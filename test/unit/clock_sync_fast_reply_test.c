// A slave with one neighbor has one incoming clock-sync slot (UcClockSyncGenerator: 1 per neighbor + 2 reserved).
// When it handles the SyncResponse, it sends the DelayRequest, and a fast master (e.g. on a host) can answer with the
// DelayResponse before the handler returns. The DelayResponse must still get a slot, i.e. the handler must free the
// slot of the SyncResponse before it sends.
#include "reactor-uc/reactor-uc.h"
#include "unity.h"

#define NUM_EVENTS 3 // 1 neighbor + NUM_RESERVED_EVENTS (2)
#define SEQ 5

Environment* _lf_environment = NULL; // used by the logging (no timestamps without it)

static ClockSynchronization clock_sync;
static ClockSyncEvent events[NUM_EVENTS];
static bool used[NUM_EVENTS];
static NeighborClock neighbor_clocks[1];

static FederatedEnvironment env;
static Scheduler scheduler;
static NetworkChannel channel;
static FederatedConnectionBundle bundle;
static FederatedConnectionBundle* bundles[1] = {&bundle};

// The system events scheduled by the clock sync, in order, and their message types at the time they were scheduled
// (a slot is reused once its event has been handled).
static SystemEvent scheduled[8];
static int scheduled_type[8];
static int num_scheduled = 0;
static int delay_requests_sent = 0;

static instant_t fake_physical_time(Environment* self) {
  (void)self;
  return MSEC(1);
}

static lf_ret_t fake_schedule_system_event_at(Scheduler* self, SystemEvent* event) {
  (void)self;
  TEST_ASSERT_LESS_THAN(8, num_scheduled);
  scheduled_type[num_scheduled] = ((ClockSyncEvent*)event->super.payload)->msg.which_message;
  scheduled[num_scheduled++] = *event;
  return LF_OK;
}

// The master: answers a DelayRequest at once, from within send_blocking.
static lf_ret_t fake_send_blocking(NetworkChannel* self, const FederateMessage* message) {
  (void)self;
  const ClockSyncMessage* msg = &message->message.clock_sync_msg;
  if (message->which_message == FederateMessage_clock_sync_msg_tag &&
      msg->which_message == ClockSyncMessage_delay_request_tag) {
    delay_requests_sent++;
    ClockSyncMessage reply = {.which_message = ClockSyncMessage_delay_response_tag};
    reply.message.delay_response.sequence_number = msg->message.delay_request.sequence_number;
    reply.message.delay_response.time = MSEC(2);
    clock_sync.handle_message_callback(&clock_sync, &reply, 0);
  }
  return LF_OK;
}

static int count_scheduled(int which_message) {
  int n = 0;
  for (int i = 0; i < num_scheduled; i++) {
    if (scheduled_type[i] == which_message) {
      n++;
    }
  }
  return n;
}

void setUp(void) {
  env.super.get_physical_time = fake_physical_time;
  env.super.scheduler = &scheduler;
  env.net_bundles = bundles;
  env.net_bundles_size = 1;
  scheduler.schedule_system_event_at = fake_schedule_system_event_at;
  channel.send_blocking = fake_send_blocking;
  bundle.net_channel = &channel;
}

void test_fast_delay_response_is_not_dropped(void) {
  ClockSynchronization_ctor(&clock_sync, &env.super, neighbor_clocks, 1, false, sizeof(ClockSyncEvent), events, used,
                            NUM_EVENTS, SEC(1), MSEC(200), 0.7, 0.3);
  TEST_ASSERT_EQUAL(1, count_scheduled(ClockSyncMessage_request_sync_tag)); // the periodic event (reserved slot)

  // The round's SyncResponse arrives and takes the only incoming slot.
  clock_sync.sequence_number = SEQ;
  ClockSyncMessage sync_response = {.which_message = ClockSyncMessage_sync_response_tag};
  sync_response.message.sync_response.sequence_number = SEQ;
  sync_response.message.sync_response.time = MSEC(1);
  clock_sync.handle_message_callback(&clock_sync, &sync_response, 0);
  TEST_ASSERT_EQUAL(1, count_scheduled(ClockSyncMessage_sync_response_tag));

  // Handling it sends the DelayRequest; the master's DelayResponse arrives before the handler returns.
  SystemEvent sync_response_event = scheduled[num_scheduled - 1];
  clock_sync.super.handle(&clock_sync.super, &sync_response_event);
  TEST_ASSERT_EQUAL(1, delay_requests_sent);
  TEST_ASSERT_EQUAL(1, count_scheduled(ClockSyncMessage_delay_response_tag));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_fast_delay_response_is_not_dropped);
  return UNITY_END();
}
