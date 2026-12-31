#include <catch2/catch_test_macros.hpp>

#include "stdkrn.hpp"
#include "ob_test_support.hpp"
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <atomic>
#include <functional>
#include <thread>

namespace {
using kernel::KHandle;
using kernel::KernelError;
using kernel::ProcessHandleTable;
using namespace kernel;
using Access = ProcessHandleTable::HandleAccess;
using Flags = ProcessHandleTable::HandleFlags;

constexpr auto TYPE_HANDLE_CLOSE_HOOK_TEST = "handle_close_hook_test"_type;
struct HandleCloseHookObject : kernel::KObjectT<HandleCloseHookObject, 1, TYPE_HANDLE_CLOSE_HOOK_TEST> {
  std::atomic<uint32_t> closeHooks{0};
  void OnLastHandleClosed() noexcept override { closeHooks.fetch_add(1); }
};

bool failHandleAllocation = false;
void *AllocateHandleNode(size_t size) noexcept {
  return failHandleAllocation ? nullptr : ::operator new(size, std::nothrow);
}

std::atomic<unsigned> handleDestructions{0};
ProcessHandleTable *reentrantTable = nullptr;
std::atomic<bool> readEntered{false}, finishRead{false};
kstd::error_code BlockingRead(kernel::KIOObject &, kstd::span<uint8_t> buffer,
                              size_t &transferred) {
  readEntered = true;
  while (!finishRead.load()) std::this_thread::yield();
  transferred = buffer.empty() ? 0 : 1;
  if (transferred) buffer[0] = 'r';
  return {};
}
const kernel::KIOOps blockingOps{.Read = BlockingRead};
struct TrackedHandleObject : kernel::KObjectT<TrackedHandleObject, 1, kernel::TYPE_IO> {
  ~TrackedHandleObject() override {
    if (reentrantTable) (void)reentrantTable->Empty();
    ++handleDestructions;
  }
};

template<typename T>
T TakeExpected(kstd::expected<T, kstd::error_code> result) {
  REQUIRE(result.has_value());
  return kstd::move(*result);
}
}

TEST_CASE("In-flight IO completes after close while replacement stays distinct",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  readEntered = false;
  finishRead = false;
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  auto replacement = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  stream->ops = &blockingOps;
  ProcessHandleTable handles;
  const auto handle = TakeExpected(handles.Allocate(stream, Access::Read, Flags::None));
  stream = nullptr;
  size_t transferred = 0;
  uint8_t byte = 0;
  kstd::error_code readStatus{};
  std::thread operation([&] {
    auto pin = handles.Lookup(handle);
    auto io = pin->object.As<kernel::KIOObject>();
    readStatus = io->Read({&byte, 1}, transferred);
  });
  while (!readEntered.load()) std::this_thread::yield();
  const auto closeStatus = handles.Close(handle);
  const auto newHandle = handles.Allocate(replacement, Access::Write, Flags::None);
  finishRead = true;
  operation.join();
  REQUIRE_FALSE(closeStatus);
  REQUIRE(newHandle);
  REQUIRE(*newHandle == handle);
  REQUIRE_FALSE(readStatus);
  REQUIRE(transferred == 1);
  REQUIRE(byte == 'r');
  REQUIRE(handles.HasAccess(handle, Access::Write));
}

TEST_CASE("Handle pin survives close and cannot close a reused entry",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  handleDestructions = 0;
  auto object = TakeExpected(kernel::CreateAnonymousKObject<TrackedHandleObject>());
  auto replacement = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  ProcessHandleTable handles;
  const auto handle = TakeExpected(handles.Allocate(object, Access::Read, Flags::None));
  const auto *original = object.get();
  object = nullptr;
  std::atomic<bool> pinned{false}, resume{false};
  std::atomic<bool> originalVisible{false}, staleRejected{false};
  std::thread operation([&] {
    auto pin = handles.Lookup(handle);
    pinned = true;
    while (!resume.load()) std::this_thread::yield();
    originalVisible = pin && pin->object.get() == original;
    staleRejected = handles.Close(handle, &pin) == KernelError::InvalidHandle;
  });
  while (!pinned.load()) std::this_thread::yield();
  const auto closed = handles.Close(handle);
  const auto newHandle = handles.Allocate(replacement, Access::Write, Flags::None);
  const bool aliveWhilePinned = handleDestructions.load() == 0;
  resume = true;
  operation.join();
  REQUIRE_FALSE(closed);
  REQUIRE(newHandle);
  REQUIRE(*newHandle == handle);
  REQUIRE(aliveWhilePinned);
  REQUIRE(originalVisible.load());
  REQUIRE(staleRejected.load());
  REQUIRE(handleDestructions.load() == 1);
  REQUIRE(handles.HasAccess(handle, Access::Write));
}

TEST_CASE("Exit invalidates reservations and pins outlive the table",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  handleDestructions = 0;
  ProcessHandleTable::Pin pin;
  {
    ProcessHandleTable handles;
    auto object = TakeExpected(kernel::CreateAnonymousKObject<TrackedHandleObject>());
    const auto handle = TakeExpected(handles.Allocate(object, Access::Read, Flags::Inheritable));
    object = nullptr;
    pin = handles.Lookup(handle);
    const auto reservation = TakeExpected(handles.Reserve(Access::Write, Flags::None));
    handles.CloseAllForExit();
    REQUIRE_FALSE(handles.Lookup(handle));
    REQUIRE(handles.Cancel(reservation) == KernelError::InvalidHandle);
    REQUIRE(handles.Allocate(pin->object, Access::Read, Flags::None).error() == KernelError::InvalidState);
    REQUIRE(handleDestructions.load() == 0);
  }
  REQUIRE(pin->object != nullptr);
  pin = {};
  REQUIRE(handleDestructions.load() == 1);
}

TEST_CASE("Handle rundown releases final objects outside the table lock",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  handleDestructions = 0;
  ProcessHandleTable handles;
  auto object = TakeExpected(kernel::CreateAnonymousKObject<TrackedHandleObject>());
  const auto handle = TakeExpected(handles.Allocate(object, Access::Read, Flags::None));
  object = nullptr;
  reentrantTable = &handles;
  REQUIRE_FALSE(handles.Close(handle));
  reentrantTable = nullptr;
  REQUIRE(handleDestructions.load() == 1);
}

TEST_CASE("Handle reservations fail cleanly and recycled slots require no allocation",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  ProcessHandleTable handles(&AllocateHandleNode);
  failHandleAllocation = true;
  const auto failed = handles.Reserve(Access::Read, Flags::None);
  REQUIRE_FALSE(failed);
  REQUIRE(failed.error() == KernelError::OutOfMemory);
  REQUIRE(handles.Empty());
  failHandleAllocation = false;
  const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
  REQUIRE(handles.Lookup(static_cast<KHandle>(0)) == nullptr);
  const auto handle = TakeExpected(handles.Bind(reservation, stream));
  REQUIRE(static_cast<uint32_t>(handle) == 0);
  failHandleAllocation = true;
  REQUIRE_FALSE(handles.Close(handle));
  const auto recycled = TakeExpected(handles.Allocate(stream, Access::Write, Flags::None));
  REQUIRE(recycled == handle);
  REQUIRE(handles.HasAccess(recycled, Access::Write));
  REQUIRE_FALSE(handles.Close(recycled));
  const auto reusedReservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
  REQUIRE(handles.Cancel(reservation) == KernelError::InvalidHandle);
  REQUIRE_FALSE(handles.Cancel(reusedReservation));
  REQUIRE(handles.Empty());
  failHandleAllocation = false;
}

TEST_CASE("Reservation bind publishes atomically and rejects stale tokens",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  ProcessHandleTable handles;
  const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
  ProcessHandleTable::Reservation invalid{};
  REQUIRE(handles.Bind(invalid, nullptr).error() == KernelError::InvalidArgument);
  REQUIRE(handles.Bind(invalid, stream).error() == KernelError::InvalidHandle);
  REQUIRE(handles.Bind(reservation, nullptr).error() == KernelError::InvalidArgument);
  const auto handle = TakeExpected(handles.Bind(reservation, stream));
  auto pin = handles.Lookup(handle);
  REQUIRE(pin);
  REQUIRE(pin->object.get() == stream.get());
  REQUIRE(handles.Bind(reservation, stream).error() == KernelError::InvalidHandle);
  REQUIRE_FALSE(handles.Close(handle));
  const auto replacement = TakeExpected(handles.Reserve(Access::Write, Flags::None));
  REQUIRE(handles.Bind(reservation, stream).error() == KernelError::InvalidHandle);
  const auto reused = TakeExpected(handles.Bind(replacement, stream));
  REQUIRE(reused == handle);
  REQUIRE_FALSE(handles.Close(reused));
}

TEST_CASE("Handle lifetime allocation fails before publication",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  ProcessHandleTable handles(nullptr, &AllocateHandleNode);
  failHandleAllocation = true;
  const auto failed = handles.Reserve(Access::Read, Flags::None);
  failHandleAllocation = false;
  REQUIRE_FALSE(failed);
  REQUIRE(failed.error() == KernelError::OutOfMemory);
  REQUIRE(handles.Empty());
  const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
  REQUIRE_FALSE(handles.Cancel(reservation));
}

TEST_CASE("Reservation publication and cancellation serialize",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  ProcessHandleTable handles;
  for (unsigned iteration = 0; iteration < 16; ++iteration) {
    const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    bool published = false, cancelled = false;
    KHandle bound{};
    std::thread publisher([&] {
      ++ready;
      while (!start.load()) std::this_thread::yield();
      auto result = handles.Bind(reservation, stream);
      published = result.has_value();
      if (result) bound = *result;
    });
    std::thread canceller([&] {
      ++ready;
      while (!start.load()) std::this_thread::yield();
      cancelled = !handles.Cancel(reservation);
    });
    while (ready.load() != 2) std::this_thread::yield();
    start = true;
    publisher.join();
    canceller.join();
    REQUIRE(published != cancelled);
    if (published) {
      REQUIRE(handles.Lookup(bound));
      REQUIRE_FALSE(handles.Close(bound));
    } else {
      REQUIRE(handles.Empty());
    }
  }
}

TEST_CASE("Competing binds publish exactly one object",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto first = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  auto second = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  ProcessHandleTable handles;
  for (unsigned iteration = 0; iteration < 16; ++iteration) {
    const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    bool published[2]{};
    kstd::error_code errors[2]{};
    KHandle bound[2]{};
    auto publish = [&](unsigned index, const kernel::KObjectPtr<kernel::KIOObject> &object) {
      ++ready;
      while (!start.load()) std::this_thread::yield();
      auto result = handles.Bind(reservation, object);
      published[index] = result.has_value();
      if (result) bound[index] = *result;
      else errors[index] = result.error();
    };
    std::thread a(publish, 0, std::cref(first));
    std::thread b(publish, 1, std::cref(second));
    while (ready.load() != 2) std::this_thread::yield();
    start = true;
    a.join();
    b.join();
    REQUIRE(published[0] != published[1]);
    const unsigned winner = published[0] ? 0 : 1;
    const unsigned loser = 1 - winner;
    REQUIRE(errors[loser] == KernelError::InvalidHandle);
    auto pin = handles.Lookup(bound[winner]);
    REQUIRE(pin);
    REQUIRE(pin->object.get() == (winner == 0 ? first.get() : second.get()));
    REQUIRE(handles.Bind(reservation, first).error() == KernelError::InvalidHandle);
    REQUIRE_FALSE(handles.Close(bound[winner]));
  }
}

TEST_CASE("Bind and process exit serialize",
          "[standard-handles][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  for (unsigned iteration = 0; iteration < 16; ++iteration) {
    ProcessHandleTable handles;
    const auto reservation = TakeExpected(handles.Reserve(Access::Read, Flags::None));
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    bool published = false;
    kstd::error_code error{};
    KHandle bound{};
    std::thread publisher([&] {
      ++ready;
      while (!start.load()) std::this_thread::yield();
      auto result = handles.Bind(reservation, stream);
      published = result.has_value();
      if (result) bound = *result;
      else error = result.error();
    });
    std::thread exiting([&] {
      ++ready;
      while (!start.load()) std::this_thread::yield();
      handles.CloseAllForExit();
    });
    while (ready.load() != 2) std::this_thread::yield();
    start = true;
    publisher.join();
    exiting.join();
    REQUIRE((published || error == KernelError::InvalidHandle));
    REQUIRE(handles.Empty());
    if (published) REQUIRE_FALSE(handles.Lookup(bound));
    REQUIRE(handles.Bind(reservation, stream).error() == KernelError::InvalidHandle);
    REQUIRE(handles.Reserve(Access::Read, Flags::None).error() == KernelError::InvalidState);
  }
}

TEST_CASE("Handle inheritance remaps process-local values", "[standard-handles]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  auto child = TakeExpected(kernel::CreateAnonymousKObject<kernel::KProcessObject>());
  REQUIRE(stream != nullptr);
  REQUIRE(child != nullptr);
  ProcessHandleTable parent;
  (void) TakeExpected(parent.Allocate(stream, Access::All, Flags::None));
  const auto parentIn = TakeExpected(parent.Allocate(stream, Access::Read, Flags::Inheritable));
  const auto parentOut = TakeExpected(parent.Allocate(stream, Access::Write, Flags::Inheritable));
  REQUIRE_FALSE(child->InheritHandlesFrom(parent));
  REQUIRE(child->handles.Size() == 2);
  const auto childIn = static_cast<KHandle>(0);
  const auto childOut = static_cast<KHandle>(1);
  REQUIRE(childIn != parentIn);
  REQUIRE(childOut != parentOut);
  REQUIRE(child->handles.Lookup(childOut)->object == stream);
  REQUIRE(child->handles.HasAccess(childIn, Access::Read));
  REQUIRE(child->handles.HasAccess(childOut, Access::Write));
  REQUIRE_FALSE(parent.Close(parentOut));
  REQUIRE(child->handles.Lookup(childOut)->object == stream);
}

TEST_CASE("Exit rundown clears protected handles and reservations without closing inherited entries", "[standard-handles]") {
  EnsureObjectManagerInitialized();
  auto stream = TakeExpected(kernel::CreateAnonymousKObject<kernel::KIOObject>());
  auto child = TakeExpected(kernel::CreateAnonymousKObject<kernel::KProcessObject>());
  ProcessHandleTable parent;
  const auto handle = TakeExpected(parent.Allocate(stream, Access::Read,
      static_cast<Flags>(static_cast<uint32_t>(Flags::Inheritable) |
                         static_cast<uint32_t>(Flags::ProtectFromClose))));
  auto reservation = TakeExpected(parent.Reserve(Access::Write, Flags::None));
  REQUIRE_FALSE(child->InheritHandlesFrom(parent));
  parent.CloseAllForExit();
  REQUIRE(parent.Empty());
  REQUIRE(parent.Lookup(handle) == nullptr);
  REQUIRE(parent.Cancel(reservation) == KernelError::InvalidHandle);
  REQUIRE(child->handles.Lookup(static_cast<KHandle>(0))->object == stream);
}

TEST_CASE("handle close hook counts table handles, not object references", "[standard-handles]") {
  EnsureObjectManagerInitialized();
  auto object = TakeExpected(kernel::CreateAnonymousKObject<HandleCloseHookObject>());
  ProcessHandleTable handles;

  const auto first = TakeExpected(handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(object.get()), Access::Read, Flags::None));
  const auto second = TakeExpected(handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(object.get()), Access::Write, Flags::None));
  REQUIRE(object->handle_count.load() == 2);

  REQUIRE_FALSE(handles.Close(first));
  CHECK(object->handle_count.load() == 1);
  CHECK(object->closeHooks.load() == 0);

  REQUIRE_FALSE(handles.Close(second));
  CHECK(object->handle_count.load() == 0);
  CHECK(object->closeHooks.load() == 1);
}

TEST_CASE("CloseAllForExit invokes the last handle close hook", "[standard-handles]") {
  EnsureObjectManagerInitialized();
  auto object = TakeExpected(kernel::CreateAnonymousKObject<HandleCloseHookObject>());
  ProcessHandleTable handles;
  (void) TakeExpected(handles.Allocate(
      kernel::KObjectPtr<kernel::KObject>(object.get()), Access::Read, Flags::None));

  handles.CloseAllForExit();
  CHECK(object->handle_count.load() == 0);
  CHECK(object->closeHooks.load() == 1);
}
