// Tests of the outlier rejection in ClockSynchronization_correct_clock (RTT filter and step guard). The source is
// included to reach the static function; the clock, the scheduler and the platform are mocks that count the calls.
#include "../../src/clock_synchronization.c"
#include "unity.h"

static FederatedEnvironment fenv;
Environment* _lf_environment = &fenv.super; // NOLINT
static ClockSynchronization cs;
static Scheduler sched;
static Platform platform;

static int steps;
static int adjusts;

static lf_ret_t mock_step_time(PhysicalClock* self, interval_t step) {
  (void)self;
  (void)step;
  steps++;
  return LF_OK;
}
static lf_ret_t mock_adjust_time(PhysicalClock* self, interval_t adjustment_ppb) {
  (void)self;
  (void)adjustment_ppb;
  adjusts++;
  return LF_OK;
}
static void mock_step_clock(Scheduler* self, interval_t step) {
  (void)self;
  (void)step;
}
static void mock_notify(Platform* self) { (void)self; }
static instant_t mock_get_physical_time(Platform* self) {
  (void)self;
  return 0;
}

void setUp(void) {
  memset(&fenv, 0, sizeof(fenv));
  memset(&cs, 0, sizeof(cs));
  fenv.clock.step_time = mock_step_time;
  fenv.clock.adjust_time = mock_adjust_time;
  sched.step_clock = mock_step_clock;
  platform.notify = mock_notify;
  platform.get_physical_time = mock_get_physical_time;
  fenv.super.scheduler = &sched;
  fenv.super.platform = &platform;
  cs.env = &fenv.super;
  cs.servo.Kp = CLOCK_SYNC_DEFAULT_KP;
  cs.servo.Ki = CLOCK_SYNC_DEFAULT_KI;
  cs.servo.clamp = CLOCK_SYNC_DEFAULT_MAX_ADJ;
  steps = 0;
  adjusts = 0;
}

/** One sync round: the slave's clock is theta ahead of the master's, d_fwd/d_bwd are the delays of both messages. */
static void sync_round(interval_t theta, interval_t d_fwd, interval_t d_bwd) {
  ClockSyncTimestamps ts;
  ts.t1 = SEC(100);
  ts.t2 = ts.t1 + d_fwd + theta;
  ts.t3 = ts.t2 + USEC(100);
  ts.t4 = ts.t3 - theta + d_bwd;
  ClockSynchronization_correct_clock(&cs, &ts);
}

/** Initial sync (one step) followed by n symmetric rounds with the given one-way delay. */
static void synced_with_rounds(int n, interval_t owd) {
  sync_round(SEC(2), owd, owd);
  for (int i = 0; i < n; i++) {
    sync_round(0, owd, owd);
  }
  TEST_ASSERT_EQUAL(1, steps);
  TEST_ASSERT_EQUAL(n, adjusts);
  steps = 0;
  adjusts = 0;
}

/** Before the first sync, a large offset is stepped even if the RTT is large. */
void test_initial_step_ignores_rtt(void) {
  sync_round(SEC(1), MSEC(10), MSEC(290));
  TEST_ASSERT_EQUAL(1, steps);
}

/** After the first sync, a large offset measured with a normal RTT is still stepped. */
void test_real_step_after_sync(void) {
  synced_with_rounds(CLOCK_SYNC_RTT_WINDOW, MSEC(3));
  sync_round(MSEC(500), MSEC(3), MSEC(3));
  TEST_ASSERT_EQUAL(1, steps);
}

/** One delayed reply (TCP retransmission) after the window is full: discarded, neither stepped nor adjusted. */
void test_delayed_round_is_discarded(void) {
  synced_with_rounds(CLOCK_SYNC_RTT_WINDOW, MSEC(3));
  sync_round(0, MSEC(3), MSEC(280));
  TEST_ASSERT_EQUAL(0, steps);
  TEST_ASSERT_EQUAL(0, adjusts);
}

/** Window not yet full: a delayed round whose offset may be small is not stepped but goes to the servo. */
void test_uncertain_offset_goes_to_servo(void) {
  synced_with_rounds(0, MSEC(3));
  sync_round(0, MSEC(3), MSEC(280)); // offset estimate 138.5 ms, rtt / 2 = 141.5 ms
  TEST_ASSERT_EQUAL(0, steps);
  TEST_ASSERT_EQUAL(1, adjusts);
}

/** A lasting increase of the delay is accepted once the window only holds the new RTTs. */
void test_window_follows_lasting_rtt_increase(void) {
  synced_with_rounds(CLOCK_SYNC_RTT_WINDOW, MSEC(3));
  for (int i = 0; i < 20; i++) {
    sync_round(0, MSEC(30), MSEC(30));
  }
  TEST_ASSERT_EQUAL(0, steps);
  TEST_ASSERT_EQUAL(20 - CLOCK_SYNC_RTT_WINDOW, adjusts);
}

static uint32_t lcg_state = 1;
static interval_t jitter(interval_t max) {
  lcg_state = lcg_state * 1103515245u + 12345u;
  return (interval_t)((lcg_state >> 8) % (uint32_t)(max / 1000)) * 1000;
}

/** A slow link (BLE-like: one-way delay 30 ms + up to 20 ms jitter per message) is not filtered away. */
void test_slow_link_keeps_rounds(void) {
  synced_with_rounds(CLOCK_SYNC_RTT_WINDOW, MSEC(30));
  for (int i = 0; i < 100; i++) {
    sync_round(0, MSEC(30) + jitter(MSEC(20)), MSEC(30) + jitter(MSEC(20)));
  }
  TEST_ASSERT_EQUAL(0, steps);
  TEST_ASSERT_EQUAL(100, adjusts);
  // A message delayed by a retransmission is still discarded.
  sync_round(0, MSEC(30), MSEC(400));
  TEST_ASSERT_EQUAL(100, adjusts);
}

/** A very fast link (50 us one way, up to 0.75 ms jitter): the floor J keeps the rounds, a 5 ms RTT is discarded. */
void test_fast_link_floor(void) {
  synced_with_rounds(CLOCK_SYNC_RTT_WINDOW, USEC(50));
  for (int i = 0; i < 100; i++) {
    sync_round(0, USEC(50) + jitter(USEC(750)), USEC(50) + jitter(USEC(750)));
  }
  TEST_ASSERT_EQUAL(100, adjusts);
  sync_round(0, USEC(50), MSEC(5));
  TEST_ASSERT_EQUAL(100, adjusts);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_initial_step_ignores_rtt);
  RUN_TEST(test_real_step_after_sync);
  RUN_TEST(test_delayed_round_is_discarded);
  RUN_TEST(test_uncertain_offset_goes_to_servo);
  RUN_TEST(test_window_follows_lasting_rtt_increase);
  RUN_TEST(test_slow_link_keeps_rounds);
  RUN_TEST(test_fast_link_floor);
  return UNITY_END();
}
