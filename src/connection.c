#include "reactor-uc/connection.h"
#include "reactor-uc/environment.h"
#include "reactor-uc/event.h"
#include "reactor-uc/logging.h"
#include <assert.h>
#include <string.h>

void Connection_register_downstream(Connection* self, Port* port) {
  LF_DEBUG(CONN, "Registering downstream %s.%p with connection %s.%p", port->super.parent->name, port,
           self->super.parent->name, self);
  validate(self->downstreams_registered < self->downstreams_size);

  self->downstreams[self->downstreams_registered++] = port;
  port->conn_in = self;
}

/**
 * @brief Recursively walks down connection graph and copies value into Input ports and triggers reactions.
 */
void LogicalConnection_trigger_downstreams(Connection* self, tag_t intended_tag, const void* value, size_t value_size) {
  LF_DEBUG(CONN, "Triggering downstreams of %p with value %p", self, value);
  for (size_t i = 0; i < self->downstreams_registered; i++) {
    Port* down = self->downstreams[i];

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
      // The intended tag follows the last written value.
      down->intended_tag = intended_tag;
    }

    for (size_t j = 0; j < down->conns_out_registered; j++) {
      LF_DEBUG(CONN, "Found further downstream connection %p to recurse down", down->conns_out[j]);
      down->conns_out[j]->trigger_downstreams(down->conns_out[j], intended_tag, value, value_size);
    }
  }
}

void Connection_ctor(Connection* self, TriggerType type, Reactor* parent, Port** downstreams, size_t num_downstreams,
                     EventPayloadPool* payload_pool, void (*prepare)(Trigger*, Event*), void (*cleanup)(Trigger*),
                     void (*trigger_downstreams)(Connection*, tag_t, const void*, size_t)) {

  self->upstream = NULL;
  self->downstreams_size = num_downstreams;
  self->downstreams_registered = 0;
  self->downstreams = downstreams;
  self->register_downstream = Connection_register_downstream;
  self->trigger_downstreams = trigger_downstreams;

  Trigger_ctor(&self->super, type, parent, payload_pool, prepare, cleanup);
}

void LogicalConnection_ctor(LogicalConnection* self, Reactor* parent, Port** downstreams, size_t num_downstreams) {
  Connection_ctor(&self->super, TRIG_CONN, parent, downstreams, num_downstreams, NULL, NULL, NULL,
                  LogicalConnection_trigger_downstreams);
}

/**
 * @brief This is called when the event associated with a delayed connection is
 * handled. Then we can follow down the connection graph and copy the buffered
 * value into the Input ports and trigger reactions.
 *
 * @param trigger
 */
void DelayedConnection_prepare(Trigger* trigger, Event* event) {
  LF_DEBUG(CONN, "Preparing delayed connection %p for triggering", trigger);
  DelayedConnection* self = (DelayedConnection*)trigger;
  assert(self->staged_payload_ptr == NULL); // Should be reset to NULL at end of last tag.
  Scheduler* sched = trigger->parent->env->scheduler;
  EventPayloadPool* pool = trigger->payload_pool;
  trigger->is_present = true;
  sched->register_for_cleanup(sched, trigger);

  LogicalConnection_trigger_downstreams(&self->super, event->intended_tag, event->super.payload, pool->payload_size);
  validate(pool->free(pool, event->super.payload) == LF_OK);
  validate(self->events_scheduled > 0);
  self->events_scheduled--;
}

void DelayedConnection_cleanup(Trigger* trigger) {
  LF_DEBUG(CONN, "Cleaning up delayed connection %p", trigger);
  DelayedConnection* self = (DelayedConnection*)trigger;
  validate(trigger->is_registered_for_cleanup);
  validate(trigger->is_present);

  trigger->is_present = false;

  // Only schedule an event if trigger_downstreams was called this tag.
  // We use has_staged_value instead of staged_payload_ptr because for void
  // ports, staged_payload_ptr is always NULL. When prepare() was called,
  // is_present is true but has_staged_value is false.
  if (self->has_staged_value) {
    LF_DEBUG(CONN, "Delayed connection %p had a staged value. Schedule it", trigger);
    Environment* env = self->super.super.parent->env;
    Scheduler* sched = env->scheduler;

    tag_t base_tag = ZERO_TAG;
    if (self->type == PHYSICAL_CONNECTION) {
      base_tag.time = env->get_physical_time(env);
    } else {
      base_tag = self->intended_tag;
    }
    tag_t tag = lf_delay_tag(base_tag, self->delay);
    Event event = EVENT_INIT(tag, &self->super.super, self->staged_payload_ptr);
    // A value intended for an earlier tag can be delayed to a tag that is already past.
    // We still handle this at the next microstep, keeping its intended tag so that
    // it is seen as late downstream.
    tag_t current_tag = sched->current_tag(sched);
    if (lf_tag_compare(tag, current_tag) <= 0) {
      event.super.tag = lf_delay_tag(current_tag, 0);
      // A value sent through a physical connection is never late.
      if (self->type == PHYSICAL_CONNECTION) {
        event.intended_tag = event.super.tag;
      }
    }
    lf_ret_t ret = sched->schedule_at(sched, &event);
    if (ret != LF_OK) {
      LF_WARN(CONN, "Failed to schedule delayed connection %p, returning payload to the pool", trigger);
      if (self->staged_payload_ptr != NULL) {
        trigger->payload_pool->free(trigger->payload_pool, self->staged_payload_ptr);
      }
      validate(self->events_scheduled > 0);
      self->events_scheduled--;
    }
    self->staged_payload_ptr = NULL;
    self->has_staged_value = false;
  }
}

void DelayedConnection_trigger_downstreams(Connection* _self, tag_t intended_tag, const void* value,
                                           size_t value_size) {
  DelayedConnection* self = (DelayedConnection*)_self;
  lf_ret_t ret;
  LF_DEBUG(CONN, "Triggering downstreams on delayed connection %p. Stage the value for later scheduling", _self);
  Trigger* trigger = &_self->super;
  Scheduler* sched = _self->super.parent->env->scheduler;
  EventPayloadPool* pool = trigger->payload_pool;
  // A tag stages at most one event. Repeated writes within the tag overwrite its value.
  if (!self->has_staged_value) {
    if (self->events_scheduled >= self->max_pending_events) {
      LF_ERR(CONN, "No more space in event buffer for delayed connection %p, dropping. Capacity is %zu", _self,
             self->max_pending_events);
      return;
    }
    // Check staged_payload_ptr instead of is_present because is_present can be
    // true from prepare() even when staged_payload_ptr is NULL.
    if (self->staged_payload_ptr == NULL) {
      ret = pool->allocate(pool, &self->staged_payload_ptr);
      if (ret != LF_OK) {
        LF_ERR(CONN, "No more space in event buffer for delayed connection %p, dropping. Capacity is %zu", _self,
               self->payload_pool.capacity);
        return;
      }
    }
    self->events_scheduled++;
  }
  trigger->is_present = true;
  self->intended_tag = intended_tag;
  self->has_staged_value = true;
  if (value_size > 0) {
    memcpy(self->staged_payload_ptr, value, value_size);
  }
  sched->register_for_cleanup(sched, &_self->super);
}

void DelayedConnection_ctor(DelayedConnection* self, Reactor* parent, Port** downstreams, size_t num_downstreams,
                            interval_t delay, ConnectionType type, size_t payload_size, void* payload_buf,
                            bool* payload_used_buf, size_t payload_buf_capacity, size_t max_pending_events) {

  self->delay = delay;
  self->max_pending_events = (max_pending_events > 0) ? max_pending_events : SIZE_MAX;
  self->events_scheduled = 0;
  self->staged_payload_ptr = NULL;
  self->has_staged_value = false;
  self->type = type;
  EventPayloadPool_ctor(&self->payload_pool, (char*)payload_buf, payload_used_buf, payload_size, payload_buf_capacity,
                        0);
  Connection_ctor(&self->super, TRIG_CONN_DELAYED, parent, downstreams, num_downstreams, &self->payload_pool,
                  DelayedConnection_prepare, DelayedConnection_cleanup, DelayedConnection_trigger_downstreams);
}
