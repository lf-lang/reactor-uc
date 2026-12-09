#ifndef REACTOR_UC_CLOCK_SYNCHRONIZATION_H
#define REACTOR_UC_CLOCK_SYNCHRONIZATION_H

#include "reactor-uc/error.h"
#include "reactor-uc/tag.h"
#include "reactor-uc/event.h"
#include "proto/message.pb.h"
#include "reactor-uc/clock_sync_filter.h"

#define CLOCK_SYNC_DEFAULT_PERIOD SEC(1)
#define CLOCK_SYNC_DEFAULT_KP 0.7            // Default value from linuxptp
#define CLOCK_SYNC_DEFAULT_KI 0.3            // Default value from linuxptp
#define CLOCK_SYNC_DEFAULT_MAX_ADJ 200000000 // This is the default max-ppb value for linuxptp
#define CLOCK_SYNC_INITAL_STEP_THRESHOLD MSEC(100)

typedef struct ClockSynchronization ClockSynchronization;
typedef struct Environment Environment;

typedef struct {
  int priority; // The clock-sync priority of a neighbor, lower is better.
} NeighborClock;

/** The payload of a clock-sync system event */
typedef struct {
  int neighbor_index;   // The index of the neighbor that the event is for.
  instant_t hw_time;    // The hardware time at which the message arrived. Unused for events of our own.
  ClockSyncMessage msg; // The message received from that neighbor.
} ClockSyncEvent;

/** Parameters and state needed by the clock servo. */
typedef struct {
  float Kp;                     // Kp of the PID controller
  float Ki;                     // Ki of the PID controller.
  interval_t accumulated_error; // The accumulated error (multiplied by Ki)
  interval_t last_error;        // The error from the last iteration (used to calculate the derivative)
  interval_t clamp;             // The maximum adjustment that the servo can make in one iteration.
} ClockServo;

/**
 * The four timestamps of a round, all in hardware time: T1 and T4 of the master's hardware clock, T2 and T3
 * of this node's. Hardware clocks are never corrected, so the measurements of several rounds can be compared
 * while the synchronized clock of this node, and that of a master which is not the grandmaster, are being
 * corrected (see clock_sync_filter.h). A master sends its synchronized time together with what its
 * synchronized clock adds to its hardware clock; T1 and T4 are the difference of the two.
 */
typedef struct {
  instant_t t1; // Master's hardware time when it sent the sync message.
  instant_t t2; // Hardware time when the slave received the sync message.
  instant_t t3; // Hardware time when the slave sent the follow-up message.
  instant_t t4; // Master's hardware time when it received the follow-up message.
} ClockSyncTimestamps;

struct ClockSynchronization {
  SystemEventHandler super; // ClockSynchronization is a subclass of SystemEventHandler
  Environment* env;
  NeighborClock* neighbor_clock; // Pointer to an array of neighbor clocks, one for each neighbor.
  size_t num_neighbours;         // Number of neighbors, length of the neighbor_clock array.
  bool is_grandmaster;           // Whether this node is the grandmaster.
  bool has_initial_sync;         // Whether the clock has been set from a full window of rounds. True for a grandmaster.
  int master_neighbor_index;     // The index of the master neighbor, if this node is not the grandmaster.
  int my_priority;               // The priority of this node.
  int sequence_number;           // The sequence number of the last sent sync request message (if slave).
  interval_t period;             // The period between sync request messages are sent to the neighbor master.
  ClockSyncTimestamps timestamps; // The timestamps of the round in progress.
  ClockSyncFilter filter;         // The bounds of the last rounds: this node's hardware clock against the master's.
  interval_t master_correction;   // What the master's synchronized clock adds to its hardware clock, as last reported.
  bool master_synchronized;       // Whether the master's own clock has been set, as last reported.
  ClockServo servo;               // The PID controller
  void (*handle_message_callback)(ClockSynchronization* self, const ClockSyncMessage* msg, size_t bundle_idx);
};

/**
 * @brief Put the timestamps of a completed round, `self->timestamps`, into the filter.
 *
 * Called by the handler of the DelayResponse. Not static so that it can be tested.
 */
void ClockSynchronization_add_round(ClockSynchronization* self);

/**
 * @brief Steer the clock towards the filter's estimate.
 *
 * Called once per period, whether or not a round has completed since the last call: the rate of the clock
 * stays in effect until it is set again, so it must not be left to the rounds, which can be lost.
 * Not static so that it can be tested.
 */
void ClockSynchronization_correct_clock(ClockSynchronization* self);

void ClockSynchronization_ctor(ClockSynchronization* self, Environment* env, NeighborClock* neighbor_clock,
                               size_t num_neighbors, bool is_grandmaster, size_t payload_size, void* payload_buf,
                               bool* payload_used_buf, size_t payload_buf_capacity, interval_t period,
                               interval_t max_adj, float servo_kp, float servo_ki);

#endif // REACTOR_UC_CLOCK_SYNCHRONIZATION_H
