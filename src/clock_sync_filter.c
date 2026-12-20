#include "reactor-uc/clock_sync_filter.h"

void ClockSyncFilter_ctor(ClockSyncFilter* self) {
  self->count = 0;
  self->next = 0;
  self->acquired = false;
}

/** The largest lower and the smallest upper bound in the window. The window must not be empty. */
static void ClockSyncFilter_best_bounds(const ClockSyncFilter* self, interval_t* lower, interval_t* upper) {
  *lower = self->rounds[0].lower;
  *upper = self->rounds[0].upper;
  for (size_t i = 1; i < self->count; i++) {
    if (self->rounds[i].lower > *lower) {
      *lower = self->rounds[i].lower;
    }
    if (self->rounds[i].upper < *upper) {
      *upper = self->rounds[i].upper;
    }
  }
}

bool ClockSyncFilter_add(ClockSyncFilter* self, interval_t lower, interval_t upper) {
  bool discarded = false;
  if (self->count > 0) {
    interval_t best_lower;
    interval_t best_upper;
    ClockSyncFilter_best_bounds(self, &best_lower, &best_upper);
    if (lower > best_upper + CLOCK_SYNC_FILTER_TOLERANCE || upper < best_lower - CLOCK_SYNC_FILTER_TOLERANCE) {
      ClockSyncFilter_ctor(self);
      discarded = true;
    }
  }

  self->rounds[self->next].lower = lower;
  self->rounds[self->next].upper = upper;
  self->next = (self->next + 1) % CLOCK_SYNC_FILTER_WINDOW;
  if (self->count < CLOCK_SYNC_FILTER_WINDOW) {
    self->count++;
  }
  if (self->count == CLOCK_SYNC_FILTER_WINDOW) {
    self->acquired = true;
  }
  return discarded;
}

bool ClockSyncFilter_estimate(const ClockSyncFilter* self, interval_t* correction, interval_t* width) {
  if (!self->acquired) {
    return false;
  }
  interval_t lower;
  interval_t upper;
  ClockSyncFilter_best_bounds(self, &lower, &upper);
  *correction = lower + (upper - lower) / 2;
  if (width != NULL) {
    *width = upper - lower;
  }
  return true;
}
