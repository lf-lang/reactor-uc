#include "reactor-uc/startup_coordinator.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/tag.h"
#include "reactor-uc/logging.h"
#include "proto/message.pb.h"

#include <reactor-uc/timer.h>

#define NEIGHBOR_INDEX_SELF -1

#ifndef TRANSIENT_WAIT_TIME
#define TRANSIENT_WAIT_TIME MSEC(250)
#endif

/**
 * @brief Open connections to all neighbors. This function will block until all connections are established.
 */
static lf_ret_t StartupCoordinator_connect_to_neighbors_blocking(StartupCoordinator* self) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  validate(self->state == StartupCoordinationState_UNINITIALIZED);
  self->state = StartupCoordinationState_CONNECTING;
  LF_DEBUG(FED, "%s connecting to %zu federated peers", self->env->main->name, env_fed->net_bundles_size);
  lf_ret_t ret;

  // Open all connections.
  for (size_t i = 0; i < env_fed->net_bundles_size; i++) {
    FederatedConnectionBundle* bundle = env_fed->net_bundles[i];
    NetworkChannel* chan = bundle->net_channel;
    ret = chan->open_connection(chan);
    // If we cannot open our network channels, then we cannot proceed and must abort.
    validate(ret == LF_OK);
  }

  bool all_connected = false;
  interval_t wait_before_retry = NEVER;
  while (!all_connected) {
    // Wait time initialized to minimum value so we can find the maximum.
    all_connected = true;
    for (size_t i = 0; i < self->num_neighbours; i++) {
      NetworkChannel* chan = env_fed->net_bundles[i]->net_channel;
      // Check whether the neighbor has reached the desired state.
      if (!chan->is_connected(chan)) {
        // If a retry function is provided, call it.
        all_connected = false;
        // Check if the expected_connect_duration is longer than the current wait time.
        if (chan->expected_connect_duration > wait_before_retry) {
          wait_before_retry = chan->expected_connect_duration;
        }
      }
    }
    if (!all_connected) {
      // This will release the critical section and allow other tasks to run.
      self->env->wait_until(self->env, self->env->get_physical_time(self->env) + wait_before_retry);
    }
  }

  LF_DEBUG(FED, "%s Established connection to all %zu federated peers", self->env->main->name,
           env_fed->net_bundles_size);
  self->state = StartupCoordinationState_HANDSHAKING;
  return LF_OK;
}

void StartupCoordinator_schedule_timers_joining(StartupCoordinator* self, Reactor* reactor,
                                                interval_t federation_start_time, interval_t join_time) {
  lf_ret_t ret;
  for (size_t i = 0; i < reactor->triggers_size; i++) {
    Trigger* trigger = reactor->triggers[i];
    if (trigger->type == TRIG_TIMER) {
      Timer* timer = (Timer*)trigger;
      const interval_t duration = join_time - federation_start_time - timer->offset;
      const interval_t individual_join_time = ((duration / timer->period) + 1) * timer->period + federation_start_time;
      tag_t tag = {.time = individual_join_time + timer->offset, .microstep = 0};
      Event event = EVENT_INIT(tag, &timer->super, NULL);
      ret = self->env->scheduler->schedule_at(self->env->scheduler, &event);
      validate(ret == LF_OK);
    }
  }
  for (size_t i = 0; i < reactor->children_size; i++) {
    StartupCoordinator_schedule_timers_joining(self, reactor->children[i], federation_start_time, join_time);
  }
}

static lf_ret_t StartupCoordinator_schedule_system_self_event(StartupCoordinator* self, instant_t time,
                                                              int message_type);

// Arm one handshake-request retry, if one is not already pending.
static void StartupCoordinator_arm_handshake_retry(StartupCoordinator* self) {
  if (self->handshake_retry_pending) {
    LF_DEBUG(FED, "Handshake retry already pending; not arming another");
    return;
  }
  if (StartupCoordinator_schedule_system_self_event(self, self->env->get_physical_time(self->env) + MSEC(250),
                                                    StartupCoordination_startup_handshake_request_tag) == LF_OK) {
    self->handshake_retry_pending = true;
  }
}

/** Schedule a system-event with `self` as the origin for some future time. */
static lf_ret_t StartupCoordinator_schedule_system_self_event(StartupCoordinator* self, instant_t time,
                                                              int message_type) {
  StartupEvent* payload = NULL;
  lf_ret_t ret;
  // Allocate one of the reserved events for our own use.
  ret = self->super.payload_pool.allocate_reserved(&self->super.payload_pool, (void**)&payload);

  if (ret != LF_OK) {
    // Report the error, retry will be attempted on the next handshake request or response.
    LF_ERR(FED, "Failed to allocate payload for startup system event. Retry dropped, will re-arm.");
    return ret;
  }

  payload->neighbor_index = NEIGHBOR_INDEX_SELF;
  payload->msg.which_message = message_type;
  tag_t tag = {.time = time, .microstep = 0};

  SystemEvent event = SYSTEM_EVENT_INIT(tag, &self->super, payload);
  ret = self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
  if (ret != LF_OK) {
    LF_ERR(FED, "Failed to schedule startup system event.");
    validate(false);
  }
  return LF_OK;
}

/** Handle an incoming message from the network. Invoked from an async context in a critical section. */
static void StartupCoordinator_handle_message_callback(StartupCoordinator* self, const StartupCoordination* msg,
                                                       size_t bundle_idx) {
  LF_DEBUG(FED, "Received startup message from neighbor %zu. Scheduling as a system event", bundle_idx);
  // Neighbors retry handshake requests (and answer each with a response) every 250 ms, also while this federate
  // does not handle system events yet (e.g. it still connects to another neighbor). Pending duplicates carry no new
  // information, so at most one request and one response per neighbor occupy the pool. Together with at most two
  // pending start time proposals per neighbor, this bounds the pool usage per neighbor (see
  // UcStartupCoordinatorGenerator), so proposals, which are not retried, are never dropped.
  NeighborState* neighbor = &self->neighbor_state[bundle_idx];
  if (msg->which_message == StartupCoordination_startup_handshake_request_tag && neighbor->handshake_request_pending) {
    LF_DEBUG(FED, "Handshake request of neighbor %zu already pending. Dropping the duplicate", bundle_idx);
    return;
  }
  if (msg->which_message == StartupCoordination_startup_handshake_response_tag &&
      neighbor->handshake_response_pending) {
    LF_DEBUG(FED, "Handshake response of neighbor %zu already pending. Dropping the duplicate", bundle_idx);
    return;
  }
  StartupEvent* payload = NULL;
  lf_ret_t ret = self->super.payload_pool.allocate(&self->super.payload_pool, (void**)&payload);
  if (ret == LF_OK) {
    if (msg->which_message == StartupCoordination_startup_handshake_request_tag) {
      neighbor->handshake_request_pending = true;
    } else if (msg->which_message == StartupCoordination_startup_handshake_response_tag) {
      neighbor->handshake_response_pending = true;
    }
    payload->neighbor_index = bundle_idx;
    memcpy(&payload->msg, msg, sizeof(StartupCoordination));
    tag_t tag = {.time = self->env->get_physical_time(self->env), .microstep = 0};
    SystemEvent event = SYSTEM_EVENT_INIT(tag, &self->super, payload);
    ret = self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
    if (ret != LF_OK) {
      // Critical error, there should be place in the system event queue if we could allocate a payload.
      LF_ERR(FED, "Failed to schedule startup system event.");
      validate(false);
    }
  } else {
    LF_ERR(FED,
           "Failed to allocate payload for incoming startup coordination message (type %d) from neighbor %zu. "
           "Dropping it",
           (int)msg->which_message, bundle_idx);
  }
}

/** Handle a request, either local or external, to do a startup handshake. This is called from the runtime context. */
static void StartupCoordinator_handle_startup_handshake_request(StartupCoordinator* self, StartupEvent* payload) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  lf_ret_t ret;
  if (payload->neighbor_index == NEIGHBOR_INDEX_SELF) {
    LF_DEBUG(FED, "Received handshake request from self");
    // This IS the pending retry, now firing. Clear before deciding to re-arm.
    self->handshake_retry_pending = false;

    switch (self->state) {
    case StartupCoordinationState_HANDSHAKING: {
      bool all_responded = true;
      for (size_t i = 0; i < self->num_neighbours; i++) {
        FederateMessage* msg = &env_fed->net_bundles[i]->send_msg;
        NetworkChannel* chan = env_fed->net_bundles[i]->net_channel;

        if (!self->neighbor_state[i].handshake_response_received) {
          all_responded = false;
          msg->which_message = FederateMessage_startup_coordination_tag;
          msg->message.startup_coordination.which_message = StartupCoordination_startup_handshake_request_tag;
          // One attempt to send is enough. Looping here would starve the scheduler and prevent other work from
          // happening. The retry will re-arm if necessary.
          ret = chan->send_blocking(chan, msg);
          if (ret != LF_OK) {
            LF_WARN(FED, "Handshake request to neighbor %zu not sent (%d); retrying in 250 ms", i, ret);
          }
        }
      }

      // A send succeeds as soon as the *link* accepts the bytes, which happens
      // even when nothing is listening yet. StartupCoordinator_start()
      // arms this event exactly once, so a peer that powers up later never sees
      // that request and we would wait for its response forever. Federates
      // on separate boards are flashed and reset seconds apart, so this is the
      // normal case rather than an edge case. Keep asking until every neighbor has
      // answered.
      if (!all_responded) {
        StartupCoordinator_arm_handshake_retry(self);
      }
      break;
    }
    case StartupCoordinationState_NEGOTIATING:
    case StartupCoordinationState_RUNNING:
      // A retry armed while we were still HANDSHAKING, fired after the last
      // neighbor answered and moved us on. Drop it.
      LF_DEBUG(FED, "Ignoring stale handshake-request retry, handshake already complete");
      break;
    default:
      validate(false);
    }

  } else {
    // We can receive a handshake request at any point.
    LF_DEBUG(FED, "Received handshake request from federate %d", payload->neighbor_index);
    // Received a handshake request from a neighbor. Respond with our current state.
    self->neighbor_state[payload->neighbor_index].handshake_request_received = true;
    FederateMessage* msg = &env_fed->net_bundles[payload->neighbor_index]->send_msg;
    NetworkChannel* chan = env_fed->net_bundles[payload->neighbor_index]->net_channel;
    msg->which_message = FederateMessage_startup_coordination_tag;
    msg->message.startup_coordination.which_message = StartupCoordination_startup_handshake_response_tag;
    msg->message.startup_coordination.message.startup_handshake_response.state = self->state;

    LF_DEBUG(FED, "We are currently in %d mode", self->state);
    // If we are in handshaking mode, then we send until we get the ACK, to ensure correct startup
    // If we are in another mode, we dont keep repeating because we dont want to block our execution.
    if (self->state == StartupCoordinationState_HANDSHAKING) {
      ret = chan->send_blocking(chan, msg);
      if (ret != LF_OK) {
        LF_WARN(FED, "Handshake response to neighbor %d not sent (%d). Retrying in the next cycle.",
                payload->neighbor_index, ret);
      }
    } else {
      ret = chan->send_blocking(chan, msg);
      if (ret != LF_OK) {
        LF_WARN(FED, "Failed to send handshake response to neighbor %d. Dropping request and wait for next.",
                payload->neighbor_index);
      }
    }
  }
}

/** Handle external handshake responses. */
static void StartupCoordinator_handle_startup_handshake_response(StartupCoordinator* self, StartupEvent* payload) {
  LF_DEBUG(FED, "Received handshake response from federate %d", payload->neighbor_index);
  switch (self->state) {
  case StartupCoordinationState_CONNECTING:
  case StartupCoordinationState_UNINITIALIZED:
    validate(false); // Should not be possible
    break;
  case StartupCoordinationState_NEGOTIATING:
  case StartupCoordinationState_RUNNING:
    // A neighbor may still have one in flight when its earlier response completes
    // our handshake, so a late or duplicate response here is expected rather than a
    // fault. We already have what we needed from the first one, so we can
    // ignore this.
    LF_DEBUG(FED, "Ignoring late handshake response from federate %d, handshake already complete",
             payload->neighbor_index);
    break;
  case StartupCoordinationState_HANDSHAKING: {
    self->neighbor_state[payload->neighbor_index].handshake_response_received = true;
    self->neighbor_state[payload->neighbor_index].initial_state_of_neighbor =
        payload->msg.message.startup_handshake_response.state;

    // Check if we have received responses from all neighbors and thus completed the handshake.
    bool all_received = true;
    for (size_t i = 0; i < self->num_neighbours; i++) {
      if (!self->neighbor_state[i].handshake_response_received) {
        LF_DEBUG(FED, "Handshake response not received from neighbor %zu", i);
        all_received = false;
        break;
      }
    }

    if (all_received) {
      LF_DEBUG(FED, "Handshake completed with %zu federated peers", self->num_neighbours);
      self->state = StartupCoordinationState_NEGOTIATING;

      bool during_startup = true;
      bool all_running = true;
      for (size_t i = 0; i < self->num_neighbours; i++) {
        LF_DEBUG(FED, "State of neighbor %i : %i", i, self->neighbor_state[i].initial_state_of_neighbor);

        if (self->neighbor_state[i].initial_state_of_neighbor != StartupCoordinationState_RUNNING) {
          all_running = false;
        }
        if (self->neighbor_state[i].initial_state_of_neighbor != StartupCoordinationState_HANDSHAKING &&
            self->neighbor_state[i].initial_state_of_neighbor != StartupCoordinationState_NEGOTIATING &&
            self->neighbor_state[i].initial_state_of_neighbor != StartupCoordinationState_CONNECTING &&
            self->neighbor_state[i].initial_state_of_neighbor != StartupCoordinationState_UNINITIALIZED) {
          during_startup = false;
        }
      }

      if (all_running) {
        // It appears that this federate is a transient federate.
        // Requesting the start tag from neighboring federates.
        StartupCoordinator_schedule_system_self_event(self, self->env->get_physical_time(self->env) + MSEC(50),
                                                      StartupCoordination_start_time_request_tag);
      } else if (during_startup) {
        // Schedule the start time negotiation to occur immediately.
        StartupCoordinator_schedule_system_self_event(self, self->env->get_physical_time(self->env) + MSEC(50),
                                                      StartupCoordination_start_time_proposal_tag);
      } else {
        // Mixed neighbour states: some runnning, some still coming up.
        // A transient federate that powers up while its neighbors are already running
        // is a normal case, and it is not a fault. The transient federate should wait
        // for the next start time proposal from its neighbors, and then join at
        // that time. It should not try to propose a start time itself, because it
        // does not know the current logical time of its neighbors. It should also
        // not abort, because that would deadlock the federation. Instead, it should
        // retry the handshake after a short delay, to give its neighbors a chance to
        //  converge on a common state.
        for (size_t j = 0; j < self->num_neighbours; j++) {
          LF_WARN(FED, "  neighbor %zu state %d", j, (int)self->neighbor_state[j].initial_state_of_neighbor);
        }
        LF_WARN(FED, "Neighbors in mixed states; retrying handshake");
        self->state = StartupCoordinationState_HANDSHAKING;
        for (size_t i = 0; i < self->num_neighbours; i++) {
          self->neighbor_state[i].handshake_response_received = false;
          self->neighbor_state[i].handshake_request_received = false;
          self->neighbor_state[i].handshake_response_sent = false;
        }
        StartupCoordinator_arm_handshake_retry(self);
      }
    }
    break;
  }
  }
}

/** Convenience function to send out a start time proposal to all neighbors for a step. */
static void send_start_time_proposal(StartupCoordinator* self, instant_t start_time, int step) {
  lf_ret_t ret;
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  LF_DEBUG(FED, "Sending start time proposal " PRINTF_TIME " step %d to all neighbors", start_time, step);
  for (size_t i = 0; i < self->num_neighbours; i++) {
    NetworkChannel* chan = env_fed->net_bundles[i]->net_channel;
    self->msg.which_message = FederateMessage_startup_coordination_tag;
    self->msg.message.startup_coordination.which_message = StartupCoordination_start_time_proposal_tag;
    self->msg.message.startup_coordination.message.start_time_proposal.time = start_time;
    self->msg.message.startup_coordination.message.start_time_proposal.step = step;
    do {
      ret = chan->send_blocking(chan, &self->msg);
    } while (ret != LF_OK);
  }
}

/** Handle a start time proposal, either from self or from neighbor. */
static void StartupCoordinator_handle_start_time_proposal(StartupCoordinator* self, StartupEvent* payload) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  if (payload->neighbor_index == NEIGHBOR_INDEX_SELF) {
    LF_DEBUG(FED, "Received start time proposal from self");
    if (self->state == StartupCoordinationState_NEGOTIATING) {
      // An event scheduled locally, means that we should start the start time negotiation.
      validate(self->start_time_proposal_step == 0); // We should not have started the negotiation yet.
      self->start_time_proposal_step = 1;
      // Calculate and broadcast our own initial proposal.
      instant_t my_proposal;
      if ((env_fed->do_clock_sync && env_fed->clock_sync->is_grandmaster) || !env_fed->do_clock_sync) {
        my_proposal = self->env->get_physical_time(self->env) + (MSEC(100) * self->longest_path);
      } else {
        my_proposal = NEVER;
      }
      send_start_time_proposal(self, my_proposal, self->start_time_proposal_step);

      // We might have already received a proposal from a neighbor so we need to compare it with our own,
      // and possibly update our own proposal.
      if (my_proposal > self->start_time_proposal) {
        self->start_time_proposal = my_proposal;
      }
    } else {
      validate(false);
    }

  } else {
    // Received an external start time proposal.
    instant_t proposed_time = payload->msg.message.start_time_proposal.time;
    size_t step = payload->msg.message.start_time_proposal.step;
    LF_DEBUG(FED, "Received start time proposal " PRINTF_TIME " step %d from federate %d", proposed_time, step,
             payload->neighbor_index);
    switch (self->state) {
    case StartupCoordinationState_UNINITIALIZED:
    case StartupCoordinationState_CONNECTING:
    case StartupCoordinationState_RUNNING:
      // Should not be possible.
      validate(false);
      break;
    case StartupCoordinationState_HANDSHAKING:
      // This is possible. Our node might be still handshaking with another neighbor.
      // Intentional fall-through
    case StartupCoordinationState_NEGOTIATING: {
      // Update the number of proposals received from this neighbor.
      // Note: Messages may be processed out of order due to scheduler timing, so we track the
      // maximum step received rather than strictly incrementing.
      LF_DEBUG(FED, "Neighbor: %d Neighbor State: %d Step: %d", payload->neighbor_index,
               self->neighbor_state[payload->neighbor_index].start_time_proposals_received, step);

      if (step > self->neighbor_state[payload->neighbor_index].start_time_proposals_received) {
        self->neighbor_state[payload->neighbor_index].start_time_proposals_received = step;
      }
      // Update the start time if the received proposal is larger than the current.
      if (payload->msg.message.start_time_proposal.time > self->start_time_proposal) {
        LF_DEBUG(FED, "Start time proposal from federate %d is larger than current, updating.",
                 payload->neighbor_index);
        self->start_time_proposal = payload->msg.message.start_time_proposal.time;
      }
    } break;
    }
  }

  // We check for completion of an iteration both after receiving an external start time proposal,
  // and after sending out our initial one.

  // Check if we have received all proposals in the current iteration.
  bool iteration_completed = true;
  for (size_t i = 0; i < self->num_neighbours; i++) {
    if (self->neighbor_state[i].start_time_proposals_received < self->start_time_proposal_step) {
      iteration_completed = false;
      break;
    }
  }

  // There is an edge case at the very first step. We might have received start time proposal from
  // both our neighbors without having sent out our first yet. Then we dont complete the iteration yet.
  if (self->start_time_proposal_step == 0) {
    iteration_completed = false;
  }

  if (iteration_completed) {
    LF_DEBUG(FED, "Start time negotiation round %d completed. Current start time: " PRINTF_TIME,
             self->start_time_proposal_step, self->start_time_proposal);
    if (self->start_time_proposal_step == self->longest_path) {
      LF_INFO(FED, "Start time negotiation completed. Starting at " PRINTF_TIME, self->start_time_proposal);
      self->state = StartupCoordinationState_RUNNING;
      self->env->scheduler->set_and_schedule_start_tag(self->env->scheduler, self->start_time_proposal);
      tag_t start_tag = {.time = self->start_time_proposal, .microstep = 0};
      Environment_schedule_startups(self->env, start_tag);
      Environment_schedule_timers(self->env, self->env->main, start_tag);
    } else {
      self->start_time_proposal_step++;
      send_start_time_proposal(self, self->start_time_proposal, self->start_time_proposal_step);
    }
  }
}

static void StartupCoordinator_handle_start_time_request(StartupCoordinator* self, StartupEvent* payload) {
  FederatedEnvironment* env = (FederatedEnvironment*)self->env;
  if (payload->neighbor_index == NEIGHBOR_INDEX_SELF) {
    for (size_t i = 0; i < self->num_neighbours; i++) {
      NetworkChannel* chan = env->net_bundles[i]->net_channel;
      self->msg.which_message = FederateMessage_startup_coordination_tag;
      self->msg.message.startup_coordination.which_message = StartupCoordination_start_time_request_tag;
      lf_ret_t ret;
      do {
        ret = chan->send_blocking(chan, &self->msg);
      } while (ret != LF_OK);
    }
    // Schedule a single timeout after all requests are sent. One timeout is
    // enough regardless of neighbour count; scheduling one per neighbour would
    // exhaust the reserved payload pool (NUM_RESERVED_EVENTS=3 slots) with
    // ≥2 neighbours because the handshake-retry event is still pending.
    StartupCoordinator_schedule_system_self_event(self, self->env->get_physical_time(self->env) + TRANSIENT_WAIT_TIME,
                                                  StartupCoordination_start_time_response_tag);
  } else {
    if (self->state == StartupCoordinationState_RUNNING) {
      FederateMessage* msg = &env->net_bundles[payload->neighbor_index]->send_msg;
      NetworkChannel* chan = env->net_bundles[payload->neighbor_index]->net_channel;
      msg->which_message = FederateMessage_startup_coordination_tag;
      msg->message.startup_coordination.which_message = StartupCoordination_start_time_response_tag;
      msg->message.startup_coordination.message.start_time_response.elapsed_logical_time =
          self->env->get_elapsed_logical_time(self->env);
      msg->message.startup_coordination.message.start_time_response.federation_start_time = self->start_time_proposal;
      chan->send_blocking(chan, msg);
      LF_INFO(FED, "SENDING TIME start_tag: " PRINTF_TIME " elapsed_time: " PRINTF_TIME,
              msg->message.startup_coordination.message.start_time_response.federation_start_time,
              msg->message.startup_coordination.message.start_time_response.elapsed_logical_time);
    }
  }
}

static void StartupCoordinator_handle_start_time_response(StartupCoordinator* self, StartupEvent* payload) {
  if (self->start_time_proposal > 0) {
    return;
  }

  if (payload->neighbor_index == NEIGHBOR_INDEX_SELF) {
    bool got_no_response = true;
    for (size_t i = 0; i < self->num_neighbours; i++) {
      if (self->neighbor_state[i].current_logical_time != 0) {
        got_no_response = false;
        break;
      }
    }

    if (got_no_response) {
      LF_ERR(FED, "No other federate responded to the start time request! Shutting Down!");
      self->env->request_shutdown(self->env, 0);
    }
    return;
  }

  const instant_t start_time = payload->msg.message.start_time_response.federation_start_time;
  const interval_t elapsed_logical = payload->msg.message.start_time_response.elapsed_logical_time;
  const instant_t current_logical_time = start_time + elapsed_logical;
  // Allow elapsed_logical == 0: a RUNNING neighbor whose logical clock has not yet
  // advanced past the federation start (e.g. an event-driven reactor with no timer
  // that has seen no inputs) legitimately reports current_logical_time == start_time.
  // Only a negative elapsed (current < start) is actually invalid, and that should never
  // happen since logical time never runs backwards.
  validate(start_time <= current_logical_time);

  self->neighbor_state[payload->neighbor_index].current_logical_time = current_logical_time;
  self->neighbor_state[payload->neighbor_index].start_time_proposals_received++;

  // checking if we got a response from all core federates
  for (size_t i = 0; i < self->num_neighbours; i++) {
    if (self->neighbor_state[i].core_federate && self->neighbor_state[i].current_logical_time == 0) {
      return;
    }
  }

  // calculating the maximum logical time from all neighbors that responded
  interval_t max_logical_time = 0;
  for (size_t i = 0; i < self->num_neighbours; i++) {
    if (self->neighbor_state[i].current_logical_time > max_logical_time) {
      max_logical_time = self->neighbor_state[i].current_logical_time;
    }
  }

  self->start_time_proposal = start_time;
  self->state = StartupCoordinationState_RUNNING;

  instant_t joining_time = max_logical_time + MSEC(50);

  // Reconcile our PHYSICAL clock with the federation before we start. We are adopting
  // the federation's LOGICAL time (joining_time), but our HW clock restarted from ~0
  // at reboot, so without this step the physical clock lags the federation by the
  // whole uptime gap and every incoming message arrives "in the future" -> the
  // federated input pool overflows. Step the physical clock up to the federation time
  // and inform the scheduler (what clock-sync does for a large initial offset).
  // The sync servo then fine-tunes the residual.
  // Without clock sync, the PhysicalClock ignores its offset (get_time() returns the hardware time), so setting the
  // time would not move the physical clock, and shifting the system events by the step would only delay all of them
  // by the whole step.
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->env;
  if (env_fed->do_clock_sync) {
    interval_t clock_step = joining_time - env_fed->clock.get_time(&env_fed->clock);
    env_fed->clock.set_time(&env_fed->clock, joining_time);
    self->env->scheduler->step_clock(self->env->scheduler, clock_step);
  }

  tag_t start_tag = {.time = joining_time, .microstep = 0};
  if (self->joining_policy == JOIN_IMMEDIATELY) {
    LF_INFO(FED, "Policy: IMMEDIATELY Scheduling join_time: " PRINTF_TIME, joining_time);
    self->env->scheduler->prepare_timestep(self->env->scheduler, NEVER_TAG);
    Environment_schedule_startups(self->env, start_tag);
    Environment_schedule_timers(self->env, self->env->main, start_tag);
    self->env->scheduler->prepare_timestep(self->env->scheduler, start_tag);
    self->env->scheduler->set_and_schedule_start_tag(self->env->scheduler, joining_time);
  } else if (self->joining_policy == JOIN_TIMER_ALIGNED) {
    LF_INFO(FED, "Policy: Timer Aligned Scheduling join_time: " PRINTF_TIME, joining_time);
    self->env->scheduler->prepare_timestep(self->env->scheduler, NEVER_TAG);
    Environment_schedule_startups(self->env, start_tag);
    StartupCoordinator_schedule_timers_joining(self, self->env->main, start_time, joining_time);
    self->env->scheduler->prepare_timestep(self->env->scheduler, start_tag);
    self->env->scheduler->set_and_schedule_start_tag(self->env->scheduler, joining_time);
  } else {
    validate(false);
  }
}

static void StartupCoordinator_handle_join_time_announcement(const StartupCoordinator* self,
                                                             const StartupEvent* payload) {
  if (payload->neighbor_index != NEIGHBOR_INDEX_SELF) {

    const FederatedEnvironment* env = (FederatedEnvironment*)self->env;
    for (size_t i = 0; i < env->net_bundles_size; i++) {
      if (env->net_bundles[i]->index == (size_t)payload->neighbor_index) {

        // we found the correct connection bundle to this federate now we set last known tag to the joining time.
        const FederatedConnectionBundle* bundle = env->net_bundles[i];
        for (size_t j = 0; j < bundle->inputs_size; j++) {
          tag_t joining_time = {.time = payload->msg.message.joining_time_announcement.joining_time, .microstep = 0};
          bundle->inputs[j]->last_known_tag = joining_time;
        }
      }
    }
  }
}

/** Invoked by scheduler when handling any system event destined for StartupCoordinator. */
static void StartupCoordinator_handle_system_event(SystemEventHandler* _self, SystemEvent* event) {
  StartupCoordinator* self = (StartupCoordinator*)_self;
  StartupEvent* payload = (StartupEvent*)event->super.payload;
  if (payload->neighbor_index != NEIGHBOR_INDEX_SELF) {
    // The pending message leaves the pool: the next one of the neighbor is accepted again.
    NeighborState* neighbor = &self->neighbor_state[payload->neighbor_index];
    if (payload->msg.which_message == StartupCoordination_startup_handshake_request_tag) {
      neighbor->handshake_request_pending = false;
    } else if (payload->msg.which_message == StartupCoordination_startup_handshake_response_tag) {
      neighbor->handshake_response_pending = false;
    }
  }
  switch (payload->msg.which_message) {
  case StartupCoordination_startup_handshake_request_tag:
    LF_DEBUG(FED, "Handle: Handshake Request Tag System Event");
    StartupCoordinator_handle_startup_handshake_request(self, payload);
    break;

  case StartupCoordination_startup_handshake_response_tag:
    LF_DEBUG(FED, "Handle: Handshake Response Tag System Event");
    StartupCoordinator_handle_startup_handshake_response(self, payload);
    break;

  case StartupCoordination_start_time_proposal_tag:
    LF_DEBUG(FED, "Handle: Start Time Proposal Tag System Event");
    StartupCoordinator_handle_start_time_proposal(self, payload);
    break;

  case StartupCoordination_start_time_response_tag:
    LF_DEBUG(FED, "Handle: Start Time Response System Event");
    StartupCoordinator_handle_start_time_response(self, payload);
    break;

  case StartupCoordination_start_time_request_tag:
    LF_DEBUG(FED, "Handle: Start Time Request Tag System Event");
    StartupCoordinator_handle_start_time_request(self, payload);
    break;

  case StartupCoordination_joining_time_announcement_tag:
    LF_DEBUG(FED, "Handle: Joining Time Announcement");
    StartupCoordinator_handle_join_time_announcement(self, payload);
    break;

  default:
    LF_ERR(FED, "Received unknown startup coordination message of type %d", payload->msg.which_message);
    validate(false);
    break;
  }

  _self->payload_pool.free(&_self->payload_pool, event->super.payload);
}

void StartupCoordinator_start(StartupCoordinator* self) {
  // Default behavior when clock-sync is enabled: start with a handshake request.
  StartupCoordinator_schedule_system_self_event(self, self->env->get_physical_time(self->env) + MSEC(250),
                                                StartupCoordination_startup_handshake_request_tag);
}

void StartupCoordinator_ctor(StartupCoordinator* self, Environment* env, NeighborState* neighbor_state,
                             size_t num_neighbors, size_t longest_path, JoiningPolicy joining_policy,
                             size_t payload_size, void* payload_buf, bool* payload_used_buf,
                             size_t payload_buf_capacity, size_t num_reserved_events) {
  validate(!(longest_path == 0 && num_neighbors > 0));
  self->env = env;
  self->longest_path = longest_path;
  self->state = StartupCoordinationState_UNINITIALIZED;
  self->handshake_retry_pending = false;
  self->neighbor_state = neighbor_state;
  self->num_neighbours = num_neighbors;
  self->longest_path = longest_path;
  self->start_time_proposal_step = 0;
  self->start_time_proposal = NEVER;
  self->joining_policy = joining_policy;
  for (size_t i = 0; i < self->num_neighbours; i++) {
    self->neighbor_state[i].core_federate = true;
    self->neighbor_state[i].current_logical_time = 0;
    self->neighbor_state[i].handshake_response_received = false;
    self->neighbor_state[i].handshake_request_received = false;
    self->neighbor_state[i].handshake_response_sent = false;
    self->neighbor_state[i].start_time_proposals_received = 0;
    self->neighbor_state[i].handshake_request_pending = false;
    self->neighbor_state[i].handshake_response_pending = false;
  }

  // How many of the pool's slots are reserved for events this coordinator
  // schedules for itself. The rest serve incoming messages. The generator sizes
  // both parts (UcStartupCoordinatorGenerator), so the reserved part is used as
  // given (a clamp to half of the pool took self-event slots away in small
  // federations, e.g. 4 of the 5 with one neighbor).
  size_t reserved = num_reserved_events;
  if (reserved == 0) {
    reserved = 1;
  }
  if (reserved > payload_buf_capacity) {
    reserved = payload_buf_capacity;
  }

  self->handle_message_callback = StartupCoordinator_handle_message_callback;
  self->start = StartupCoordinator_start;
  self->connect_to_neighbors_blocking = StartupCoordinator_connect_to_neighbors_blocking;
  self->super.handle = StartupCoordinator_handle_system_event;
  EventPayloadPool_ctor(&self->super.payload_pool, (char*)payload_buf, payload_used_buf, payload_size,
                        payload_buf_capacity, reserved);
}
