// The receive path of the TCP channel when a message arrives in pieces: a peer (a plain socket here) sends the first
// part of a message, pauses, and then sends the rest together with a burst of further messages. The channel's
// receive thread reads the first part, finds no complete message and calls recv again, which blocks until the burst
// arrives. That second recv must not write past the end of the read buffer, and every message must arrive intact.
#include "reactor-uc/platform/posix/tcp_ip_channel.h"
#include "reactor-uc/reactor-uc.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/serialization.h"
#include "reactor-uc/startup_coordinator.h"
#include "unity.h"
#include "test_util.h"
#include <arpa/inet.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#define HOST "127.0.0.1"
#define PORT 9002
// More than a read buffer full, so the second recv can return a whole buffer's worth of bytes.
#define NUM_MESSAGES 200
#define PAYLOAD_SIZE 16

Reactor parent;
FederatedEnvironment env;
Environment* _lf_environment = &env.super;
FederatedConnectionBundle server_bundle;
FederatedConnectionBundle* net_bundles[] = {&server_bundle};
StartupCoordinator startup_coordinator;
ShutdownCoordinator shutdown_coordinator;

TcpIpChannel _server_tcp_channel;
NetworkChannel* server_channel = &_server_tcp_channel.super;

static atomic_int received = 0;
static atomic_int out_of_order = 0;

void setUp(void) {
  FederatedEnvironment_ctor(&env, NULL, NULL, false, net_bundles, 1, &startup_coordinator, &shutdown_coordinator, NULL);
  TcpIpChannel_ctor(&_server_tcp_channel, HOST, PORT, AF_INET, true);
  FederatedConnectionBundle_ctor(&server_bundle, &parent, server_channel, NULL, NULL, 0, NULL, NULL, 0, 0);
}

void tearDown(void) { server_channel->free(server_channel); }

static void make_message(FederateMessage* msg, int i) {
  memset(msg, 0, sizeof(*msg));
  msg->which_message = FederateMessage_tagged_message_tag;
  TaggedMessage* tagged = &msg->message.tagged_message;
  tagged->conn_id = i;
  snprintf((char*)tagged->payload.bytes, PAYLOAD_SIZE, "message %05d", i);
  tagged->payload.size = PAYLOAD_SIZE;
}

static void receive_callback(FederatedConnectionBundle* self, const FederateMessage* msg) {
  (void)self;
  FederateMessage expected;
  int i = atomic_load(&received);
  make_message(&expected, i);
  const TaggedMessage* tagged = &msg->message.tagged_message;
  if (msg->which_message != FederateMessage_tagged_message_tag || tagged->conn_id != i ||
      tagged->payload.size != PAYLOAD_SIZE ||
      memcmp(tagged->payload.bytes, expected.message.tagged_message.payload.bytes, PAYLOAD_SIZE) != 0) {
    atomic_fetch_add(&out_of_order, 1);
  }
  atomic_fetch_add(&received, 1);
}

static void send_all(int fd, const unsigned char* buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = send(fd, buf + sent, len - sent, 0);
    TEST_ASSERT_TRUE(n > 0);
    sent += (size_t)n;
  }
}

void test_message_split_across_recv_calls(void) {
  // All messages, serialized back to back as the channel's send_blocking would send them.
  static unsigned char stream[NUM_MESSAGES * 64];
  size_t len = 0;
  int first_len = 0;
  for (int i = 0; i < NUM_MESSAGES; i++) {
    FederateMessage msg;
    make_message(&msg, i);
    int n = serialize_to_protobuf(&msg, stream + len, sizeof(stream) - len);
    TEST_ASSERT_TRUE(n > 0);
    if (i == 0) {
      first_len = n;
    }
    len += (size_t)n;
  }
  TEST_ASSERT_TRUE(len > TCP_IP_CHANNEL_BUFFERSIZE + (size_t)first_len);

  server_channel->register_receive_callback(server_channel, receive_callback, NULL);
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  TEST_ASSERT_TRUE(fd >= 0);
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(PORT)};
  inet_pton(AF_INET, HOST, &addr.sin_addr);
  int tries = 50;
  while (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 && --tries > 0) {
    usleep(100000);
  }
  TEST_ASSERT_TRUE(tries > 0);
  while (!server_channel->is_connected(server_channel)) {
    usleep(10000);
  }

  // The first part of the first message: the receiver reads it, cannot decode it and calls recv again.
  size_t head = (size_t)first_len / 2;
  send_all(fd, stream, head);
  usleep(200000);
  // The rest and the burst: the blocked recv returns as many bytes as it asked for.
  send_all(fd, stream + head, len - head);

  for (int i = 0; i < 300 && atomic_load(&received) < NUM_MESSAGES; i++) {
    usleep(10000);
  }
  close(fd);

  TEST_ASSERT_EQUAL_INT(0, atomic_load(&out_of_order));
  TEST_ASSERT_EQUAL_INT(NUM_MESSAGES, atomic_load(&received));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_message_split_across_recv_calls);
  return UNITY_END();
}
