#include <catch2/catch_test_macros.hpp>

#include "ob_test_support.hpp"

#include <kernel/ipc.hpp>

#include "../../../kernel/Components/Executive/src/ipc/message_queue.hpp"
#include "../../../kernel/Components/Executive/src/wait.hpp"

namespace {
template<typename T>
T TakeExpected(kstd::expected<T, kstd::error_code> result) {
  REQUIRE(result.has_value());
  return kstd::move(*result);
}

struct PortPair {
  kernel::KObjectPtr<kernel::KPort> port;
  kernel::KObjectPtr<kernel::KPortConnection> client;
  kernel::KObjectPtr<kernel::KPortConnection> server;
  kernel::KPortConnectionShared shared;

  PortPair() {
    EnsureObjectManagerInitialized();
    port = TakeExpected(kernel::CreateAnonymousKObject<kernel::KPort>());
    server = TakeExpected(kernel::CreateAnonymousKObject<kernel::KPortConnection>());
    client = TakeExpected(kernel::CreateAnonymousKObject<kernel::KPortConnection>());
    client->end = kernel::KPortConnection::End::Client;
    server->end = kernel::KPortConnection::End::Server;
    client->port = port;
    server->port = port;
    client->peer = server.get();
    server->peer = client.get();
    client->shared = &shared;
    server->shared = &shared;
    shared.state = kernel::PortConnectionState::Connected;
    shared.clientEnd = client.get();
  }

  ~PortPair() {
    client->peer = nullptr;
    server->peer = nullptr;
    client->shared = nullptr;
    server->shared = nullptr;
  }
};

kernel::KPortMessagePtr message(kernel::PortMessageType type, uint32_t messageId = 0) {
  auto result = kernel::KPortMessagePtr(new kernel::KPortMessage{});
  result->type = type;
  result->messageId = messageId;
  return result;
}
} // namespace

TEST_CASE("port datagrams do not become replyable requests", "[ipc][port]") {
  PortPair pair;
  REQUIRE_FALSE(KE_PORT_Send(*pair.client, message(kernel::PortMessageType::Datagram)));
  auto datagram = KE_PORT_Receive(*pair.port, kstd::chrono::milliseconds(0));
  REQUIRE(datagram);
  CHECK((*datagram)->type == kernel::PortMessageType::Datagram);
  const uint32_t datagramId = (*datagram)->messageId;
  CHECK(KE_PORT_Reply(*pair.server, datagramId, message(kernel::PortMessageType::Reply)) ==
        kernel::KernelError::NotFound);

  kernel::PendingCall pending;
  pending.messageId = datagramId + 1;
  pair.client->pending = &pending;
  auto request = message(kernel::PortMessageType::Request, pending.messageId);
  request->from = pair.server;
  bool queued = false;
  {
    const uintptr_t state = kernel::wait::lock().lock_irqsave();
    queued = pair.port->queue.Push(kstd::move(request), pair.port->header);
    kernel::wait::lock().unlock_irqrestore(state);
  }
  REQUIRE(queued);

  auto received = KE_PORT_Receive(*pair.port, kstd::chrono::milliseconds(0));
  REQUIRE(received);
  CHECK((*received)->type == kernel::PortMessageType::Request);
  CHECK(pair.server->openRequestCount == 1);

  REQUIRE_FALSE(KE_PORT_Reply(*pair.server, pending.messageId,
                              message(kernel::PortMessageType::Reply)));
  CHECK(pending.reply != nullptr);
  CHECK(pair.client->queue.empty());
  CHECK(pair.server->openRequestCount == 0);
  pair.client->pending = nullptr;
}

TEST_CASE("port calls and sends fail when the connection is not connected", "[ipc][port]") {
  PortPair pair;
  pair.shared.state = kernel::PortConnectionState::Pending;
  CHECK(KE_PORT_Send(*pair.client, message(kernel::PortMessageType::Datagram)) ==
        kernel::KernelError::DeviceNotReady);
  auto request = message(kernel::PortMessageType::Request);
  CHECK(KE_PORT_Call(*pair.client, kstd::move(request), kstd::chrono::milliseconds(0)).error() ==
        kernel::KernelError::DeviceNotReady);
}

TEST_CASE("server rundown unlinks a connection closed by either peer", "[ipc][port]") {
  PortPair pair;
  pair.port->connections = pair.server.get();

  SECTION("the client closes first") {
    pair.client->OnLastHandleClosed();
    REQUIRE(pair.port->connections == pair.server.get());
    auto notice = KE_PORT_Receive(*pair.port, kstd::chrono::milliseconds(0));
    REQUIRE(notice);
    REQUIRE((*notice)->type == kernel::PortMessageType::ConnectionClosed);
    REQUIRE((*notice)->from.get() == pair.server.get());
    pair.server->OnLastHandleClosed();
    CHECK(pair.port->connections == nullptr);
  }

  SECTION("the server closes first") {
    pair.server->OnLastHandleClosed();
    CHECK(pair.port->connections == nullptr);
    pair.client->OnLastHandleClosed();
    CHECK(pair.port->connections == nullptr);
  }

  SECTION("the closed server is not the first connection") {
    auto other = TakeExpected(kernel::CreateAnonymousKObject<kernel::KPortConnection>());
    other->end = kernel::KPortConnection::End::Server;
    other->port = pair.port;
    other->nextPort = pair.server.get();
    pair.port->connections = other.get();
    pair.client->OnLastHandleClosed();
    pair.server->OnLastHandleClosed();
    CHECK(pair.port->connections == other.get());
    CHECK(other->nextPort == nullptr);
    other->OnLastHandleClosed();
    CHECK(pair.port->connections == nullptr);
  }
}