#include "unity.h"
#include "action_lib.h"

LF_DEFINE_REACTION_BODY(ActionLib, reaction) {
  LF_SCOPE_SELF(ActionLib);
  LF_SCOPE_ENV();
  LF_SCOPE_ACTION(ActionLib, act);
  if (self->cnt == 0) {
    lf_schedule(act, 0, 41);
    lf_schedule(act, 0, 42);
    lf_schedule(act, 0, 43);
  } else {
    TEST_ASSERT_EQUAL(0, env->get_elapsed_logical_time(env));
    TEST_ASSERT_EQUAL(self->cnt, env->scheduler->current_tag(env->scheduler).microstep);
    TEST_ASSERT_EQUAL(40 + self->cnt, act->value);
  }
  self->cnt++;
}

LF_DEFINE_REACTION_BODY(ActionLib, r_shutdown) {
  LF_SCOPE_SELF(ActionLib);
  TEST_ASSERT_EQUAL(4, self->cnt);
}

void test_run() { lf_start(); }
int main() {
  UNITY_BEGIN();
  RUN_TEST(test_run);
  return UNITY_END();
}
