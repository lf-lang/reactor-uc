#include <limits.h>
#include <string.h>

#include "reactor-uc/schedulers/dynamic/scheduler.h"
#include "reactor-uc/port.h"
#include "reactor-uc/scheduler.h"
#include "reactor-uc/environment.h"
#include "reactor-uc/logging.h"
#include "reactor-uc/timer.h"
#include "reactor-uc/tag.h"

/**
 * @brief Builtin triggers (startup/shutdown) are chained together as a linked
 * list and to prepare such a trigger we must iterate through the list.
 */
static void Scheduler_prepare_builtin(Event* event) {
  Trigger* trigger = event->trigger;
  do {
    trigger->prepare(trigger, event);
    trigger = (Trigger*)((BuiltinTrigger*)trigger)->next;
  } while (trigger);
}

static void Scheduler_pop_system_events_and_handle(Scheduler* untyped_self, tag_t next_tag) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;
  lf_ret_t ret;

  validate(self->system_event_queue);
  validate(self->system_event_queue->empty(self->system_event_queue) == false);

  // Double-check that the head tag still matches what the scheduler decided to handle.
  // If a new event was inserted with an earlier tag, we might see a different tag now.
  // In that case, log a warning and return without popping (the scheduler will re-evaluate next iteration).
  tag_t head_tag = self->system_event_queue->next_tag(self->system_event_queue);
  if (lf_tag_compare(head_tag, next_tag) != 0) {
    LF_WARN(SCHED,
            "System event queue head tag (" PRINTF_TAG ") does not match expected tag (" PRINTF_TAG
            "). Releasing lock and re-evaluating.",
            head_tag, next_tag);
    return;
  }

  do {
    ArbitraryEvent _event;
    SystemEvent* system_event = &_event.system_event;

    ret = self->system_event_queue->pop(self->system_event_queue, &system_event->super);
    validate(ret == LF_OK);
    validate(system_event->super.type == SYSTEM_EVENT);
    LF_DEBUG(SCHED, "Popped system event %p with tag" PRINTF_TAG "next tag" PRINTF_TAG, system_event,
             system_event->super.tag, next_tag);
    assert(lf_tag_compare(system_event->super.tag, next_tag) == 0);
    LF_DEBUG(SCHED, "Handling system event %p for tag " PRINTF_TAG, system_event, system_event->super.tag);

    system_event->handler->handle(system_event->handler, system_event);

  } while (lf_tag_compare(next_tag, self->system_event_queue->next_tag(self->system_event_queue)) == 0);
}

/**
 * @brief Pop off all the events from the event queue which have a tag matching
 * `next_tag` and prepare the associated triggers.
 */
static void Scheduler_pop_events_and_prepare(Scheduler* untyped_self, tag_t next_tag) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;
  lf_ret_t ret;

  if (lf_tag_compare(next_tag, self->event_queue->next_tag(self->event_queue)) != 0) {
    return;
  }

  do {
    ArbitraryEvent _event;
    Event* event = &_event.event;

    ret = self->event_queue->pop(self->event_queue, &event->super);

    // After popping the event, we dont need the critical section.

    validate(ret == LF_OK);

    validate(event->super.type == EVENT);
    assert(lf_tag_compare(event->super.tag, next_tag) == 0);
    LF_DEBUG(SCHED, "Handling event %p for tag " PRINTF_TAG, event, event->super.tag);

    Trigger* trigger = event->trigger;
    if (trigger->type == TRIG_STARTUP || trigger->type == TRIG_SHUTDOWN) {
      Scheduler_prepare_builtin(event);
    } else {
      trigger->prepare(trigger, event);
    }

  } while (lf_tag_compare(next_tag, self->event_queue->next_tag(self->event_queue)) == 0);
}

void Scheduler_register_for_cleanup(Scheduler* untyped_self, Trigger* trigger) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  LF_DEBUG(SCHED, "Registering trigger %p for cleanup", trigger);
  if (trigger->is_registered_for_cleanup) {
    return;
  }

  if (self->cleanup_ll_head == NULL) {
    assert(self->cleanup_ll_tail == NULL);
    self->cleanup_ll_head = trigger;
    self->cleanup_ll_tail = trigger;
  } else {
    self->cleanup_ll_tail->next = trigger;
    self->cleanup_ll_tail = trigger;
  }
  trigger->is_registered_for_cleanup = true;
}

void Scheduler_prepare_timestep(Scheduler* untyped_self, tag_t tag) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  // Before setting `current_tag` we must lock because it is read from async and channel context.
  MUTEX_LOCK(self->mutex);
  self->current_tag = tag;
  MUTEX_UNLOCK(self->mutex);
  self->super.intended_tag = tag;

  self->reaction_queue->reset(self->reaction_queue);
}

void Scheduler_clean_up_timestep(Scheduler* untyped_self) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  assert(self->reaction_queue->empty(self->reaction_queue));
  assert(self->deferred_head == NULL);

  LF_DEBUG(SCHED, "Cleaning up timestep for tag " PRINTF_TAG, self->current_tag);
  Trigger* cleanup_trigger = self->cleanup_ll_head;

  while (cleanup_trigger) {
    Trigger* this = cleanup_trigger;
    assert(!(this->next == NULL && this != self->cleanup_ll_tail));
    this->cleanup(this);
    this->is_registered_for_cleanup = false;
    cleanup_trigger = this->next;
    this->next = NULL;
  }

  self->cleanup_ll_head = NULL;
  self->cleanup_ll_tail = NULL;
}

/**
 * @brief Checks whether the given trigger is a port triggering the reaction with
 * a value intended for an earlier tag. If yes, the intended tag is compared to
 * the current earliest intended tag among the late ports and lowered if needed.
 */
static bool _Scheduler_trigger_is_late(const DynamicScheduler* self, const Trigger* trigger, const Reaction* reaction,
                                       tag_t* late_tag) {
  const Port* port = (const Port*)trigger;
  // No violation if the port does not carry an value, or the intended tag is after
  // or equal to the current tag.
  if (!trigger->is_present || lf_tag_compare(port->intended_tag, self->current_tag) >= 0) {
    return false;
  }
  // The port carries a value intended for an earlier tag.
  // Check if it triggers this reaction. If yes, lower the late_tag if needed and return true.
  for (size_t i = 0; i < port->effects.size; i++) {
    if (port->effects.reactions[i] == reaction) {
      LF_DEBUG(SCHED, "Port %p intended for " PRINTF_TAG " is late at " PRINTF_TAG, (void*)port, port->intended_tag,
               self->current_tag);
      if (lf_tag_compare(port->intended_tag, *late_tag) < 0) {
        *late_tag = port->intended_tag;
      }
      return true;
    }
  }
  return false;
}

/**
 * @brief Checks for safe-to-process violations for the given reaction, i.e. whether
 * a port triggering it holds a value intended for an earlier tag. Only the reactions
 * triggered by the late port are affected. An input can be late because it was received
 * late from the network or because it was computed from a late value by an upstream
 * reaction without a tardy handler.
 *
 * @param self
 * @param reaction
 * @param late_tag Lowered to the earliest intended tag among the late ports.
 * @return true if a violation was detected, false otherwise.
 */
static bool _Scheduler_stp_violated(DynamicScheduler* self, Reaction* reaction, tag_t* late_tag) {
  bool violated = false;
  const Reactor* parent = reaction->parent;
  // Check the triggers of the parent reactor
  for (size_t i = 0; i < parent->triggers_size; i++) {
    Trigger* trigger = parent->triggers[i];
    if (trigger->type == TRIG_INPUT) {
      violated |= _Scheduler_trigger_is_late(self, trigger, reaction, late_tag);
    }
  }
  // Check the triggers of the children reactors
  for (size_t i = 0; i < parent->children_size; i++) {
    const Reactor* child = parent->children[i];
    for (size_t j = 0; j < child->triggers_size; j++) {
      Trigger* trigger = child->triggers[j];
      if (trigger->type == TRIG_OUTPUT) {
        violated |= _Scheduler_trigger_is_late(self, trigger, reaction, late_tag);
      }
    }
  }
  return violated;
}

/**
 * @brief Checks for deadline violations for the given reaction. If a violation is detected
 * the violation handler is called.
 *
 * @param self
 * @param reaction
 * @return true if a violation was detected and handled, false otherwise.
 */
static bool _Scheduler_check_and_handle_deadline_violations(DynamicScheduler* self, Reaction* reaction) {
  if (self->env->get_lag(self->env) >= reaction->deadline) {
    LF_WARN(SCHED, "Deadline violation detected for %s->reaction_%d", reaction->parent->name, reaction->index);
    reaction->deadline_violation_handler(reaction);
    return true;
  }
  return false;
}

static void Scheduler_defer_until_level_done(Scheduler* untyped_self, LevelDeferredAction* action) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;
  if (action->pending) {
    return; // already registered at this tag
  }
  action->pending = true;

  // Insert sorted by level, after all actions with the same level (FIFO within a level).
  LevelDeferredAction** pos = &self->deferred_head;
  while (*pos != NULL && (*pos)->level <= action->level) {
    pos = &(*pos)->next;
  }
  action->next = *pos;
  *pos = action;
}

/** Execute all pending deferred actions with a level lower than `next_level`. */
static void _Scheduler_execute_deferred_actions(DynamicScheduler* self, int next_level) {
  while (self->deferred_head != NULL && self->deferred_head->level < next_level) {
    LevelDeferredAction* action = self->deferred_head;
    self->deferred_head = action->next;
    action->next = NULL;
    action->pending = false;
    action->execute(action);
  }
}

void Scheduler_run_timestep(Scheduler* untyped_self) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  while (!self->reaction_queue->empty(self->reaction_queue)) {
    Reaction* reaction = self->reaction_queue->pop(self->reaction_queue);

    // Reactions are popped in non-decreasing level order. Before executing the first reaction of a higher
    // level, all reactions of the lower levels have been executed, so their deferred actions can run now.
    _Scheduler_execute_deferred_actions(self, reaction->level);

    // If one among the deadline or the STP violation handlers has been invoked.
    bool violation_handled = false;

    tag_t late_tag = FOREVER_TAG;
    // Only federated programs can have STP violations.
    if (self->env->is_federated && _Scheduler_stp_violated(self, reaction, &late_tag)) {
      if (reaction->stp_violation_handler != NULL) {
        LF_WARN(SCHED, "STP violation on %s->reaction_%d, invoking handler", reaction->parent->name, reaction->index);
        reaction->stp_violation_handler(reaction);
        violation_handled = true;
      } else {
        // No handler, execute the deadline violation handler or the reaction body with
        // the late input. The values they write are intended for the late tag, so the
        // violation is passed downstream to the reactions triggered by them.
        LF_WARN(SCHED, "STP violation on %s->reaction_%d and no handler declared. Executing with a late input",
                reaction->parent->name, reaction->index);
        self->super.intended_tag = late_tag;
      }
    }

    // Handle deadline violations. The deadline violation handler is not
    // invoked if the STP violation handler has been.
    if (!violation_handled && reaction->deadline_violation_handler != NULL &&
        _Scheduler_check_and_handle_deadline_violations(self, reaction)) {
      violation_handled = true;
    }

    // If no violation handler was invoked, execute the reaction body.
    if (!violation_handled) {
      LF_DEBUG(SCHED, "Executing %s->reaction_%d", reaction->parent->name, reaction->index);
      reaction->body(reaction);
    }

    self->super.intended_tag = self->current_tag;
  }

  // All reactions of this tag have been executed.
  _Scheduler_execute_deferred_actions(self, INT_MAX);
}

void Scheduler_do_shutdown(Scheduler* untyped_self, tag_t shutdown_tag) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  LF_INFO(SCHED, "Scheduler terminating at tag " PRINTF_TAG, shutdown_tag);
  self->super.prepare_timestep(untyped_self, shutdown_tag);

  Scheduler_pop_events_and_prepare(untyped_self, shutdown_tag);

  Trigger* shutdown = &self->env->shutdown->super;

  Event event = EVENT_INIT(shutdown_tag, shutdown, NULL);
  if (shutdown) {
    Scheduler_prepare_builtin(&event);

    self->run_timestep(untyped_self);
    self->clean_up_timestep(untyped_self);
  }
}

void Scheduler_set_and_schedule_start_tag(Scheduler* untyped_self, instant_t start_time) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  // Set start and stop tags. This is always called from the runtime context. But asynchronous and channel context
  // read start_time and stop_tag when calling `Scheduler_schedule_at` and thus we must lock before updating them.
  MUTEX_LOCK(self->mutex);
  tag_t stop_tag = {.time = lf_time_add(start_time, untyped_self->duration), .microstep = 0};
  untyped_self->start_time = start_time;
  self->stop_tag = stop_tag;
  self->super.running = true;
  MUTEX_UNLOCK(self->mutex);

  // Initial events will be scheduled by the Startup Coordinator, based on which policy was selected
}

void Scheduler_run(Scheduler* untyped_self) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  Environment* env = self->env;
  lf_ret_t res = LF_OK;
  tag_t start_tag = {.time = untyped_self->start_time, .microstep = 0};
  tag_t next_tag = NEVER_TAG;
  tag_t next_system_tag = FOREVER_TAG;
  bool going_to_shutdown = false;
  bool next_event_is_system_event = false;
  LF_DEBUG(SCHED, "Scheduler running with keep_alive=%d", self->super.keep_alive);

  while (self->super.keep_alive || !self->event_queue->empty(self->event_queue) || untyped_self->start_time == NEVER) {
    LF_DEBUG(SCHED, "Beginning scheduler loop iteration");
    if (env->poll_network_channels) {
      LF_DEBUG(SCHED, "Polling network channels");
      /* Poll network channels and act on their return value:
       * - LF_NETWORK_CHANNEL_RETRY : at least one message was processed -> re-evaluate queues immediately
       * - LF_NETWORK_CHANNEL_EMPTY : no data available
       * - LF_ERR  : an error occurred while polling
       */
      /* Drain network channels: keep polling while messages are available. */
      do {
        res = env->poll_network_channels(env);
        LF_DEBUG(SCHED, "Poll returned %d", res);
        if (res == LF_NETWORK_CHANNEL_RETRY) {
          LF_DEBUG(SCHED, "More messages to process from network channels");
          /* More data to process */
          continue;
        } else if (res == LF_NETWORK_CHANNEL_EMPTY) {
          LF_DEBUG(SCHED, "No more messages to process from network channels");
          /* No more data to process */
          break;
        } else if (res == LF_ERR) {
          LF_WARN(SCHED, "Polling network channels returned an error");
          /* Stop draining on error */
          break;
        } else {
          /* Any other return value: stop draining */
          break;
        }
      } while (true);
    }

    next_tag = self->event_queue->next_tag(self->event_queue);

    // Check that next tag is greater than start tag. Could be violated if we are scheduling events when the start
    // tag is decided, or receive an input in that period.
    if (lf_tag_compare(next_tag, start_tag) < 0) {
      LF_WARN(SCHED, "Dropping event with tag " PRINTF_TAG " because it is before start tag " PRINTF_TAG, next_tag,
              start_tag);
      ArbitraryEvent e;
      self->event_queue->pop(self->event_queue, (AbstractEvent*)&e);
      e.event.trigger->payload_pool->free(e.event.trigger->payload_pool, e.event.super.payload);
      continue;
    }

    // If we have system events, we need to check if the next event is a system event.
    if (self->system_event_queue) {
      next_system_tag = self->system_event_queue->next_tag(self->system_event_queue);
    }

    // Handle the one with lower tag, if they are equal, prioritize normal events.
    if (lf_tag_compare(next_tag, next_system_tag) > 0) {
      next_tag = next_system_tag;
      next_event_is_system_event = true;
      LF_DEBUG(SCHED, "Next event is a system_event at " PRINTF_TAG, next_tag);
    } else {
      next_event_is_system_event = false;
      LF_DEBUG(SCHED, "Next event is at " PRINTF_TAG, next_tag);
    }

    // Detect if event is past the stop tag, in which case we go to shutdown instead.
    // Events AT the stop tag should still be processed normally.
    if (lf_tag_compare(next_tag, self->stop_tag) > 0) {
      LF_DEBUG(SCHED, "Next event is beyond stop tag: " PRINTF_TAG, self->stop_tag);
      next_tag = self->stop_tag;
      going_to_shutdown = true;
      next_event_is_system_event = false;
    }

    LF_DEBUG(SCHED, "sleeping for " PRINTF_TAG, next_tag.time);
    // We have found the next tag we want to handle. Wait until physical time reaches this tag.
    res = self->env->wait_until(self->env, next_tag.time);

    if (res == LF_SLEEP_INTERRUPTED) {
      LF_DEBUG(SCHED, "Sleep interrupted before completion");
      // Reset the shutdown flag in the case it was set before sleeping:
      // now there is another event to handle before the stop tag
      going_to_shutdown = false;
      continue;
    } else if (res != LF_OK) {
      throw("Sleep failed");
    }

    if (next_event_is_system_event) {
      LF_DEBUG(SCHED, "handling the system event!");
      Scheduler_pop_system_events_and_handle(untyped_self, next_tag);
      continue;
    }

    // For federated execution, acquire next_tag before proceeding. This function
    // might sleep and will return LF_SLEEP_INTERRUPTED if sleep was interrupted.
    // We also acquire the tag when going to shutdown to ensure that in-flight messages
    // that should arrive before the shutdown tag have time to be received.
    if (self->env->acquire_tag) {
      res = self->env->acquire_tag(self->env, next_tag);
      if (res == LF_SLEEP_INTERRUPTED) {
        LF_DEBUG(SCHED, "Sleep interrupted while waiting for federated input to resolve.");
        // Reset the shutdown flag so we can re-evaluate the next tag
        going_to_shutdown = false;
        continue;
      }
    }
    // Once we are here, we have are committed to executing `next_tag`.

    // If we have reached the stop tag, we break the while loop and go to termination.
    if (lf_tag_compare(next_tag, self->stop_tag) == 0 && going_to_shutdown) {
      break;
    }

    self->super.prepare_timestep(untyped_self, next_tag);
    Scheduler_pop_events_and_prepare(untyped_self, next_tag);
    LF_DEBUG(SCHED, "Acquired tag %" PRINTF_TAG, next_tag);

    // Emptying the reaction queue, executing all reactions and cleaning up the tag
    // can be done outside the critical section.
    self->run_timestep(untyped_self);
    self->clean_up_timestep(untyped_self);
  }

  // Figure out which tag which should execute shutdown at.
  tag_t shutdown_tag;
  if (lf_tag_compare(self->stop_tag, self->current_tag) == 0) {
    LF_DEBUG(SCHED, "Shutting down because we reached the stop tag.");
    shutdown_tag = self->stop_tag;
  } else if (!self->super.keep_alive && self->event_queue->empty(self->event_queue)) {
    LF_DEBUG(SCHED, "Shutting down due to starvation.");
    shutdown_tag = lf_delay_tag(self->current_tag, 0);
  } else {
    shutdown_tag = self->stop_tag;
  }

  self->super.do_shutdown(untyped_self, shutdown_tag);
}

lf_ret_t Scheduler_schedule_at(Scheduler* super, Event* event) {
  DynamicScheduler* self = (DynamicScheduler*)super;
  lf_ret_t ret;

  // This can be called from the async context and the channel context. It reads stop_tag, current_tag, start_time
  // and more and we lock the scheduler mutex before doing anything.
  MUTEX_LOCK(self->mutex);

  // Check if we are trying to schedule past stop tag. This is expected behavior during
  // shutdown when timers try to schedule their next event.
  if (lf_tag_compare(event->super.tag, self->stop_tag) > 0) {
    LF_DEBUG(SCHED, "Dropping event at tag " PRINTF_TAG " past stop tag " PRINTF_TAG, event->super.tag, self->stop_tag);
    ret = LF_AFTER_STOP_TAG;
    goto unlock_and_return;
  }

  // Check if we are trying to schedule into the past
  if (lf_tag_compare(event->super.tag, self->current_tag) <= 0) {
    LF_WARN(SCHED, "Trying to schedule event into the past at tag: " PRINTF_TAG, event->super.tag);
    LF_WARN(SCHED, "Current tag: " PRINTF_TAG, self->current_tag);
    ret = LF_PAST_TAG;
    goto unlock_and_return;
  }

  // Check if we are trying to schedule before the start tag
  if (self->super.start_time > 0) {
    tag_t start_tag = {.time = self->super.start_time, .microstep = 0};
    if (lf_tag_compare(event->super.tag, start_tag) < 0 || self->super.start_time == NEVER) {
      LF_WARN(SCHED, "Trying to schedule event at tag " PRINTF_TAG " which is before start tag", event->super.tag);
      ret = LF_INVALID_TAG;
      goto unlock_and_return;
    }
  }

  ret = self->event_queue->insert(self->event_queue, (AbstractEvent*)event);
  if (ret != LF_OK) {
    // A full event queue is a back-pressure condition, not a programming error:
    // a federate that restarts next to a peer which has been running for minutes
    // receives a burst of messages whose tags are all in the past, each of which
    // is rescheduled onto the current tag, and the queue fills.
    // Asserting here panics the board.
    LF_WARN(SCHED, "Event queue rejected event at tag " PRINTF_TAG " (%d); dropping", event->super.tag, ret);
    goto unlock_and_return;
  }

  self->env->platform->notify(self->env->platform);

unlock_and_return:
  MUTEX_UNLOCK(self->mutex);
  return ret;
}

lf_ret_t Scheduler_schedule_system_event_at(Scheduler* super, SystemEvent* event) {
  DynamicScheduler* self = (DynamicScheduler*)super;
  lf_ret_t ret;
  MUTEX_LOCK(self->mutex);

  ret = self->system_event_queue->insert(self->system_event_queue, (AbstractEvent*)event);
  validate(ret == LF_OK);
  MUTEX_UNLOCK(self->mutex);

  self->env->platform->notify(self->env->platform);
  return LF_OK;
}

void Scheduler_set_duration(Scheduler* self, interval_t duration) { self->duration = duration; }

void Scheduler_request_shutdown(Scheduler* untyped_self, tag_t shutdown_time, bool overwrite) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  Environment* env = self->env;
  // request shutdown is called from reactions which are not executed in critical sections.
  // Thus we enter a critical section before setting the stop tag.
  MUTEX_LOCK(self->mutex);
  if (lf_tag_compare(self->stop_tag, FOREVER_TAG) == 0 || !self->shutdown_requested) {
    self->stop_tag = shutdown_time;
    LF_INFO(SCHED, "Shutdown requested, will stop at tag" PRINTF_TAG, self->stop_tag);
  } else {
    LF_ERR(SCHED, "Wanting to overwrite already set stop tag - dropping!");
  }

  if (overwrite) {
    self->shutdown_requested = false;
  } else {
    self->shutdown_requested = true;
  }

  env->platform->notify(env->platform);
  MUTEX_UNLOCK(self->mutex);
}

/** If the clock is stepped, forward or backward, we need to adjust the tags of all events in the system event queue. */
static void Scheduler_step_clock(Scheduler* _self, interval_t step) {
  DynamicScheduler* self = (DynamicScheduler*)_self;
  EventQueue* queue = self->system_event_queue;

  // Shifting the tags of all events in the system event queue
  queue->shift_all_tags(queue, step);
}

lf_ret_t Scheduler_add_to_reaction_queue(Scheduler* untyped_self, Reaction* reaction) {
  DynamicScheduler* self = (DynamicScheduler*)untyped_self;

  return self->reaction_queue->insert(self->reaction_queue, reaction);
}

tag_t Scheduler_current_tag(Scheduler* untyped_self) { return ((DynamicScheduler*)untyped_self)->current_tag; }

lf_ret_t Scheduler_cancel_event(Scheduler* self, Trigger* trigger, instant_t event_time) {
  DynamicScheduler* scheduler = (DynamicScheduler*)self;
  tag_t event_tag = {.time = event_time, .microstep = 0};
  Event key = EVENT_INIT(event_tag, trigger, NULL);
  void* payload = NULL;

  lf_ret_t ret = scheduler->event_queue->remove_matching(scheduler->event_queue, (AbstractEvent*)&key, &payload);
  if (ret != LF_OK) {
    LF_DEBUG(SCHED, "Could not find event to cancel for trigger %p at time " PRINTF_TIME, trigger, event_time);
    return LF_EVENT_NOT_FOUND;
  }

  LF_DEBUG(SCHED, "Cancelled event for trigger %p at time " PRINTF_TIME, trigger, event_time);
  // The event is no longer reachable through the queue, so the payload is ours to free.
  trigger->payload_pool->free(trigger->payload_pool, payload);
  return LF_OK;
}

lf_ret_t Scheduler_replace_event_payload(Scheduler* self, Trigger* trigger, instant_t event_time,
                                         const void* new_value) {
  DynamicScheduler* scheduler = (DynamicScheduler*)self;
  validate(new_value != NULL);
  tag_t event_tag = {.time = event_time, .microstep = 0};
  Event key = EVENT_INIT(event_tag, trigger, NULL);

  lf_ret_t ret = scheduler->event_queue->replace_payload(scheduler->event_queue, (AbstractEvent*)&key, new_value,
                                                         trigger->payload_pool->payload_size);
  if (ret == LF_EVENT_NOT_FOUND) {
    LF_DEBUG(SCHED, "Could not find event to replace payload for trigger %p at time " PRINTF_TIME, trigger, event_time);
    return LF_EVENT_NOT_FOUND;
  }
  if (ret != LF_OK) {
    return ret;
  }

  LF_DEBUG(SCHED, "Replaced payload of event for trigger %p at time " PRINTF_TIME, trigger, event_time);
  return LF_OK;
}

void DynamicScheduler_ctor(DynamicScheduler* self, Environment* env, EventQueue* event_queue,
                           EventQueue* system_event_queue, ReactionQueue* reaction_queue, interval_t duration,
                           bool keep_alive) {
  self->env = env;

  self->super.keep_alive = keep_alive;
  self->super.duration = duration;
  self->stop_tag = FOREVER_TAG;
  self->shutdown_requested = false;
  self->current_tag = NEVER_TAG;
  self->super.intended_tag = NEVER_TAG;
  self->cleanup_ll_head = NULL;
  self->cleanup_ll_tail = NULL;
  self->deferred_head = NULL;
  self->event_queue = event_queue;
  self->reaction_queue = reaction_queue;
  self->system_event_queue = system_event_queue;

  self->super.start_time = NEVER;
  self->super.running = false;
  self->super.run = Scheduler_run;
  self->clean_up_timestep = Scheduler_clean_up_timestep;
  self->run_timestep = Scheduler_run_timestep;

  self->super.prepare_timestep = Scheduler_prepare_timestep;
  self->super.do_shutdown = Scheduler_do_shutdown;
  self->super.schedule_at = Scheduler_schedule_at;
  self->super.schedule_system_event_at = Scheduler_schedule_system_event_at;
  self->super.register_for_cleanup = Scheduler_register_for_cleanup;
  self->super.request_shutdown = Scheduler_request_shutdown;
  self->super.set_and_schedule_start_tag = Scheduler_set_and_schedule_start_tag;
  self->super.add_to_reaction_queue = Scheduler_add_to_reaction_queue;
  self->super.defer_until_level_done = Scheduler_defer_until_level_done;
  self->super.current_tag = Scheduler_current_tag;
  self->super.step_clock = Scheduler_step_clock;
  self->super.cancel_event = Scheduler_cancel_event;
  self->super.replace_event_payload = Scheduler_replace_event_payload;

  Mutex_ctor(&self->mutex.super);
}
