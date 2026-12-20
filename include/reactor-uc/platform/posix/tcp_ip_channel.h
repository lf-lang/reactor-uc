#ifndef REACTOR_UC_TCP_IP_CHANNEL_H
#define REACTOR_UC_TCP_IP_CHANNEL_H
#include <nanopb/pb.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "proto/message.pb.h"
#include "reactor-uc/error.h"
#include "reactor-uc/network_channel.h"
#include "reactor-uc/environment.h"

#define TCP_IP_CHANNEL_EXPECTED_CONNECT_DURATION MSEC(10)
#define TCP_IP_CHANNEL_WORKER_THREAD_MAIN_LOOP_SLEEP MSEC(100)
// The read and the write buffer each hold one delimited message, so this is the largest message the channel can
// send or receive (the length prefix included). Every channel has both buffers and its own receive thread, so on
// a microcontroller with many peers these sizes dominate the RAM per peer; they can be lowered at compile time
// (e.g. to the CoAP channel's COAP_UDP_IP_CHANNEL_MAX_MESSAGE_SIZE).
#ifndef TCP_IP_CHANNEL_BUFFERSIZE
#define TCP_IP_CHANNEL_BUFFERSIZE 1024
#endif
#define TCP_IP_CHANNEL_NUM_RETRIES 255
#ifndef TCP_IP_CHANNEL_RECV_THREAD_STACK_SIZE
#define TCP_IP_CHANNEL_RECV_THREAD_STACK_SIZE 2048
#endif
#ifndef TCP_IP_CHANNEL_RECV_THREAD_STACK_GUARD_SIZE
#define TCP_IP_CHANNEL_RECV_THREAD_STACK_GUARD_SIZE 128
#endif

typedef struct TcpIpChannel TcpIpChannel;
typedef struct FederatedConnectionBundle FederatedConnectionBundle;

struct TcpIpChannel {
  NetworkChannel super;

  int fd;
  int client;
  int send_failed_event_fds[2]; // These file descriptors are used to signal the recv select to stop blocking
  NetworkChannelState state;
  pthread_mutex_t mutex;

  const char* host;
  unsigned short port;
  int protocol_family;

  FederateMessage output;
  unsigned char write_buffer[TCP_IP_CHANNEL_BUFFERSIZE];
  unsigned char read_buffer[TCP_IP_CHANNEL_BUFFERSIZE];
  unsigned int read_index;

  fd_set set;
  bool is_server;
  bool has_warned_about_connection_failure;

  // required for callbacks
  pthread_t worker_thread;
  pthread_attr_t worker_thread_attr;
  // Used as the stack of the receive thread (pthread_attr_setstack). A plain char array is only byte-aligned, but
  // the ABIs require an aligned stack pointer (e.g. 8 bytes on ARM AAPCS, 16 on x86-64); a misaligned stack breaks
  // 64-bit varargs (garbage timestamps and tags in log lines printed from the receive thread on Zephyr).
  char worker_thread_stack[TCP_IP_CHANNEL_RECV_THREAD_STACK_SIZE] __attribute__((aligned(16)));

  FederatedConnectionBundle* federated_connection;
  void (*receive_callback)(FederatedConnectionBundle* conn, const FederateMessage* message);
};

void TcpIpChannel_ctor(TcpIpChannel* self, const char* host, unsigned short port, int protocol_family, bool is_server);

#endif
