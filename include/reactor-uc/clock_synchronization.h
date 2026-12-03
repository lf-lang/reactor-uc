#ifndef REACTOR_UC_CLOCK_SYNCHRONIZATION_H
#define REACTOR_UC_CLOCK_SYNCHRONIZATION_H

#include "reactor-uc/error.h"
#include "reactor-uc/tag.h"
#include "reactor-uc/event.h"
#include "proto/message.pb.h"

#define CLOCK_SYNC_DEFAULT_PERIOD SEC(1)
// Servo gains for a sync period of 1 s (linuxptp's defaults). ClockSynchronization_ctor scales them down for longer
// periods.
#define CLOCK_SYNC_DEFAULT_KP 0.7            // Default value from linuxptp
#define CLOCK_SYNC_DEFAULT_KI 0.3            // Default value from linuxptp
#define CLOCK_SYNC_DEFAULT_MAX_ADJ 200000000 // This is the default max-ppb value for linuxptp
#define CLOCK_SYNC_INITAL_STEP_THRESHOLD MSEC(100)

// Outlier rejection (only after the first sync round). The offset estimate assumes equal delays in both directions;
// only the part of the RTT above the minimal RTT can be asymmetric, so it bounds the error of a round.
// A round is used only if rtt <= max(K * min_rtt, min_rtt + 2 * J), with min_rtt the smallest RTT of the previous
// WINDOW rounds (discarded rounds included, so the minimum follows a lasting change of the network delay).
// K scales with the latency of the link; J is a floor for very fast links whose timing jitter exceeds (K - 1) * min_rtt.
#ifndef CLOCK_SYNC_RTT_FILTER_K
#define CLOCK_SYNC_RTT_FILTER_K 3
#endif
#ifndef CLOCK_SYNC_RTT_FILTER_J
#define CLOCK_SYNC_RTT_FILTER_J MSEC(1)
#endif
#ifndef CLOCK_SYNC_RTT_WINDOW
#define CLOCK_SYNC_RTT_WINDOW 8
#endif

typedef struct ClockSynchronization ClockSynchronization;
typedef struct Environment Environment;

typedef struct {
  int priority; // The clock-sync priority of a neighbor, lower is better.
} NeighborClock;

/** The payload of a clock-sync system event */
typedef struct {
  int neighbor_index;   // The index of the neighbor that the event is for.
  ClockSyncMessage msg; // The message received from that neighbor.
} ClockSyncEvent;

/** Parameters and state needed by the clock servo. */
typedef struct {
  float Kp;                     // Kp of the PID controller, scaled to the sync period.
  float Ki;                     // Ki of the PID controller, scaled to the sync period.
  interval_t accumulated_error; // The accumulated error (multiplied by Ki)
  interval_t last_error;        // The error from the last iteration (used to calculate the derivative)
  interval_t clamp;             // The maximum adjustment that the servo can make in one iteration.
} ClockServo;

/** The four timestamps used to calculate the one-way-delay + clock offset between a slave and a master. */
typedef struct {
  instant_t t1; // Time when the master sent the sync message.
  instant_t t2; // Time when the slave received the sync message.
  instant_t t3; // Time when the slave sent the follow-up message.
  instant_t t4; // Time when the master received the follow-up message.
} ClockSyncTimestamps;

struct ClockSynchronization {
  SystemEventHandler super; // ClockSynchronization is a subclass of SystemEventHandler
  Environment* env;
  NeighborClock* neighbor_clock;  // Pointer to an array of neighbor clocks, one for each neighbor.
  size_t num_neighbours;          // Number of neighbors, length of the neighbor_clock array.
  bool is_grandmaster;            // Whether this node is the grandmaster.
  bool has_initial_sync;          // Whether at least one sync round has completed.
  int master_neighbor_index;      // The index of the master neighbor, if this node is not the grandmaster.
  int my_priority;                // The priority of this node.
  int sequence_number;            // The sequence number of the last sent sync request message (if slave).
  interval_t period;              // The period between sync request messages are sent to the neighbor master.
  ClockSyncTimestamps timestamps; // The timestamps used to compute clock offset.
  ClockServo servo;               // The PID controller
  interval_t rtt_window[CLOCK_SYNC_RTT_WINDOW]; // The RTTs of the last rounds (ring buffer), see CLOCK_SYNC_RTT_WINDOW.
  size_t rtt_count;                             // Number of RTTs in rtt_window (at most CLOCK_SYNC_RTT_WINDOW).
  size_t rtt_next;                              // Index in rtt_window where the next RTT is stored.
  void (*handle_message_callback)(ClockSynchronization* self, const ClockSyncMessage* msg, size_t bundle_idx);
};

void ClockSynchronization_ctor(ClockSynchronization* self, Environment* env, NeighborClock* neighbor_clock,
                               size_t num_neighbors, bool is_grandmaster, size_t payload_size, void* payload_buf,
                               bool* payload_used_buf, size_t payload_buf_capacity, interval_t period,
                               interval_t max_adj, float servo_kp, float servo_ki);

#endif // REACTOR_UC_CLOCK_SYNCHRONIZATION_H
