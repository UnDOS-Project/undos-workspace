#include <catch2/catch_test_macros.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KVttyObject.hpp>
#include <kernel/device.hpp>
#include <kernel/driver.hpp>
#include <kernel/io.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/vfs.hpp>
#include <kernel/io/flights.hpp>
#include <kernel/dispatch.hpp>
#include <kernel/io/request_queue.hpp>
#include "dispatch_test_hooks.hpp"
#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"
#include "syscalls.hpp"
#include <string.h>
#include <atomic>
#include <thread>

namespace {
std::atomic<bool> deviceReadEntered{false};
std::atomic<bool> deviceReadContinue{false};
std::atomic<unsigned> concurrentIoEntered{0};
std::atomic<bool> concurrentIoContinue{false};
kernel::KDevicePtr<kernel::KDevice> nestedIoUpper;
kernel::KDevicePtr<kernel::KDevice> nestedIoLower;
bool nestedIoCountsObserved = false;

kstd::error_code CountedFailure(const kernel::KDevicePtr<kernel::KDevice> &device) {
  return device->InFlightIoOperations() == 1
             ? kernel::KernelError::DeviceError
             : kernel::KernelError::InvalidArgument;
}
}

TEST_CASE("async submission validates arguments before acquisition", "[io][async-preflight]") {
  uint8_t byte{};
  kernel::KDiskMediaInfo media{};
  const auto flags = kernel::AsyncRequestFlags::None;
  const auto invalidFlags = static_cast<kernel::AsyncRequestFlags>(1u);
  const kernel::KDeviceId unknown{.index = UINT32_MAX, .generation = 1};
  CHECK(KE_IO_ReadDeviceAsync(unknown, {}, UINT64_MAX, {&byte, 1}, flags, {}, nullptr).error()
        == kernel::KernelError::ArithmeticOverflow);
  CHECK(KE_IO_WriteDeviceAsync(unknown, {}, UINT64_MAX, {&byte, 1}, flags, {}, nullptr).error()
        == kernel::KernelError::ArithmeticOverflow);
  CHECK(KE_IO_GetMediaInfoAsync(unknown, {}, nullptr, flags, {}, nullptr).error()
        == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_FlushMediaAsync(unknown, {}, invalidFlags, {}, nullptr).error()
        == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_ControlDeviceAsync({}, {}, 0, {}, {}, nullptr, flags, {}, nullptr).error()
        == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_QuiesceDeviceAsync(unknown, {.index = 1, .generation = 0}, {}, nullptr).error()
        == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_GetMediaInfoAsync({}, {}, &media, flags, {}, nullptr).error()
        == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_CancelAsync({}) == kernel::IoCancelResult::NotFound);
}

TEST_CASE("async preflight checks handlers and releases acquired devices", "[io][async-preflight]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  auto device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  uint8_t byte{};
  kernel::KDiskMediaInfo media{};
  const auto flags = kernel::AsyncRequestFlags::None;
  size_t transferred = 7;
  static unsigned callbacks;
  callbacks = 0;
  const kernel::IoCompletionFn callback{[](void *, kernel::IoFlightHandle, kstd::error_code,
                                           size_t, kernel::IoCompletionFlags) { ++callbacks; }};
  CHECK(KE_IO_ReadDeviceAsync(device->id, {}, 0, {&byte, 1}, flags, callback, nullptr).error()
        == kernel::KernelError::Unsupported);
  CHECK(KE_IO_WriteDeviceAsync(device->id, {}, 0, {&byte, 1}, flags, callback, nullptr).error()
        == kernel::KernelError::Unsupported);
  CHECK(KE_IO_GetMediaInfoAsync(device->id, {}, &media, flags, callback, nullptr).error()
        == kernel::KernelError::Unsupported);
  CHECK(KE_IO_ControlDeviceAsync(device->id, {}, 0, {}, {}, &transferred, flags, callback, nullptr).error()
        == kernel::KernelError::Unsupported);
  CHECK(transferred == 0);
  CHECK(device->InFlightIoOperations() == 0);

  REQUIRE(KE_IO_BeginDeviceRemoval(device->id));
  CHECK(KE_IO_FlushMediaAsync(device->id, {}, flags, callback, nullptr).error()
        == kernel::KernelError::DeviceNotReady);
  CHECK(KE_IO_QuiesceDeviceAsync(device->id, {}, callback, nullptr).error()
        == kernel::KernelError::DeviceNotReady);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK(callbacks == 0);
}

namespace {
struct FlightRecord {
  unsigned calls{0};
  kernel::IoFlightHandle handle{};
  kstd::error_code status{};
  size_t transferred{0};
  kernel::IoCompletionFlags flags{kernel::IoCompletionFlags::None};
};
FlightRecord flightRecord;
kernel::IoFlightHandle pendingFlight{};
kernel::KDevice *flightDevice = nullptr;
uint32_t inFlightDuringDispatch = 0;

void RecordFlight(void *, kernel::IoFlightHandle handle, kstd::error_code status, size_t transferred,
                  kernel::IoCompletionFlags flags) {
  ++flightRecord.calls;
  flightRecord.handle = handle;
  flightRecord.status = status;
  flightRecord.transferred = transferred;
  flightRecord.flags = flags;
}

bool SameHandle(kernel::IoFlightHandle a, kernel::IoFlightHandle b) {
  return a.context == b.context && a.requestId == b.requestId && a.generation == b.generation;
}

struct FlightFixture {
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDevice> device;
  FlightFixture() {
    EnsureObjectManagerInitialized();
    kernel::io::detail::AcceptFlightsWithoutWorker();
    REQUIRE(kernel::io::detail::DrainCompletions() == 0);
    driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
    device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
    flightRecord = {};
    pendingFlight = {};
    flightDevice = device.get();
  }
};
}

TEST_CASE("async inline completion notifies once after dispatch returns", "[io][async-flight]") {
  FlightFixture fx;
  fx.driver->ReadAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &req) {
    req.buffer[0] = 0x5a;
    KE_IO_Complete(req.handle, {}, req.buffer.size(), kernel::IoCompletionFlags::None);
    // The request stays valid until dispatch returns, even after completion.
    inFlightDuringDispatch = flightDevice->InFlightIoOperations();
    CHECK(req.buffer.size() == 2);
  };
  uint8_t buffer[2]{};
  const auto submitted = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(submitted);
  CHECK(submitted->IsValid());
  CHECK(inFlightDuringDispatch == 1);
  CHECK(flightRecord.calls == 0);
  CHECK(fx.device->InFlightIoOperations() == 1);

  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(flightRecord.calls == 1);
  CHECK(SameHandle(flightRecord.handle, *submitted));
  CHECK_FALSE(flightRecord.status);
  CHECK(flightRecord.transferred == 2);
  CHECK(buffer[0] == 0x5a);
  CHECK(fx.device->InFlightIoOperations() == 0);

  KE_IO_Complete(*submitted, kernel::KernelError::DeviceError, 0, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  CHECK(flightRecord.calls == 1);
}

TEST_CASE("async deferred completion rejects stale handles", "[io][async-flight]") {
  FlightFixture fx;
  fx.driver->WriteAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IOWrite &req) {
    pendingFlight = req.handle;
  };
  const uint8_t buffer[4]{};
  const auto first = KE_IO_WriteDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(first);
  CHECK(SameHandle(pendingFlight, *first));
  CHECK(kernel::io::detail::DrainCompletions() == 0);

  auto stale = *first;
  ++stale.generation;
  KE_IO_Complete(stale, {}, 4, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  CHECK(fx.device->InFlightIoOperations() == 1);

  // A byte count past the buffer is clamped and cannot report success.
  KE_IO_Complete(*first, {}, 9, kernel::IoCompletionFlags::FromIsrOrDpc);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(flightRecord.calls == 1);
  CHECK(flightRecord.transferred == 4);
  CHECK(flightRecord.status == kernel::KernelError::DeviceError);
  CHECK(flightRecord.flags == kernel::IoCompletionFlags::FromIsrOrDpc);
  CHECK(fx.device->InFlightIoOperations() == 0);

  const auto second = KE_IO_WriteDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(second);
  CHECK_FALSE(SameHandle(*first, *second));
  KE_IO_Complete(*first, {}, 0, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  KE_IO_Complete(*second, {}, 4, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(flightRecord.calls == 2);
  CHECK(SameHandle(flightRecord.handle, *second));
}

TEST_CASE("async manager-completed and control flights use the same notification path", "[io][async-flight]") {
  FlightFixture fx;
  fx.driver->ReadAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &) { FAIL("unexpected dispatch"); };
  const auto empty = KE_IO_ReadDeviceAsync(fx.device->id, {}, UINT64_MAX, {}, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(empty);
  const auto flush = KE_IO_FlushMediaAsync(fx.device->id, {}, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(flush);
  CHECK(flightRecord.calls == 0);
  CHECK(kernel::io::detail::DrainCompletions() == 2);
  CHECK(flightRecord.calls == 2);
  CHECK_FALSE(flightRecord.status);
  CHECK(fx.device->InFlightIoOperations() == 0);

  fx.driver->DeviceControlAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IODeviceControl &req) {
    KE_IO_Complete(req.handle, kernel::KernelError::IoError, 1, kernel::IoCompletionFlags::None);
  };
  uint8_t output[3]{};
  size_t transferred = 7;
  const auto control = KE_IO_ControlDeviceAsync(fx.device->id, {}, 1, {}, output, &transferred,
                                                kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(control);
  CHECK(transferred == 0);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(transferred == 1);
  CHECK(flightRecord.status == kernel::KernelError::IoError);
}

namespace {
unsigned cancelCalls = 0;
unsigned cancelCallsDuringDispatch = 0;
kernel::IoCancelResult cancelDuringDispatch{};
unsigned quiesceCalls = 0;

kernel::IoCancelResult CancelByCompleting(const kernel::KDevicePtr<kernel::KDevice> &, kernel::BaseAsyncIoRequest &req) {
  ++cancelCalls;
  KE_IO_Complete(req.handle, kernel::KernelError::Timeout, 0, kernel::IoCompletionFlags::Cancelled);
  return kernel::IoCancelResult::CancelledNow;
}

void HoldRead(const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &req) { pendingFlight = req.handle; }

void QuiesceDone(const kernel::KDevicePtr<kernel::KDevice> &, kernel::IOQuiesce &req) {
  ++quiesceCalls;
  KE_IO_Complete(req.handle, {}, 0, kernel::IoCompletionFlags::None);
}

void CountCookie(void *cookie, kernel::IoFlightHandle, kstd::error_code, size_t, kernel::IoCompletionFlags) {
  ++*static_cast<unsigned *>(cookie);
}
}// namespace

TEST_CASE("async cancel during dispatch is sent when dispatch returns", "[io][async-cancel]") {
  FlightFixture fx;
  cancelCalls = 0;
  fx.driver->CancelIo = CancelByCompleting;
  fx.driver->ReadAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &req) {
    // The driver has not queued the request yet: the cancel must wait.
    cancelDuringDispatch = KE_IO_CancelAsync(req.handle);
    cancelCallsDuringDispatch = cancelCalls;
    pendingFlight = req.handle;
  };
  uint8_t buffer[1]{};
  unsigned cookieCalls = 0;
  const auto submitted = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None,
                                               &CountCookie, &cookieCalls);
  REQUIRE(submitted);
  CHECK(cancelDuringDispatch == kernel::IoCancelResult::Deferred);
  CHECK(cancelCallsDuringDispatch == 0);
  CHECK(cancelCalls == 1);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(cookieCalls == 1);
  CHECK(fx.device->InFlightIoOperations() == 0);
  CHECK(KE_IO_CancelAsync(*submitted) == kernel::IoCancelResult::NotFound);
}

TEST_CASE("async cancel without driver support leaves natural completion", "[io][async-cancel]") {
  FlightFixture fx;
  fx.driver->ReadAsync = HoldRead;
  uint8_t buffer[1]{};
  const auto submitted = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None,
                                               &RecordFlight, nullptr);
  REQUIRE(submitted);
  CHECK(KE_IO_CancelAsync(*submitted) == kernel::IoCancelResult::Uncancellable);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  KE_IO_Complete(pendingFlight, {}, 1, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(flightRecord.calls == 1);
  CHECK_FALSE(flightRecord.status);
}

TEST_CASE("async quiesce drains earlier flights and closes its scope", "[io][async-quiesce]") {
  FlightFixture fx;
  quiesceCalls = 0;
  fx.driver->ReadAsync = HoldRead;
  fx.driver->QuiesceIo = QuiesceDone;
  const kernel::IoContextId scope{.index = 3, .generation = 1};
  const kernel::IoContextId other{.index = 4, .generation = 1};
  uint8_t buffer[1]{};
  unsigned quiesced = 0;

  const auto held = KE_IO_ReadDeviceAsync(fx.device->id, scope, 0, buffer, kernel::AsyncRequestFlags::None,
                                          &RecordFlight, nullptr);
  REQUIRE(held);
  const auto quiesce = KE_IO_QuiesceDeviceAsync(fx.device->id, scope, &CountCookie, &quiesced);
  REQUIRE(quiesce);
  CHECK(quiesceCalls == 1);
  // The driver part is done, but an earlier flight in scope is still active.
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  CHECK(quiesced == 0);
  CHECK(KE_IO_CancelAsync(*quiesce) == kernel::IoCancelResult::Uncancellable);

  // The closed scope rejects new flights; other scopes still enter.
  CHECK(KE_IO_ReadDeviceAsync(fx.device->id, scope, 0, buffer, kernel::AsyncRequestFlags::None,
                              &RecordFlight, nullptr).error() == kernel::KernelError::DeviceNotReady);
  const auto outside = KE_IO_ReadDeviceAsync(fx.device->id, other, 0, buffer, kernel::AsyncRequestFlags::None,
                                             &RecordFlight, nullptr);
  REQUIRE(outside);
  KE_IO_Complete(*outside, {}, 1, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(quiesced == 0);

  KE_IO_Complete(*held, {}, 1, kernel::IoCompletionFlags::None);
  // The held flight notifies first; its retirement then releases the quiesce.
  CHECK(kernel::io::detail::DrainCompletions() == 2);
  CHECK(quiesced == 1);
  CHECK(fx.device->InFlightIoOperations() == 0);
}

TEST_CASE("removal quiesce cancels flights and waits for their notification", "[io][async-quiesce]") {
  FlightFixture fx;
  cancelCalls = 0;
  quiesceCalls = 0;
  fx.driver->ReadAsync = HoldRead;
  fx.driver->CancelIo = CancelByCompleting;
  fx.driver->QuiesceIo = QuiesceDone;
  uint8_t buffer[1]{};
  const auto held = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None,
                                          &RecordFlight, nullptr);
  REQUIRE(held);

  // Quiesce for removal needs the closed gate.
  CHECK(kernel::io::QuiesceForRemoval(fx.device) == kernel::KernelError::InvalidState);
  REQUIRE(KE_IO_BeginDeviceRemoval(fx.device->id));
  CHECK(KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None,
                              &RecordFlight, nullptr).error() == kernel::KernelError::DeviceNotReady);
  CHECK_FALSE(kernel::io::QuiesceForRemoval(fx.device));
  CHECK(cancelCalls == 1);
  CHECK(quiesceCalls == 1);
  CHECK(flightRecord.calls == 1);
  CHECK(flightRecord.status == kernel::KernelError::Timeout);
  CHECK(flightRecord.flags == kernel::IoCompletionFlags::Cancelled);
  CHECK(fx.device->InFlightIoOperations() == 0);
}

TEST_CASE("blocking adapter submits a flight and returns its result", "[io][async-adapter]") {
  FlightFixture fx;
  fx.driver->ReadAsync = [](const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &req) {
    req.buffer[0] = 0x77;
    pendingFlight = req.handle;
    KE_IO_Complete(req.handle, kernel::KernelError::IoError, 1, kernel::IoCompletionFlags::None);
  };
  uint8_t byte{};
  size_t transferred = 0;
  CHECK(KE_IO_ReadDevice(fx.device, 0, kstd::span<uint8_t>(&byte, 1), transferred) == kernel::KernelError::IoError);
  CHECK(pendingFlight.IsValid());
  CHECK(transferred == 1);
  CHECK(byte == 0x77);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  CHECK(fx.device->InFlightIoOperations() == 0);
  // No FlushAsync handler means there is no cache to flush.
  CHECK_FALSE(KE_IO_FlushMedia(fx.device));
  kernel::KDiskMediaInfo media{};
  CHECK(KE_IO_GetMediaInfo(fx.device, media) == kernel::KernelError::Unsupported);
}

TEST_CASE("device IO counts active callbacks and balances errors", "[io][device-operations]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device, uint64_t,
                    kstd::span<uint8_t>, size_t &) { return CountedFailure(device); }>;
  driver->WriteAsync = kernel::io::WriteInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device, uint64_t,
                     kstd::span<const uint8_t>, size_t &) { return CountedFailure(device); }>;
  driver->GetMediaInfoAsync = kernel::io::GetMediaInfoInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device,
                            kernel::KDiskMediaInfo &) { return CountedFailure(device); }>;
  driver->FlushAsync = kernel::io::FlushInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device) {
    return CountedFailure(device);
  }>;
  driver->DeviceControlAsync = kernel::io::ControlInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device, uint32_t,
                             kstd::span<const uint8_t>, kstd::span<uint8_t>, size_t &) {
    return CountedFailure(device);
  }>;
  auto device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  uint8_t byte{};
  size_t transferred = 0;
  kernel::KDiskMediaInfo media{};

  REQUIRE(device->InFlightIoOperations() == 0);
  CHECK(KE_IO_ReadDevice(device, 0, kstd::span<uint8_t>(&byte, 1), transferred) == kernel::KernelError::DeviceError);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK(KE_IO_WriteDevice(device, 0, kstd::span<const uint8_t>(&byte, 1), transferred) == kernel::KernelError::DeviceError);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK(KE_IO_GetMediaInfo(device, media) == kernel::KernelError::DeviceError);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK(KE_IO_FlushMedia(device) == kernel::KernelError::DeviceError);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK(KE_IO_ControlDevice(device, 0, {}, {}, transferred) == kernel::KernelError::DeviceError);
  CHECK(device->InFlightIoOperations() == 0);
}

TEST_CASE("forwarded device IO counts each active device", "[io][device-operations]") {
  EnsureObjectManagerInitialized();
  auto upperDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  auto lowerDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  lowerDriver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device, uint64_t,
                         kstd::span<uint8_t>, size_t &) -> kstd::error_code {
    nestedIoCountsObserved = nestedIoUpper->InFlightIoOperations() == 1 &&
                             device->InFlightIoOperations() == 1;
    return {};
  }>;
  upperDriver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &device, uint64_t offset,
                         kstd::span<uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    const auto status = KE_IO_ReadDevice(nestedIoLower, offset, buffer, transferred);
    nestedIoCountsObserved = nestedIoCountsObserved &&
                             device->InFlightIoOperations() == 1 &&
                             nestedIoLower->InFlightIoOperations() == 0;
    return status;
  }>;
  nestedIoUpper = KE_IO_CreateDevice(upperDriver, 0, {}, kernel::device_type::Volume).value();
  nestedIoLower = KE_IO_CreateDevice(lowerDriver, 0, {}, kernel::device_type::Disk).value();
  nestedIoCountsObserved = false;
  uint8_t byte{};
  size_t transferred = 0;

  CHECK_FALSE(KE_IO_ReadDevice(nestedIoUpper, 0, kstd::span<uint8_t>(&byte, 1), transferred));
  CHECK(nestedIoCountsObserved);
  CHECK(nestedIoUpper->InFlightIoOperations() == 0);
  CHECK(nestedIoLower->InFlightIoOperations() == 0);
  nestedIoUpper = nullptr;
  nestedIoLower = nullptr;
}

TEST_CASE("device IO counts concurrent callbacks", "[io][device-operations]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t,
                    kstd::span<uint8_t>, size_t &) -> kstd::error_code {
    ++concurrentIoEntered;
    while (!concurrentIoContinue.load()) std::this_thread::yield();
    return {};
  }>;
  auto device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  concurrentIoEntered = 0;
  concurrentIoContinue = false;
  uint8_t bytes[2]{};
  size_t transferred[2]{};
  kstd::error_code statuses[2]{};
  std::thread first([&] {
    statuses[0] = KE_IO_ReadDevice(device, 0, kstd::span<uint8_t>(&bytes[0], 1), transferred[0]);
  });
  std::thread second([&] {
    statuses[1] = KE_IO_ReadDevice(device, 0, kstd::span<uint8_t>(&bytes[1], 1), transferred[1]);
  });
  while (concurrentIoEntered.load() != 2) std::this_thread::yield();
  const auto inFlight = device->InFlightIoOperations();
  concurrentIoContinue = true;
  first.join();
  second.join();

  CHECK(inFlight == 2);
  CHECK(device->InFlightIoOperations() == 0);
  CHECK_FALSE(statuses[0]);
  CHECK_FALSE(statuses[1]);
}

TEST_CASE("IO factories report invalid inputs rather than successful null objects", "[io][kernel-error]") {
  auto source = KE_IO_CreateTtySourceStream(nullptr);
  REQUIRE_FALSE(source);
  REQUIRE(source.error() == kernel::KernelError::InvalidArgument);
  auto sink = KE_IO_CreateTtySinkStream(nullptr);
  REQUIRE_FALSE(sink);
  REQUIRE(sink.error() == kernel::KernelError::InvalidArgument);
  auto device = KE_IO_CreateDeviceStream(nullptr, kernel::KIOObject::OpenMode::Read);
  REQUIRE_FALSE(device);
  REQUIRE(device.error() == kernel::KernelError::InvalidArgument);
  auto object = KE_IO_FromObject(nullptr);
  REQUIRE_FALSE(object);
  REQUIRE(object.error() == kernel::KernelError::InvalidHandle);
}

TEST_CASE("device namespace lookup retains objects during concurrent unlink",
          "[io][device-namespace]") {
  EnsureObjectManagerInitialized();
  auto parent = KE_OB_GetDeviceDirectory();
  auto object = kernel::CreateKObject<kernel::KDeviceObject>("DeviceNamespaceRace").value();
  std::atomic<bool> start{false}, done{false}, failed{false};
  std::thread writer([&] {
    while (!start.load()) std::this_thread::yield();
    for (size_t i = 0; i < 1000; ++i) {
      if (KE_OB_InsertObject(parent, object) || KE_OB_RemoveObject(parent, object)) {
        failed = true;
        break;
      }
    }
    done = true;
  });
  start = true;
  do {
    const auto found = KE_OB_LookupObject("/Device/DeviceNamespaceRace");
    if (found && found.get() != object.get()) failed = true;
    const auto alias = KE_OB_LookupObject("/Device/../Device/DeviceNamespaceRace");
    if (alias && alias.get() != object.get()) failed = true;
  } while (!done.load());
  writer.join();
  REQUIRE_FALSE(failed.load());
  REQUIRE_FALSE(KE_OB_LookupObject("/Device/DeviceNamespaceRace"));
}

TEST_CASE("device stack dispatches IO without a separate identity", "[io][device]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t,
                    kstd::span<uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    buffer[0] = 0x42;
    transferred = 1;
    return {};
  }>;
  auto bus = KE_IO_CreateBus(driver, 0, {}).value();
  auto device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  auto filter = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  REQUIRE_FALSE(KE_IO_AttachChildDevice(bus, device));
  auto attached = KE_IO_AttachFilterDevice(filter, device);
  REQUIRE(attached);
  REQUIRE(attached->get() == device.get());
  REQUIRE(KE_IO_AcquireUpperDevice(device->id).Ptr().get() == filter.get());
  REQUIRE(KE_IO_AcquireLowerDevice(filter->id).Ptr().get() == device.get());

  auto stream = KE_IO_CreateDeviceStream(filter).value();
  uint8_t data[1]{};
  size_t transferred = 0;
  REQUIRE_FALSE(stream->Read(data, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(data[0] == 0x42);
  REQUIRE_FALSE(KE_IO_DetachChildDevice(bus, device));
}

TEST_CASE("handle close or exit does not end admitted child-device IO",
          "[io][handle-rundown]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t,
                    kstd::span<uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    deviceReadEntered = true;
    while (!deviceReadContinue.load()) std::this_thread::yield();
    buffer[0] = 0x31;
    transferred = 1;
    return {};
  }>;
  auto parent = KE_IO_CreateBus(driver, 0, {}).value();
  auto child = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value();
  REQUIRE_FALSE(KE_IO_AttachChildDevice(parent, child));
  auto stream = KE_IO_CreateDeviceStream(child).value();
  auto process = kernel::CreateAnonymousKObject<kernel::KProcessObject>().value();
  const auto handle = process->handles.Allocate(
      stream, kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None).value();
  stream = nullptr;
  deviceReadEntered = false;
  deviceReadContinue = false;
  uint8_t bytes[1]{};
  size_t transferred = 9;
  kstd::error_code status{};
  std::thread reader([&] {
    auto pin = process->handles.Lookup(handle);
    auto io = pin->object.As<kernel::KIOObject>();
    status = io->Read(bytes, transferred);
  });
  while (!deviceReadEntered.load()) std::this_thread::yield();
  const auto inFlight = child->InFlightIoOperations();
  kstd::error_code closeStatus{};
  SECTION("close") { closeStatus = process->handles.Close(handle); }
  SECTION("exit handle teardown") { process->handles.CloseAllForExit(); }
  const bool invalidated = !process->handles.Lookup(handle);
  deviceReadContinue = true;
  reader.join();
  // The stream holds a KDeviceId: the read acquires the device (1) and the
  // dispatch guard counts the operation (1), both on the shared counter.
  REQUIRE(inFlight == 2);
  REQUIRE(child->InFlightIoOperations() == 0);
  REQUIRE_FALSE(closeStatus);
  REQUIRE(invalidated);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == 1);
  REQUIRE(bytes[0] == 0x31);
}

TEST_CASE("Device streams accept generic success and preserve foreign failures", "[io][kernel-error]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
  REQUIRE(driver != nullptr);
  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t offset,
                    kstd::span<uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    if (offset != 0) {
      return {static_cast<int>(kernel::KernelError::DeviceError), kstd::generic_category()};
    }
    buffer[0] = 42;
    transferred = 1;
    return {};
  }>;
  auto device = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk).value_or(nullptr);
  REQUIRE(device != nullptr);
  auto stream = KE_IO_CreateDeviceStream(device, kernel::KIOObject::OpenMode::Read).value_or(nullptr);
  REQUIRE(stream != nullptr);
  uint8_t buffer[1]{};
  size_t transferred = 0;
  REQUIRE_FALSE(stream->Read(buffer, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(buffer[0] == 42);
  REQUIRE(stream->offset == 1);

  const auto error = stream->Read(buffer, transferred);
  REQUIRE(error);
  REQUIRE(error.value() == static_cast<int>(kernel::KernelError::DeviceError));
  REQUIRE(&error.category() == &kstd::generic_category());
  REQUIRE(error != kernel::KernelError::DeviceError);
  REQUIRE(transferred == 0);
  REQUIRE(stream->offset == 1);
}

TEST_CASE("KIOObject TTY stream operations", "[io][kioobject][tty]") {
  EnsureObjectManagerInitialized();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE(vtty != nullptr);

  auto sourceStream = KE_IO_CreateTtySourceStream(vtty, "TestSource").value_or(nullptr);
  auto sinkStream = KE_IO_CreateTtySinkStream(vtty, "TestSink").value_or(nullptr);
  REQUIRE(sourceStream != nullptr);
  REQUIRE(sinkStream != nullptr);
  REQUIRE(sourceStream->ops == &kernel::io::TtySourceOps);
  REQUIRE(sinkStream->ops == &kernel::io::TtySinkOps);

  SECTION("Write to sourceStream, read line from sinkStream") {
    const uint8_t input[] = {'H', 'e', 'l', 'l', 'o', '\n'};
    size_t written = 0;
    auto status = sourceStream->Write(kstd::span<const uint8_t>(input, sizeof(input)), written);
    REQUIRE_FALSE(status);
    REQUIRE(written == sizeof(input));

    uint8_t readBuf[32] = {0};
    size_t readBytes = 0;
    status = sinkStream->Read(kstd::span<uint8_t>(readBuf, sizeof(readBuf)), readBytes);
    REQUIRE_FALSE(status);
    REQUIRE(readBytes == 6);
    REQUIRE(memcmp(readBuf, "Hello\n", 6) == 0);
  }

  SECTION("Write to sinkStream, read echo from sourceStream") {
    // Sink writes to display output
    const uint8_t msg[] = {'O', 'K', '\n'};
    size_t written = 0;
    auto status = sinkStream->Write(kstd::span<const uint8_t>(msg, sizeof(msg)), written);
    REQUIRE_FALSE(status);
    REQUIRE(written == 3);

    // Source reads output with NL->CRNL translation: "OK\r\n"
    uint8_t readBuf[32] = {0};
    size_t readBytes = 0;
    status = sourceStream->Read(kstd::span<uint8_t>(readBuf, sizeof(readBuf)), readBytes);
    REQUIRE_FALSE(status);
    REQUIRE(readBytes == 4);
    REQUIRE(memcmp(readBuf, "OK\r\n", 4) == 0);
  }

  SECTION("KE_IO_FromObject adapters") {
    auto rawSink = kernel::CreateAnonymousKObject<kernel::KVttySinkObject>().value_or(nullptr);
    rawSink->vtty = vtty;
    auto adaptedSink = KE_IO_FromObject(rawSink).value_or(nullptr);
    REQUIRE(adaptedSink != nullptr);
    REQUIRE(adaptedSink->ops == &kernel::io::TtySinkOps);

    auto rawSource = kernel::CreateAnonymousKObject<kernel::KVttySourceObject>().value_or(nullptr);
    rawSource->vtty = vtty;
    auto adaptedSource = KE_IO_FromObject(rawSource).value_or(nullptr);
    REQUIRE(adaptedSource != nullptr);
    REQUIRE(adaptedSource->ops == &kernel::io::TtySourceOps);

    // Calling KE_IO_FromObject on an existing KIOObject returns it as is
    auto identity = KE_IO_FromObject(sourceStream).value_or(nullptr);
    REQUIRE(identity == sourceStream);
  }

  SECTION("Closing KIOObject closes stream and prevents further I/O") {
    REQUIRE_FALSE(sourceStream->Close());
    REQUIRE(sourceStream->isClosed);

    uint8_t buf[16] = {0};
    size_t transferred = 0;
    REQUIRE(sourceStream->Read(kstd::span<uint8_t>(buf, sizeof(buf)), transferred) == kernel::KernelError::DeviceError);
    REQUIRE(sourceStream->Write(kstd::span<const uint8_t>(buf, sizeof(buf)), transferred) == kernel::KernelError::DeviceError);
  }
}

TEST_CASE("Child TTY reader does not own the terminal endpoint", "[io][tty][standard-handles]") {
  EnsureObjectManagerInitialized();
  kernel::tty::VttyPtr tty(new kernel::tty::KVtty());
  auto terminal = KE_IO_CreateTtySinkStream(tty).value_or(nullptr);
  REQUIRE(terminal != nullptr);
  {
    auto reader = KE_IO_CreateTtySinkStream(tty).value_or(nullptr);
    REQUIRE(reader != nullptr);
    reader->blockingRead = true;
    reader->ownsTtyEndpoint = false;
    const uint8_t line[] = {'x', '\n'};
    REQUIRE(tty->source_write(line, sizeof(line)).value() == sizeof(line));
    uint8_t buffer[8]{};
    size_t transferred = 0;
    REQUIRE_FALSE(reader->Read(buffer, transferred));
    REQUIRE(transferred == sizeof(line));
    REQUIRE(memcmp(buffer, line, transferred) == 0);
    REQUIRE_FALSE(reader->Close());
    REQUIRE_FALSE(tty->is_sink_closed());
  }
  REQUIRE_FALSE(tty->is_sink_closed());
  const uint8_t output[] = {'o', 'k'};
  size_t transferred = 0;
  REQUIRE_FALSE(terminal->Write(output, transferred));
  REQUIRE(transferred == sizeof(output));
  REQUIRE_FALSE(terminal->Close());
  REQUIRE(tty->is_sink_closed());
}

TEST_CASE("TTY reader syscall creates an independent blocking input handle", "[io][tty]") {
  EnsureObjectManagerInitialized();
  auto process = kernel::CreateAnonymousKObject<kernel::KProcessObject>().value();
  auto thread = kernel::CreateAnonymousKObject<kernel::KThreadObject>().value();
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct ResetThread { ~ResetThread() { test_sched::SetCurrentThread(nullptr); } } reset;

  kernel::tty::VttyPtr tty(new kernel::tty::KVtty());
  auto sink = KE_IO_CreateTtySinkStream(tty).value();
  const auto access = kernel::ProcessHandleTable::HandleAccess::Read;
  const auto flags = kernel::ProcessHandleTable::HandleFlags::None;
  const auto sinkHandle = process->handles.Allocate(sink, access, flags).value();
  __KRN_TTY_CREATEREADER_V1 args{};
  args.sinkHandle = static_cast<uint32_t>(sinkHandle);
  REQUIRE_FALSE(handle_CreateReader_V1(static_cast<__KRN_TTY_CREATEREADER_V1 &&>(args)));
  auto pin = process->handles.Lookup(static_cast<kernel::KHandle>(args.readerHandle));
  REQUIRE(pin);
  auto reader = pin->object.As<kernel::KIOObject>();
  REQUIRE(reader);
  REQUIRE(reader->blockingRead);
  REQUIRE_FALSE(reader->ownsTtyEndpoint);
  const uint8_t input[] = {'x', '\n'};
  REQUIRE(tty->source_write(input, sizeof(input)).value() == sizeof(input));
  uint8_t output[2]{};
  size_t transferred = 0;
  REQUIRE_FALSE(reader->Read(output, transferred));
  REQUIRE(transferred == sizeof(input));
  REQUIRE(memcmp(input, output, sizeof(input)) == 0);
  REQUIRE_FALSE(process->handles.Close(static_cast<kernel::KHandle>(args.readerHandle)));
  reader = nullptr;
  pin = {};
  REQUIRE_FALSE(tty->is_sink_closed());
  args.sinkHandle = UINT32_MAX;
  REQUIRE(handle_CreateReader_V1(static_cast<__KRN_TTY_CREATEREADER_V1 &&>(args)) ==
          kernel::KernelError::InvalidHandle);
}

TEST_CASE("KIOObject Device stream dispatch", "[io][kioobject][device]") {
  EnsureObjectManagerInitialized();
  static uint8_t devStorage[64] = {0};
  memset(devStorage, 0xAB, sizeof(devStorage));

  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
  REQUIRE(driver != nullptr);

  driver->ReadAsync = kernel::io::ReadInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t offset,
                    kstd::span<uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    if (offset >= sizeof(devStorage)) {
      transferred = 0;
      return kernel::KernelError::OutOfRange;
    }
    const size_t available = sizeof(devStorage) - static_cast<size_t>(offset);
    const size_t toCopy = buffer.size() < available ? buffer.size() : available;
    memcpy(buffer.data(), devStorage + offset, toCopy);
    transferred = toCopy;
    return kernel::KernelError::Success;
  }>;

  driver->WriteAsync = kernel::io::WriteInline<+[](const kernel::KDevicePtr<kernel::KDevice> &, uint64_t offset,
                     kstd::span<const uint8_t> buffer, size_t &transferred) -> kstd::error_code {
    if (offset >= sizeof(devStorage)) {
      transferred = 0;
      return kernel::KernelError::OutOfRange;
    }
    const size_t available = sizeof(devStorage) - static_cast<size_t>(offset);
    const size_t toCopy = buffer.size() < available ? buffer.size() : available;
    memcpy(devStorage + offset, buffer.data(), toCopy);
    transferred = toCopy;
    return kernel::KernelError::Success;
  }>;

  auto device = KE_IO_CreateDevice(driver, 0, "TestDev", kernel::device_type::Disk, CreateDeviceFlags::None).value_or(nullptr);
  REQUIRE(device != nullptr);

  auto devStream = KE_IO_CreateDeviceStream(device, kernel::KIOObject::OpenMode::ReadWrite, "TestDevStream").value_or(nullptr);
  REQUIRE(devStream != nullptr);
  REQUIRE(devStream->ops == &kernel::io::DeviceOps);

  // Read initial pattern
  uint8_t readBuf[16] = {0};
  size_t transferred = 0;
  auto status = devStream->Read(kstd::span<uint8_t>(readBuf, sizeof(readBuf)), transferred);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == 16);
  REQUIRE(readBuf[0] == 0xAB);
  REQUIRE(devStream->offset == 16);

  // Write new data at current offset (16)
  const uint8_t writeBuf[4] = {1, 2, 3, 4};
  status = devStream->Write(kstd::span<const uint8_t>(writeBuf, sizeof(writeBuf)), transferred);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == 4);
  REQUIRE(devStream->offset == 20);
  REQUIRE(devStorage[16] == 1);
  REQUIRE(devStorage[17] == 2);
  REQUIRE(devStorage[18] == 3);
  REQUIRE(devStorage[19] == 4);
}

namespace {
void CountStop(void *context) { ++*static_cast<unsigned *>(context); }
}// namespace

TEST_CASE("removal runs down producers and interrupts the driver left behind", "[io][producer]") {
  FlightFixture fx;
  test_dispatch::Reset();
  unsigned stops = 0;
  kernel::KDeviceProducer forgotten{.stop = &CountStop, .context = &stops, .name = "forgotten"};
  kernel::KDeviceProducer unregistered{.stop = &CountStop, .context = &stops, .name = "unregistered"};
  kernel::KDeviceProducer noStop{};
  CHECK(KE_IO_RegisterProducer(fx.device, noStop) == kernel::KernelError::InvalidState);
  REQUIRE_FALSE(KE_IO_RegisterProducer(fx.device, forgotten));
  CHECK(KE_IO_RegisterProducer(fx.device, forgotten) == kernel::KernelError::InvalidState);
  REQUIRE_FALSE(KE_IO_RegisterProducer(fx.device, unregistered));
  KE_IO_UnregisterProducer(unregistered);

  auto routine = [](const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject> &, void *) {};
  using IsrRoutine = kernel::cfunc<void(const kernel::KObjectPtr<kernel::KInterruptServiceRoutineObject> &, void *)>;
  auto leaked = KE_IO_ConnectInterrupt(fx.device, 10, IsrRoutine(routine), nullptr);
  auto released = KE_IO_ConnectInterrupt(fx.device, 11, IsrRoutine(routine), nullptr);
  REQUIRE(leaked);
  REQUIRE(released);
  KE_IO_DisconnectInterrupt(11, *released);

  REQUIRE(KE_IO_BeginDeviceRemoval(fx.device->id));
  kernel::KDeviceProducer late{.stop = &CountStop, .context = &stops, .name = "late"};
  CHECK(KE_IO_RegisterProducer(fx.device, late) == kernel::KernelError::DeviceNotReady);

  CHECK(kernel::io::RundownProducers(fx.device) == 2);
  CHECK(stops == 1);
  CHECK_FALSE(forgotten.registered);
  // The leaked IRQ is disconnected: its source is gone.
  CHECK(KE_DISPATCH_EnqueueInterrupt({42, 10, 1, 0}) == kernel::KernelError::InvalidArgument);
  CHECK(kernel::io::RundownProducers(fx.device) == 0);
}

namespace {
kernel::io::DriverRequestQueue testQueue;
kernel::io::DriverRequestQueue *TestQueue(const kernel::KDevicePtr<kernel::KDevice> &) { return &testQueue; }
void CompleteRead(const kernel::KDevicePtr<kernel::KDevice> &, kernel::BaseAsyncIoRequest &req) {
  KE_IO_Complete(req.handle, {}, 1, kernel::IoCompletionFlags::None);
}
}// namespace

TEST_CASE("driver request queue runs inline without a worker and rejects after stop", "[io][request-queue]") {
  FlightFixture fx;
  fx.driver->ReadAsync = kernel::io::QueueRequest<TestQueue, kernel::IORead>;
  // Hosted tests create no threads: the queue stays inline and unregistered.
  CHECK(testQueue.Start(fx.device, &CompleteRead));
  CHECK_FALSE(testQueue.HasWorker());
  uint8_t buffer[1]{};
  REQUIRE(KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr));
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK_FALSE(flightRecord.status);
  CHECK(kernel::io::RundownProducers(fx.device) == 0);

  testQueue.Stop();
  REQUIRE(KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr));
  CHECK(kernel::io::detail::DrainCompletions() == 1);
  CHECK(flightRecord.status == kernel::KernelError::DeviceNotReady);
}

TEST_CASE("flight table resize keeps old handles stale", "[io][async-resize]") {
  FlightFixture fx;
  fx.driver->ReadAsync = HoldRead;
  uint8_t buffer[1]{};
  CHECK(kernel::io::ResizeFlightTable(kernel::io::kMinFlightSlots - 1) == kernel::KernelError::InvalidArgument);
  CHECK(kernel::io::ResizeFlightTable(kernel::io::kMaxFlightSlots + 1) == kernel::KernelError::InvalidArgument);

  const auto held = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(held);
  CHECK(kernel::io::ResizeFlightTable(32) == kernel::KernelError::Retry);
  KE_IO_Complete(*held, {}, 1, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 1);

  REQUIRE_FALSE(kernel::io::ResizeFlightTable(32));
  CHECK(kernel::io::FlightSlotCount() == 32);
  CHECK(KE_IO_CancelAsync(*held) == kernel::IoCancelResult::NotFound);
  const auto next = KE_IO_ReadDeviceAsync(fx.device->id, {}, 0, buffer, kernel::AsyncRequestFlags::None, &RecordFlight, nullptr);
  REQUIRE(next);
  CHECK(next->generation > held->generation);
  // A completion for the old handle must not retire the new flight.
  KE_IO_Complete(*held, {}, 1, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 0);
  KE_IO_Complete(*next, {}, 1, kernel::IoCompletionFlags::None);
  CHECK(kernel::io::detail::DrainCompletions() == 1);

  REQUIRE_FALSE(kernel::io::ResizeFlightTable(kernel::io::kBootFlightSlots));
  CHECK(kernel::io::FlightSlotCount() == kernel::io::kBootFlightSlots);
}
