#include "reactor-uc/platform/posix/tcp_ip_channel.h"
#include "reactor-uc/reactor-uc.h"
#include "reactor-uc/environments/federated_environment.h"
#include "reactor-uc/startup_coordinator.h"
#include "unity.h"
#include "test_util.h"
#include <inttypes.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <sys/resource.h>
#include <fcntl.h>

#define MESSAGE_CONTENT "Hello World1234"
#define MESSAGE_CONNECTION_ID 42
#define HOST "127.0.0.1"
#define PORT 9000

Reactor parent;
FederatedEnvironment env;
Environment* _lf_environment = &env.super;
FederatedConnectionBundle server_bundle;
FederatedConnectionBundle client_bundle;
FederatedConnectionBundle* net_bundles[] = {&server_bundle, &client_bundle};
StartupCoordinator startup_coordinator;
ShutdownCoordinator shutdown_coordinator;

TcpIpChannel _server_tcp_channel;
TcpIpChannel _client_tcp_channel;
NetworkChannel* server_channel = &_server_tcp_channel.super;
NetworkChannel* client_channel = &_client_tcp_channel.super;

bool server_callback_called = false;
bool client_callback_called = false;

void setUp(void) {
  /* init environment */
  FederatedEnvironment_ctor(&env, NULL, NULL, false, net_bundles, 2, &startup_coordinator, &shutdown_coordinator, NULL);

  /* init server */
  TcpIpChannel_ctor(&_server_tcp_channel, HOST, PORT, AF_INET, true);

  /* init client */
  TcpIpChannel_ctor(&_client_tcp_channel, HOST, PORT, AF_INET, false);

  /* init bundles */
  FederatedConnectionBundle_ctor(&server_bundle, &parent, server_channel, NULL, NULL, 0, NULL, NULL, 0, 0);
  FederatedConnectionBundle_ctor(&client_bundle, &parent, client_channel, NULL, NULL, 0, NULL, NULL, 0, 0);
}

void tearDown(void) {
  server_channel->free(server_channel);
  client_channel->free(client_channel);
}

/* TESTS */
void test_open_connection_non_blocking(void) {
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  sleep(1);

  TEST_ASSERT_TRUE(server_channel->is_connected(server_channel));
  TEST_ASSERT_TRUE(client_channel->is_connected(client_channel));
}

void server_callback_handler(FederatedConnectionBundle* self, const FederateMessage* _msg) {
  (void)self;
  const TaggedMessage* msg = &_msg->message.tagged_message;
  printf("\nServer: Received message with connection number %i and content %s\n", msg->conn_id,
         (char*)msg->payload.bytes);
  TEST_ASSERT_EQUAL_STRING(MESSAGE_CONTENT, (char*)msg->payload.bytes);
  TEST_ASSERT_EQUAL(MESSAGE_CONNECTION_ID, msg->conn_id);

  server_callback_called = true;
}

void test_client_send_and_server_recv(void) {
  // open connection
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  // wait for connection to be established
  while (!server_channel->is_connected(server_channel) || !client_channel->is_connected(client_channel)) {
    sleep(1);
  }

  // register receive callback for handling incoming messages
  server_channel->register_receive_callback(server_channel, server_callback_handler, NULL);

  /* create message */
  FederateMessage msg;
  msg.which_message = FederateMessage_tagged_message_tag;

  TaggedMessage* port_message = &msg.message.tagged_message;
  port_message->conn_id = MESSAGE_CONNECTION_ID;
  const char* message = MESSAGE_CONTENT;
  memcpy(port_message->payload.bytes, message, sizeof(MESSAGE_CONTENT)); // NOLINT
  port_message->payload.size = sizeof(MESSAGE_CONTENT);

  /* send message */
  TEST_ASSERT_OK(client_channel->send_blocking(client_channel, &msg));

  /* wait for the callback */
  sleep(1);

  /* check if the callback was called */
  TEST_ASSERT_TRUE(server_callback_called);
}

void client_callback_handler(FederatedConnectionBundle* self, const FederateMessage* _msg) {
  (void)self;
  const TaggedMessage* msg = &_msg->message.tagged_message;
  printf("\nClient: Received message with connection number %i and content %s\n", msg->conn_id,
         (char*)msg->payload.bytes);
  TEST_ASSERT_EQUAL_STRING(MESSAGE_CONTENT, (char*)msg->payload.bytes);
  TEST_ASSERT_EQUAL(MESSAGE_CONNECTION_ID, msg->conn_id);

  client_callback_called = true;
}

void test_server_send_and_client_recv(void) {
  // open connection
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  // wait for connection to be established
  while (!server_channel->is_connected(server_channel) || !client_channel->is_connected(client_channel)) {
    sleep(1);
  }

  // register receive callback for handling incoming messages
  client_channel->register_receive_callback(client_channel, client_callback_handler, NULL);

  /* create message */
  FederateMessage msg;
  msg.which_message = FederateMessage_tagged_message_tag;

  TaggedMessage* port_message = &msg.message.tagged_message;
  port_message->conn_id = MESSAGE_CONNECTION_ID;
  const char* message = MESSAGE_CONTENT;
  memcpy(port_message->payload.bytes, message, sizeof(MESSAGE_CONTENT)); // NOLINT
  port_message->payload.size = sizeof(MESSAGE_CONTENT);

  /* send message */
  TEST_ASSERT_OK(server_channel->send_blocking(server_channel, &msg));

  /* wait for the callback */
  sleep(1);

  /* check if the callback was called */
  TEST_ASSERT_TRUE(client_callback_called);
}

void test_socket_reset(void) {
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  sleep(1);

  TEST_ASSERT_TRUE(server_channel->is_connected(server_channel));
  TEST_ASSERT_TRUE(client_channel->is_connected(client_channel));

  // reset the client socket
  ssize_t bytes_written = write(_client_tcp_channel.send_failed_event_fds[1], "X", 1);
  if (bytes_written == -1) {
    LF_ERR(NET, "Failed informing worker thread, that send_blocking failed errno=%d", errno);
  } else {
    LF_INFO(NET, "Successfully informed worker thread!");
  }

  sleep(1);

  // client and server should both have recovered now
  TEST_ASSERT_TRUE(server_channel->is_connected(server_channel));
  TEST_ASSERT_TRUE(client_channel->is_connected(client_channel));
}

static int min_int(int a, int b) { return a < b ? a : b; }

static bool is_invalid_or_open(int fd) { return fd == -1 || fcntl(fd, F_GETFD) != -1; }

void test_socket_reset_recovers_from_failed_socket(void) {
  // Only the client is opened: its connects are refused, so its worker thread resets the socket every
  // TCP_IP_CHANNEL_EXPECTED_CONNECT_DURATION. The server is opened only after the limit is restored, so this test
  // checks only the client's reset (the server's accept() is tested by test_server_recovers_from_failed_accept).
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  usleep(100000);

  TEST_ASSERT_FALSE(client_channel->is_connected(client_channel));

  // Make the client's next socket() fail with EMFILE: a new descriptor gets the lowest free number, which after the
  // reset has closed the client's socket and socketpair is the smallest of these and of the currently lowest free
  // number. Lowering the soft limit to that number fails every new descriptor, existing ones stay usable.
  struct rlimit old_limit;
  TEST_ASSERT_EQUAL(0, getrlimit(RLIMIT_NOFILE, &old_limit));
  int lowest_free = dup(STDIN_FILENO);
  TEST_ASSERT_TRUE(lowest_free >= 0);
  close(lowest_free);
  int limit =
      min_int(lowest_free, min_int(_client_tcp_channel.fd, min_int(_client_tcp_channel.send_failed_event_fds[0],
                                                                   _client_tcp_channel.send_failed_event_fds[1])));
  struct rlimit low_limit = {.rlim_cur = (rlim_t)limit, .rlim_max = old_limit.rlim_max};
  TEST_ASSERT_EQUAL(0, setrlimit(RLIMIT_NOFILE, &low_limit));

  // Several resets fail meanwhile.
  usleep(200000);

  // Each descriptor of the client must be invalid (-1) or open, never a number that the reset closed.
  TEST_ASSERT_TRUE(is_invalid_or_open(_client_tcp_channel.fd));
  TEST_ASSERT_TRUE(is_invalid_or_open(_client_tcp_channel.send_failed_event_fds[0]));
  TEST_ASSERT_TRUE(is_invalid_or_open(_client_tcp_channel.send_failed_event_fds[1]));

  // Once descriptors are available again, the client's next reset must succeed and the channel must connect.
  TEST_ASSERT_EQUAL(0, setrlimit(RLIMIT_NOFILE, &old_limit));
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));

  sleep(1);

  TEST_ASSERT_TRUE(server_channel->is_connected(server_channel));
  TEST_ASSERT_TRUE(client_channel->is_connected(client_channel));
}

void test_server_recovers_from_failed_accept(void) {
  // Lower the soft limit to the lowest free number and fill any free numbers below it, so that every new descriptor
  // fails with EMFILE. The server and client sockets already exist.
  struct rlimit old_limit;
  TEST_ASSERT_EQUAL(0, getrlimit(RLIMIT_NOFILE, &old_limit));
  int lowest_free = dup(STDIN_FILENO);
  TEST_ASSERT_TRUE(lowest_free >= 0);
  close(lowest_free);
  struct rlimit low_limit = {.rlim_cur = (rlim_t)lowest_free, .rlim_max = old_limit.rlim_max};
  TEST_ASSERT_EQUAL(0, setrlimit(RLIMIT_NOFILE, &low_limit));
  int fillers[64];
  int num_fillers = 0;
  while (num_fillers < 64 && (fillers[num_fillers] = dup(STDIN_FILENO)) >= 0) {
    num_fillers++;
  }

  // The server binds and calls accept(), which fails with EMFILE (Linux allocates the new descriptor before it waits
  // for a connection). The server must retry instead of ending the program.
  TEST_ASSERT_OK(server_channel->open_connection(server_channel));

  usleep(200000);

  TEST_ASSERT_FALSE(server_channel->is_connected(server_channel));

  // Once descriptors are available again, the server must accept the client.
  for (int i = 0; i < num_fillers; i++) {
    close(fillers[i]);
  }
  TEST_ASSERT_EQUAL(0, setrlimit(RLIMIT_NOFILE, &old_limit));
  TEST_ASSERT_OK(client_channel->open_connection(client_channel));

  sleep(1);

  TEST_ASSERT_TRUE(server_channel->is_connected(server_channel));
  TEST_ASSERT_TRUE(client_channel->is_connected(client_channel));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_open_connection_non_blocking);
  RUN_TEST(test_client_send_and_server_recv);
  RUN_TEST(test_server_send_and_client_recv);
  RUN_TEST(test_socket_reset);
  RUN_TEST(test_socket_reset_recovers_from_failed_socket);
  RUN_TEST(test_server_recovers_from_failed_accept);
  return UNITY_END();
}
