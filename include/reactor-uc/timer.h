
#ifndef REACTOR_UC_TIMER_H
#define REACTOR_UC_TIMER_H

#include "reactor-uc/reaction.h"
#include "reactor-uc/reactor.h"
#include "reactor-uc/trigger.h"
typedef struct Timer Timer;

struct Timer {
  Trigger super;
  instant_t offset;
  interval_t period;
  TriggerEffects effects;
  TriggerObservers observers;
#if LF_RUNTIME_EXTENSIONS
  LfGate gate; // Extension gate checked when the timer is armed for the first time. If the gate is closed, the timer
               // will not be armed.
  // Event control sets this when it takes over scheduling the next periodic event.
  bool skip_periodic_rearm;
#endif
} __attribute__((aligned(MEM_ALIGNMENT)));

void Timer_ctor(Timer* self, Reactor* parent, instant_t offset, interval_t period, Reaction** effects,
                size_t effects_size, Reaction** observers, size_t observers_size);

#endif
