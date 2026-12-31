#include <catch2/catch_test_macros.hpp>

#include "ob_test_support.hpp"
#include <kernel/io/flights.hpp>
#include <kernel/ob/event_broadcaster.hpp>

#define DriverEntry VolMgrStackTestDriverEntry
#include "../../../drivers/volmgr/volmgr.cpp"
#undef DriverEntry

namespace {
int readCalls = 0;

kstd::error_code ReadUnavailable(const kernel::KDevicePtr<kernel::KDevice> &,
                                 uint64_t, kstd::span<uint8_t>, size_t &transferred) {
  ++readCalls;
  transferred = 0;
  return kernel::KernelError::DeviceError;
}
}// namespace

TEST_CASE("VolMgr starts and rescans its own filter above another filter", "[volmgr][start]") {
  EnsureObjectManagerInitialized();
  readCalls = 0;
  auto diskDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  diskDriver->ReadAsync = kernel::io::ReadInline<ReadUnavailable>;
  auto disk = KE_IO_CreateDevice(diskDriver, 0, {}, kernel::device_type::Disk).value();
  auto otherDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  auto other = KE_IO_CreateDevice(otherDriver, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(other, disk));

  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  REQUIRE_FALSE(VolMgr_AddDevice(driver, disk));
  auto filter = KE_IO_AcquireUpperDevice(other->id).Ptr();
  REQUIRE(filter);
  REQUIRE(VolMgr_StartDevice(filter) == kernel::KernelError::DeviceError);
  CHECK(readCalls == 1);

  kernel::event::broadcast_sync(
      kernel::event::make_source(disk),
      kernel::event::make_event_code(KE_PNP_EventCategory(), kernel::pnp::DeviceEvent::MediaChanged));
  CHECK(readCalls == 2);
  filter->deviceExtension.as<VolMgrFdoContext>()->mediaInterest = {};
}

namespace {
uint64_t diskReadOffset = 0;

kstd::error_code DiskRead(const kernel::KDevicePtr<kernel::KDevice> &, uint64_t offset,
                          kstd::span<uint8_t> buffer, size_t &transferred) {
  diskReadOffset = offset;
  for (auto &byte: buffer) byte = 0xd5;
  transferred = buffer.size();
  return {};
}

kstd::error_code DiskMedia(const kernel::KDevicePtr<kernel::KDevice> &, kernel::KDiskMediaInfo &info) {
  info = {.sectorSize = 512, .sectorCount = 1000, .removable = true};
  return {};
}
}// namespace

TEST_CASE("VolMgr forwards volume IO as child flights to its disk", "[volmgr][async]") {
  EnsureObjectManagerInitialized();
  auto diskDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  diskDriver->ReadAsync = kernel::io::ReadInline<DiskRead>;
  diskDriver->GetMediaInfoAsync = kernel::io::GetMediaInfoInline<DiskMedia>;
  auto disk = KE_IO_CreateDevice(diskDriver, 0, {}, kernel::device_type::Disk).value();

  auto volumeDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  volumeDriver->ReadAsync = volmgr::VolMgr_ReadAsync;
  volumeDriver->GetMediaInfoAsync = volmgr::VolMgr_GetMediaInfoAsync;
  volumeDriver->FlushAsync = volmgr::VolMgr_FlushAsync;
  auto volume = KE_IO_CreateDeviceWithContext<volmgr::VolumeContext>(volumeDriver, "VolMgrAsyncVolume",
                                                                    kernel::device_type::Volume).value();
  auto *ctx = KE_IO_GetDeviceContext<volmgr::VolumeContext>(volume);
  ctx->disk = disk;
  ctx->baseOffsetBytes = 1024;
  ctx->lengthBytes = 4096;

  uint8_t buffer[512]{};
  size_t transferred = 0;
  REQUIRE_FALSE(KE_IO_ReadDevice(volume, 512, buffer, transferred));
  CHECK(diskReadOffset == 1536);
  CHECK(transferred == sizeof(buffer));
  CHECK(buffer[0] == 0xd5);
  CHECK(KE_IO_ReadDevice(volume, 4096, buffer, transferred));

  kernel::KDiskMediaInfo info{};
  REQUIRE_FALSE(KE_IO_GetMediaInfo(volume, info));
  CHECK(info.sectorCount == 8);
  CHECK(info.removable);
  // The disk has no flush handler: success, forwarded through a child flight.
  CHECK_FALSE(KE_IO_FlushMedia(volume));

  // A disk under removal rejects the child; the parent completes with that error.
  REQUIRE(KE_IO_BeginDeviceRemoval(disk->id));
  CHECK(KE_IO_ReadDevice(volume, 0, buffer, transferred) == kernel::KernelError::DeviceNotReady);
  CHECK(volume->InFlightIoOperations() == 0);
  CHECK(disk->InFlightIoOperations() == 0);
  ctx->disk = nullptr;
}

namespace {
kernel::IoFlightHandle heldDiskRead{};
struct ParentResult {
  unsigned calls{0};
  kstd::error_code status{};
  kernel::IoCompletionFlags flags{};
};

void HoldDiskRead(const kernel::KDevicePtr<kernel::KDevice> &, kernel::IORead &req) { heldDiskRead = req.handle; }

kernel::IoCancelResult CancelDiskRead(const kernel::KDevicePtr<kernel::KDevice> &, kernel::BaseAsyncIoRequest &req) {
  KE_IO_Complete(req.handle, kernel::KernelError::Timeout, 0, kernel::IoCompletionFlags::Cancelled);
  return kernel::IoCancelResult::CancelledNow;
}

void RecordParent(void *cookie, kernel::IoFlightHandle, kstd::error_code status, size_t, kernel::IoCompletionFlags flags) {
  auto *result = static_cast<ParentResult *>(cookie);
  ++result->calls;
  result->status = status;
  result->flags = flags;
}
}// namespace

TEST_CASE("VolMgr cancels a volume request through its child flight", "[volmgr][async]") {
  EnsureObjectManagerInitialized();
  kernel::io::detail::AcceptFlightsWithoutWorker();
  REQUIRE(kernel::io::detail::DrainCompletions() == 0);
  auto diskDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  diskDriver->ReadAsync = HoldDiskRead;
  diskDriver->CancelIo = CancelDiskRead;
  auto disk = KE_IO_CreateDevice(diskDriver, 0, {}, kernel::device_type::Disk).value();

  auto volumeDriver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  volumeDriver->ReadAsync = volmgr::VolMgr_ReadAsync;
  volumeDriver->CancelIo = volmgr::VolMgr_CancelIo;
  auto volume = KE_IO_CreateDeviceWithContext<volmgr::VolumeContext>(volumeDriver, "VolMgrCancelVolume",
                                                                    kernel::device_type::Volume).value();
  auto *ctx = KE_IO_GetDeviceContext<volmgr::VolumeContext>(volume);
  ctx->disk = disk;
  ctx->lengthBytes = 4096;

  uint8_t buffer[512]{};
  ParentResult result{};
  heldDiskRead = {};
  const auto parent = KE_IO_ReadDeviceAsync(volume->id, {}, 0, buffer, kernel::AsyncRequestFlags::None,
                                            &RecordParent, &result);
  REQUIRE(parent);
  REQUIRE(heldDiskRead.IsValid());

  CHECK(KE_IO_CancelAsync(*parent) == kernel::IoCancelResult::CancellationSent);
  // The child notifies first; its callback completes the parent.
  CHECK(kernel::io::detail::DrainCompletions() == 2);
  CHECK(result.calls == 1);
  CHECK(result.status == kernel::KernelError::Timeout);
  CHECK(result.flags == kernel::IoCompletionFlags::Cancelled);
  CHECK(KE_IO_CancelAsync(*parent) == kernel::IoCancelResult::NotFound);
  CHECK(volume->InFlightIoOperations() == 0);
  CHECK(disk->InFlightIoOperations() == 0);
  ctx->disk = nullptr;
}
