#ifndef REACTOR_UC_FEDERATED_H
#define REACTOR_UC_FEDERATED_H

#include "reactor-uc/connection.h"
#include "reactor-uc/network_channel.h"
#include "reactor-uc/reactor.h"

typedef struct FederatedConnectionBundle FederatedConnectionBundle;
typedef struct FederatedOutputConnection FederatedOutputConnection;
typedef struct FederatedInputConnection FederatedInputConnection;
typedef struct FederatedFlushReactor FederatedFlushReactor;
typedef struct NetworkChannel NetworkChannel;

/**
 * @brief A function type for serializers that takes port values and serializes them into a message buffer.
 *
 * The default implementation is a raw memcpy, but this can be overridden with a custom implementation,
 * or with protobufs.
 *
 * @param user_struct A pointer to the port value to serialize
 * @param user_struct_size The size of the port value to serialize
 * @param msg_buffer A pointer to the buffer to write the serialized message to
 * @return The size of the serialized message
 */
typedef int (*serialize_hook)(const void* user_struct, size_t user_struct_size, unsigned char* msg_buffer);

/**
 * @brief A function type for deserializers that takes a message buffer and deserializes them to a port value.
 *
 * The default implementation is a raw memcpy, but this can be overridden with a custom implementation,
 * or with protobufs.
 *
 * The message comes from the network, so its size must not be trusted: a deserializer must never write more
 * than user_struct_size bytes into user_struct.
 *
 * @param user_struct A pointer to the port value into which the message should be deserialized. NULL for ports of
 * type void.
 * @param user_struct_size The size of the port value (0 for ports of type void)
 * @param msg_buffer A pointer to the buffer with the serialized message
 * @param msg_size The size of the serialized message
 * @return Whether the deserialization was successful
 */
typedef lf_ret_t (*deserialize_hook)(void* user_struct, size_t user_struct_size, const unsigned char* msg_buffer,
                                     size_t msg_size);

/**
 * @brief A FederatedConnectionBundle is a collection of input and output connections to a single other federate.
 *
 * These connections are all multiplexed onto a single NetworkChannel. The bundle also contains the pointers to
 * the serializers and deserializers for each connection.
 */
struct FederatedConnectionBundle {
  Reactor* parent;             // Pointer to the federate
  NetworkChannel* net_channel; // Pointer to the network super doing the actual I/O
  // Pointer to an array of input connections which should live in the derived struct.
  FederatedInputConnection** inputs;
  deserialize_hook* deserialize_hooks;
  size_t inputs_size;

  // Pointer to an array of output connections which should live in the derived struct.
  FederateMessage send_msg;
  FederatedOutputConnection** outputs;
  serialize_hook* serialize_hooks;
  size_t outputs_size;
  bool server;  // Does this federate work as server or client
  size_t index; // Index of this FederatedConnectionBundle in the Environment's net_bundles array
};

void FederatedConnectionBundle_ctor(FederatedConnectionBundle* self, Reactor* parent, NetworkChannel* net_channel,
                                    FederatedInputConnection** inputs, deserialize_hook* deserialize_hooks,
                                    size_t inputs_size, FederatedOutputConnection** outputs,
                                    serialize_hook* serialize_hooks, size_t outputs_size, size_t index);
/**
 * @brief This reactor is part of the FederatedOutputConnection and has the purpose of flushing and sending
 * the value transmitted by the last downstream port/reaction.
 */
struct FederatedFlushReactor {
  Reactor super;
  Port input_port;
  Reaction flush_reaction;
  Trigger* flush_triggers;
  Reaction* reaction_array;
};

/**
 * @brief Instantiates the FederatedFlushReactor object by initializing the reaction, input port, and reactor.
 */
void FederatedFlushReactor_ctor(FederatedFlushReactor* self, Reactor* parent, void* payload_buf, size_t payload_size,
                                FederatedOutputConnection* connection);

/**
 * @brief A single output connection from this federate to another federate.
 *
 * This connection has a single upstream output port in the current federate, but might be connected to multiple
 * input ports in the downstream federate. But all input ports must be in the same federate.
 *
 */
struct FederatedOutputConnection {
  Connection super; // Inherits from Connection, it wastes some memory but makes for a nicer architecture.
  FederatedConnectionBundle* bundle; // A pointer to the super it is within
  int conn_id;
  FederatedFlushReactor flush_reactor;
};

void FederatedConnectionBundle_validate(FederatedConnectionBundle* bundle);

void FederatedOutputConnection_ctor(FederatedOutputConnection* self, Reactor* parent, FederatedConnectionBundle* bundle,
                                    int conn_id, void* payload_buf, size_t payload_size);

/**
 * @brief A single input connection coming from another federate.
 *
 * This connection has a single upstream output port in the other federate, but might be connected to multiple input
 * ports in the current federate.
 *
 */
struct FederatedInputConnection {
  Connection super;
  MUTEX_T mutex;
  interval_t delay;     // The amount of delay on this connection
  ConnectionType type;  // Whether this is a logical or physical connection
  tag_t last_known_tag; // The latest tag this input is known at.
  // The largest tag at which a message of this connection was scheduled (on time or late).
  // An input port can be set only once per tag, so every message of this connection must get its own tag:
  // a late message (its tag is in the past) is moved to the current tag plus one microstep, which can be the
  // tag of an on-time message of this connection that is already queued or still to come. Every message is
  // therefore scheduled after this tag, which also keeps the messages of the connection in order.
  tag_t last_scheduled_tag;
  instant_t max_wait; // The maximum time we are willing to wait for this input to become known at any given tag.
  EventPayloadPool payload_pool;
  int conn_id;
  /**
   * @brief Schedule a received message on this input connection
   *
   * This is called by the network channel when a message is received.
   */
  void (*schedule)(FederatedInputConnection* self, TaggedMessage* msg);
};

void FederatedInputConnection_ctor(FederatedInputConnection* self, Reactor* parent, interval_t delay, bool is_physical,
                                   interval_t max_wait, Port** downstreams, size_t downstreams_size, void* payload_buf,
                                   bool* payload_used_buf, size_t payload_size, size_t payload_buf_capacity);

#endif
