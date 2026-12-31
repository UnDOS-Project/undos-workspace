#include <catch2/catch_test_macros.hpp>

#include "../../../kernel/Components/Executive/src/ipc/message_queue.hpp"

TEST_CASE("IPC message queue is FIFO and signals while non-empty", "[ipc][message-queue]") {
  kernel::KPortMessageQueue queue;
  kernel::KDispatcherHeader header;

  for (uint32_t i = 0; i < kernel::PORT_QUEUE_DEPTH; ++i) {
    kernel::KPortMessagePtr message(new kernel::KPortMessage{});
    message->messageId = i + 1;
    REQUIRE(queue.Push(kstd::move(message), header));
    CHECK(header.signalled);
  }

  kernel::KPortMessagePtr overflow(new kernel::KPortMessage{});
  CHECK_FALSE(queue.Push(kstd::move(overflow), header));
  CHECK(overflow != nullptr);
  CHECK(queue.size() == kernel::PORT_QUEUE_DEPTH);

  for (uint32_t i = 0; i < kernel::PORT_QUEUE_DEPTH; ++i) {
    auto message = queue.Pop(header);
    REQUIRE(message);
    CHECK(message->messageId == i + 1);
    CHECK(header.signalled == (i + 1 < kernel::PORT_QUEUE_DEPTH));
  }
  CHECK(queue.empty());
}