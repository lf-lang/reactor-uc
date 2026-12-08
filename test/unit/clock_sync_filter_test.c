#include "unity.h"

#include "reactor-uc/clock_sync_filter.h"

#include <stdint.h>

/** A small generator of our own, so that the test has the same delays on every platform. */
static uint32_t rng_state = 12345;
static interval_t random_delay(interval_t min, interval_t max) {
  rng_state = rng_state * 1664525u + 1013904223u;
  // 24 random bits, taken as microseconds: enough for delays of up to 16 seconds.
  return min + USEC((interval_t)((rng_state >> 8) % (uint32_t)((max - min) / USEC(1) + 1)));
}

/** Bounds of a round with the given delays, for a node whose clock needs `correction`. */
static void add_round(ClockSyncFilter* filter, interval_t correction, interval_t to_node, interval_t to_master) {
  ClockSyncFilter_add(filter, correction - to_node, correction + to_master);
}

void test_no_estimate_before_window_is_full(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  interval_t correction = -1;

  for (int i = 0; i < CLOCK_SYNC_FILTER_WINDOW - 1; i++) {
    add_round(&filter, MSEC(50), MSEC(10), MSEC(10));
    TEST_ASSERT_FALSE(ClockSyncFilter_estimate(&filter, &correction, NULL));
  }
  TEST_ASSERT_EQUAL_INT64(-1, correction);

  add_round(&filter, MSEC(50), MSEC(10), MSEC(10));
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, NULL));
  TEST_ASSERT_EQUAL_INT64(MSEC(50), correction);
}

/** The example of three rounds: none is good, the best bound of each direction together is. */
void test_best_bounds_come_from_different_rounds(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  for (int i = 0; i < CLOCK_SYNC_FILTER_WINDOW - 3; i++) {
    add_round(&filter, MSEC(50), MSEC(200), MSEC(200));
  }
  add_round(&filter, MSEC(50), MSEC(150), MSEC(20));
  add_round(&filter, MSEC(50), MSEC(10), MSEC(180));
  add_round(&filter, MSEC(50), MSEC(90), MSEC(5));

  interval_t correction;
  interval_t width;
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, &width));
  // Lower bound 50 - 10 = 40 from the second of them, upper bound 50 + 5 = 55 from the third.
  TEST_ASSERT_EQUAL_INT64(USEC(47500), correction);
  TEST_ASSERT_EQUAL_INT64(MSEC(15), width);
}

/** Delays of 0 to 200 ms at random in each direction: a single round is off by up to 100 ms. */
void test_random_delays(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  const interval_t truth = SEC(3) + MSEC(12);
  interval_t worst_single = 0;
  interval_t worst_filtered = 0;

  for (int i = 0; i < 2000; i++) {
    interval_t to_node = random_delay(0, MSEC(200));
    interval_t to_master = random_delay(0, MSEC(200));
    add_round(&filter, truth, to_node, to_master);

    interval_t single = (to_master - to_node) / 2;
    single = single < 0 ? -single : single;
    worst_single = single > worst_single ? single : worst_single;

    interval_t correction;
    interval_t width;
    if (ClockSyncFilter_estimate(&filter, &correction, &width)) {
      interval_t error = correction > truth ? correction - truth : truth - correction;
      worst_filtered = error > worst_filtered ? error : worst_filtered;
      // The truth is within the bounds, so the error is at most half their distance.
      TEST_ASSERT_TRUE(error <= width / 2);
    }
  }
  TEST_ASSERT_GREATER_THAN_INT64(MSEC(90), worst_single);
  TEST_ASSERT_LESS_THAN_INT64(MSEC(45), worst_filtered);
}

/** A delay that is always longer in one direction leaves half the difference, and no more. */
void test_fixed_asymmetry_stays(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  const interval_t truth = MSEC(500);
  interval_t sum = 0;
  int estimates = 0;

  for (int i = 0; i < 2000; i++) {
    add_round(&filter, truth, random_delay(MSEC(50), MSEC(250)), random_delay(0, MSEC(200)));
    interval_t correction;
    if (ClockSyncFilter_estimate(&filter, &correction, NULL)) {
      sum += correction;
      estimates++;
    }
  }
  // The node's clock ends up behind by (50 - 0) / 2 = 25 ms on average. What a window of random delays
  // has not found moves a single estimate around that, in both directions.
  TEST_ASSERT_INT64_WITHIN(MSEC(3), truth - MSEC(25), sum / estimates);
}

/** Old rounds leave the window: a slow change of the correction is followed. */
void test_window_follows_drift(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  interval_t truth = 0;
  interval_t correction = 0;

  for (int i = 0; i < 200; i++) {
    truth += USEC(20); // 20 ppm at one round a second
    add_round(&filter, truth, MSEC(2), MSEC(2));
  }
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, NULL));
  TEST_ASSERT_INT64_WITHIN(USEC(400), truth, correction);
}

/** The master's clock jumps: the window starts again and gives no estimate until it is full. */
void test_contradiction_discards_window(void) {
  ClockSyncFilter filter;
  ClockSyncFilter_ctor(&filter);
  interval_t correction = 0;

  for (int i = 0; i < CLOCK_SYNC_FILTER_WINDOW; i++) {
    TEST_ASSERT_FALSE(ClockSyncFilter_add(&filter, MSEC(100) - MSEC(5), MSEC(100) + MSEC(5)));
  }
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, NULL));

  // Within the tolerance: kept.
  TEST_ASSERT_FALSE(ClockSyncFilter_add(&filter, MSEC(100) + MSEC(8), MSEC(100) + MSEC(30)));
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, NULL));

  // The master is two seconds ahead now.
  TEST_ASSERT_TRUE(ClockSyncFilter_add(&filter, SEC(2) - MSEC(5), SEC(2) + MSEC(5)));
  TEST_ASSERT_FALSE(ClockSyncFilter_estimate(&filter, &correction, NULL));
  for (int i = 1; i < CLOCK_SYNC_FILTER_WINDOW; i++) {
    TEST_ASSERT_FALSE(ClockSyncFilter_add(&filter, SEC(2) - MSEC(5), SEC(2) + MSEC(5)));
  }
  TEST_ASSERT_TRUE(ClockSyncFilter_estimate(&filter, &correction, NULL));
  TEST_ASSERT_EQUAL_INT64(SEC(2), correction);
}

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_no_estimate_before_window_is_full);
  RUN_TEST(test_best_bounds_come_from_different_rounds);
  RUN_TEST(test_random_delays);
  RUN_TEST(test_fixed_asymmetry_stays);
  RUN_TEST(test_window_follows_drift);
  RUN_TEST(test_contradiction_discards_window);
  return UNITY_END();
}
