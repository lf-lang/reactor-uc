#ifndef REACTOR_UC_SCHEDULER_H
#define REACTOR_UC_SCHEDULER_H

#include "reactor-uc/queues.h"
#include "reactor-uc/event.h"
#include "reactor-uc/tag.h"
#include "reactor-uc/error.h"

typedef struct Scheduler Scheduler;
typedef struct Environment Environment;

struct Scheduler {
  bool running;
  interval_t start_time;
  interval_t duration; // The duration after which the program should stop.
  bool keep_alive;     // Whether the program should keep running even if there are no more events to process.
  // The tag the values written by the executing reaction are intended for. This is the current tag, unless the reaction
  // runs with a late input and no tardy handler: then it is the earliest intended tag among its late inputs, so that
  // what it writes is late too.
  tag_t intended_tag;

  /**
   * @brief Schedules an event on trigger at a specified tag. This function will
   * enter a critcal section if the environment has async events.
   */
  lf_ret_t (*schedule_at)(Scheduler* self, Event* event);

  lf_ret_t (*schedule_system_event_at)(Scheduler* self, SystemEvent* event);

  /**
   * @brief Runs the program. Does not return until program has completed.
   */
  void (*run)(Scheduler* self);

  void (*step_clock)(Scheduler* self, interval_t step);

  /**
   * @brief Called to execute all reactions triggered by a shutdown trigger.
   */
  void (*do_shutdown)(Scheduler* self, tag_t stop_tag);

  void (*request_shutdown)(Scheduler* self, tag_t shutdown_time, bool overwrite);

  /**
   * @brief Register Trigger for cleanup. The cleanup function of the trigger
   * will be called in `clean_up_timestep`.
   */
  void (*register_for_cleanup)(Scheduler* self, Trigger* trigger);

  void (*set_and_schedule_start_tag)(Scheduler* self, instant_t start_time);

  // void (*set_duration)(Scheduler *self, interval_t duration);

  lf_ret_t (*add_to_reaction_queue)(Scheduler* self, Reaction* reaction);

  tag_t (*current_tag)(Scheduler* self);

  /**
   * @brief After committing to a tag, but before executing reactions, the
   * scheduler must prepare the timestep by adding reactions to the reaction
   * queue.
   */
  void (*prepare_timestep)(Scheduler* self, tag_t tag);

  /**
   * @brief Cancel a pending event for a `trigger` at `event_time`. Returns
   * LF_EVENT_NOT_FOUND if no matching event exists.
   */
  lf_ret_t (*cancel_event)(Scheduler* self, Trigger* trigger, instant_t event_time);

  /**
   * @brief Replace the payload of a pending event for a `trigger` at
   * `event_time`. Returns LF_EVENT_NOT_FOUND if no matching event exists.
   */
  lf_ret_t (*replace_event_payload)(Scheduler* self, Trigger* trigger, instant_t event_time, const void* new_value);

  /** @brief Remove every pending event of `trigger` into `out`. */
  lf_ret_t (*take_events_by_trigger)(Scheduler* self, Trigger* trigger, Event* out, size_t capacity, size_t* count);
  /** @brief Remove every pending event of `trigger`, freeing their payloads. */
  lf_ret_t (*purge_events_by_trigger)(Scheduler* self, Trigger* trigger, size_t* count);
};

Scheduler* Scheduler_new(Environment* env, EventQueue* event_queue, EventQueue* system_event_queue,
                         ReactionQueue* reaction_queue, interval_t duration, bool keep_alive);

#endif
