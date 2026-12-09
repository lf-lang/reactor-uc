// The start time negotiation waits for the clock synchronization: a federate whose clock is not set yet
// holds its proposal back, and proposes its own time once it is.
#include <string.h>

#include "reactor-uc/clock_synchronization.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/startup_coordinator.h"
#include "unity.h"

#define PAYLOAD_CAPACITY 8
#define RESERVED_EVENTS 4
#define MAX_RECORDED 8

static FederatedEnvironment env;
Environment* _lf_environment = &env.super;

static instant_t now;
static instant_t fake_platform_time(Platform* self) {
  (void)self;
  return now;
}
static instant_t fake_env_time(Environment* self) {
  (void)self;
  return now;
}
static Platform platform = {.get_physical_time = fake_platform_time};

// The scheduler records what the coordinator schedules.
static SystemEvent system_events[MAX_RECORDED];
static size_t num_system_events;
static tag_t start_tag;
static int start_tags_set;

static lf_ret_t fake_schedule_system_event_at(Scheduler* self, SystemEvent* event) {
  (void)self;
  TEST_ASSERT_LESS_THAN(MAX_RECORDED, num_system_events);
  system_events[num_system_events++] = *event;
  return LF_OK;
}
static lf_ret_t fake_schedule_at(Scheduler* self, Event* event) {
  (void)self;
  (void)event;
  return LF_OK;
}
static void fake_set_and_schedule_start_tag(Scheduler* self, instant_t start_time) {
  (void)self;
  start_tag.time = start_time;
  start_tags_set++;
}
static Scheduler scheduler = {.schedule_system_event_at = fake_schedule_system_event_at,
                              .schedule_at = fake_schedule_at,
                              .set_and_schedule_start_tag = fake_set_and_schedule_start_tag};

// The channel records the proposals that are sent.
static instant_t sent_proposals[MAX_RECORDED];
static size_t num_sent_proposals;
static lf_ret_t fake_send_blocking(NetworkChannel* self, const FederateMessage* message) {
  (void)self;
  if (message->which_message == FederateMessage_startup_coordination_tag &&
      message->message.startup_coordination.which_message == StartupCoordination_start_time_proposal_tag) {
    TEST_ASSERT_LESS_THAN(MAX_RECORDED, num_sent_proposals);
    sent_proposals[num_sent_proposals++] = message->message.startup_coordination.message.start_time_proposal.time;
  }
  return LF_OK;
}
static NetworkChannel channel = {.send_blocking = fake_send_blocking};
static FederatedConnectionBundle bundle;
static FederatedConnectionBundle* bundles[1] = {&bundle};

static Reactor main_reactor;
static ClockSynchronization clock_sync;
static StartupCoordinator startup;
static NeighborState neighbor_state[1];
static StartupEvent payloads[PAYLOAD_CAPACITY];
static bool payloads_used[PAYLOAD_CAPACITY];

/** A federate with one neighbor, the handshake done, about to start the negotiation. */
static void setup(bool do_clock_sync, bool is_grandmaster, bool has_initial_sync) {
  memset(&env, 0, sizeof(env));
  memset(&bundle, 0, sizeof(bundle));
  memset(&main_reactor, 0, sizeof(main_reactor));
  memset(&clock_sync, 0, sizeof(clock_sync));
  memset(payloads_used, 0, sizeof(payloads_used));
  num_system_events = 0;
  num_sent_proposals = 0;
  start_tags_set = 0;
  now = SEC(5);

  bundle.net_channel = &channel;
  env.super.platform = &platform;
  env.super.scheduler = &scheduler;
  env.super.get_physical_time = fake_env_time;
  env.super.main = &main_reactor;
  env.net_bundles = bundles;
  env.net_bundles_size = 1;
  env.do_clock_sync = do_clock_sync;
  env.clock_sync = do_clock_sync ? &clock_sync : NULL;
  clock_sync.is_grandmaster = is_grandmaster;
  clock_sync.has_initial_sync = has_initial_sync;

  StartupCoordinator_ctor(&startup, &env.super, neighbor_state, 1, 1, JOIN_IMMEDIATELY, sizeof(StartupEvent), payloads,
                          payloads_used, PAYLOAD_CAPACITY, RESERVED_EVENTS);
  env.startup_coordinator = &startup;
  startup.state = StartupCoordinationState_NEGOTIATING;
}

/** Hand the coordinator a start time proposal: its own event (neighbor -1) or one of the neighbor. */
static void deliver_proposal(int neighbor_index, instant_t time, int step) {
  StartupEvent* payload = NULL;
  TEST_ASSERT_EQUAL(LF_OK, startup.super.payload_pool.allocate(&startup.super.payload_pool, (void**)&payload));
  payload->neighbor_index = neighbor_index;
  payload->msg.which_message = StartupCoordination_start_time_proposal_tag;
  payload->msg.message.start_time_proposal.time = time;
  payload->msg.message.start_time_proposal.step = step;
  SystemEvent event = SYSTEM_EVENT_INIT(((tag_t){.time = now}), &startup.super, payload);
  startup.super.handle(&startup.super, &event);
}

static size_t payloads_in_use(void) {
  size_t count = 0;
  for (size_t i = 0; i < PAYLOAD_CAPACITY; i++) {
    count += payloads_used[i] ? 1 : 0;
  }
  return count;
}

void test_unsynchronized_federate_holds_its_proposal_back(void) {
  setup(true, false, false);

  deliver_proposal(-1, 0, 0);
  TEST_ASSERT_EQUAL_UINT(0, num_sent_proposals);
  TEST_ASSERT_EQUAL_UINT(0, startup.start_time_proposal_step);
  TEST_ASSERT_EQUAL(StartupCoordinationState_NEGOTIATING, startup.state);

  // It looks again in 100 ms.
  TEST_ASSERT_EQUAL_UINT(1, num_system_events);
  TEST_ASSERT_EQUAL_INT64(now + MSEC(100), system_events[0].super.tag.time);
  StartupEvent* retry = (StartupEvent*)system_events[0].super.payload;
  TEST_ASSERT_EQUAL(-1, retry->neighbor_index);
  TEST_ASSERT_EQUAL(StartupCoordination_start_time_proposal_tag, retry->msg.which_message);
  // Only the event for that is held; the one just handled has been freed.
  TEST_ASSERT_EQUAL_UINT(1, payloads_in_use());
}

void test_federation_does_not_start_while_a_federate_waits_for_its_clock(void) {
  setup(true, false, false);

  // The grandmaster's proposal arrives. Ours is still missing, so nothing starts.
  deliver_proposal(0, SEC(5) + MSEC(100), 1);
  deliver_proposal(-1, 0, 0);
  TEST_ASSERT_EQUAL_INT(0, start_tags_set);
  TEST_ASSERT_EQUAL(StartupCoordinationState_NEGOTIATING, startup.state);
}

void test_start_time_is_that_of_the_federate_ready_last(void) {
  setup(true, false, false);
  const instant_t grandmaster_proposal = SEC(5) + MSEC(100);
  deliver_proposal(0, grandmaster_proposal, 1);
  deliver_proposal(-1, 0, 0);

  // Twenty seconds later the clock is synchronized.
  now += SEC(20);
  clock_sync.has_initial_sync = true;
  deliver_proposal(-1, 0, 0);

  TEST_ASSERT_EQUAL_UINT(1, num_sent_proposals);
  TEST_ASSERT_EQUAL_INT64(now + MSEC(100), sent_proposals[0]);
  // With one neighbor and a longest path of 1 the negotiation is complete now.
  TEST_ASSERT_EQUAL(StartupCoordinationState_RUNNING, startup.state);
  TEST_ASSERT_EQUAL_INT(1, start_tags_set);
  TEST_ASSERT_EQUAL_INT64(now + MSEC(100), start_tag.time);
  TEST_ASSERT_GREATER_THAN_INT64(grandmaster_proposal, start_tag.time);
}

void test_grandmaster_proposes_at_once(void) {
  setup(true, true, true);
  deliver_proposal(-1, 0, 0);
  TEST_ASSERT_EQUAL_UINT(1, num_sent_proposals);
  TEST_ASSERT_EQUAL_INT64(now + MSEC(100), sent_proposals[0]);
  TEST_ASSERT_EQUAL_UINT(0, num_system_events);
}

void test_without_clock_synchronization_nothing_waits(void) {
  setup(false, false, false);
  deliver_proposal(-1, 0, 0);
  TEST_ASSERT_EQUAL_UINT(1, num_sent_proposals);
  TEST_ASSERT_EQUAL_INT64(now + MSEC(100), sent_proposals[0]);
  TEST_ASSERT_EQUAL_UINT(0, num_system_events);
}

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_unsynchronized_federate_holds_its_proposal_back);
  RUN_TEST(test_federation_does_not_start_while_a_federate_waits_for_its_clock);
  RUN_TEST(test_start_time_is_that_of_the_federate_ready_last);
  RUN_TEST(test_grandmaster_proposes_at_once);
  RUN_TEST(test_without_clock_synchronization_nothing_waits);
  return UNITY_END();
}
