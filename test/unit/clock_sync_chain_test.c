// A chain of three nodes: A is the grandmaster, B synchronizes to A and C to B. Every node has its own
// hardware clock, PhysicalClock and ClockSynchronization. C never exchanges a message with A.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "reactor-uc/clock_synchronization.h"
#include "reactor-uc/environments/federated_environment.h"
#include "unity.h"

typedef struct {
  Platform super;
  instant_t boot; // Hardware time is the true time minus this, ...
  int ppm;        // ... running fast by this.
} FakePlatform;

typedef struct {
  FederatedEnvironment env;
  FakePlatform platform;
  ClockSynchronization clock_sync;
  int steps;
} Node;

static Node node_b;
static Node node_c;
static FakePlatform platform_a; // The grandmaster has only a hardware clock.
Environment* _lf_environment = &node_b.env.super;

static instant_t true_time;

static instant_t hw_at(const FakePlatform* platform, instant_t time) {
  instant_t elapsed = time - platform->boot;
  return elapsed + elapsed / 1000000 * platform->ppm;
}
static instant_t fake_get_physical_time(Platform* self) { return hw_at((FakePlatform*)self, true_time); }
static void fake_notify(Platform* self) { (void)self; }

static void fake_step_clock(Scheduler* self, interval_t step);
static Scheduler scheduler_b = {.step_clock = fake_step_clock};
static Scheduler scheduler_c = {.step_clock = fake_step_clock};
static void fake_step_clock(Scheduler* self, interval_t step) {
  (void)step;
  (self == &scheduler_b ? &node_b : &node_c)->steps++;
}

static uint32_t rng_state;
static interval_t random_between(interval_t min, interval_t max) {
  rng_state = rng_state * 1664525u + 1013904223u;
  return min + USEC((interval_t)((rng_state >> 8) % (uint32_t)((max - min) / USEC(1) + 1)));
}
/** One message through the access point twice, with 0 to 200 ms of random delay each time. */
static interval_t slow_delay(void) { return MSEC(2) + random_between(0, MSEC(200)) + random_between(0, MSEC(200)); }
static interval_t fast_delay(void) { return random_between(MSEC(1), MSEC(3)); }

static void node_setup(Node* node, Scheduler* scheduler, instant_t boot, int ppm) {
  memset(node, 0, sizeof(*node));
  node->platform.super.get_physical_time = fake_get_physical_time;
  node->platform.super.notify = fake_notify;
  node->platform.boot = boot;
  node->platform.ppm = ppm;
  node->env.super.platform = &node->platform.super;
  node->env.super.scheduler = scheduler;
  PhysicalClock_ctor(&node->env.clock, &node->env.super, true);
  node->clock_sync.env = &node->env.super;
  node->clock_sync.servo.Kp = CLOCK_SYNC_DEFAULT_KP;
  node->clock_sync.servo.Ki = CLOCK_SYNC_DEFAULT_KI;
  node->clock_sync.servo.clamp = CLOCK_SYNC_DEFAULT_MAX_ADJ;
  ClockSyncFilter_ctor(&node->clock_sync.filter);
}

static void setup(void) {
  true_time = SEC(100);
  rng_state = 7;
  platform_a.boot = SEC(40); // A has been up for a minute,
  platform_a.ppm = 0;
  node_setup(&node_b, &scheduler_b, SEC(70), 15);  // B for half a minute,
  node_setup(&node_c, &scheduler_c, SEC(95), -20); // C for five seconds.
}

/** The synchronized time of a node at a true time. */
static instant_t sync_at(Node* node, instant_t time) {
  instant_t saved = true_time;
  true_time = time;
  instant_t sync = node->env.clock.get_time(&node->env.clock);
  true_time = saved;
  return sync;
}

/**
 * One round of `slave` with its master, started at `start`. What the handlers of the messages do is done
 * here: the master sends its synchronized time and its correction, the slave subtracts one from the other.
 * `master` is NULL for the grandmaster, whose synchronized clock is its hardware clock.
 */
static void do_round(Node* slave, Node* master, instant_t start, interval_t (*delay)(void)) {
  const FakePlatform* master_platform = master ? &master->platform : &platform_a;
  instant_t sent1 = start + delay();
  instant_t received2 = sent1 + delay();
  instant_t sent3 = received2 + MSEC(1);
  instant_t received4 = sent3 + delay();

  instant_t time1 = master ? sync_at(master, sent1) : hw_at(master_platform, sent1);
  instant_t time4 = master ? sync_at(master, received4) : hw_at(master_platform, received4);
  interval_t correction1 = time1 - hw_at(master_platform, sent1);
  interval_t correction4 = time4 - hw_at(master_platform, received4);

  slave->clock_sync.timestamps.t1 = time1 - correction1;
  slave->clock_sync.timestamps.t2 = hw_at(&slave->platform, received2);
  slave->clock_sync.timestamps.t3 = hw_at(&slave->platform, sent3);
  slave->clock_sync.timestamps.t4 = time4 - correction4;
  slave->clock_sync.master_correction = correction4;
  slave->clock_sync.master_synchronized = master ? master->clock_sync.has_initial_sync : true;
  ClockSynchronization_add_round(&slave->clock_sync);
}

static interval_t magnitude(interval_t x) { return x < 0 ? -x : x; }
/** How far a node's synchronized clock is from the grandmaster's. */
static interval_t error_of(Node* node) { return sync_at(node, true_time) - hw_at(&platform_a, true_time); }

/** One period of 1 s for both nodes. A round completes with the given chance, for each node on its own. */
static void period(int percent_completed, interval_t (*delay)(void)) {
  instant_t start = true_time;
  ClockSynchronization_correct_clock(&node_b.clock_sync);
  ClockSynchronization_correct_clock(&node_c.clock_sync);
  if (random_between(0, USEC(99)) < USEC(percent_completed)) {
    do_round(&node_b, NULL, start, delay);
  }
  if (random_between(0, USEC(99)) < USEC(percent_completed)) {
    do_round(&node_c, &node_b, start, delay);
  }
  true_time = start + SEC(1);
}

/** C fills its window while B is not synchronized yet, and is synchronized right after B. */
void test_chain_starts_in_one_window(void) {
  setup();
  int b_synchronized_at = -1;
  int c_synchronized_at = -1;
  for (int i = 0; i < 40 && c_synchronized_at < 0; i++) {
    period(100, slow_delay);
    if (node_b.clock_sync.has_initial_sync && b_synchronized_at < 0) {
      b_synchronized_at = i;
    }
    if (node_c.clock_sync.has_initial_sync && c_synchronized_at < 0) {
      c_synchronized_at = i;
    }
    // C is never ahead of its master.
    TEST_ASSERT_TRUE(node_b.clock_sync.has_initial_sync || !node_c.clock_sync.has_initial_sync);
  }
  printf("chain start: B synchronized in period %d, C in period %d\n", b_synchronized_at, c_synchronized_at);
  TEST_ASSERT_EQUAL_INT(CLOCK_SYNC_FILTER_WINDOW, b_synchronized_at);
  TEST_ASSERT_INT_WITHIN(2, b_synchronized_at, c_synchronized_at);
  TEST_ASSERT_EQUAL_INT(1, node_b.steps);
  TEST_ASSERT_EQUAL_INT(1, node_c.steps);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(200), magnitude(error_of(&node_c)));
}

/** Ten minutes on the slow network: neither clock is stepped again, and C's window is never discarded. */
void test_chain_on_slow_network(void) {
  setup();
  for (int i = 0; i < 60; i++) {
    period(75, slow_delay);
  }
  TEST_ASSERT_TRUE(node_c.clock_sync.has_initial_sync);

  double sum_sq_b = 0;
  double sum_sq_c = 0;
  interval_t worst_b = 0;
  interval_t worst_c = 0;
  bool c_acquired = true;
  for (int i = 0; i < 600; i++) {
    period(75, slow_delay);
    true_time -= MSEC(500); // read the clocks in the middle of the period
    interval_t b = magnitude(error_of(&node_b));
    interval_t c = magnitude(error_of(&node_c));
    true_time += MSEC(500);
    worst_b = b > worst_b ? b : worst_b;
    worst_c = c > worst_c ? c : worst_c;
    sum_sq_b += (double)b * (double)b;
    sum_sq_c += (double)c * (double)c;
    c_acquired = c_acquired && node_c.clock_sync.filter.acquired;
  }
  printf("chain, slow network: B largest error %lld us, rms %.0f us; C largest error %lld us, rms %.0f us\n",
         (long long)(worst_b / 1000), sqrt(sum_sq_b / 600) / 1000, (long long)(worst_c / 1000),
         sqrt(sum_sq_c / 600) / 1000);
  TEST_ASSERT_EQUAL_INT(1, node_b.steps);
  TEST_ASSERT_EQUAL_INT(1, node_c.steps);
  TEST_ASSERT_TRUE(c_acquired);
  // Each hop adds its own uncertainty: C is within twice what one hop is held to.
  TEST_ASSERT_LESS_THAN_INT64(CLOCK_SYNC_INITAL_STEP_THRESHOLD, worst_b);
  TEST_ASSERT_LESS_THAN_INT64(2 * CLOCK_SYNC_INITAL_STEP_THRESHOLD, worst_c);
}

void test_chain_on_fast_network(void) {
  setup();
  for (int i = 0; i < 60; i++) {
    period(100, fast_delay);
  }
  interval_t worst_c = 0;
  for (int i = 0; i < 300; i++) {
    period(100, fast_delay);
    interval_t c = magnitude(error_of(&node_c));
    worst_c = c > worst_c ? c : worst_c;
  }
  printf("chain, fast network: C largest error %lld us\n", (long long)(worst_c / 1000));
  TEST_ASSERT_EQUAL_INT(1, node_c.steps);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(3), worst_c);
}

/** B's clock is stepped by a second (as its master's would make it): C follows without a new window. */
void test_follower_follows_a_step_of_its_master(void) {
  setup();
  for (int i = 0; i < 60; i++) {
    period(100, fast_delay);
  }
  TEST_ASSERT_EQUAL_INT(1, node_c.steps);

  platform_a.boot -= SEC(1); // the grandmaster's clock is a second ahead of where it was
  int periods = 0;
  while (magnitude(error_of(&node_c)) > MSEC(5) && periods < 60) {
    period(100, fast_delay);
    periods++;
    TEST_ASSERT_TRUE(node_c.clock_sync.filter.acquired); // C's window is about B's hardware clock: untouched
  }
  printf("master stepped: C back within 5 ms after %d periods (B steps %d, C steps %d)\n", periods, node_b.steps,
         node_c.steps);
  // B needs a new window, since its master's hardware clock has changed. C then follows at once.
  TEST_ASSERT_LESS_THAN_INT(CLOCK_SYNC_FILTER_WINDOW + 5, periods);
  TEST_ASSERT_EQUAL_INT(2, node_b.steps);
  TEST_ASSERT_EQUAL_INT(2, node_c.steps);
}

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_chain_starts_in_one_window);
  RUN_TEST(test_chain_on_slow_network);
  RUN_TEST(test_chain_on_fast_network);
  RUN_TEST(test_follower_follows_a_step_of_its_master);
  return UNITY_END();
}
