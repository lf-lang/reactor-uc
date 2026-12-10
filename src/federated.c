#include "reactor-uc/federated.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/logging.h"
#include "reactor-uc/platform.h"
#include "reactor-uc/serialization.h"
#include "reactor-uc/tag.h"

void FederatedOutputConnection_flush_reaction(Reaction* reaction) {
  Reactor* reactor = reaction->parent;
  Port* port = (Port*)reactor->triggers[0];
  FederatedOutputConnection* self = (FederatedOutputConnection*)reactor->children; // big hack
  Trigger* trigger = &self->super.super;
  Scheduler* sched = reactor->env->scheduler;
  NetworkChannel* channel = self->bundle->net_channel;
  LF_DEBUG(FED, "Flushing Network Channel %s", reactor->name);

  if (channel->is_connected(channel)) {
    assert(self->super.super.is_registered_for_cleanup);
    assert(self->super.super.is_present == false);
    assert(port->super.is_present);

    self->bundle->send_msg.which_message = FederateMessage_tagged_message_tag;

    TaggedMessage* tagged_msg = &self->bundle->send_msg.message.tagged_message;
    tagged_msg->conn_id = self->conn_id;
    tagged_msg->tag.time = sched->current_tag(sched).time;
    tagged_msg->tag.microstep = sched->current_tag(sched).microstep;

    int msg_size = 0;
    if (port->value_size > 0) {
      assert(self->bundle->serialize_hooks[self->conn_id]);
      msg_size =
          (*self->bundle->serialize_hooks[self->conn_id])(port->value_ptr, port->value_size, tagged_msg->payload.bytes);
    }

    if (msg_size < 0) {
      LF_ERR(FED, "Failed to serialize payload for federated output connection %p", trigger);
    } else {
      tagged_msg->payload.size = msg_size;

      LF_DEBUG(FED, "FedOutConn %p sending tagged message conn_id=%d size=%u tag:" PRINTF_TAG, trigger,
               tagged_msg->conn_id, tagged_msg->payload.size, tagged_msg->tag);
      if (channel->send_blocking(channel, &self->bundle->send_msg) != LF_OK) {
        LF_ERR(FED, "FedOutConn %p failed to send message", trigger);
      }
    }
  } else {
    LF_WARN(FED, "FedOutConn %p not connected. Dropping staged message", trigger);
  }
}

// Called when a reaction does lf_set(outputPort). Should buffer the output data
// for later transmission.
void FederatedOutputConnection_trigger_downstream(Connection* _self, tag_t intended_tag, const void* value,
                                                  size_t value_size) {

  (void)intended_tag;
  LF_DEBUG(FED, "Triggering downstreams on federated output connection %p. Stage for later TX", _self);
  Port* down = &((FederatedOutputConnection*)_self)->flush_reactor.input_port;
  Scheduler* sched = _self->super.parent->env->scheduler;

  if (down->effects.size > 0 || down->observers.size > 0) {
    validate(value_size == down->value_size);
    if (value_size > 0) {
      memcpy(down->value_ptr, value, value_size); // NOLINT
    }

    // Only call `prepare` and thus trigger downstream reactions once per
    // tag. This is to support multiple writes to the same port with
    // "last write wins"
    if (!down->super.is_present) {
      down->super.prepare(&down->super, NULL);
    }
    // The message is sent with the current tag across federated connections.
    // No late messages are sent across federated connections.
    down->intended_tag = sched->current_tag(sched);
  }

  sched->register_for_cleanup(sched, &_self->super);
}

// Called at the end of a logical tag if lf_set was called on the output
void FederatedOutputConnection_cleanup(Trigger* trigger) {
  LF_DEBUG(FED, "Cleaning up federated output connection %p", trigger);
  (void)trigger;
}

void FederatedFlushReactor_ctor(FederatedFlushReactor* self, Reactor* parent, void* payload_buf, size_t payload_size,
                                FederatedOutputConnection* connection) {
  Reactor_ctor(&self->super, "FederatedOutputConnection", parent->env, parent, NULL, 0, &self->reaction_array, 1,
               &self->flush_triggers, 1);
  Port_ctor(&self->input_port, TRIG_INPUT, &self->super, payload_buf, payload_size, &self->reaction_array, 1, NULL, 0,
            NULL, 0, NULL, 0);
  Reaction_ctor(&self->flush_reaction, &self->super, FederatedOutputConnection_flush_reaction, NULL, 0, 0, NULL, 0,
                NULL);
  self->reaction_array = &self->flush_reaction;
  self->flush_triggers = (Trigger*)&self->input_port;
  Port* input_port = (Port*)*self->super.triggers;
  input_port->effects.reactions[0] = &self->flush_reaction;
  input_port->effects.num_registered = 1;
  input_port->effects.size = 1;
  input_port->effects.reactions[0] = &self->flush_reaction;
  input_port->conn_in = &connection->super;
  self->super.children = (Reactor**)connection; // big hack
}

void FederatedOutputConnection_ctor(FederatedOutputConnection* self, Reactor* parent, FederatedConnectionBundle* bundle,
                                    int conn_id, void* payload_buf, size_t payload_size) {
  FederatedFlushReactor_ctor(&self->flush_reactor, parent, payload_buf, payload_size, self);
  Connection_ctor(&self->super, TRIG_CONN_FEDERATED_OUTPUT, parent, (Port**)&self->flush_reactor.flush_triggers, 1,
                  NULL, NULL, FederatedOutputConnection_cleanup, FederatedOutputConnection_trigger_downstream);
  self->super.downstreams_registered = 1;
  self->conn_id = conn_id;
  self->bundle = bundle;
}

// Called by Scheduler if an event for this Trigger is popped of event queue
void FederatedInputConnection_prepare(Trigger* trigger, Event* event) {
  (void)event;
  LF_DEBUG(FED, "Preparing federated input connection %p for triggering", trigger);
  FederatedInputConnection* self = (FederatedInputConnection*)trigger;
  Environment* env = trigger->parent->env;
  Scheduler* sched = env->scheduler;
  EventPayloadPool* pool = trigger->payload_pool;
  trigger->is_present = true;
  sched->register_for_cleanup(sched, trigger);

  assert(self->super.downstreams_size == 1);
  Port* down = self->super.downstreams[0];

  if (down->effects.size > 0 || down->observers.size > 0) {
    validate(pool->payload_size == down->value_size);
    if (down->value_size > 0) {
      memcpy(down->value_ptr, event->super.payload, pool->payload_size); // NOLINT
    }
    LF_DEBUG(FED, "FederatedInputConnection %p preparing downstream port %p for tag: " PRINTF_TAG, (void*)trigger,
             (void*)down, event->super.tag.time, event->super.tag.microstep);
    if (pool->payload_size >= sizeof(int)) {
      int payload_int = 0;
      memcpy(&payload_int, event->super.payload, sizeof(int));
      LF_DEBUG(FED, "  payload first int = %d", payload_int);
    }
    down->super.prepare(&down->super, event);
  }

  for (size_t i = 0; i < down->conns_out_registered; i++) {
    LF_DEBUG(CONN, "Found further downstream connection %p to recurse down", down->conns_out[i]);
    down->conns_out[i]->trigger_downstreams(down->conns_out[i], event->intended_tag, event->super.payload,
                                            pool->payload_size);
  }

  pool->free(pool, event->super.payload);
}

// Called at the end of a logical tag if it was registered for cleanup.
void FederatedInputConnection_cleanup(Trigger* trigger) {
  LF_DEBUG(FED, "Cleaning up federated input connection %p", trigger);
  assert(trigger->is_registered_for_cleanup);
  assert(trigger->is_present);
  trigger->is_present = false;
}

void FederatedInputConnection_ctor(FederatedInputConnection* self, Reactor* parent, interval_t delay, bool is_physical,
                                   interval_t max_wait, Port** downstreams, size_t downstreams_size, void* payload_buf,
                                   bool* payload_used_buf, size_t payload_size, size_t payload_buf_capacity) {
  EventPayloadPool_ctor(&self->payload_pool, (char*)payload_buf, payload_used_buf, payload_size, payload_buf_capacity,
                        0);
  Connection_ctor(&self->super, TRIG_CONN_FEDERATED_INPUT, parent, downstreams, downstreams_size, &self->payload_pool,
                  FederatedInputConnection_prepare, FederatedInputConnection_cleanup, NULL);
  Mutex_ctor(&self->mutex.super);
  self->delay = delay;
  if (is_physical) {
    self->type = PHYSICAL_CONNECTION;
  } else {
    self->type = LOGICAL_CONNECTION;
  }
  self->last_known_tag = NEVER_TAG;
  self->last_scheduled_tag = NEVER_TAG;
  self->max_wait = max_wait;
}

// Callback registered with the NetworkChannel. Is called asynchronously when there is a TaggedMessage available.
void FederatedConnectionBundle_handle_tagged_msg(FederatedConnectionBundle* self, const FederateMessage* _msg) {
  const TaggedMessage* msg = &_msg->message.tagged_message;
  LF_DEBUG(FED, "Callback on FedConnBundle %p for message of size=%u with tag:" PRINTF_TAG, self, msg->payload.size,
           msg->tag);
  // conn_id comes from the network. A federate from another build of the program can send an id that does not
  // exist here, so it must be checked in release builds too.
  if (msg->conn_id < 0 || (size_t)msg->conn_id >= self->inputs_size) {
    LF_ERR(FED, "Received message for unknown connection %d (bundle has %zu inputs). Dropping", (int)msg->conn_id,
           self->inputs_size);
    return;
  }
  lf_ret_t ret;
  FederatedInputConnection* input = self->inputs[msg->conn_id];
  Environment* env = self->parent->env;
  Scheduler* sched = env->scheduler;
  EventPayloadPool* pool = &input->payload_pool;

  tag_t base_tag = ZERO_TAG;

  if (input->type == PHYSICAL_CONNECTION) {
    base_tag.time = env->get_physical_time(env);
  } else {
    base_tag.time = msg->tag.time;
    base_tag.microstep = msg->tag.microstep;
  }

  tag_t tag = lf_delay_tag(base_tag, input->delay);
  LF_DEBUG(FED, "Scheduling input %p at tag: " PRINTF_TAG, input, tag);

  // Take the value received over the network copy it into the payload_pool of
  // the input port and schedule an event for it.
  void* payload;

  // Note that we now lock the FederatedInputConnection mutex so we can read the last_know_tag from it.
  MUTEX_LOCK(input->mutex);
  ret = pool->allocate(pool, &payload);
  if (ret != LF_OK) {
    LF_ERR(FED, "Input buffer at Connection %p is full. Dropping incoming msg", input);
  } else {
    LF_DEBUG(FED, "Allocated payload for input %p (pool payload_size=%zu)", input, pool->payload_size);
    lf_ret_t status =
        (*self->deserialize_hooks[msg->conn_id])(payload, pool->payload_size, msg->payload.bytes, msg->payload.size);

    LF_DEBUG(FED, "Deserialization returned %d for conn %d", status, msg->conn_id);

    bool queued = false;
    if (status == LF_OK) {
      // The event keeps the tag of the message as its intended tag, also if it is moved to a later tag below.
      Event event = EVENT_INIT(tag, &input->super.super, payload);
      // Every message of this connection gets its own tag after the previous one (see last_scheduled_tag). The
      // sender sends in tag order, so this only moves a message whose tag was taken by an earlier late message.
      if (lf_tag_compare(event.super.tag, input->last_scheduled_tag) <= 0) {
        event.super.tag = lf_delay_tag(input->last_scheduled_tag, 0);
        LF_WARN(FED,
                "Tag of a message on input %p already taken by an earlier late message. Moving it one microstep later",
                input);
      }
      ret = sched->schedule_at(sched, &event);
      LF_DEBUG(FED, "First schedule_at returned %d for desired tag: " PRINTF_TAG, ret, event.super.tag);
      switch (ret) {
      case LF_AFTER_STOP_TAG:
        LF_WARN(FED, "Tried scheduling event after stop tag. Dropping");
        pool->free(pool, payload);
        break;
      case LF_PAST_TAG: {
        LF_WARN(FED, "Safe-to-process violation! Tried scheduling event to a past tag. Handling now instead!");
        // The current tag is at or after the tag of the event, which is after last_scheduled_tag,
        // so the next microstep is free on this connection.
        event.super.tag = lf_delay_tag(sched->current_tag(sched), 0);
        status = sched->schedule_at(sched, &event);
        LF_DEBUG(FED, "Second schedule_at (fallback) returned %d for tag: " PRINTF_TAG, status, event.super.tag);
        if (status == LF_OK) {
          input->last_scheduled_tag = event.super.tag;
          queued = true;
        } else {
          LF_ERR(FED, "Failed to schedule event at current tag also. Dropping");
          pool->free(pool, payload);
        }
        break;
      }
      case LF_INVALID_TAG:
        LF_WARN(FED, "Dropping event with invalid tag");
        pool->free(pool, payload);
        break;
      case LF_OK:
        input->last_scheduled_tag = event.super.tag;
        queued = true;
        break;
      case LF_VALUE_BUFFER_FULL:
      // EventQueue_insert() returns LF_EVENT_QUEUE_FULL.
      case LF_EVENT_QUEUE_FULL:
        LF_ERR(FED, "EventQueue is full! desired tag: " PRINTF_TAG " current tag: " PRINTF_TAG, tag,
               env->get_logical_time(env));
        pool->free(pool, payload);
        break;
      default:
        LF_ERR(FED, "Unknown return value `%d` from schedule_at_locked", ret);
        pool->free(pool, payload);
        validate(false);
        break;
      }
    } else {
      LF_ERR(FED, "Cannot deserialize message from other Federate. Dropping");
      pool->free(pool, payload);
    }
    if (!queued) {
      pool->free(pool, payload);
    }

    if (lf_tag_compare(input->last_known_tag, tag) < 0) {
      LF_DEBUG(FED, "Updating last known tag for input %p to " PRINTF_TAG, input, tag);
      input->last_known_tag = tag;
    }
  }
  MUTEX_UNLOCK(input->mutex);
}

void FederatedConnectionBundle_msg_received_cb(FederatedConnectionBundle* self, const FederateMessage* msg) {
  FederatedEnvironment* env_fed = (FederatedEnvironment*)self->parent->env;
  switch (msg->which_message) {
  case FederateMessage_tagged_message_tag:
    LF_DEBUG(FED, "Handling tagged message");
    FederatedConnectionBundle_handle_tagged_msg(self, msg);
    break;
  case FederateMessage_startup_coordination_tag:
    LF_DEBUG(FED, "Handling start up message");
    env_fed->startup_coordinator->handle_message_callback(env_fed->startup_coordinator,
                                                          &msg->message.startup_coordination, self->index);
    break;
  case FederateMessage_shutdown_coordination_tag:
    LF_DEBUG(FED, "Handling shutdown message");
    env_fed->shutdown_coordinator->handle_message_callback(env_fed->shutdown_coordinator,
                                                           &msg->message.shutdown_coordination, self->index);
    break;
  case FederateMessage_clock_sync_msg_tag:
    LF_DEBUG(FED, "Handling clock sync message");
    if (env_fed->do_clock_sync) {
      env_fed->clock_sync->handle_message_callback(env_fed->clock_sync, &msg->message.clock_sync_msg, self->index);
    } else {
      LF_WARN(FED, "Received clock-sync message but clock-sync is disabled. Ignoring");
    }
    break;
  default:
    LF_ERR(FED, "Unknown message type %d. Dropping message.", msg->which_message);
    return;
  }
}

void FederatedConnectionBundle_ctor(FederatedConnectionBundle* self, Reactor* parent, NetworkChannel* net_channel,
                                    FederatedInputConnection** inputs, deserialize_hook* deserialize_hooks,
                                    size_t inputs_size, FederatedOutputConnection** outputs,
                                    serialize_hook* serialize_hooks, size_t outputs_size, size_t index) {
  validate(self);
  validate(parent);
  validate(net_channel);
  self->inputs = inputs;
  self->inputs_size = inputs_size;
  self->net_channel = net_channel;
  self->outputs = outputs;
  self->outputs_size = outputs_size;
  self->parent = parent;
  self->deserialize_hooks = deserialize_hooks;
  self->serialize_hooks = serialize_hooks;
  self->index = index;
  self->net_channel->register_receive_callback(self->net_channel, FederatedConnectionBundle_msg_received_cb, self);
}

void FederatedConnectionBundle_validate(FederatedConnectionBundle* bundle) {
  validate(bundle);
  validate(bundle->net_channel);
  for (size_t i = 0; i < bundle->inputs_size; i++) {
    validate(bundle->inputs[i]);
    validate(bundle->deserialize_hooks[i]);
    validate(bundle->inputs[i]->super.super.parent);
    validate(bundle->inputs[i]->super.super.payload_pool->payload_size < SERIALIZATION_MAX_PAYLOAD_SIZE);
  }
  for (size_t i = 0; i < bundle->outputs_size; i++) {
    validate(bundle->outputs[i]);
    validate(bundle->serialize_hooks[i]);
    validate(bundle->outputs[i]->super.super.parent);
  }
}
