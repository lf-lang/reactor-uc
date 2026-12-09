// The clock synchronization from a completed round to the clock, in a loop with a simulated master:
// rounds with random delays go into ClockSynchronization_add_round, ClockSynchronization_correct_clock
// runs once per period, and the synchronized clock is compared with the master's.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "reactor-uc/clock_synchronization.h"
#include "reactor-uc/environments/federated_environment.h"
#include "unity.h"

static FederatedEnvironment env;
Environment* _lf_environment = &env.super;

static instant_t hw_time;
static int clock_steps;
static interval_t master_offset;

static instant_t fake_get_physical_time(Platform* self) {
  (void)self;
  return hw_time;
}
static void fake_notify(Platform* self) { (void)self; }
static void fake_step_clock(Scheduler* self, interval_t step) {
  (void)self;
  (void)step;
  clock_steps++;
}

static Platform platform = {.get_physical_time = fake_get_physical_time, .notify = fake_notify};
static Scheduler scheduler = {.step_clock = fake_step_clock};
static ClockSynchronization clock_sync;

/** The master's clock at a hardware time of this node: ahead by master_offset and 20 ppm faster. */
static instant_t master_time(instant_t hw) { return hw + master_offset + hw / 1000000 * 20; }

static uint32_t rng_state;
static interval_t random_between(interval_t min, interval_t max) {
  rng_state = rng_state * 1664525u + 1013904223u;
  return min + USEC((interval_t)((rng_state >> 8) % (uint32_t)((max - min) / USEC(1) + 1)));
}

/** The delay of one message that passes the access point twice, with 0 to 200 ms of random delay each time. */
static interval_t slow_delay(void) { return MSEC(2) + random_between(0, MSEC(200)) + random_between(0, MSEC(200)); }
static interval_t fast_delay(void) { return random_between(MSEC(1), MSEC(3)); }

static void setup(interval_t offset) {
  memset(&env, 0, sizeof(env));
  env.super.platform = &platform;
  env.super.scheduler = &scheduler;
  PhysicalClock_ctor(&env.clock, &env.super, true);

  memset(&clock_sync, 0, sizeof(clock_sync));
  clock_sync.env = &env.super;
  clock_sync.servo.Kp = CLOCK_SYNC_DEFAULT_KP;
  clock_sync.servo.Ki = CLOCK_SYNC_DEFAULT_KI;
  clock_sync.servo.clamp = CLOCK_SYNC_DEFAULT_MAX_ADJ;
  ClockSyncFilter_ctor(&clock_sync.filter);
  // The master is a grandmaster: its synchronized clock is its hardware clock.
  clock_sync.master_synchronized = true;
  clock_sync.master_correction = 0;

  hw_time = SEC(10);
  clock_steps = 0;
  master_offset = offset;
  rng_state = 2026;
}

/** One round that starts at `start`. With `quantize` the time stamps have a resolution of 1 ms. */
static void do_round(instant_t start, interval_t (*delay)(void), bool quantize) {
  instant_t sync_sent_hw = start + delay(); // the request reaches the master
  instant_t t2 = sync_sent_hw + delay();
  instant_t t3 = t2 + MSEC(1);
  clock_sync.timestamps.t1 = master_time(sync_sent_hw);
  clock_sync.timestamps.t2 = t2;
  clock_sync.timestamps.t3 = t3;
  clock_sync.timestamps.t4 = master_time(t3 + delay());
  if (quantize) {
    clock_sync.timestamps.t1 -= clock_sync.timestamps.t1 % MSEC(1);
    clock_sync.timestamps.t2 -= clock_sync.timestamps.t2 % MSEC(1);
    clock_sync.timestamps.t3 -= clock_sync.timestamps.t3 % MSEC(1);
    clock_sync.timestamps.t4 -= clock_sync.timestamps.t4 % MSEC(1);
  }
  ClockSynchronization_add_round(&clock_sync);
}

static interval_t clock_error(void) { return env.clock.get_time(&env.clock) - master_time(hw_time); }
static interval_t magnitude(interval_t x) { return x < 0 ? -x : x; }

/**
 * Runs `periods` periods of 1 s. A round completes in `percent_completed` of them. Returns the largest
 * error of the clock, read in the middle of each period, and adds up the squares for the caller.
 */
static interval_t run(int periods, int percent_completed, interval_t (*delay)(void), bool quantize, double* sum_sq) {
  interval_t worst = 0;
  for (int i = 0; i < periods; i++) {
    instant_t period_start = hw_time;
    ClockSynchronization_correct_clock(&clock_sync);
    if (random_between(0, USEC(99)) < USEC(percent_completed)) {
      do_round(period_start, delay, quantize);
    }
    hw_time = period_start + MSEC(500);
    interval_t error = magnitude(clock_error());
    worst = error > worst ? error : worst;
    if (sum_sq) {
      *sum_sq += (double)error * (double)error;
    }
    hw_time = period_start + SEC(1);
  }
  return worst;
}

/** Until a window of rounds is full the clock is not touched; then it is set once, with the rate at zero. */
void test_initial_synchronization_waits_for_full_window(void) {
  setup(SEC(4));
  for (int i = 0; i < CLOCK_SYNC_FILTER_WINDOW; i++) {
    ClockSynchronization_correct_clock(&clock_sync);
    TEST_ASSERT_FALSE(clock_sync.has_initial_sync);
    TEST_ASSERT_EQUAL_INT64(hw_time, env.clock.get_time(&env.clock));
    do_round(hw_time, slow_delay, false);
    hw_time += SEC(1);
  }
  TEST_ASSERT_EQUAL_INT(0, clock_steps);

  // A rate left on the clock must not survive the step.
  env.clock.adjust_time(&env.clock, 50000000);
  ClockSynchronization_correct_clock(&clock_sync);
  TEST_ASSERT_TRUE(clock_sync.has_initial_sync);
  TEST_ASSERT_EQUAL_INT(1, clock_steps);
  TEST_ASSERT_TRUE(env.clock.adjustment == 0.0);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(100), magnitude(clock_error()));
}

/** Ten minutes at the slow access point with a quarter of the rounds lost: no step after the first. */
void test_slow_network(void) {
  setup(SEC(4));
  run(40, 75, slow_delay, false, NULL);
  TEST_ASSERT_TRUE(clock_sync.has_initial_sync);
  TEST_ASSERT_EQUAL_INT(1, clock_steps);

  double sum_sq = 0;
  interval_t worst = run(600, 75, slow_delay, false, &sum_sq);
  printf("slow network: largest error %lld us, rms %.0f us\n", (long long)(worst / 1000), sqrt(sum_sq / 600) / 1000);
  TEST_ASSERT_EQUAL_INT(1, clock_steps);
  // The error stays below the step threshold, which is why nothing steps the clock again. How far below
  // depends on the delays: here the two best bounds of a window are often 100 ms and more apart.
  TEST_ASSERT_LESS_THAN_INT64(CLOCK_SYNC_INITAL_STEP_THRESHOLD, worst);
  TEST_ASSERT_TRUE(sqrt(sum_sq / 600) < (double)MSEC(30));
}

/** No round completes for a minute: the clock stays where it is, whatever rate it had before. */
void test_no_rounds_for_a_while(void) {
  setup(SEC(4));
  run(120, 75, slow_delay, false, NULL);
  interval_t before = magnitude(clock_error());
  interval_t worst = run(60, 0, slow_delay, false, NULL);
  printf("no rounds: error %lld us before, at most %lld us during\n", (long long)(before / 1000),
         (long long)(worst / 1000));
  TEST_ASSERT_EQUAL_INT(1, clock_steps);
  // 20 ppm for a minute are 1.2 ms; the rest is what the clock was off by when the rounds stopped.
  TEST_ASSERT_LESS_THAN_INT64(before + MSEC(5), worst);
}

/** A network without added delay and time stamps of 1 ms resolution: the window is never discarded. */
void test_fast_network(void) {
  setup(SEC(4));
  run(40, 100, fast_delay, true, NULL);
  TEST_ASSERT_TRUE(clock_sync.has_initial_sync);

  double sum_sq = 0;
  bool acquired = true;
  interval_t worst = 0;
  for (int i = 0; i < 300; i++) {
    interval_t w = run(1, 100, fast_delay, true, &sum_sq);
    worst = w > worst ? w : worst;
    acquired = acquired && clock_sync.filter.acquired;
  }
  printf("fast network: largest error %lld us, rms %.0f us\n", (long long)(worst / 1000), sqrt(sum_sq / 300) / 1000);
  TEST_ASSERT_TRUE(acquired);
  TEST_ASSERT_EQUAL_INT(1, clock_steps);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(3), worst);
}

/** The master's clock jumps by two seconds: one more step, after a new window of rounds. */
void test_master_steps_its_clock(void) {
  setup(SEC(4));
  run(60, 100, slow_delay, false, NULL);
  TEST_ASSERT_EQUAL_INT(1, clock_steps);

  master_offset += SEC(2);
  run(CLOCK_SYNC_FILTER_WINDOW, 100, slow_delay, false, NULL);
  // The window has started again and is not full: the clock has not been stepped on a single round.
  TEST_ASSERT_EQUAL_INT(1, clock_steps);
  run(5, 100, slow_delay, false, NULL);
  TEST_ASSERT_EQUAL_INT(2, clock_steps);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(100), magnitude(clock_error()));
}

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_initial_synchronization_waits_for_full_window);
  RUN_TEST(test_slow_network);
  RUN_TEST(test_no_rounds_for_a_while);
  RUN_TEST(test_fast_network);
  RUN_TEST(test_master_steps_its_clock);
  return UNITY_END();
}
