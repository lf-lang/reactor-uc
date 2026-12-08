#include "reactor-uc/clock_synchronization.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/error.h"
#include "reactor-uc/logging.h"
#include "proto/message.pb.h"

#define UNKNOWN_PRIORITY INT32_MAX // If priority is unknown we set it to the maximum int32 value
#define GRANDMASTER_PRIORITY 0     // The grandmaster has priority of 0
#define NEIGHBOR_INDEX_SELF -1
#define NEIGHBOR_INDEX_UNKNOWN -2
#define NUM_RESERVED_EVENTS 2 // There is 1 periodic event, but it is rescheduled before it is freed so we need 2.

void ClockSynchronization_add_round(ClockSynchronization* self) {
  ClockSyncTimestamps* timestamps = &self->timestamps;
  // No delay is negative, so the message to this node bounds from below what has to be added to this node's
  // hardware clock to get the master's hardware clock, and the message to the master bounds it from above.
  // See clock_sync_filter.h.
  interval_t lower = timestamps->t1 - timestamps->t2;
  interval_t upper = timestamps->t4 - timestamps->t3;
  LF_DEBUG(CLOCK_SYNC,
           "Round complete. T1hw=" PRINTF_TIME " T2hw=" PRINTF_TIME " T3hw=" PRINTF_TIME " T4hw=" PRINTF_TIME,
           timestamps->t1, timestamps->t2, timestamps->t3, timestamps->t4);
  LF_DEBUG(CLOCK_SYNC, "RTT: " PRINTF_TIME " lower: " PRINTF_TIME " upper: " PRINTF_TIME, upper - lower, lower, upper);

  // The two bounds are a round-trip time apart. A negative round-trip time is physically impossible. It
  // indicates message reordering, a clock step on the peer in the middle of the round, or a corrupted
  // timestamp. Discard the round.
  if (upper < lower) {
    LF_WARN(CLOCK_SYNC, "Discarding sync round with negative RTT " PRINTF_TIME, upper - lower);
    return;
  }

  if (ClockSyncFilter_add(&self->filter, lower, upper)) {
    LF_WARN(CLOCK_SYNC, "Sync round contradicts the earlier ones, a hardware clock has changed. Starting again");
  }
}

/** The rate for the clock, in ppb, from the servo's state. The proportional part is left out without an error. */
static interval_t ClockSynchronization_servo_output(ClockSynchronization* self, bool has_error, interval_t error) {
  float correction_float = self->servo.Ki * self->servo.accumulated_error;
  if (has_error) {
    correction_float += self->servo.Kp * error;
  }
  interval_t correction = (interval_t)correction_float;
  if (correction > self->servo.clamp) {
    correction = self->servo.clamp;
  } else if (correction < -self->servo.clamp) {
    correction = -self->servo.clamp;
  }
  return correction;
}

void ClockSynchronization_correct_clock(ClockSynchronization* self) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  interval_t target;
  interval_t width;

  if (!self->master_synchronized || !ClockSyncFilter_estimate(&self->filter, &target, &width)) {
    // Nothing to steer by: the first window is not full yet, the window has just been started again, or the
    // master's own clock is not set. Before the initial synchronization the clock is left alone. After it,
    // take the proportional part out of the rate, so that the clock does not keep running after an error
    // that is not measured anymore.
    if (self->has_initial_sync) {
      env_fed->clock.adjust_time(&env_fed->clock, ClockSynchronization_servo_output(self, false, 0));
    }
    return;
  }

  // The filter relates the two hardware clocks. The master's synchronized clock is its hardware clock plus
  // the correction it reports, which is 0 for a grandmaster. So a master that steps or slews its clock does
  // not invalidate the window; this node follows it through the reported correction.
  target += self->master_correction;

  // What the synchronized clock adds to the hardware clock now, against what it should add.
  instant_t hw_now = self->env->platform->get_physical_time(self->env->platform);
  interval_t current = env_fed->clock.get_time(&env_fed->clock) - hw_now;
  interval_t error = target - current;
  interval_t error_abs = error > 0 ? error : -error;
  LF_DEBUG(CLOCK_SYNC, "Estimate: " PRINTF_TIME " width: " PRINTF_TIME " clock: " PRINTF_TIME " error: " PRINTF_TIME,
           target, width, current, error);

  // Step the clock when it is set for the first time, and later whenever the error is too large to slew
  // away in reasonable time. The error is that of a full window of rounds, so a single round with a long
  // delay cannot cause a step; a master that has stepped its own clock can, once the window has filled
  // again with rounds measured after that.
  if (!self->has_initial_sync || error_abs > CLOCK_SYNC_INITAL_STEP_THRESHOLD) {
    if (self->has_initial_sync) {
      LF_INFO(CLOCK_SYNC,
              "Clock offset to grand master is " PRINTF_TIME
              " which is greater than the step threshold. Stepping clock",
              error);
    } else {
      LF_INFO(CLOCK_SYNC, "Initial synchronization. Stepping clock by " PRINTF_TIME ", bounds " PRINTF_TIME " apart",
              error, width);
    }

    // Step the clock in a single locked operation, and only report the step to the rest
    // of the runtime if it actually happened.
    lf_ret_t step_ret = env_fed->clock.step_time(&env_fed->clock, error);
    if (step_ret != LF_OK) {
      LF_WARN(CLOCK_SYNC, "Failed to step clock by " PRINTF_TIME ". Retrying in the next period", error);
      return;
    }
    // A step leaves the rate of the clock as it was. Without this the clock runs away from the value it
    // has just been set to, at the rate that was meant to remove the error before the step.
    env_fed->clock.adjust_time(&env_fed->clock, 0);
    self->has_initial_sync = true;
    self->servo.accumulated_error = 0;
    self->servo.last_error = 0;
    // Also inform the scheduler that we have stepped the clock so it can adjust timestamps
    // of pending events.
    self->env->scheduler->step_clock(self->env->scheduler, error);
    self->env->platform->notify(self->env->platform);
    return;
  }

  // Record last error. Currently unused, but can be used to implement the derivative part of a PID
  self->servo.last_error = error;
  // Integrate the error, used for the integral part of the PID.
  self->servo.accumulated_error += error;
  // Anti-windup: bound the integrator itself, not just the controller output. Without
  // this the accumulated error keeps growing while the correction is saturated, so the
  // servo stays saturated long after the error is gone (and can eventually overflow).
  if (self->servo.accumulated_error > self->servo.clamp) {
    self->servo.accumulated_error = self->servo.clamp;
  } else if (self->servo.accumulated_error < -self->servo.clamp) {
    self->servo.accumulated_error = -self->servo.clamp;
  }
  interval_t correction = ClockSynchronization_servo_output(self, true, error);

  LF_DEBUG(CLOCK_SYNC, "Accumulated error: " PRINTF_TIME " Correction: " PRINTF_TIME, self->servo.accumulated_error,
           correction);

  env_fed->clock.adjust_time(&env_fed->clock, correction);
}

/** Send our current clock priority to all connected neighbors. */
static void ClockSynchronization_broadcast_priority(ClockSynchronization* self) {
  lf_ret_t ret;
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  LF_DEBUG(CLOCK_SYNC, "Broadcasting priority %d to all neighbors", self->my_priority);
  for (size_t i = 0; i < self->num_neighbours; i++) {
    // Do not send out the priority to the master neighbor, because this is the origin
    // of our priority.
    if (((int)i) == self->master_neighbor_index) {
      continue;
    }

    FederatedConnectionBundle* bundle = env_fed->net_bundles[i];
    NetworkChannel* chan = bundle->net_channel;
    bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
    bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_priority_tag;
    bundle->send_msg.message.clock_sync_msg.message.priority.priority = self->my_priority;
    ret = chan->send_blocking(chan, &bundle->send_msg);
    if (ret != LF_OK) {
      LF_WARN(CLOCK_SYNC, "Failed to send priority to neighbor %zu", i);
    }
  }
}

/**
 * @brief
 *  Schedule a system event for the given time with the given message type with source neighbor set to self.
 */
static void ClockSynchronization_schedule_system_event(ClockSynchronization* self, instant_t time, int message_type) {
  ClockSyncEvent* payload = NULL;
  lf_ret_t ret;

  ret = self->super.payload_pool.allocate_reserved(&self->super.payload_pool, (void**)&payload);

  if (ret != LF_OK) {
    LF_ERR(CLOCK_SYNC, "Failed to allocate payload for clock-sync system event.");
    validate(false);
    return;
  }
  payload->neighbor_index = NEIGHBOR_INDEX_SELF; // Means that we are the source of the message.
  payload->hw_time = 0;
  payload->msg.which_message = message_type;
  tag_t tag = {.time = time, .microstep = 0};
  SystemEvent event = SYSTEM_EVENT_INIT(tag, &self->super, payload);

  ret = self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
  if (ret != LF_OK) {
    LF_ERR(CLOCK_SYNC, "Failed to schedule clock-sync system event.");
    self->super.payload_pool.free(&self->super.payload_pool, payload);
    validate(false);
  }
}

/** Compute my clock sync priority and also set the correct index of the master neighbor. */
static void ClockSynchronization_update_neighbor_priority(ClockSynchronization* self, int neighbor, int priority) {
  if (neighbor < 0 || neighbor >= (int)self->num_neighbours) {
    LF_WARN(CLOCK_SYNC, "Ignoring priority %d for out-of-range neighbor %d, we have %zu neighbors", priority, neighbor,
            self->num_neighbours);
    return;
  }
  self->neighbor_clock[neighbor].priority = priority;
  if (self->is_grandmaster) {
    self->master_neighbor_index = -1;
    self->my_priority = GRANDMASTER_PRIORITY;
  } else {
    int my_priority = UNKNOWN_PRIORITY;
    int gm_index = NEIGHBOR_INDEX_UNKNOWN;
    for (size_t i = 0; i < self->num_neighbours; i++) {
      int neighbor_priority = self->neighbor_clock[i].priority;
      if (neighbor_priority != UNKNOWN_PRIORITY && (neighbor_priority + 1) < my_priority) {
        my_priority = neighbor_priority + 1;
        gm_index = i;
      }
    }
    if (gm_index != self->master_neighbor_index) {
      // The window relates our hardware clock to that of the master we had. It says nothing about another.
      ClockSyncFilter_ctor(&self->filter);
      self->master_synchronized = false;
    }
    self->master_neighbor_index = gm_index;
    self->my_priority = my_priority;
  }
}

/** Handle incoming network messages with ClockSyncMessages. Called from async context. */
static void ClockSynchronization_handle_message_callback(ClockSynchronization* self, const ClockSyncMessage* msg,
                                                         size_t bundle_idx) {
  LF_DEBUG(CLOCK_SYNC, "Received clock sync message from neighbor %zu. Scheduling as a system event", bundle_idx);
  ClockSyncEvent* payload = NULL;
  tag_t tag = {.time = self->env->get_physical_time(self->env), .microstep = 0};

  lf_ret_t ret = self->super.payload_pool.allocate(&self->super.payload_pool, (void**)&payload);

  if (ret == LF_OK) {
    payload->neighbor_index = bundle_idx;
    payload->hw_time = self->env->platform->get_physical_time(self->env->platform);
    memcpy(&payload->msg, msg, sizeof(ClockSyncMessage));

    SystemEvent event = SYSTEM_EVENT_INIT(tag, &self->super, payload);
    ret = self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
    if (ret != LF_OK) {
      LF_ERR(CLOCK_SYNC, "Failed to schedule clock-sync system event.");
      validate(false); // This should not be possible.
    }
  } else {
    LF_WARN(CLOCK_SYNC, "Failed to allocate payload for clock-sync system event. %i ", ret);
  }
}

static void ClockSynchronization_handle_priority_request(ClockSynchronization* self, int src_neighbor) {
  lf_ret_t ret;
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  if (src_neighbor == NEIGHBOR_INDEX_SELF) {
    LF_DEBUG(CLOCK_SYNC, "Send clock sync priority requests to all neighbors");
    for (size_t i = 0; i < self->num_neighbours; i++) {
      // Do not send out the priority to the master neighbor, because this is the origin
      // of our priority.
      if (((int)i) == self->master_neighbor_index) {
        continue;
      }

      FederatedConnectionBundle* bundle = env_fed->net_bundles[i];
      NetworkChannel* chan = bundle->net_channel;
      bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
      bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_priority_request_tag;
      ret = chan->send_blocking(chan, &bundle->send_msg);
      if (ret != LF_OK) {
        LF_WARN(CLOCK_SYNC, "Failed to request priority to neighbor %zu", i);
      }
    }
  } else {
    LF_DEBUG(CLOCK_SYNC, "Handling priority request from neighbor %d replying with %d", src_neighbor,
             self->my_priority);
    FederatedConnectionBundle* bundle = env_fed->net_bundles[src_neighbor];
    NetworkChannel* chan = bundle->net_channel;
    bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
    bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_priority_tag;
    bundle->send_msg.message.clock_sync_msg.message.priority.priority = self->my_priority;
    ret = chan->send_blocking(chan, &bundle->send_msg);
    if (ret != LF_OK) {
      LF_WARN(CLOCK_SYNC, "Failed to send priority to neighbor %d", src_neighbor);
    }
  }
}

/** Update the priority of a neighbour and possibly update our own priority and broadcast it, if it has changed. */
static void ClockSynchronization_handle_priority_update(ClockSynchronization* self, int src_neighbor, int priority) {
  LF_DEBUG(CLOCK_SYNC, "Received priority %d from neighbor %d", priority, src_neighbor);
  int my_old_priority = self->my_priority;
  ClockSynchronization_update_neighbor_priority(self, src_neighbor, priority);
  int my_new_priority = self->my_priority;
  if (my_new_priority != my_old_priority) {
    LF_DEBUG(CLOCK_SYNC, "Received priority changes my priority from %d to %d, broadcasting", my_old_priority,
             my_new_priority);
    ClockSynchronization_broadcast_priority(self);
  }
}

/** Handle a DelayRequest message from a slave. Respond with the time at which the request was received. */
static void ClockSynchronization_handle_delay_request(ClockSynchronization* self, SystemEvent* event) {
  lf_ret_t ret;
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  ClockSyncEvent* payload = (ClockSyncEvent*)event->super.payload;
  int src_neighbor = payload->neighbor_index;
  LF_DEBUG(CLOCK_SYNC, "Handling delay request from neighbor %d", src_neighbor);
  assert(src_neighbor >= 0);
  assert(src_neighbor < (int)self->num_neighbours);
  FederatedConnectionBundle* bundle = env_fed->net_bundles[src_neighbor];
  NetworkChannel* chan = bundle->net_channel;
  bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
  bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_delay_response_tag;
  // The tag is our synchronized time at the arrival of the request, hw_time our hardware time then.
  bundle->send_msg.message.clock_sync_msg.message.delay_response.time = event->super.tag.time;
  bundle->send_msg.message.clock_sync_msg.message.delay_response.correction = event->super.tag.time - payload->hw_time;
  bundle->send_msg.message.clock_sync_msg.message.delay_response.synchronized = self->has_initial_sync;
  bundle->send_msg.message.clock_sync_msg.message.delay_response.sequence_number =
      payload->msg.message.delay_request.sequence_number;
  ret = chan->send_blocking(chan, &bundle->send_msg);
  if (ret != LF_OK) {
    LF_WARN(CLOCK_SYNC, "Failed to send DelayResponse to neighbor %d", src_neighbor);
  }
}

/** Handle a SyncResponse from a master. Record the time of arrival and send a DelayRequest. */
static void ClockSynchronization_handle_sync_response(ClockSynchronization* self, SystemEvent* event) {
  ClockSyncEvent* payload = (ClockSyncEvent*)event->super.payload;
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  lf_ret_t ret;
  SyncResponse* msg = &payload->msg.message.sync_response;
  int src_neighbor = payload->neighbor_index;
  LF_DEBUG(CLOCK_SYNC, "Handling sync response from neighbor %d", src_neighbor);

  if (msg->sequence_number != self->sequence_number) {
    LF_WARN(CLOCK_SYNC, "Received out-of-order sync response %d from neighbor %d dropping", msg->sequence_number,
            src_neighbor);
    return;
  }

  self->timestamps.t1 = msg->time - msg->correction;
  self->timestamps.t2 = payload->hw_time;
  self->master_correction = msg->correction;
  self->master_synchronized = msg->synchronized;

  FederatedConnectionBundle* bundle = env_fed->net_bundles[src_neighbor];
  NetworkChannel* chan = bundle->net_channel;
  bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
  bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_delay_request_tag;
  bundle->send_msg.message.clock_sync_msg.message.delay_request.sequence_number = self->sequence_number;
  self->timestamps.t3 = self->env->platform->get_physical_time(self->env->platform);
  ret = chan->send_blocking(chan, &bundle->send_msg);
  if (ret != LF_OK) {
    LF_WARN(CLOCK_SYNC, "Failed to send DelayRequest to neighbor %d. Updating priorities", src_neighbor);
    ClockSynchronization_handle_priority_update(self, src_neighbor, UNKNOWN_PRIORITY);
  }
}

/** Handle a DelayResponse from a master. This completes a sync round, which goes into the filter. */
static void ClockSynchronization_handle_delay_response(ClockSynchronization* self, SystemEvent* event) {
  DelayResponse* msg = &((ClockSyncEvent*)event->super.payload)->msg.message.delay_response;
  LF_DEBUG(CLOCK_SYNC, "Handling delay response");
  if (msg->sequence_number != self->sequence_number) {
    LF_WARN(CLOCK_SYNC, "Received out-of-order sync response %d, dropping", msg->sequence_number);
    return;
  }
  self->timestamps.t4 = msg->time - msg->correction;
  self->master_correction = msg->correction;
  self->master_synchronized = msg->synchronized;
  ClockSynchronization_add_round(self);
}

/** Handle a SyncRequest message from a slave. Repond with SyncResponse which contains the time of its transmission. */
static void ClockSynchronization_handle_request_sync(ClockSynchronization* self, SystemEvent* event) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  ClockSyncEvent* payload = (ClockSyncEvent*)event->super.payload;
  lf_ret_t ret;
  int src_neighbor = payload->neighbor_index;
  if (src_neighbor == NEIGHBOR_INDEX_SELF) {
    // The start of a period: steer the clock by what the rounds so far have measured.
    ClockSynchronization_correct_clock(self);

    if (self->master_neighbor_index >= 0) {
      LF_DEBUG(CLOCK_SYNC, "Sending out ReguestSync to master neighbor %d", self->master_neighbor_index);
      FederatedConnectionBundle* bundle = env_fed->net_bundles[self->master_neighbor_index];
      NetworkChannel* chan = bundle->net_channel;
      bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
      bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_request_sync_tag;
      bundle->send_msg.message.clock_sync_msg.message.request_sync.sequence_number = ++self->sequence_number;
      ret = chan->send_blocking(chan, &bundle->send_msg);
      if (ret != LF_OK) {
        // Deliberately do NOT demote the master here. `send_blocking` reports a failure
        // for any transient channel condition, such as a reconnect window or a briefly
        // unreachable peer. Demoting on such an error would drop a perfectly good master
        // and leave this node unsynchronized until it has re-learned the priorities. Keep
        // the master and retry on the next round.
        LF_WARN(CLOCK_SYNC, "Failed to send RequestSync to master neighbor %d. Retrying on the next round",
                self->master_neighbor_index);
      }

    } else {
      // The grandmaster announces its priority exactly once, from its own constructor, so a
      // federate that starts, or restarts, after that announcement never receives it. Pull the
      // priorities instead of waiting for another announcement that will never come. Without
      // this the node stays master-less forever: it sends no clock-sync message, so no neighbor
      // has anything to reply to, and its clock is never synchronized again.
      LF_DEBUG(CLOCK_SYNC, "No master neighbor, requesting priorities from all neighbors.");
      ClockSynchronization_handle_priority_request(self, NEIGHBOR_INDEX_SELF);
    }

    LF_DEBUG(CLOCK_SYNC, "Scheduling next RequestSync");
    ClockSynchronization_schedule_system_event(self, self->env->get_physical_time(self->env) + self->period,
                                               ClockSyncMessage_request_sync_tag);
  } else {
    LF_DEBUG(CLOCK_SYNC, "Handling RequestSync from neighbor %d", src_neighbor);
    FederatedConnectionBundle* bundle = env_fed->net_bundles[src_neighbor];
    NetworkChannel* chan = bundle->net_channel;
    bundle->send_msg.which_message = FederateMessage_clock_sync_msg_tag;
    bundle->send_msg.message.clock_sync_msg.which_message = ClockSyncMessage_sync_response_tag;
    // Our synchronized time, and what part of it is correction: the slave works with our hardware time.
    instant_t time = self->env->get_physical_time(self->env);
    bundle->send_msg.message.clock_sync_msg.message.sync_response.time = time;
    bundle->send_msg.message.clock_sync_msg.message.sync_response.correction =
        time - env_fed->clock.to_hw_time(&env_fed->clock, time);
    bundle->send_msg.message.clock_sync_msg.message.sync_response.synchronized = self->has_initial_sync;
    bundle->send_msg.message.clock_sync_msg.message.sync_response.sequence_number =
        payload->msg.message.request_sync.sequence_number;
    ret = chan->send_blocking(chan, &bundle->send_msg);
    if (ret != LF_OK) {
      LF_WARN(CLOCK_SYNC, "Failed to send SyncResponse to neighbor %d", src_neighbor);
    }
  }
}

/** Handle system events. This is done synchronously from the runtime context. */
static void ClockSynchronization_handle_system_event(SystemEventHandler* _self, SystemEvent* event) {
  ClockSynchronization* self = (ClockSynchronization*)_self;
  ClockSyncEvent* payload = (ClockSyncEvent*)event->super.payload;
  LF_DEBUG(CLOCK_SYNC, "Handle ClockSync system event %d from neighbor %d", payload->msg.which_message,
           payload->neighbor_index);

  switch (payload->msg.which_message) {
  case ClockSyncMessage_priority_request_tag:
    ClockSynchronization_handle_priority_request(self, payload->neighbor_index);
    break;
  case ClockSyncMessage_priority_tag:
    ClockSynchronization_handle_priority_update(self, payload->neighbor_index, payload->msg.message.priority.priority);
    break;
  case ClockSyncMessage_request_sync_tag:
    ClockSynchronization_handle_request_sync(self, event);
    break;
  case ClockSyncMessage_sync_response_tag:
    ClockSynchronization_handle_sync_response(self, event);
    break;
  case ClockSyncMessage_delay_request_tag:
    ClockSynchronization_handle_delay_request(self, event);
    break;
  case ClockSyncMessage_delay_response_tag:
    ClockSynchronization_handle_delay_response(self, event);
    break;
  case ClockSyncMessage_priority_broadcast_request_tag:
    ClockSynchronization_broadcast_priority(self);
    break;
  }

  self->super.payload_pool.free(&self->super.payload_pool, event->super.payload);
}

void ClockSynchronization_ctor(ClockSynchronization* self, Environment* env, NeighborClock* neighbor_clock,
                               size_t num_neighbors, bool is_grandmaster, size_t payload_size, void* payload_buf,
                               bool* payload_used_buf, size_t payload_buf_capacity, interval_t period,
                               interval_t max_adj, float servo_kp, float servo_ki) {
  self->env = env;
  self->neighbor_clock = neighbor_clock;
  self->num_neighbours = num_neighbors;
  self->is_grandmaster = is_grandmaster;
  self->master_neighbor_index = -1;
  self->sequence_number = -1;
  // A grandmaster has nothing to synchronize to. Every other node has to fill a window of rounds first.
  self->has_initial_sync = is_grandmaster;
  ClockSyncFilter_ctor(&self->filter);
  self->master_correction = 0;
  self->master_synchronized = false;
  if (is_grandmaster) {
    self->my_priority = GRANDMASTER_PRIORITY;
  } else {
    self->my_priority = UNKNOWN_PRIORITY;
  }
  self->timestamps.t1 = 0;
  self->timestamps.t2 = 0;
  self->timestamps.t3 = 0;
  self->timestamps.t4 = 0;
  self->handle_message_callback = ClockSynchronization_handle_message_callback;
  self->super.handle = ClockSynchronization_handle_system_event;
  self->period = period;

  EventPayloadPool_ctor(&self->super.payload_pool, (char*)payload_buf, payload_used_buf, payload_size,
                        payload_buf_capacity, NUM_RESERVED_EVENTS);

  for (size_t i = 0; i < num_neighbors; i++) {
    self->neighbor_clock[i].priority = UNKNOWN_PRIORITY;
  }

  // Initialize the servo.
  self->servo.Kp = servo_kp;
  self->servo.Ki = servo_ki;
  self->servo.accumulated_error = 0;
  self->servo.last_error = 0;
  self->servo.clamp = max_adj;

  // If we are a grandmaster, schedule the broadcast of the priority.
  if (self->is_grandmaster) {
    ClockSynchronization_schedule_system_event(self, 0, ClockSyncMessage_priority_broadcast_request_tag);
  } else {
    // If we are not a grandmaster, schedule the periodic request for sync.
    ClockSynchronization_schedule_system_event(self, 0, ClockSyncMessage_request_sync_tag);
  }
}