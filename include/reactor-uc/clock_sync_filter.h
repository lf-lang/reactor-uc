#ifndef REACTOR_UC_CLOCK_SYNC_FILTER_H
#define REACTOR_UC_CLOCK_SYNC_FILTER_H

#include "reactor-uc/tag.h"
#include <stdbool.h>
#include <stddef.h>

/**
 * @file clock_sync_filter.h
 * @brief Selects, from the last rounds of the clock synchronization, the measurements with the least delay.
 *
 * A round measures one message in each direction. With `hw` the hardware clock of this node and
 * `correction` what has to be added to it to get the master's time:
 *
 *   master to this node:  T2hw - T1 = delay - correction   =>   correction >= T1 - T2hw   (lower bound)
 *   this node to master:  T4 - T3hw = delay + correction   =>   correction <= T4 - T3hw   (upper bound)
 *
 * because no delay is negative. The two bounds of one round are a round-trip time apart. The filter keeps
 * the bounds of the last CLOCK_SYNC_FILTER_WINDOW rounds and estimates the correction as the middle between
 * the largest lower bound and the smallest upper bound, which need not come from the same round.
 *
 * The bounds are in hardware time, so they stay valid when the synchronized clock is stepped or its rate
 * is changed. They are only comparable while the two oscillators do not drift apart by much over the
 * window, which holds for crystal oscillators and windows of some tens of seconds.
 */

/** Number of rounds the filter keeps, and the number it needs before it gives an estimate. */
#ifndef CLOCK_SYNC_FILTER_WINDOW
#define CLOCK_SYNC_FILTER_WINDOW 16
#endif

/**
 * By how much a new round may contradict the rounds in the window before the window is discarded.
 * It has to cover the resolution of the time stamps and the drift of the oscillators over the window.
 */
#ifndef CLOCK_SYNC_FILTER_TOLERANCE
#define CLOCK_SYNC_FILTER_TOLERANCE MSEC(10)
#endif

typedef struct {
  interval_t lower; // The correction is at least this.
  interval_t upper; // The correction is at most this.
} ClockSyncBounds;

typedef struct {
  ClockSyncBounds rounds[CLOCK_SYNC_FILTER_WINDOW];
  size_t count;  // Number of valid entries in `rounds`.
  size_t next;   // Index of the entry the next round is written to.
  bool acquired; // Whether the window has been full since it was last discarded.
} ClockSyncFilter;

void ClockSyncFilter_ctor(ClockSyncFilter* self);

/**
 * @brief Add the bounds of a completed round.
 *
 * If the round contradicts the rounds in the window by more than CLOCK_SYNC_FILTER_TOLERANCE, the master's
 * clock has changed: the window is discarded and starts again with this round.
 *
 * @return true if the window was discarded.
 */
bool ClockSyncFilter_add(ClockSyncFilter* self, interval_t lower, interval_t upper);

/**
 * @brief The current estimate of the correction.
 *
 * @param correction Set to the middle between the best lower and the best upper bound.
 * @param width Set to the distance between the two; the estimate is off by at most half of it, unless a
 *        delay is always longer in one direction by more than that. May be NULL.
 * @return false if the window has not been full since it was last discarded; nothing is set then.
 */
bool ClockSyncFilter_estimate(const ClockSyncFilter* self, interval_t* correction, interval_t* width);

#endif // REACTOR_UC_CLOCK_SYNC_FILTER_H
