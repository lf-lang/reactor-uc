// Closed-loop tests of the clock-sync servo for different sync periods. The source is included to reach the static
// functions. The mock clock models a slave whose clock is theta ahead of the master: an adjustment of the clock rate
// (in ppb) stays in effect for one sync period, so it changes theta by (drift + adjustment) * period.
#include "../../src/clock_synchronization.c"
#include "unity.h"

static FederatedEnvironment fenv;
Environment* _lf_environment = &fenv.super; // NOLINT
static ClockSynchronization cs;
static Scheduler sched;
static Platform platform;
static NeighborClock neighbor_clocks[1];
static ClockSyncEvent payloads[NUM_RESERVED_EVENTS];
static bool payloads_used[NUM_RESERVED_EVENTS];

static interval_t theta;
static interval_t adjustment_ppb;
static int steps;

static lf_ret_t mock_step_time(PhysicalClock* self, interval_t step) {
  (void)self;
  theta += step;
  steps++;
  return LF_OK;
}
static lf_ret_t mock_adjust_time(PhysicalClock* self, interval_t ppb) {
  (void)self;
  adjustment_ppb = ppb;
  return LF_OK;
}
static void mock_step_clock(Scheduler* self, interval_t step) {
  (void)self;
  (void)step;
}
static lf_ret_t mock_schedule_system_event_at(Scheduler* self, SystemEvent* event) {
  (void)self;
  (void)event;
  return LF_OK;
}
static void mock_notify(Platform* self) { (void)self; }
static instant_t mock_get_physical_time(Platform* self) {
  (void)self;
  return 0;
}

static void init(interval_t period) {
  memset(&fenv, 0, sizeof(fenv));
  memset(&cs, 0, sizeof(cs));
  memset(payloads_used, 0, sizeof(payloads_used));
  fenv.clock.step_time = mock_step_time;
  fenv.clock.adjust_time = mock_adjust_time;
  sched.step_clock = mock_step_clock;
  sched.schedule_system_event_at = mock_schedule_system_event_at;
  platform.notify = mock_notify;
  platform.get_physical_time = mock_get_physical_time;
  fenv.super.scheduler = &sched;
  fenv.super.platform = &platform;
  ClockSynchronization_ctor(&cs, &fenv.super, neighbor_clocks, 1, false, sizeof(ClockSyncEvent), payloads,
                            payloads_used, NUM_RESERVED_EVENTS, period, CLOCK_SYNC_DEFAULT_MAX_ADJ,
                            CLOCK_SYNC_DEFAULT_KP, CLOCK_SYNC_DEFAULT_KI);
  theta = 0;
  adjustment_ppb = 0;
  steps = 0;
}

/** One sync round with a symmetric delay of 2 ms, then the clock runs for one period. */
static void sync_round(interval_t period, interval_t drift_ppb) {
  ClockSyncTimestamps ts;
  ts.t1 = SEC(100);
  ts.t2 = ts.t1 + MSEC(2) + theta;
  ts.t3 = ts.t2 + USEC(100);
  ts.t4 = ts.t3 - theta + MSEC(2);
  ClockSynchronization_correct_clock(&cs, &ts);
  theta += (interval_t)((double)(drift_ppb + adjustment_ppb) * (double)period / (double)BILLION);
}

static interval_t abs_time(interval_t t) { return t < 0 ? -t : t; }

/** The gains are linuxptp's for 1 s. They are kept for shorter periods and scaled by 1 s / period for longer ones. */
void test_gains_scaled_to_period(void) {
  init(MSEC(500));
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KP, cs.servo.Kp);
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KI, cs.servo.Ki);
  init(SEC(1));
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KP, cs.servo.Kp);
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KI, cs.servo.Ki);
  init(SEC(5));
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KP / 5, cs.servo.Kp);
  TEST_ASSERT_FLOAT_WITHIN(1e-6, CLOCK_SYNC_DEFAULT_KI / 5, cs.servo.Ki);
}

/** For periods of 1 s and longer, an initial offset is removed in the same way per round, whatever the period. */
static void check_same_response_per_round(interval_t period) {
  enum { ROUNDS = 30 };
  interval_t reference[ROUNDS];
  init(SEC(1));
  theta = MSEC(5);
  for (int i = 0; i < ROUNDS; i++) {
    sync_round(SEC(1), 0);
    reference[i] = theta;
  }
  init(period);
  theta = MSEC(5);
  for (int i = 0; i < ROUNDS; i++) {
    sync_round(period, 0);
    TEST_ASSERT_INT64_WITHIN(USEC(1), reference[i], theta);
  }
  TEST_ASSERT_EQUAL(0, steps);
}

void test_same_response_per_round_2s(void) { check_same_response_per_round(SEC(2)); }
void test_same_response_per_round_5s(void) { check_same_response_per_round(SEC(5)); }
void test_same_response_per_round_10s(void) { check_same_response_per_round(SEC(10)); }

/** A crystal that is 100 ppm fast: the servo removes an initial offset and the drift without stepping the clock. */
static void check_converges_with_drift(interval_t period) {
  init(period);
  theta = MSEC(10);
  interval_t max_late = 0;
  for (int i = 0; i < 200; i++) {
    sync_round(period, 100000);
    if (i >= 20 && (interval_t)i * period >= SEC(20) && abs_time(theta) > max_late) {
      max_late = abs_time(theta);
    }
  }
  TEST_ASSERT_EQUAL(0, steps);
  // After 20 rounds (and at least 20 s) the offset is small and stays small. Periods below 1 s keep the gains for
  // 1 s, so they converge in the same time, not in the same number of rounds.
  TEST_ASSERT_LESS_THAN_INT64(USEC(100), max_late);
  TEST_ASSERT_LESS_THAN_INT64(USEC(1), abs_time(theta));
}

void test_converges_with_drift_500ms(void) { check_converges_with_drift(MSEC(500)); }
void test_converges_with_drift_1s(void) { check_converges_with_drift(SEC(1)); }
void test_converges_with_drift_2s(void) { check_converges_with_drift(SEC(2)); }
void test_converges_with_drift_5s(void) { check_converges_with_drift(SEC(5)); }
void test_converges_with_drift_10s(void) { check_converges_with_drift(SEC(10)); }

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_gains_scaled_to_period);
  RUN_TEST(test_same_response_per_round_2s);
  RUN_TEST(test_same_response_per_round_5s);
  RUN_TEST(test_same_response_per_round_10s);
  RUN_TEST(test_converges_with_drift_500ms);
  RUN_TEST(test_converges_with_drift_1s);
  RUN_TEST(test_converges_with_drift_2s);
  RUN_TEST(test_converges_with_drift_5s);
  RUN_TEST(test_converges_with_drift_10s);
  return UNITY_END();
}
