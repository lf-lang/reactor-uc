#include "reactor-uc/trigger.h"
#include "reactor-uc/action.h"
#include "reactor-uc/connection.h"
#include "reactor-uc/environment.h"

void Trigger_ctor(Trigger* self, TriggerType type, Reactor* parent, EventPayloadPool* payload_pool,
                  void (*prepare)(Trigger*, Event*), void (*cleanup)(Trigger*)) {
  self->type = type;
  self->parent = parent;
  self->next = NULL;
  self->is_present = false;
  self->is_registered_for_cleanup = false;
  self->prepare = prepare;
  self->cleanup = cleanup;
  self->payload_pool = payload_pool;
}

static bool Trigger_is_physical_action(const Trigger* self) {
  if (self->type != TRIG_ACTION) {
    return false;
  }
  return ((const Action*)self)->type == PHYSICAL_ACTION;
}

void Trigger_lock_scheduling(Trigger* self) {
  if (Trigger_is_physical_action(self)) {
    MUTEX_LOCK(((PhysicalAction*)self)->mutex);
  }
}

void Trigger_unlock_scheduling(Trigger* self) {
  if (Trigger_is_physical_action(self)) {
    MUTEX_UNLOCK(((PhysicalAction*)self)->mutex);
  }
}

void Trigger_release_pending_event_locked(Trigger* self, void* payload) {
  if (payload != NULL && self->payload_pool != NULL) {
    validate(self->payload_pool->free(self->payload_pool, payload) == LF_OK);
  }
  if (self->type == TRIG_ACTION) {
    Action* action = (Action*)self;
    validate(action->events_scheduled > 0);
    action->events_scheduled--;
  } else if (self->type == TRIG_CONN_DELAYED) {
    DelayedConnection* connection = (DelayedConnection*)self;
    validate(connection->events_scheduled > 0);
    connection->events_scheduled--;
  }
}

void Trigger_release_pending_event(Trigger* self, void* payload) {
  Trigger_lock_scheduling(self);
  Trigger_release_pending_event_locked(self, payload);
  Trigger_unlock_scheduling(self);
}
