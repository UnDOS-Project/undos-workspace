#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <kernel/configuration_manager.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/kobject/KConfigurationRoot.hpp>
#include <kernel/pnp/configuration_manager.hpp>
#include <kernel/pnp/pnp_manager.hpp>
#include <kernel/pci.hpp>
#include <kernel/resource.hpp>
#include <kernel/vfs.hpp>

#include <cstdio>
#include <vector>

#include "configuration_manager_io.hpp"
#include "fake_disk.hpp"
#include "fake_disk_file_backend.hpp"
#include "ob_test_support.hpp"
#include "pnp_internal.hpp"
#include "pnp_enum_hive_fixture.hpp"

namespace kernel::pnp::detail {
Mutex s_bindLock;
Mutex s_queueLock;
kstd::list<PnpWorkItem> s_workQueue;
kstd::list<PnpWorkItem> s_unboundDevices;
KDispatcherHeader s_workAvailable{};

void RequestDriverLoad(const kstd::string &) {}
}// namespace kernel::pnp::detail

namespace {
int enumerateCalls = 0;
int interestCalls = 0;
int startCalls = 0;
kstd::error_code startResult{};
kernel::KDevicePtr<kernel::KDevice> startedDevice;
std::vector<kernel::KDevice *> removedDevices;
kernel::KDevice *removeFailure = nullptr;
bool removalSawRemovedState = true;
constexpr auto successType = kernel::DeviceType::from_literal("pnp-start-success");
constexpr auto noFilterType = kernel::DeviceType::from_literal("pnp-start-no-filter");
constexpr auto lateFailureType = kernel::DeviceType::from_literal("pnp-start-late-failure");
constexpr auto pciTestType = kernel::DeviceType::from_literal("pnp-pci-owner");

kstd::error_code AttachBus(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                           const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto lower = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown);
  if (!lower) return lower.error();
  if (const auto attached = KE_IO_AttachFilterDevice(*lower, pdo); !attached) return attached.error();
  const auto fdo = KE_IO_CreateBus(driver, 0, {});
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachInterest(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                                const kernel::KDevicePtr<kernel::KDevice> &lower) {
  ++interestCalls;
  const auto filter = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown);
  if (!filter) return filter.error();
  const auto attached = KE_IO_AttachFilterDevice(*filter, lower);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachDisk(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                            const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Disk);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachPciTestDevice(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                                    const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, pciTestType);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachSuccessDevice(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                                     const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, successType);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachNoFilterDevice(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                                      const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, noFilterType);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachLateFailureDevice(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                                        const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, lateFailureType);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code AttachNothing(const kernel::KObjectPtr<kernel::KDriverObject> &,
                               const kernel::KDevicePtr<kernel::KDevice> &) {
  ++interestCalls;
  return {};
}

kstd::error_code Start(const kernel::KDevicePtr<kernel::KDevice> &device) {
  ++startCalls;
  startedDevice = device;
  return startResult;
}

kstd::error_code StartSuccessfully(const kernel::KDevicePtr<kernel::KDevice> &) {
  ++startCalls;
  return {};
}

kstd::error_code QueryPciInfo(const kernel::KDevicePtr<kernel::KDevice> &,
                              uint32_t code, kstd::span<const uint8_t>,
                              kstd::span<uint8_t> output, size_t &transferred) {
  transferred = 0;
  if (code != kernel::pci::IOCTL_PCI_GET_DEVICE_INFO) return kernel::KernelError::Unsupported;
  if (output.size() < sizeof(kernel::pci::DeviceInfo)) return kernel::KernelError::BufferTooSmall;
  kernel::pci::DeviceInfo info{};
  info.vendorId = 0x1013;
  __builtin_memcpy(output.data(), &info, sizeof(info));
  transferred = sizeof(info);
  return {};
}

kstd::error_code StartWithPciQuery(const kernel::KDevicePtr<kernel::KDevice> &device) {
  ++startCalls;
  startedDevice = device;
  const auto acquiredPdo = KE_IO_AcquireStackPdo(device->id);
  const auto &pdo = acquiredPdo.Ptr();
  if (!pdo) return kernel::KernelError::InvalidState;
  kernel::pci::DeviceInfo info{};
  if (const auto error = kernel::pci::GetDeviceInfo(pdo, info)) return error;
  return info.vendorId == 0x1013 ? kstd::error_code{} : kernel::KernelError::DeviceError;
}

kstd::error_code FunctionControl(const kernel::KDevicePtr<kernel::KDevice> &,
                                 uint32_t code, kstd::span<const uint8_t>,
                                 kstd::span<uint8_t>, size_t &transferred) {
  transferred = 0;
  return code == 42 ? kstd::error_code{} : kernel::KernelError::Unsupported;
}

kstd::error_code Remove(const kernel::KDevicePtr<kernel::KDevice> &device) {
  removedDevices.push_back(device.get());
  removalSawRemovedState &= device->pnpState == kernel::KPnpState::Removed;
  return device.get() == removeFailure ? kernel::KernelError::DeviceError : kstd::error_code{};
}

kernel::KObjectPtr<kernel::KDriverObject> MakeDriver(const char *name) {
  return kernel::CreateKObject<kernel::KDriverObject>(name).value();
}
}// namespace

UNDOS_KERNEL_API_DEF kstd::error_code KE_PNP_EnumerateBus(
    const kernel::KDevicePtr<kernel::KDeviceBus> &) noexcept {
  ++enumerateCalls;
  return {};
}

namespace {
struct CapturedResource {
  kernel::ResourceType type{};
  uint64_t start = 0;
  uint64_t length = 0;
  uint16_t flags = 0;
};

struct StubRequirementsList {
  std::vector<CapturedResource> resources;
};

std::vector<CapturedResource> lastAssignedResources;
bool lastAssignedHadList = false;
kstd::error_code assignResult{};
kernel::KDevice *lastAssignedDevice = nullptr;
}// namespace

UNDOS_KERNEL_API_DEF kstd::expected<kernel::IoResourceRequirementsList *, kstd::error_code>
KE_RES_CreateRequirementsList(kernel::DeviceType) noexcept {
  return reinterpret_cast<kernel::IoResourceRequirementsList *>(new StubRequirementsList{});
}

UNDOS_KERNEL_API_DEF kstd::expected<kernel::IoResourceList *, kstd::error_code>
KE_RES_AddAlternative(kernel::IoResourceRequirementsList *req) noexcept {
  return reinterpret_cast<kernel::IoResourceList *>(req);
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddPort(
    kernel::IoResourceList *list, uint32_t start, uint32_t length,
    kernel::ResourceOption, kernel::ResourceShare) noexcept {
  reinterpret_cast<StubRequirementsList *>(list)->resources.push_back(
      {kernel::ResourceType::Port, start, length});
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddMemory(
    kernel::IoResourceList *list, uint32_t start, uint32_t length,
    kernel::ResourceOption, kernel::ResourceShare) noexcept {
  reinterpret_cast<StubRequirementsList *>(list)->resources.push_back(
      {kernel::ResourceType::Memory, start, length});
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddInterrupt(
    kernel::IoResourceList *list, uint32_t irq,
    kernel::ResourceOption, kernel::ResourceShare) noexcept {
  reinterpret_cast<StubRequirementsList *>(list)->resources.push_back(
      {kernel::ResourceType::Interrupt, irq, 1});
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AddDma(
    kernel::IoResourceList *list, uint32_t dma,
    kernel::ResourceOption, kernel::ResourceShare) noexcept {
  reinterpret_cast<StubRequirementsList *>(list)->resources.push_back(
      {kernel::ResourceType::Dma, dma, 1});
  return {};
}

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_SetLastDescriptorFlags(kernel::IoResourceList *list,
                                                                    uint16_t flags) noexcept {
  auto *stub = reinterpret_cast<StubRequirementsList *>(list);
  if (!stub || stub->resources.empty()) return kernel::KernelError::InvalidArgument;
  stub->resources.back().flags |= flags;
  return {};
}

namespace {
// Minimal stand-in for the arbiter (resource_manager.cpp is not linked here):
// each device's grant is every resource of its requirements list. Overlap is
// a conflict only when a test enables fakeConflicts.
struct FakeGrant {
  kernel::KDevice *device;
  std::vector<CapturedResource> resources;
};
std::vector<FakeGrant> fakeGrants;
bool fakeConflicts = false;
int releaseCalls = 0;

FakeGrant *FindFakeGrant(const kernel::KDevice *device) {
  for (auto &grant: fakeGrants)
    if (grant.device == device) return &grant;
  return nullptr;
}

void DropFakeGrant(const kernel::KDevice *device) {
  std::erase_if(fakeGrants, [&](const FakeGrant &grant) { return grant.device == device; });
}

bool Overlaps(const CapturedResource &a, const CapturedResource &b) {
  return a.type == b.type && a.start < b.start + b.length && b.start < a.start + a.length;
}

void ResetFakeArbiter() {
  fakeGrants.clear();
  fakeConflicts = false;
  releaseCalls = 0;
  assignResult = {};
}

// The fake arbiter is process-wide and Catch2 runs test cases in random
// order. Grants and fakeConflicts left by one test case must not make a
// later test case see a resource conflict.
struct FakeArbiterResetListener : Catch::EventListenerBase {
  using EventListenerBase::EventListenerBase;
  void testCaseStarting(Catch::TestCaseInfo const &) override { ResetFakeArbiter(); }
};
}// namespace

CATCH_REGISTER_LISTENER(FakeArbiterResetListener)

UNDOS_KERNEL_API_DEF kstd::error_code KE_RES_AssignResources(
    const kernel::KDevicePtr<kernel::KDevice> &device, kernel::IoResourceRequirementsList *req) noexcept {
  lastAssignedDevice = device.get();
  lastAssignedResources.clear();
  lastAssignedHadList = req != nullptr;
  if (req) {
    lastAssignedResources = reinterpret_cast<StubRequirementsList *>(req)->resources;
  }
  DropFakeGrant(device.get());
  if (assignResult) return assignResult;
  if (fakeConflicts) {
    for (const auto &grant: fakeGrants)
      for (const auto &held: grant.resources)
        for (const auto &wanted: lastAssignedResources)
          if (Overlaps(held, wanted)) return kernel::KernelError::ResourceConflict;
  }
  fakeGrants.push_back({device.get(), lastAssignedResources});
  return {};
}

UNDOS_KERNEL_API_DEF void KE_RES_ReleaseResources(const kernel::KDevicePtr<kernel::KDevice> &device) noexcept {
  ++releaseCalls;
  const auto *grant = FindFakeGrant(device.get());
  if (!grant) return;
  // Same contract as resource_manager.cpp: PnP sees the dropped grant.
  std::vector<kernel::CmPartialResourceDescriptor> nodes(grant->resources.size());
  kernel::CmResourceList released;
  for (size_t i = 0; i < nodes.size(); ++i) {
    nodes[i].type = grant->resources[i].type;
    nodes[i].flags = grant->resources[i].flags;
    nodes[i].start = static_cast<uint32_t>(grant->resources[i].start);
    nodes[i].length = static_cast<uint32_t>(grant->resources[i].length);
    released.descriptors.push_back(&nodes[i]);
  }
  DropFakeGrant(device.get());
  kernel::pnp::detail::RetryConflictingDevices(released);
}

kstd::vector<kernel::pnp::detail::ConflictWindow> kernel::pnp::detail::RequirementWindows(
    const kernel::IoResourceRequirementsList *requirements) {
  kstd::vector<ConflictWindow> windows;
  if (!requirements) return windows;
  for (const auto &resource: reinterpret_cast<const StubRequirementsList *>(requirements)->resources)
    windows.push_back({.type = resource.type,
                       .flags = resource.flags,
                       .start = static_cast<uint32_t>(resource.start),
                       .end = static_cast<uint32_t>(resource.start + (resource.length ? resource.length - 1 : 0))});
  return windows;
}

UNDOS_KERNEL_API_DEF bool KE_RES_CopyAssigned(const kernel::KDevicePtr<kernel::KDevice> &device,
                                              kernel::ResourceType type, size_t index,
                                              kernel::CmPartialResourceDescriptor &out) noexcept {
  const auto *grant = FindFakeGrant(device.get());
  if (!grant) return false;
  for (const auto &resource: grant->resources) {
    if (resource.type != type) continue;
    if (index-- != 0) continue;
    out.type = resource.type;
    out.start = static_cast<uint32_t>(resource.start);
    out.length = static_cast<uint32_t>(resource.length);
    out.translatedStart = out.start;
    return true;
  }
  return false;
}
UNDOS_KERNEL_API_DEF void KE_RES_FreeRequirementsList(kernel::IoResourceRequirementsList *req) noexcept {
  delete reinterpret_cast<StubRequirementsList *>(req);
}

TEST_CASE("PnP dispatches removal top-down once even when a callback fails", "[pnp][remove]") {
  EnsureObjectManagerInitialized();
  removedDevices.clear();
  removalSawRemovedState = true;
  auto driver = MakeDriver("PnpRemoveCallbacks");
  driver->RemoveDevice = Remove;
  auto pdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value();
  auto middle = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value();
  auto upper = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(middle, pdo));
  REQUIRE(KE_IO_AttachFilterDevice(upper, pdo));
  pdo->pnpState = kernel::KPnpState::Started;
  middle->pnpState = kernel::KPnpState::StoppedStartFailed;
  removeFailure = middle.get();

  CHECK(KE_PNP_RemoveDeviceAndWait(pdo) == kernel::KernelError::DeviceError);
  CHECK(removedDevices == std::vector<kernel::KDevice *>{upper.get(), middle.get(), pdo.get()});
  CHECK(removalSawRemovedState);
  CHECK(pdo->pnpState == kernel::KPnpState::Removed);
  CHECK(middle->pnpState == kernel::KPnpState::Removed);
  CHECK(upper->pnpState == kernel::KPnpState::Removed);

  removeFailure = nullptr;
  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(pdo));
  CHECK(removedDevices.size() == 3);
}

TEST_CASE("PnP preserves the PDO owner and bus interface after binding", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  startCalls = 0;

  auto enumerator = MakeDriver("PnpPciEnumerator");
  enumerator->BusControl = QueryPciInfo;
  auto function = MakeDriver("PnpPciFunction");
  function->AddDevice = AttachPciTestDevice;
  function->StartDevice = StartWithPciQuery;
  function->DeviceControlAsync = kernel::io::ControlInline<FunctionControl>;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(function));

  auto pdo = KE_IO_CreateDevice(enumerator, 0, {}, kernel::device_type::Unknown).value();
  auto intermediateDriver = MakeDriver("PnpPciIntermediate");
  auto intermediate = KE_IO_CreateDevice(intermediateDriver, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(intermediate, pdo));
  pdo->hardwareId = "PnpPciFunction";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  REQUIRE(KE_IO_AcquireUpperDevice(intermediate->id).Ptr());
  const auto fdo = KE_IO_AcquireUpperDevice(intermediate->id).Ptr();
  CHECK(pdo->driverObject.get() == enumerator.get());
  CHECK(intermediate->driverObject.get() == intermediateDriver.get());
  CHECK(fdo->driverObject.get() == function.get());
  CHECK(startedDevice.get() == fdo.get());
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(startCalls == 1);
  kernel::pci::DeviceInfo info{};
  REQUIRE_FALSE(kernel::pci::GetDeviceInfo(pdo, info));
  CHECK(info.vendorId == 0x1013);
  size_t transferred = 0;
  CHECK_FALSE(KE_IO_ControlDevice(fdo, 42, {}, {}, transferred));
}

TEST_CASE("PnP does not start a function driver that attaches no device", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  startCalls = 0;
  startedDevice = nullptr;
  auto driver = MakeDriver("PnpMissingFdo");
  driver->AddDevice = AttachNothing;
  driver->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(driver));

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpMissingFdo";
  CHECK_FALSE(KE_IO_AcquireStackPdo(pdo->id));
  CHECK_FALSE(KE_IO_AcquireStackPdo(kernel::InvalidDeviceId));
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(startCalls == 0);
  CHECK_FALSE(startedDevice);
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedStartFailed);
}

TEST_CASE("PnP stops function startup when StartDevice fails", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  enumerateCalls = 0;
  interestCalls = 0;
  startCalls = 0;
  startedDevice = nullptr;
  startResult = kernel::KernelError::DeviceError;

  auto driver = MakeDriver("PnpStartFailure");
  driver->AddDevice = AttachBus;
  driver->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(driver));

  auto interest = MakeDriver("PnpStartFailureInterest");
  interest->AddDevice = AttachInterest;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(kernel::device_type::Bus, interest));

  auto enumerator = MakeDriver("PnpStartFailureEnumerator");
  auto pdo = KE_IO_CreateDevice(enumerator, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpStartFailure";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(pdo->driverObject.get() == enumerator.get());
  REQUIRE(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  REQUIRE(KE_IO_AcquireUpperDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr()->id).Ptr());
  REQUIRE(startedDevice.get() == KE_IO_AcquireUpperDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr()->id).Ptr().get());
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(KE_IO_AcquireUpperDevice(pdo->id).Ptr()->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(KE_IO_AcquireUpperDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr()->id).Ptr()->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(enumerateCalls == 0);
  CHECK(interestCalls == 0);
  CHECK(startCalls == 1);
}

TEST_CASE("PnP marks the entire stack failed when an interest fails to start", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  interestCalls = 0;
  startCalls = 0;
  startedDevice = nullptr;
  startResult = kernel::KernelError::DeviceError;

  auto function = MakeDriver("PnpInterestFailure");
  function->AddDevice = AttachDisk;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(function));

  auto precedingInterest = MakeDriver("PnpInterestBeforeFailure");
  precedingInterest->AddDevice = AttachInterest;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(kernel::device_type::Disk, precedingInterest));

  auto interest = MakeDriver("PnpInterestFailureFilter");
  interest->AddDevice = AttachInterest;
  interest->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(kernel::device_type::Disk, interest));

  auto nextInterest = MakeDriver("PnpInterestAfterFailure");
  nextInterest->AddDevice = AttachInterest;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(kernel::device_type::Disk, nextInterest));

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpInterestFailure";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  const auto fdo = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(fdo);
  const auto precedingFilter = KE_IO_AcquireUpperDevice(fdo->id).Ptr();
  REQUIRE(precedingFilter);
  const auto failedFilter = KE_IO_AcquireUpperDevice(precedingFilter->id).Ptr();
  REQUIRE(failedFilter);
  CHECK(interestCalls == 2);
  CHECK(startCalls == 1);
  CHECK(startedDevice.get() == failedFilter.get());
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(fdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(precedingFilter->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(failedFilter->pnpState == kernel::KPnpState::StoppedStartFailed);
}

TEST_CASE("PnP fails the stack when an interest fails after earlier starts succeed", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  interestCalls = 0;
  startCalls = 0;
  startedDevice = nullptr;
  startResult = kernel::KernelError::DeviceError;

  auto function = MakeDriver("PnpLateStartFailure");
  function->AddDevice = AttachLateFailureDevice;
  function->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(function));

  auto precedingInterest = MakeDriver("PnpLateStartSuccessInterest");
  precedingInterest->AddDevice = AttachInterest;
  precedingInterest->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(lateFailureType, precedingInterest));

  auto failedInterest = MakeDriver("PnpLateStartFailureInterest");
  failedInterest->AddDevice = AttachInterest;
  failedInterest->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(lateFailureType, failedInterest));

  auto nextInterest = MakeDriver("PnpLateStartSkippedInterest");
  nextInterest->AddDevice = AttachInterest;
  nextInterest->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(lateFailureType, nextInterest));

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpLateStartFailure";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  const auto fdo = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(fdo);
  const auto precedingFilter = KE_IO_AcquireUpperDevice(fdo->id).Ptr();
  REQUIRE(precedingFilter);
  const auto failedFilter = KE_IO_AcquireUpperDevice(precedingFilter->id).Ptr();
  REQUIRE(failedFilter);
  CHECK_FALSE(KE_IO_AcquireUpperDevice(failedFilter->id).Ptr());
  CHECK(interestCalls == 2);
  CHECK(startCalls == 3);
  CHECK(startedDevice.get() == failedFilter.get());
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(fdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(precedingFilter->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(failedFilter->pnpState == kernel::KPnpState::StoppedStartFailed);
}

TEST_CASE("PnP continues normal startup when callbacks succeed", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  interestCalls = 0;
  startCalls = 0;
  startedDevice = nullptr;
  startResult = {};

  auto function = MakeDriver("PnpStartSuccess");
  function->AddDevice = AttachSuccessDevice;
  function->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(function));

  auto interest = MakeDriver("PnpStartSuccessFilter");
  interest->AddDevice = AttachInterest;
  interest->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(successType, interest));

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpStartSuccess";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  const auto fdo = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(fdo);
  REQUIRE(KE_IO_AcquireUpperDevice(fdo->id).Ptr());
  CHECK(startedDevice.get() == KE_IO_AcquireUpperDevice(fdo->id).Ptr().get());
  CHECK(startCalls == 2);
  CHECK(interestCalls == 1);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(fdo->pnpState == kernel::KPnpState::Started);
  CHECK(KE_IO_AcquireUpperDevice(fdo->id).Ptr()->pnpState == kernel::KPnpState::Started);
}

TEST_CASE("An interest that attaches no filter is not started", "[pnp][start]") {
  EnsureObjectManagerInitialized();
  interestCalls = 0;
  startCalls = 0;
  startedDevice = nullptr;
  startResult = kernel::KernelError::DeviceError;

  auto function = MakeDriver("PnpStartNoFilter");
  function->AddDevice = AttachNoFilterDevice;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(function));

  auto interest = MakeDriver("PnpStartNoFilterInterest");
  interest->AddDevice = AttachNothing;
  interest->StartDevice = Start;
  REQUIRE_FALSE(KE_PNP_RegisterDeviceInterest(noFilterType, interest));

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpStartNoFilter";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  const auto fdo = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(fdo);
  CHECK_FALSE(KE_IO_AcquireUpperDevice(fdo->id).Ptr());
  CHECK(interestCalls == 1);
  CHECK(startCalls == 0);
  CHECK_FALSE(startedDevice);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(fdo->pnpState == kernel::KPnpState::Started);
}

namespace {
kstd::error_code AttachAudio(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                             const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Audio);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

}// namespace

TEST_CASE("Enum per-instance Disabled flag prevents driver binding", "[pnp][enum]") {
  PnpEnumHiveFixture fx("disabled");
  startCalls = 0;

  auto drv = MakeDriver("PnpEnumDisabledDrv");
  drv->AddDevice = AttachAudio;
  drv->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));

  auto busKey = KE_CM_CreateKey(fx.enumKey, "ISAPNP", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto devKey = KE_CM_CreateKey(busKey, "CTL0025", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto instKey = KE_CM_CreateKey(devKey, "12345678_00", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(instKey, "Disabled", "1");

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpEnumDisabledDrv";
  pdo->instanceId = "ISAPNP/CTL0025/12345678_00";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(startCalls == 0);
  CHECK_FALSE(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
}

TEST_CASE("Enum per-instance Service, LogConf, and Device Parameters apply to a device", "[pnp][enum]") {
  PnpEnumHiveFixture fx("override");
  startCalls = 0;
  lastAssignedResources.clear();
  lastAssignedHadList = false;

  auto overrideDrv = MakeDriver("PnpEnumOverrideDrv");
  overrideDrv->AddDevice = AttachAudio;
  overrideDrv->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(overrideDrv));

  auto defaultDrv = MakeDriver("PnpEnumDefaultDrv");
  defaultDrv->AddDevice = AttachAudio;
  defaultDrv->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(defaultDrv));

  auto busKey = KE_CM_CreateKey(fx.enumKey, "ISAPNP", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto devKey = KE_CM_CreateKey(busKey, "CTL0025", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto instKey = KE_CM_CreateKey(devKey, "AABBCCDD_00", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(instKey, "Service", "PnpEnumOverrideDrv");
  auto logConf = KE_CM_CreateKey(instKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(logConf, "IoPorts", "0x220-0x22F, 0x330-0x331");
  fx.SetString(logConf, "Irq", "5");
  fx.SetString(logConf, "Dma", "1, 5");
  auto paramsKey = KE_CM_CreateKey(instKey, "Device Parameters", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(paramsKey, "Volume", "75");

  // Sibling instance with identically named LogConf and Device Parameters
  // subkeys: verify path-derived CFG1 hashes isolate sibling subtrees.
  auto siblingKey = KE_CM_CreateKey(devKey, "11223344_00", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto siblingLogConf = KE_CM_CreateKey(siblingKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(siblingLogConf, "IoPorts", "0x240-0x24F");
  auto siblingParams = KE_CM_CreateKey(siblingKey, "Device Parameters", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(siblingParams, "Volume", "40");

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = "PnpEnumDefaultDrv";
  pdo->instanceId = "ISAPNP/CTL0025/AABBCCDD_00";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  const auto fdo = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(fdo);
  CHECK(fdo->driverObject.get() == overrideDrv.get());
  CHECK(startCalls == 1);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);

  // Verify LogConf descriptors were passed to KE_RES_AssignResources.
  REQUIRE(lastAssignedHadList);
  REQUIRE(lastAssignedResources.size() == 5);
  CHECK(lastAssignedResources[0].type == kernel::ResourceType::Port);
  CHECK(lastAssignedResources[0].start == 0x220);
  CHECK(lastAssignedResources[0].length == 0x10);
  CHECK(lastAssignedResources[1].type == kernel::ResourceType::Port);
  CHECK(lastAssignedResources[1].start == 0x330);
  CHECK(lastAssignedResources[1].length == 2);
  CHECK(lastAssignedResources[2].type == kernel::ResourceType::Interrupt);
  CHECK(lastAssignedResources[2].start == 5);
  CHECK(lastAssignedResources[3].type == kernel::ResourceType::Dma);
  CHECK(lastAssignedResources[3].start == 1);
  CHECK(lastAssignedResources[4].type == kernel::ResourceType::Dma);
  CHECK(lastAssignedResources[4].start == 5);

  // Verify KE_PNP_OpenDeviceParametersKey works from the FDO.
  const auto openedParams = KE_PNP_OpenDeviceParametersKey(fdo);
  REQUIRE(openedParams);
  const auto volKey = KE_CM_OpenKey(*openedParams, "Volume");
  REQUIRE(volKey);
  char buf[16]{};
  const auto len = KE_CM_GetKeyValueString(*volKey, kstd::span(buf, sizeof(buf)));
  REQUIRE(len);
  CHECK(kstd::string_view(buf, *len) == "75");
}

TEST_CASE("Enum LogConf IoDecode marks ports as 10-bit decode", "[pnp][enum]") {
  PnpEnumHiveFixture fx("iodecode");
  startCalls = 0;

  auto drv = MakeDriver("PnpEnumIoDecodeDrv");
  drv->AddDevice = AttachAudio;
  drv->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));

  auto busKey = KE_CM_CreateKey(fx.enumKey, "ISAPNP", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto devKey = KE_CM_CreateKey(busKey, "LPT0002", kernel::KConfigurationKeyAccess::ReadWrite).value();

  {// IoDecode=10 flags every IoPorts range.
    auto instKey = KE_CM_CreateKey(devKey, "0", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto logConf = KE_CM_CreateKey(instKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
    fx.SetString(logConf, "IoPorts", "0x278-0x27F, 0x678-0x67A");
    fx.SetString(logConf, "Irq", "5");
    fx.SetString(logConf, "IoDecode", "10");
    lastAssignedResources.clear();
    lastAssignedHadList = false;

    auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
    pdo->hardwareId = "PnpEnumIoDecodeDrv";
    pdo->instanceId = "ISAPNP/LPT0002/0";
    kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

    REQUIRE(lastAssignedHadList);
    REQUIRE(lastAssignedResources.size() == 3);
    CHECK(lastAssignedResources[0].flags == kernel::resource_flags::kPortDecode10Bit);
    CHECK(lastAssignedResources[1].flags == kernel::resource_flags::kPortDecode10Bit);
    CHECK(lastAssignedResources[2].type == kernel::ResourceType::Interrupt);
    CHECK(lastAssignedResources[2].flags == 0);
    CHECK(startCalls == 1);
  }

  {// IoDecode=16 keeps full decode.
    auto instKey = KE_CM_CreateKey(devKey, "1", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto logConf = KE_CM_CreateKey(instKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
    fx.SetString(logConf, "IoPorts", "0x378-0x37F");
    fx.SetString(logConf, "IoDecode", "16");
    lastAssignedResources.clear();
    lastAssignedHadList = false;

    auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
    pdo->hardwareId = "PnpEnumIoDecodeDrv";
    pdo->instanceId = "ISAPNP/LPT0002/1";
    kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

    REQUIRE(lastAssignedHadList);
    REQUIRE(lastAssignedResources.size() == 1);
    CHECK(lastAssignedResources[0].flags == 0);
    CHECK(startCalls == 2);
  }

  {// An unknown IoDecode value rejects the LogConf.
    auto instKey = KE_CM_CreateKey(devKey, "2", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto logConf = KE_CM_CreateKey(instKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
    fx.SetString(logConf, "IoPorts", "0x278-0x27F");
    fx.SetString(logConf, "IoDecode", "12");
    lastAssignedResources.clear();
    lastAssignedHadList = false;

    auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
    pdo->hardwareId = "PnpEnumIoDecodeDrv";
    pdo->instanceId = "ISAPNP/LPT0002/2";
    kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

    CHECK_FALSE(lastAssignedHadList);
    CHECK(startCalls == 2);
    CHECK(pdo->pnpState != kernel::KPnpState::Started);
  }
}

TEST_CASE("One driver binds and starts N instances with unique device names", "[pnp][enum]") {
  EnsureObjectManagerInitialized();
  startCalls = 0;

  auto drv = MakeDriver("PnpMultiInstanceDrv");
  drv->AddDevice = [](const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                      const kernel::KDevicePtr<kernel::KDevice> &pdo) -> kstd::error_code {
    const auto fdo = KE_IO_CreateDevice(driver, 0, "MultiInstanceFdo",
                                        kernel::device_type::Audio, CreateDeviceFlags::MultipleAllowed);
    if (!fdo) return fdo.error();
    const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
    return attached ? kstd::error_code{} : attached.error();
  };
  drv->StartDevice = StartSuccessfully;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));

  std::vector<kernel::KDevicePtr<kernel::KDevice>> pdos;
  for (int i = 0; i < 3; ++i) {
    auto pdo = KE_IO_CreateDevice(nullptr, 0, "PnpMultiInstanceDrv",
                                  kernel::device_type::Unknown, CreateDeviceFlags::MultipleAllowed);
    REQUIRE(pdo);
    (*pdo)->hardwareId = "PnpMultiInstanceDrv";
    kernel::pnp::detail::ProcessDevice({.pdo = (*pdo)->id});
    CHECK((*pdo)->pnpState == kernel::KPnpState::Started);
    const auto fdo = KE_IO_AcquireUpperDevice((*pdo)->id).Ptr();
    REQUIRE(fdo);
    CHECK(fdo->driverObject.get() == drv.get());
    pdos.push_back(*pdo);
  }
  CHECK(startCalls == 3);
}



namespace {
// What a root bus driver's StartDevice could see: the grant PnP made, and on
// which device, at the moment StartDevice ran.
std::vector<CapturedResource> grantAtStart;
kernel::KDevice *grantDeviceAtStart = nullptr;
kernel::KDevice *stackPdoAtStart = nullptr;

int rootBusAddCalls = 0;

kstd::error_code AttachRootBus(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                               const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  // Task #59 contract: AddDevice only attaches; it never looks at resources.
  ++rootBusAddCalls;
  const auto fdo = KE_IO_CreateBus(driver, 0, {});
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code StartRootBus(const kernel::KDevicePtr<kernel::KDevice> &device) {
  ++startCalls;
  grantAtStart = lastAssignedHadList ? lastAssignedResources : std::vector<CapturedResource>{};
  grantDeviceAtStart = lastAssignedDevice;
  stackPdoAtStart = KE_IO_AcquireStackPdo(device->id).Ptr().get();
  return {};
}

kernel::KDevicePtr<kernel::KDevice> ProcessRootControllerEntry(PnpEnumHiveFixture &fx, const char *driverName) {
  auto drv = MakeDriver(driverName);
  drv->AddDevice = AttachRootBus;
  drv->StartDevice = StartRootBus;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));

  auto rootKey = KE_CM_CreateKey(fx.enumKey, "Root", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto entryKey = KE_CM_CreateKey(rootKey, "0003", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(entryKey, "HardwareId", driverName);
  fx.SetString(entryKey, "ProbePort", "none");
  auto logConf = KE_CM_CreateKey(entryKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(logConf, "IoPorts", "0x3E0-0x3E1");
  fx.SetString(logConf, "Memory", "0xD0000-0xD0FFF");

  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown).value();
  pdo->hardwareId = driverName;
  pdo->instanceId = "Root/0003";
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  return pdo;
}
}// namespace

TEST_CASE("Root bus controller ranges from LogConf are granted to the root PDO before StartDevice", "[pnp][enum]") {
  PnpEnumHiveFixture fx("rootgrant");
  startCalls = 0;
  assignResult = {};
  grantAtStart.clear();
  grantDeviceAtStart = nullptr;
  stackPdoAtStart = nullptr;

  const auto pdo = ProcessRootControllerEntry(fx, "PnpRootGrantBusDrv");

  REQUIRE(startCalls == 1);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(grantDeviceAtStart == pdo.get());
  CHECK(stackPdoAtStart == pdo.get());
  REQUIRE(grantAtStart.size() == 2);
  CHECK(grantAtStart[0].type == kernel::ResourceType::Port);
  CHECK(grantAtStart[0].start == 0x3E0);
  CHECK(grantAtStart[0].length == 2);
  CHECK(grantAtStart[1].type == kernel::ResourceType::Memory);
  CHECK(grantAtStart[1].start == 0xD0000);
  CHECK(grantAtStart[1].length == 0x1000);
}

TEST_CASE("Root bus whose LogConf ranges conflict is never started", "[pnp][enum]") {
  PnpEnumHiveFixture fx("rootconflict");
  ResetFakeArbiter();
  startCalls = 0;
  rootBusAddCalls = 0;
  // Another device already holds 0x3E0 (the arbiter itself is stubbed here).
  assignResult = kernel::KernelError::ResourceConflict;

  const auto pdo = ProcessRootControllerEntry(fx, "PnpRootConflictBusDrv");
  assignResult = {};

  CHECK(lastAssignedDevice == pdo.get());
  CHECK(rootBusAddCalls == 0);
  CHECK(startCalls == 0);
  CHECK_FALSE(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedConflicting);
}

namespace {
// Ownership-ordering harness: a driver that records what it could see of its
// grant in each callback, an enumerator that routes and reverts resources,
// and a counting root probe reader.
std::vector<const char *> callOrder;
int addCalls = 0;
int applyCalls = 0;
int revertCalls = 0;
int probeReads = 0;
uint16_t lastProbePort = 0;
uint8_t probeValue = 0x00;
bool grantAtAdd = false;
bool grantAtStartSeen = false;
kstd::error_code addResult{};
kstd::error_code applyResult{};
kstd::error_code orderStartResult{};
kstd::list<kernel::KDevicePtr<kernel::KDevice>> claimedRemoval;
bool claimRemovalInApply = false;

bool HasPortGrant(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  return kernel::resource::IsAssignedRange(pdo, kernel::ResourceType::Port, 0x3C0, 0x20);
}

uint8_t CountingProbe(uint16_t port) {
  ++probeReads;
  lastProbePort = port;
  return probeValue;
}

void ResetOrderHarness() {
  ResetFakeArbiter();
  callOrder.clear();
  addCalls = applyCalls = revertCalls = probeReads = startCalls = 0;
  lastProbePort = 0;
  probeValue = 0x00;
  grantAtAdd = grantAtStartSeen = false;
  addResult = applyResult = orderStartResult = {};
  claimedRemoval.clear();
  claimRemovalInApply = false;
  kernel::pnp::detail::g_rootProbeRead = CountingProbe;
}

kstd::error_code OrderAdd(const kernel::KObjectPtr<kernel::KDriverObject> &driver,
                          const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  ++addCalls;
  callOrder.push_back("add");
  grantAtAdd = HasPortGrant(pdo);
  if (addResult) return addResult;
  const auto fdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Video, CreateDeviceFlags::MultipleAllowed);
  if (!fdo) return fdo.error();
  const auto attached = KE_IO_AttachFilterDevice(*fdo, pdo);
  return attached ? kstd::error_code{} : attached.error();
}

kstd::error_code OrderStart(const kernel::KDevicePtr<kernel::KDevice> &fdo) {
  ++startCalls;
  callOrder.push_back("start");
  grantAtStartSeen = HasPortGrant(KE_IO_AcquireStackPdo(fdo->id).Ptr());
  return orderStartResult;
}

kstd::error_code OrderApply(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  ++applyCalls;
  callOrder.push_back("apply");
  if (claimRemovalInApply) claimedRemoval = kernel::pnp::detail::BeginStackRemoval(pdo);
  return applyResult;
}

kstd::error_code OrderRevert(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  ++revertCalls;
  // The grant must still be held while the bus undoes its routing.
  callOrder.push_back(HasPortGrant(pdo) ? "revert-owned" : "revert-unowned");
  return {};
}

kernel::KObjectPtr<kernel::KDriverObject> MakeOrderDriver(const char *name) {
  auto drv = MakeDriver(name);
  drv->AddDevice = OrderAdd;
  drv->StartDevice = OrderStart;
  REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));
  return drv;
}

// Root/<name> entry with the given ProbePort (nullptr: none written) and IoPorts.
kernel::KDevicePtr<kernel::KDevice> MakeRootEntry(PnpEnumHiveFixture &fx, const char *name, const char *hwid,
                                                  const char *probePort, const char *ioPorts) {
  auto rootKey = KE_CM_CreateKey(fx.enumKey, "Root", kernel::KConfigurationKeyAccess::ReadWrite).value();
  auto entryKey = KE_CM_CreateKey(rootKey, name, kernel::KConfigurationKeyAccess::ReadWrite).value();
  fx.SetString(entryKey, "HardwareId", hwid);
  if (probePort) fx.SetString(entryKey, "ProbePort", probePort);
  if (ioPorts) {
    auto logConf = KE_CM_CreateKey(entryKey, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value();
    fx.SetString(logConf, "IoPorts", ioPorts);
  }
  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown, CreateDeviceFlags::MultipleAllowed).value();
  pdo->hardwareId = hwid;
  kstd::static_string<32> path;
  kstd::format(path, "Root/{}", name);
  pdo->instanceId = kstd::string_view(path);
  return pdo;
}

// A device enumerated by a bus whose QueryResourceRequirements asks for the
// VGA register block.
kstd::expected<kernel::IoResourceRequirementsList *, kstd::error_code>
QueryVgaPorts(const kernel::KDevicePtr<kernel::KDevice> &) {
  auto req = KE_RES_CreateRequirementsList(kernel::device_type::Unknown);
  if (!req) return req;
  auto alt = KE_RES_AddAlternative(*req);
  (void) KE_RES_AddPort(*alt, 0x3C0, 0x20, kernel::ResourceOption::Preferred, kernel::ResourceShare::DeviceExclusive);
  return *req;
}

kernel::KObjectPtr<kernel::KDriverObject> MakeOrderBus(const char *name, bool canRevert) {
  auto bus = MakeDriver(name);
  bus->QueryResourceRequirements = QueryVgaPorts;
  bus->ApplyChildResources = OrderApply;
  if (canRevert) bus->ReleaseChildResources = OrderRevert;
  return bus;
}

kernel::KDevicePtr<kernel::KDevice> MakeBusChild(const kernel::KObjectPtr<kernel::KDriverObject> &bus, const char *hwid) {
  auto pdo = KE_IO_CreateDevice(bus, 0, {}, kernel::device_type::Unknown, CreateDeviceFlags::MultipleAllowed).value();
  pdo->hardwareId = hwid;
  return pdo;
}
}// namespace

TEST_CASE("A device whose resources another device owns never reaches its driver", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  fakeConflicts = true;
  MakeOrderDriver("PnpOwnConflictDrv");
  auto bus = MakeOrderBus("PnpOwnConflictBus", true);

  auto owner = MakeBusChild(bus, "PnpOwnConflictDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = owner->id});
  REQUIRE(owner->pnpState == kernel::KPnpState::Started);
  ResetOrderHarness();
  fakeConflicts = true;
  fakeGrants.push_back({owner.get(), {{kernel::ResourceType::Port, 0x3C0, 0x20}}});

  auto contender = MakeBusChild(bus, "PnpOwnConflictDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = contender->id});

  CHECK(addCalls == 0);
  CHECK(applyCalls == 0);
  CHECK(startCalls == 0);
  CHECK(probeReads == 0);
  CHECK_FALSE(KE_IO_AcquireUpperDevice(contender->id).Ptr());
  CHECK(contender->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(HasPortGrant(owner));
  CHECK_FALSE(HasPortGrant(contender));
}

namespace {
// Runs queued work like the PnP worker. The bound fails a test that loops.
int DrainPnpQueue() {
  using namespace kernel::pnp::detail;
  int processed = 0;
  for (;;) {
    PnpWorkItem item;
    {
      kstd::unique_lock guard(s_queueLock);
      if (s_workQueue.empty()) return processed;
      item = s_workQueue.front();
      s_workQueue.pop_front();
    }
    REQUIRE(++processed <= 16);
    if (item.removal.empty())
      ProcessDevice(item);
    else
      (void) CompleteStackRemoval(item.removal);
  }
}

size_t ParkedConflicts() {
  kstd::unique_lock guard(kernel::pnp::detail::s_queueLock);
  return kernel::pnp::detail::s_conflictingDevices.size();
}

void ResetRetryHarness() {
  ResetOrderHarness();
  fakeConflicts = true;
  kstd::unique_lock guard(kernel::pnp::detail::s_queueLock);
  kernel::pnp::detail::s_workQueue.clear();
  kernel::pnp::detail::s_conflictingDevices.clear();
}
}// namespace

TEST_CASE("A StoppedConflicting device starts after the owner releases its range", "[pnp][ownership][retry]") {
  EnsureObjectManagerInitialized();
  ResetRetryHarness();
  MakeOrderDriver("PnpRetryDrv");
  auto bus = MakeOrderBus("PnpRetryBus", true);

  auto owner = MakeBusChild(bus, "PnpRetryDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = owner->id});
  REQUIRE(owner->pnpState == kernel::KPnpState::Started);
  auto contender = MakeBusChild(bus, "PnpRetryDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = contender->id});
  REQUIRE(contender->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(ParkedConflicts() == 1);
  CHECK(DrainPnpQueue() == 0);

  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(owner));
  CHECK(ParkedConflicts() == 0);
  CHECK(DrainPnpQueue() == 1);

  CHECK(contender->pnpState == kernel::KPnpState::Started);
  CHECK(HasPortGrant(contender));
  CHECK(addCalls == 2);
  CHECK(startCalls == 2);
}

TEST_CASE("Only a release that collides with a parked device's requirements retries it, once", "[pnp][ownership][retry]") {
  EnsureObjectManagerInitialized();
  ResetRetryHarness();
  MakeOrderDriver("PnpRetryKeepDrv");
  auto bus = MakeOrderBus("PnpRetryKeepBus", true);

  auto owner = MakeBusChild(bus, "PnpRetryKeepDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = owner->id});
  auto contender = MakeBusChild(bus, "PnpRetryKeepDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = contender->id});
  REQUIRE(contender->pnpState == kernel::KPnpState::StoppedConflicting);
  const auto contenderRequirements = lastAssignedResources;
  auto other = KE_IO_CreateDevice(MakeDriver("PnpRetryKeepOther"), 0, {}, kernel::device_type::Unknown).value();

  // Unrelated releases (another port, the same range as memory, an IRQ) and a
  // release without a grant do not retry the contender.
  fakeGrants.push_back({other.get(), {{kernel::ResourceType::Port, 0x60, 1},
                                      {kernel::ResourceType::Memory, 0x3C0, 0x20},
                                      {kernel::ResourceType::Interrupt, 5, 1}}});
  KE_RES_ReleaseResources(other);
  KE_RES_ReleaseResources(other);
  CHECK(DrainPnpQueue() == 0);
  CHECK(ParkedConflicts() == 1);

  // A colliding release while the owner still holds the range: one retry, the
  // same conflict, parked again, and no further work.
  fakeGrants.push_back({other.get(), {{kernel::ResourceType::Port, 0x3D0, 4}}});
  KE_RES_ReleaseResources(other);
  CHECK(ParkedConflicts() == 0);
  CHECK(DrainPnpQueue() == 1);
  CHECK(contender->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(ParkedConflicts() == 1);
  CHECK(DrainPnpQueue() == 0);

  // A 10-bit decoder at an ISA alias (0x7C0 = 0x3C0 + 0x400) also collides.
  fakeGrants.push_back({other.get(), {{kernel::ResourceType::Port, 0x7C0, 1, kernel::resource_flags::kPortDecode10Bit}}});
  KE_RES_ReleaseResources(other);
  CHECK(DrainPnpQueue() == 1);
  CHECK(ParkedConflicts() == 1);

  // A release between a failed assignment and the park: only a colliding one
  // requeues the device at once.
  {
    kstd::unique_lock guard(kernel::pnp::detail::s_queueLock);
    kernel::pnp::detail::s_conflictingDevices.clear();
  }
  StubRequirementsList stub{contenderRequirements};
  const auto *requirements = reinterpret_cast<const kernel::IoResourceRequirementsList *>(&stub);
  {
    const kernel::pnp::detail::ConflictWatch watch;
    fakeGrants.push_back({other.get(), {{kernel::ResourceType::Port, 0x60, 1}}});
    KE_RES_ReleaseResources(other);
    kernel::pnp::detail::ParkConflictingDevice({.pdo = contender->id},
                                               kernel::pnp::detail::RequirementWindows(requirements), watch);
  }
  CHECK(ParkedConflicts() == 1);
  CHECK(DrainPnpQueue() == 0);
  {
    kstd::unique_lock guard(kernel::pnp::detail::s_queueLock);
    kernel::pnp::detail::s_conflictingDevices.clear();
  }
  {
    const kernel::pnp::detail::ConflictWatch watch;
    fakeGrants.push_back({other.get(), {{kernel::ResourceType::Port, 0x3C0, 1}}});
    KE_RES_ReleaseResources(other);
    kernel::pnp::detail::ParkConflictingDevice({.pdo = contender->id},
                                               kernel::pnp::detail::RequirementWindows(requirements), watch);
  }
  CHECK(ParkedConflicts() == 0);
  CHECK(DrainPnpQueue() == 1);
  CHECK(contender->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(ParkedConflicts() == 1);

  CHECK(addCalls == 1);
  CHECK(HasPortGrant(owner));
  CHECK_FALSE(HasPortGrant(contender));
}

TEST_CASE("Every eligible contender is retried; the first to arbitrate wins", "[pnp][ownership][retry]") {
  EnsureObjectManagerInitialized();
  ResetRetryHarness();
  MakeOrderDriver("PnpRetryManyDrv");
  auto bus = MakeOrderBus("PnpRetryManyBus", true);

  auto owner = MakeBusChild(bus, "PnpRetryManyDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = owner->id});
  auto first = MakeBusChild(bus, "PnpRetryManyDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = first->id});
  auto second = MakeBusChild(bus, "PnpRetryManyDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = second->id});
  REQUIRE(ParkedConflicts() == 2);

  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(owner));
  CHECK(DrainPnpQueue() == 2);
  CHECK(first->pnpState == kernel::KPnpState::Started);
  CHECK(second->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(ParkedConflicts() == 1);

  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(first));
  CHECK(DrainPnpQueue() == 1);
  CHECK(second->pnpState == kernel::KPnpState::Started);
  CHECK(HasPortGrant(second));
  CHECK(startCalls == 3);
}

TEST_CASE("Removal or Disabled before the release cancels the retry", "[pnp][ownership][retry]") {
  EnsureObjectManagerInitialized();
  ResetRetryHarness();
  static const auto driver = MakeOrderDriver("PnpRetryCancelDrv");
  static const auto bus = MakeOrderBus("PnpRetryCancelBus", true);

  auto owner = MakeBusChild(bus, "PnpRetryCancelDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = owner->id});
  REQUIRE(owner->pnpState == kernel::KPnpState::Started);

  SECTION("Removal") {
    auto contender = MakeBusChild(bus, "PnpRetryCancelDrv");
    kernel::pnp::detail::ProcessDevice({.pdo = contender->id});
    REQUIRE(contender->pnpState == kernel::KPnpState::StoppedConflicting);
    REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(contender));

    REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(owner));
    CHECK(DrainPnpQueue() == 0);
    CHECK(ParkedConflicts() == 0);
    CHECK(contender->pnpState == kernel::KPnpState::Removed);
    CHECK_FALSE(HasPortGrant(contender));
  }
  SECTION("Disabled") {
    PnpEnumHiveFixture fx("retry_disabled");
    auto busKey = KE_CM_CreateKey(fx.enumKey, "RETRY", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto devKey = KE_CM_CreateKey(busKey, "DEV", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto instKey = KE_CM_CreateKey(devKey, "00", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto contender = MakeBusChild(bus, "PnpRetryCancelDrv");
    contender->instanceId = "RETRY/DEV/00";
    kernel::pnp::detail::ProcessDevice({.pdo = contender->id});
    REQUIRE(contender->pnpState == kernel::KPnpState::StoppedConflicting);
    fx.SetString(instKey, "Disabled", "1");

    REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(owner));
    CHECK(DrainPnpQueue() == 1);
    CHECK(ParkedConflicts() == 0);
    CHECK(contender->pnpState == kernel::KPnpState::Stopped);
    CHECK_FALSE(HasPortGrant(contender));
  }
  CHECK(addCalls == 1);
  CHECK(startCalls == 1);
}

TEST_CASE("A root entry that conflicted at its probe reservation is probed after the release", "[pnp][ownership][retry][enum]") {
  PnpEnumHiveFixture fx("retry_rootprobe");
  EnsureObjectManagerInitialized();
  ResetRetryHarness();
  auto owner = KE_IO_CreateDevice(MakeDriver("PnpRetryRootOwner"), 0, {}, kernel::device_type::Unknown).value();
  fakeGrants.push_back({owner.get(), {{kernel::ResourceType::Port, 0x3C0, 0x20}}});
  static const auto driver = MakeOrderDriver("PnpRetryRootDrv");
  auto pdo = MakeRootEntry(fx, "0106", "PnpRetryRootDrv", nullptr, "0x3C0-0x3DF");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  REQUIRE(pdo->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(probeReads == 0);

  KE_RES_ReleaseResources(owner);
  CHECK(DrainPnpQueue() == 1);
  kernel::pnp::detail::g_rootProbeRead = HAL_IO_In8;

  CHECK(probeReads == 1);
  CHECK(lastProbePort == 0x3C0);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(HasPortGrant(pdo));
}

TEST_CASE("PnP grants resources before AddDevice, then applies and starts in order", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  MakeOrderDriver("PnpOwnOrderDrv");
  auto bus = MakeOrderBus("PnpOwnOrderBus", true);

  auto pdo = MakeBusChild(bus, "PnpOwnOrderDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(grantAtAdd);
  CHECK(grantAtStartSeen);
  CHECK(callOrder == std::vector<const char *>{"add", "apply", "start"});
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
  CHECK(HasPortGrant(pdo));
  CHECK(revertCalls == 0);
}

TEST_CASE("A failed detection reverts bus routing and frees the range for a fallback", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  fakeConflicts = true;
  MakeOrderDriver("PnpOwnFailDrv");
  auto bus = MakeOrderBus("PnpOwnFailBus", true);

  orderStartResult = kernel::KernelError::NotFound;
  auto failing = MakeBusChild(bus, "PnpOwnFailDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = failing->id});

  CHECK(failing->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(callOrder == std::vector<const char *>{"add", "apply", "start", "revert-owned"});
  CHECK(revertCalls == 1);
  CHECK_FALSE(HasPortGrant(failing));

  orderStartResult = {};
  auto fallback = MakeBusChild(bus, "PnpOwnFailDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = fallback->id});
  CHECK(fallback->pnpState == kernel::KPnpState::Started);
  CHECK(HasPortGrant(fallback));
}

TEST_CASE("A failed start keeps the grant when the bus cannot revert its routing", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  MakeOrderDriver("PnpOwnKeepDrv");
  auto bus = MakeOrderBus("PnpOwnKeepBus", false);

  orderStartResult = kernel::KernelError::NotFound;
  auto pdo = MakeBusChild(bus, "PnpOwnKeepDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(pdo->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK(applyCalls == 1);
  CHECK(releaseCalls == 0);
  CHECK(HasPortGrant(pdo));
}

TEST_CASE("AddDevice or ApplyChildResources failure releases the grant", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  static const auto driver = MakeOrderDriver("PnpOwnUnwindDrv");
  static const auto bus = MakeOrderBus("PnpOwnUnwindBus", true);

  SECTION("AddDevice fails") {
    addResult = kernel::KernelError::DeviceError;
    auto pdo = MakeBusChild(bus, "PnpOwnUnwindDrv");
    kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
    CHECK(addCalls == 1);
    CHECK(applyCalls == 0);
    CHECK(startCalls == 0);
    CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
    CHECK_FALSE(HasPortGrant(pdo));
  }
  SECTION("ApplyChildResources fails") {
    applyResult = kernel::KernelError::ResourceConflict;
    auto pdo = MakeBusChild(bus, "PnpOwnUnwindDrv");
    kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
    CHECK(applyCalls == 1);
    CHECK(startCalls == 0);
    CHECK(revertCalls == 0);
    CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
    CHECK_FALSE(HasPortGrant(pdo));
  }
}

TEST_CASE("Removal claimed before Starting is not started and leaves no grant", "[pnp][ownership]") {
  EnsureObjectManagerInitialized();
  ResetOrderHarness();
  MakeOrderDriver("PnpOwnRemoveDrv");
  auto bus = MakeOrderBus("PnpOwnRemoveBus", true);
  claimRemovalInApply = true;

  auto pdo = MakeBusChild(bus, "PnpOwnRemoveDrv");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});

  CHECK(startCalls == 0);
  REQUIRE_FALSE(claimedRemoval.empty());
  REQUIRE_FALSE(kernel::pnp::detail::CompleteStackRemoval(claimedRemoval));
  CHECK(pdo->pnpState == kernel::KPnpState::Removed);
  CHECK_FALSE(HasPortGrant(pdo));
}

namespace {
kernel::KDevicePtr<kernel::KDevice> ProcessRootProbeEntry(PnpEnumHiveFixture &fx, const char *name,
                                                          const char *probePort, const char *ioPorts) {
  ResetOrderHarness();
  // Every root-probe case binds through this one driver; register it once.
  static const auto driver = MakeOrderDriver("PnpRootProbeDrv");
  auto pdo = MakeRootEntry(fx, name, "PnpRootProbeDrv", probePort, ioPorts);
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  kernel::pnp::detail::g_rootProbeRead = HAL_IO_In8;
  return pdo;
}
}// namespace

TEST_CASE("Root probe reads a present device once on its granted port, then binds", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_present");
  const auto pdo = ProcessRootProbeEntry(fx, "0100", nullptr, "0x3C0-0x3DF");
  CHECK(probeReads == 1);
  CHECK(lastProbePort == 0x3C0);
  CHECK(grantAtAdd);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
}

TEST_CASE("Root probe of an absent device releases its grant and never binds", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_absent");
  ResetOrderHarness();
  probeValue = 0xFF;
  static const auto driver = MakeOrderDriver("PnpRootAbsentDrv");
  auto pdo = MakeRootEntry(fx, "0101", "PnpRootAbsentDrv", nullptr, "0x3C0-0x3DF");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  kernel::pnp::detail::g_rootProbeRead = HAL_IO_In8;
  CHECK(probeReads == 1);
  CHECK(addCalls == 0);
  CHECK(releaseCalls == 1);
  CHECK_FALSE(HasPortGrant(pdo));
  CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
}

TEST_CASE("Root entry with ProbePort none binds without a read", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_none");
  const auto pdo = ProcessRootProbeEntry(fx, "0102", "none", "0x3C0-0x3DF");
  CHECK(probeReads == 0);
  CHECK(pdo->pnpState == kernel::KPnpState::Started);
}

TEST_CASE("Root ProbePort without IoPorts is never read", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_noio");
  const auto pdo = ProcessRootProbeEntry(fx, "0103", "0x3C0", nullptr);
  CHECK(probeReads == 0);
  CHECK(addCalls == 0);
  CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
}

TEST_CASE("Root ProbePort outside its IoPorts is never read", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_outside");
  const auto pdo = ProcessRootProbeEntry(fx, "0104", "0x3F8", "0x3C0-0x3DF");
  CHECK(probeReads == 0);
  CHECK(addCalls == 0);
  CHECK_FALSE(HasPortGrant(pdo));
  CHECK(pdo->pnpState == kernel::KPnpState::Stopped);
}

TEST_CASE("Root probe range owned by another device is never read", "[pnp][ownership][enum]") {
  PnpEnumHiveFixture fx("rootprobe_owned");
  ResetOrderHarness();
  fakeConflicts = true;
  auto ownerDriver = MakeDriver("PnpRootProbeOwner");
  auto owner = KE_IO_CreateDevice(ownerDriver, 0, {}, kernel::device_type::Unknown).value();
  fakeGrants.push_back({owner.get(), {{kernel::ResourceType::Port, 0x3C0, 0x20}}});
  static const auto driver = MakeOrderDriver("PnpRootOwnedDrv");
  auto pdo = MakeRootEntry(fx, "0105", "PnpRootOwnedDrv", nullptr, "0x3C0-0x3DF");
  kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  kernel::pnp::detail::g_rootProbeRead = HAL_IO_In8;
  CHECK(probeReads == 0);
  CHECK(addCalls == 0);
  CHECK(pdo->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(HasPortGrant(owner));
}

namespace {
// Task #64: a PCI IDE function with compatibility LogConf and the Root ATA
// fallback for the same channel. The PCI function is a child of a Boot bus;
// the Root entry is in the phase its hive Start resolves to.
constexpr const char *kIdeDriverName = "PnpIdeAtaDrv";
constexpr const char *kIdeChannelPorts = "0x1F0-0x1F7,0x3F6-0x3F6";
kernel::KDevice *ideFailingPdo = nullptr;
std::vector<kernel::KDevice *> ideStarted;

kstd::error_code IdeStart(const kernel::KDevicePtr<kernel::KDevice> &fdo) {
  auto *pdo = KE_IO_AcquireStackPdo(fdo->id).Ptr().get();
  ++startCalls;
  if (pdo == ideFailingPdo) return kernel::KernelError::NotFound;
  ideStarted.push_back(pdo);
  return {};
}

void ResetIdeHarness() {
  ResetOrderHarness();
  fakeConflicts = true;
  ideFailingPdo = nullptr;
  ideStarted.clear();
  static const auto driver = [] {
    auto drv = MakeDriver(kIdeDriverName);
    drv->AddDevice = OrderAdd;
    drv->StartDevice = IdeStart;
    REQUIRE_FALSE(KE_PNP_RegisterDriver(drv));
    return drv;
  }();
}

kernel::KConfigurationKeyPtr CreatePath(const kernel::KConfigurationKeyPtr &parent, std::initializer_list<const char *> names) {
  auto key = parent;
  for (const char *name: names) key = KE_CM_CreateKey(key, name, kernel::KConfigurationKeyAccess::ReadWrite).value();
  return key;
}

void SetChannelLogConf(PnpEnumHiveFixture &fx, const kernel::KConfigurationKeyPtr &entryKey) {
  auto logConf = CreatePath(entryKey, {"LogConf"});
  fx.SetString(logConf, "IoPorts", kIdeChannelPorts);
  fx.SetString(logConf, "Irq", "14");
  fx.SetString(logConf, "IrqShare", "Shared");
}

// Root/ATA1F0 as config.py authors it.
kernel::KDevicePtr<kernel::KDevice> MakeRootAta(PnpEnumHiveFixture &fx) {
  auto entryKey = CreatePath(fx.enumKey, {"Root", "ATA1F0"});
  fx.SetString(entryKey, "HardwareId", kIdeDriverName);
  fx.SetString(entryKey, "Start", "BootFallback");
  fx.SetString(entryKey, "ProbePort", "0x1F7");
  SetChannelLogConf(fx, entryKey);
  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Unknown, CreateDeviceFlags::MultipleAllowed).value();
  pdo->hardwareId = kIdeDriverName;
  pdo->instanceId = "Root/ATA1F0";
  return pdo;
}

// A PCI IDE function bound through its per-instance Enum key (Docs/PnP.md,
// PCI IDE compatibility-mode setup). Like bus_pci, the bus has no
// ApplyChildResources.
kernel::KDevicePtr<kernel::KDevice> MakePciIde(PnpEnumHiveFixture &fx, bool disabled) {
  static const auto bus = MakeDriver("PnpIdePciBus");
  auto instKey = CreatePath(fx.enumKey, {"PCI", "VEN_8086#DEV_7010", "00_01_1"});
  fx.SetString(instKey, "Service", kIdeDriverName);
  if (disabled) fx.SetString(instKey, "Disabled", "1");
  SetChannelLogConf(fx, instKey);
  auto pdo = KE_IO_CreateDevice(bus, 0, {}, kernel::device_type::Unknown, CreateDeviceFlags::MultipleAllowed).value();
  pdo->hardwareId = "PCI\\VEN_8086&DEV_7010";
  pdo->instanceId = "PCI/VEN_8086#DEV_7010/00_01_1";
  return pdo;
}

// The boot sequence of main.cpp: the Boot pass (root buses and the children
// they enumerate) drains before the BootFallback pass. `reported` is in the
// order the devices reach the PnP queue (Root entries before bus children).
void ProcessBootPasses(PnpEnumHiveFixture &fx, const std::vector<kernel::KDevicePtr<kernel::KDevice>> &reported) {
  auto rootKey = KE_CM_OpenKey(fx.enumKey, "Root");
  auto phaseOf = [&](const kernel::KDevicePtr<kernel::KDevice> &pdo) {
    if (pdo->driverObject) return kernel::pnp::RootStartPhase::Boot;
    const kstd::string_view path(pdo->instanceId.data(), pdo->instanceId.size());
    const auto entry = KE_CM_OpenKey(*rootKey, path.substr(5));
    REQUIRE(entry);
    return kernel::pnp::detail::ResolveRootPhase(*entry);
  };
  for (const auto phase: {kernel::pnp::RootStartPhase::Boot, kernel::pnp::RootStartPhase::BootFallback}) {
    for (const auto &pdo: reported)
      if (phaseOf(pdo) == phase) kernel::pnp::detail::ProcessDevice({.pdo = pdo->id});
  }
  kernel::pnp::detail::g_rootProbeRead = HAL_IO_In8;
}

bool OwnsChannel(const kernel::KDevicePtr<kernel::KDevice> &pdo) {
  return kernel::resource::IsAssignedRange(pdo, kernel::ResourceType::Port, 0x1F0, 8) &&
         kernel::resource::IsAssignedRange(pdo, kernel::ResourceType::Port, 0x3F6, 1);
}
}// namespace

TEST_CASE("A PCI IDE function binds the compatibility channel before the Root ATA fallback", "[pnp][enum][ide]") {
  PnpEnumHiveFixture fx("ide_present");
  ResetIdeHarness();
  auto rootAta = MakeRootAta(fx);
  auto pciIde = MakePciIde(fx, false);

  ProcessBootPasses(fx, {rootAta, pciIde});

  CHECK(pciIde->pnpState == kernel::KPnpState::Started);
  CHECK(OwnsChannel(pciIde));
  CHECK(ideStarted == std::vector<kernel::KDevice *>{pciIde.get()});
  // The fallback never reaches its driver and never reads a port the PCI
  // function owns.
  CHECK(rootAta->pnpState == kernel::KPnpState::StoppedConflicting);
  CHECK(addCalls == 1);
  CHECK(probeReads == 0);
  CHECK_FALSE(OwnsChannel(rootAta));
}

TEST_CASE("Root ATA fallback binds when no PCI IDE function exists", "[pnp][enum][ide]") {
  PnpEnumHiveFixture fx("ide_absent");
  ResetIdeHarness();
  auto rootAta = MakeRootAta(fx);

  ProcessBootPasses(fx, {rootAta});

  CHECK(probeReads == 1);
  CHECK(lastProbePort == 0x1F7);
  CHECK(rootAta->pnpState == kernel::KPnpState::Started);
  CHECK(OwnsChannel(rootAta));
}

TEST_CASE("Root ATA fallback binds when the PCI IDE function is disabled", "[pnp][enum][ide]") {
  PnpEnumHiveFixture fx("ide_disabled");
  ResetIdeHarness();
  auto rootAta = MakeRootAta(fx);
  auto pciIde = MakePciIde(fx, true);

  ProcessBootPasses(fx, {rootAta, pciIde});

  CHECK(pciIde->pnpState == kernel::KPnpState::Stopped);
  CHECK_FALSE(OwnsChannel(pciIde));
  CHECK(rootAta->pnpState == kernel::KPnpState::Started);
  CHECK(OwnsChannel(rootAta));
  CHECK(ideStarted == std::vector<kernel::KDevice *>{rootAta.get()});
}

TEST_CASE("Root ATA fallback binds after the PCI IDE function fails to start", "[pnp][enum][ide]") {
  PnpEnumHiveFixture fx("ide_failed");
  ResetIdeHarness();
  auto rootAta = MakeRootAta(fx);
  auto pciIde = MakePciIde(fx, false);
  ideFailingPdo = pciIde.get();

  ProcessBootPasses(fx, {rootAta, pciIde});

  CHECK(pciIde->pnpState == kernel::KPnpState::StoppedStartFailed);
  CHECK_FALSE(OwnsChannel(pciIde));
  CHECK(startCalls == 2);
  CHECK(rootAta->pnpState == kernel::KPnpState::Started);
  CHECK(OwnsChannel(rootAta));
  CHECK(ideStarted == std::vector<kernel::KDevice *>{rootAta.get()});
}
