#include <catch2/catch_test_macros.hpp>

#include "../../../kernel/Components/Executive/src/ipc/handle_transfer.hpp"
#include "ob_test_support.hpp"

#include <kernel/kobject/KEventObject.hpp>

#include <new>

namespace {
size_t limitedAllocations = 0;
size_t allocationLimit = 0;

void *allocate_limited(size_t size) noexcept {
  if (limitedAllocations++ >= allocationLimit) return nullptr;
  return ::operator new(size, std::nothrow);
}

template<typename T>
T TakeExpected(kstd::expected<T, kstd::error_code> result) {
  REQUIRE(result.has_value());
  return kstd::move(*result);
}
} // namespace

TEST_CASE("IPC handle transfer captures and narrows access", "[ipc][handle-transfer]") {
  EnsureObjectManagerInitialized();
  auto event = TakeExpected(kernel::CreateAnonymousKObject<kernel::KEventObject>());
  kernel::ProcessHandleTable sender, receiver;
  const auto source = TakeExpected(sender.Allocate(
      kernel::KObjectPtr<kernel::KObject>(event.get()),
      kernel::ProcessHandleTable::HandleAccess::Read |
          kernel::ProcessHandleTable::HandleAccess::Write |
          kernel::ProcessHandleTable::HandleAccess::Duplicate,
      kernel::ProcessHandleTable::HandleFlags::None));
  const uint32_t sourceHandles[] = {static_cast<uint32_t>(source)};
  const kernel::ProcessHandleTable::HandleAccess requested[] = {
      kernel::ProcessHandleTable::HandleAccess::Read};
  kernel::KPortMessage message;

  REQUIRE_FALSE(kernel::ipc::capture_handles(sender, message, sourceHandles, requested, 1));
  CHECK(message.handleCount == 1);
  CHECK(message.handles[0].object.get() == event.get());
  CHECK(message.handles[0].access == kernel::ProcessHandleTable::HandleAccess::Read);

  kernel::KHandle connectionHandle{};
  kernel::KHandle transferredHandles[1]{};
  const kernel::ObjectType expectedTypes[] = {kernel::TYPE_EVENT};
  REQUIRE_FALSE(kernel::ipc::bind_message_handles(
      receiver, message, {}, connectionHandle, transferredHandles, expectedTypes));
  const auto received = receiver.Lookup(transferredHandles[0]);
  REQUIRE(received);
  CHECK(received->object.get() == event.get());
  CHECK(received->access == kernel::ProcessHandleTable::HandleAccess::Read);
}

TEST_CASE("DuplicateHandle preserves object identity and narrows access", "[ipc][handle-transfer]") {
  EnsureObjectManagerInitialized();
  auto event = TakeExpected(kernel::CreateAnonymousKObject<kernel::KEventObject>());
  kernel::ProcessHandleTable source, target;
  const auto original = TakeExpected(source.Allocate(
      kernel::KObjectPtr<kernel::KObject>(event.get()),
      kernel::ProcessHandleTable::HandleAccess::Read |
          kernel::ProcessHandleTable::HandleAccess::Duplicate,
      kernel::ProcessHandleTable::HandleFlags::None));

  const auto duplicate = kernel::ipc::duplicate_handle(
      source, original, target, kernel::ProcessHandleTable::HandleAccess::Read);
  REQUIRE(duplicate);
  const auto received = target.Lookup(*duplicate);
  REQUIRE(received);
  CHECK(received->object.get() == event.get());
  CHECK(received->access == kernel::ProcessHandleTable::HandleAccess::Read);
  CHECK(kernel::ipc::duplicate_handle(
            source, original, target, kernel::ProcessHandleTable::HandleAccess::Write).error() ==
        kernel::KernelError::AccessDenied);
}

TEST_CASE("IPC receive handle binding cancels all reservations when full", "[ipc][handle-transfer]") {
  EnsureObjectManagerInitialized();
  auto event = TakeExpected(kernel::CreateAnonymousKObject<kernel::KEventObject>());
  kernel::KPortMessage message;
  message.handleCount = 2;
  for (auto &handle : message.handles) {
    handle.object = kernel::KObjectPtr<kernel::KObject>(event.get());
    handle.access = kernel::ProcessHandleTable::HandleAccess::Read;
  }

  limitedAllocations = 0;
  allocationLimit = 2;
  kernel::ProcessHandleTable receiver(allocate_limited, allocate_limited);
  kernel::KHandle connectionHandle{};
  kernel::KHandle transferredHandles[2]{};
  CHECK(kernel::ipc::bind_message_handles(
            receiver, message, {}, connectionHandle, transferredHandles) ==
        kernel::KernelError::ResourceLimitExceeded);
  CHECK(receiver.Empty());
  CHECK(limitedAllocations == 3);
  allocationLimit = SIZE_MAX;
}

TEST_CASE("IPC receive checks expected object types before binding", "[ipc][handle-transfer]") {
  EnsureObjectManagerInitialized();
  auto event = TakeExpected(kernel::CreateAnonymousKObject<kernel::KEventObject>());
  kernel::KPortMessage message;
  message.handleCount = 1;
  message.handles[0].object = kernel::KObjectPtr<kernel::KObject>(event.get());
  message.handles[0].access = kernel::ProcessHandleTable::HandleAccess::Read;
  kernel::ProcessHandleTable receiver;
  kernel::KHandle connectionHandle{};
  kernel::KHandle transferredHandles[1]{};
  const kernel::ObjectType expectedTypes[] = {kernel::TYPE_PORT};

  CHECK(kernel::ipc::bind_message_handles(
            receiver, message, {}, connectionHandle, transferredHandles, expectedTypes) ==
        kernel::KernelError::WrongObjectType);
  CHECK(receiver.Empty());
}

TEST_CASE("IPC handle transfer requires Duplicate and rejects widened access", "[ipc][handle-transfer]") {
  EnsureObjectManagerInitialized();
  auto event = TakeExpected(kernel::CreateAnonymousKObject<kernel::KEventObject>());
  kernel::ProcessHandleTable sender;
  const auto source = TakeExpected(sender.Allocate(
      kernel::KObjectPtr<kernel::KObject>(event.get()),
      kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None));
  const uint32_t sourceHandles[] = {static_cast<uint32_t>(source)};
  const kernel::ProcessHandleTable::HandleAccess requested[] = {
      kernel::ProcessHandleTable::HandleAccess::Read};
  kernel::KPortMessage message;

  CHECK(kernel::ipc::capture_handles(sender, message, sourceHandles, requested, 1) ==
        kernel::KernelError::AccessDenied);
  CHECK(message.handleCount == 0);
}