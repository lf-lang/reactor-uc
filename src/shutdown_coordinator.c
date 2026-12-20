#include <reactor-uc/shutdown_coordinator.h>

#include "reactor-uc/environments/federated_environment.h"

#include <reactor-uc/logging.h>

// One event is reserved for our own shutdown request (ShutdownCoordinator_shutdown), so that announcements of the
// neighbors cannot use it up. Received announcements use the other events of the pool.
#define NUM_RESERVED_EVENTS 1

/** Handle an incoming message from the network. Invoked from an async context in a critical section. */
static void ShutdownCoordinator_handle_message_callback(ShutdownCoordinator* self, const ShutdownCoordination* msg,
                                                        size_t bundle_idx) {
  LF_DEBUG(FED, "Received shutdown message from neighbor %zu. Scheduling as a system event", bundle_idx);
  ShutdownEvent* payload = NULL;
  lf_ret_t ret = self->super.payload_pool.allocate(&self->super.payload_pool, (void**)&payload);
  if (ret == LF_OK) {
    payload->neighbor_index = bundle_idx;
    memcpy(&payload->msg, msg, sizeof(ShutdownCoordination));
    tag_t tag = {.time = self->env->get_physical_time(self->env), .microstep = 0};
    SystemEvent event = SYSTEM_EVENT_INIT(tag, &self->super, payload);
    ret = self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
    if (ret != LF_OK) {
      // Critical error, there should be place in the system event queue if we could allocate a payload.
      LF_ERR(FED, "Failed to schedule shutdown system event.");
      validate(false);
    }
  } else {
    LF_ERR(FED, "Failed to allocate payload for incoming shutdown coordination message. Dropping it");
  }
}

static void ShutdownCoordinator_perform_shutdown(ShutdownCoordinator* self, const ShutdownCoordination* msg,
                                                 size_t source_bundle_idx) {

  size_t current_step = msg->message.shutdown_time_announcement.step;
  self->msg.which_message = FederateMessage_shutdown_coordination_tag;
  memcpy(&self->msg.message.shutdown_coordination, msg, sizeof(ShutdownCoordination));
  self->msg.message.shutdown_coordination.message.shutdown_time_announcement.step = current_step + 1;

  // A federate only accepts announcements with step <= longest_path (see ShutdownCoordinator_handle_time_proposal),
  // so forwarding an announcement with a larger step has no effect. Not sending it saves network traffic and,
  // more importantly, bounds the number of shutdown messages a federate can receive (and must buffer as system
  // events) to one per accepted proposal and neighbor.
  if (current_step + 1 > self->longest_path) {
    return;
  }

  // now we forward this message with increased step count, to all neighbors
  for (size_t i = 0; i < ((FederatedEnvironment*)self->env)->net_bundles_size; i++) {
    if (source_bundle_idx != i) {
      const FederatedConnectionBundle* bundle = ((FederatedEnvironment*)self->env)->net_bundles[i];
      lf_ret_t ret = bundle->net_channel->send_blocking(bundle->net_channel, &self->msg);

      if (ret != LF_OK) {
        LF_ERR(FED, "Cannot send shutdown message to neighboring federate!");
      }
    }
  }
}

static void ShutdownCoordinator_handle_time_proposal(ShutdownCoordinator* self, const ShutdownCoordination* msg,
                                                     size_t source_bundle_idx) {
  const tag_t announcement_tag = {
      .time = msg->message.shutdown_time_announcement.current_tag.time,
      .microstep = msg->message.shutdown_time_announcement.current_tag.microstep,
  };
  const tag_t shutdown_tag = {
      .time = msg->message.shutdown_time_announcement.shutdown_tag.time,
      .microstep = msg->message.shutdown_time_announcement.shutdown_tag.microstep,
  };

  const tag_t current_tag = self->env->scheduler->current_tag(self->env->scheduler);

  size_t current_step = msg->message.shutdown_time_announcement.step;

  bool shutdown_larger = lf_tag_compare(shutdown_tag, self->proposed_shutdown_time) == 1;
  bool shutdown_in_the_past = lf_tag_compare(shutdown_tag, current_tag) <= 0;
  bool announcement_time_less = lf_tag_compare(announcement_tag, self->announcement_of_shutdown) < 0;
  bool announcement_time_equal = lf_tag_compare(announcement_tag, self->announcement_of_shutdown) == 0;

  if (current_step <= self->longest_path && announcement_time_less && shutdown_in_the_past) {
    LF_ERR(FED, "Shutdown announcement received for a tag that is in the past - performing shutdown at the next tag");

    self->proposed_shutdown_time = lf_delay_tag(current_tag, 0);
    self->announcement_of_shutdown = announcement_tag;

    ShutdownCoordinator_perform_shutdown(self, msg, source_bundle_idx);
    self->env->scheduler->request_shutdown(self->env->scheduler, self->proposed_shutdown_time, true);
  }

  if (current_step <= self->longest_path && ((announcement_time_equal && shutdown_larger) || announcement_time_less)) {
    LF_INFO(FED, "New and larger shutdown time received! Adjusting the shutdown time and broadcasting it.");
    self->proposed_shutdown_time = shutdown_tag;
    self->announcement_of_shutdown = announcement_tag;

    ShutdownCoordinator_perform_shutdown(self, msg, source_bundle_idx);
    self->env->scheduler->request_shutdown(self->env->scheduler, self->proposed_shutdown_time, true);
  } else {
    LF_WARN(FED, "Shutdown message received but dropped! Current Step: %i", current_step);
  }
}

/** Invoked by scheduler when handling any system event destined for ShutdownCoordinator. */
static void ShutdownCoordinator_handle_system_event(SystemEventHandler* _self, SystemEvent* event) {
  ShutdownCoordinator* self = (ShutdownCoordinator*)_self;
  // Copy the payload and free its slot before handling it: the handler forwards the announcement, and a neighbor's
  // next announcement must find its slot (one per neighbor, UcShutdownCoordinatorGenerator) free. No handler keeps
  // the payload after it returns.
  ShutdownEvent payload_copy = *(ShutdownEvent*)event->super.payload;
  _self->payload_pool.free(&_self->payload_pool, event->super.payload);
  ShutdownEvent* payload = &payload_copy;
  if (payload->msg.which_message == ShutdownCoordination_shutdown_time_announcement_tag) {
    LF_DEBUG(FED, "Handle: ShutdownCoordination time proposal tag");
    ShutdownCoordinator_handle_time_proposal(self, &payload->msg, payload->neighbor_index);
  } else {
    throw("Unknown shutdown message, which cannot be handled!");
  }
}

void ShutdownCoordinator_shutdown(ShutdownCoordinator* self, interval_t shutdown_offset) {
  LF_INFO(FED, "User is requesting shutdown!");

  tag_t current_tag = self->env->scheduler->current_tag(self->env->scheduler);
  tag_t proposed_shutdown_time = lf_delay_tag(current_tag, shutdown_offset);

  ShutdownEvent* payload = NULL;
  lf_ret_t ret = self->super.payload_pool.allocate_reserved(&self->super.payload_pool, (void**)&payload);
  if (ret != LF_OK) {
    // The reserved event is still used by an earlier request of ours.
    ret = self->super.payload_pool.allocate(&self->super.payload_pool, (void**)&payload);
  }

  if (ret == LF_OK) {
    payload->neighbor_index = -1;
    payload->msg.which_message = ShutdownCoordination_shutdown_time_announcement_tag;
    payload->msg.message.shutdown_time_announcement.step = 0;
    payload->msg.message.shutdown_time_announcement.current_tag.time = current_tag.time;
    payload->msg.message.shutdown_time_announcement.current_tag.microstep = current_tag.microstep;
    payload->msg.message.shutdown_time_announcement.shutdown_tag.time = proposed_shutdown_time.time;
    payload->msg.message.shutdown_time_announcement.shutdown_tag.microstep = proposed_shutdown_time.microstep;

    current_tag.microstep += 1;
    SystemEvent event = SYSTEM_EVENT_INIT(current_tag, &self->super, payload);
    event.handler->handle = ShutdownCoordinator_handle_system_event;

    self->env->scheduler->schedule_system_event_at(self->env->scheduler, &event);
  } else {
    LF_ERR(FED, "cannot shutdown, because buffer is full");
  }
}

void ShutdownCoordinator_ctor(ShutdownCoordinator* self, Environment* env, size_t longest_path, size_t payload_size,
                              void* payload_buf, bool* payload_used_buf, size_t payload_buf_capacity) {
  EventPayloadPool_ctor(&self->super.payload_pool, (char*)payload_buf, payload_used_buf, payload_size,
                        payload_buf_capacity, NUM_RESERVED_EVENTS);
  self->handle_message_callback = ShutdownCoordinator_handle_message_callback;
  self->shutdown = ShutdownCoordinator_shutdown;
  self->super.handle = ShutdownCoordinator_handle_system_event;
  self->env = env;
  self->announcement_of_shutdown = FOREVER_TAG;
  self->proposed_shutdown_time = NEVER_TAG;
  self->longest_path = longest_path;
}
