#include <catch2/catch_test_macros.hpp>

#include <kernel/dma.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/io.hpp>
#include <kernel/virtual_memory.hpp>

#include "ob_test_support.hpp"

#include "../../../drivers/bus_pci/pci_dma.hpp"

namespace pci_dma {

namespace {
bool g_busMasterEnabled = false;
unsigned g_enableWrites = 0;
unsigned g_disableWrites = 0;
}

kstd::error_code UpdateBusMaster(
    const kernel::KDevicePtr<kernel::KDevice> &, bool enabled,
    bool *previous) noexcept {
  if (previous) *previous = g_busMasterEnabled;
  if (enabled != g_busMasterEnabled) {
    if (enabled) ++g_enableWrites;
    else ++g_disableWrites;
    g_busMasterEnabled = enabled;
  }
  return {};
}

}// namespace pci_dma

namespace test_host_vmm {
size_t UnmapCalls() noexcept;
void SetPhysicalAddress(kernel::VirtualAddress virt,
                        kernel::PhysicalAddress phys) noexcept;
}

namespace test_host_pmm {
bool FrameRunAllocated(kernel::PhysicalAddress base, size_t count) noexcept;
}

namespace {

kernel::DmaDescription PciMasterDescription() {
  return {
      .width = kernel::DmaWidth::Width32Bit,
      .mode = kernel::DmaMode::Single,
      .isMaster = true,
      .autoInitialize = false,
      .channel = 0,
      .port = 0,
      .maximumLength = 65536,
  };
}

struct Capture {
  kernel::ScatterGatherList *list{};
};

struct AddressSpaceRootGuard {
  kernel::vmm::AddressSpace &space;
  kernel::PhysicalAddress root;
  explicit AddressSpaceRootGuard(kernel::vmm::AddressSpace &addressSpace)
      : space(addressSpace), root(addressSpace.translation_root) {
    space.translation_root = HAL_VMM_GetCurrentTranslationRoot();
  }
  ~AddressSpaceRootGuard() { space.translation_root = root; }
};

void CaptureList(const kernel::KDevicePtr<kernel::KDevice> &,
                 kernel::VirtualAddress context,
                 kernel::ScatterGatherList *list) {
  context.as_ptr<Capture>()->list = list;
}

}// namespace

TEST_CASE("PCI DMA adapter owns Bus Master Enable by reference") {
  EnsureObjectManagerInitialized();
  auto device = KE_IO_CreateDevice(nullptr, 0, "PciDmaBmeDevice",
                                   kernel::device_type::Unknown);
  REQUIRE(device);

  pci_dma::Adapter adapter{};
  pci_dma::Initialize(adapter);
  pci_dma::g_busMasterEnabled = false;
  pci_dma::g_enableWrites = 0;
  pci_dma::g_disableWrites = 0;
  auto first = pci_dma::GetAdapter(*device, PciMasterDescription(), adapter);
  REQUIRE(first);
  auto second = pci_dma::GetAdapter(*device, PciMasterDescription(), adapter);
  REQUIRE(second);
  CHECK(*first == *second);
  CHECK(pci_dma::g_busMasterEnabled);
  CHECK(pci_dma::g_enableWrites == 1);
  KE_DMA_PutAdapter(*first);
  CHECK(pci_dma::g_busMasterEnabled);
  KE_DMA_PutAdapter(*second);
  CHECK_FALSE(pci_dma::g_busMasterEnabled);
  CHECK(pci_dma::g_disableWrites == 1);

  pci_dma::g_busMasterEnabled = true;
  auto firmwareOwned = pci_dma::GetAdapter(*device, PciMasterDescription(), adapter);
  REQUIRE(firmwareOwned);
  KE_DMA_PutAdapter(*firmwareOwned);
  CHECK(pci_dma::g_busMasterEnabled);
  CHECK(pci_dma::g_disableWrites == 1);
}

TEST_CASE("PCI DMA common buffers are uncached and bound all mappings") {
  EnsureObjectManagerInitialized();
  AddressSpaceRootGuard rootGuard(KE_VMM_GetKernelAddressSpace());
  auto device = KE_IO_CreateDevice(nullptr, 0, "PciDmaBufferDevice",
                                   kernel::device_type::Unknown);
  REQUIRE(device);

  pci_dma::Adapter adapter{};
  pci_dma::Initialize(adapter);
  pci_dma::g_busMasterEnabled = false;
  auto result = pci_dma::GetAdapter(*device, PciMasterDescription(), adapter);
  REQUIRE(result);
  auto *dma = *result;

  kernel::PhysicalAddress physical{};
  const auto cached = dma->AllocateCommonBuffer(
      dma, 4096, &physical, kernel::DmaAllocationFlags::CacheEnabled);
  REQUIRE_FALSE(cached);
  CHECK(cached.error() == kernel::KernelError::Unsupported);
  CHECK_FALSE(dma->AllocateCommonBuffer(
      dma, 0, &physical, kernel::DmaAllocationFlags::None));

  const auto buffer = dma->AllocateCommonBuffer(
      dma, 8192, &physical, kernel::DmaAllocationFlags::None);
  if (!buffer) INFO(buffer.error().value());
  REQUIRE(buffer);
  CHECK(test_host_pmm::FrameRunAllocated(physical, 2));
  CHECK(physical.value <= UINT32_MAX);
  kernel::vmm::ProtectFlags flags{};
  REQUIRE(HAL_VMM_QueryPage(*buffer, &flags));
  CHECK(kernel::vmm::has_flag(flags, kernel::vmm::ProtectFlags::NOCACHE));
  CHECK(HAL_VMM_GetPhysicalAddress(*buffer + 4096).value ==
        HAL_VMM_GetPhysicalAddress(*buffer).value + 4096);

  Capture capture{};
  auto status = KE_DMA_GetScatterGatherList(
      dma, *device, *buffer, 8192, kernel::DmaDirection::SystemToDevice,
      CaptureList, kernel::VirtualAddress::from_ptr(&capture));
  REQUIRE_FALSE(status);
  REQUIRE(capture.list);
  REQUIRE(capture.list->elements.size() == 1);
  CHECK(capture.list->elements.front().address == physical);
  CHECK(capture.list->elements.front().length == 8192);
  KE_DMA_PutScatterGatherList(dma, capture.list, kernel::DmaDirection::SystemToDevice);

  test_host_vmm::SetPhysicalAddress(
      *buffer + 4096, kernel::PhysicalAddress(0x100000000ull));
  const auto unaddressable = KE_DMA_GetScatterGatherList(
      dma, *device, *buffer, 8192, kernel::DmaDirection::SystemToDevice,
      CaptureList, kernel::VirtualAddress::from_ptr(&capture));
  CHECK(unaddressable == kernel::KernelError::OutOfRange);

  test_host_vmm::SetPhysicalAddress(
      *buffer + 4096, kernel::PhysicalAddress(physical.value + 8192));
  status = KE_DMA_GetScatterGatherList(
      dma, *device, *buffer, 8192, kernel::DmaDirection::SystemToDevice,
      CaptureList, kernel::VirtualAddress::from_ptr(&capture));
  REQUIRE_FALSE(status);
  REQUIRE(capture.list);
  REQUIRE(capture.list->elements.size() == 2);
  CHECK(capture.list->elements.front().address == physical);
  CHECK(capture.list->elements.front().length == 4096);
  CHECK(capture.list->elements.back().address.value == physical.value + 8192);
  CHECK(capture.list->elements.back().length == 4096);
  KE_DMA_PutScatterGatherList(dma, capture.list, kernel::DmaDirection::SystemToDevice);

  const auto outside = KE_DMA_GetScatterGatherList(
      dma, *device, *buffer + 8192, 1, kernel::DmaDirection::SystemToDevice,
      CaptureList, kernel::VirtualAddress::from_ptr(&capture));
  CHECK(outside == kernel::KernelError::Unsupported);
  size_t mapLength = 1;
  const auto outsideMap = KE_DMA_MapTransfer(
      dma, kernel::VirtualAddress{}, *buffer + 8192, &mapLength,
      kernel::DmaDirection::SystemToDevice);
  REQUIRE_FALSE(outsideMap);
  CHECK(outsideMap.error() == kernel::KernelError::Unsupported);

  const size_t unmapsBeforeFree = test_host_vmm::UnmapCalls();
  dma->FreeCommonBuffer(dma, 8192, physical, *buffer);
  CHECK(test_host_vmm::UnmapCalls() == unmapsBeforeFree + 2);
  CHECK_FALSE(test_host_pmm::FrameRunAllocated(physical, 2));
  KE_DMA_PutAdapter(dma);
}

TEST_CASE("PCI PDO cleanup frees common buffers and restores provider-owned BME") {
  EnsureObjectManagerInitialized();
  AddressSpaceRootGuard rootGuard(KE_VMM_GetKernelAddressSpace());
  auto device = KE_IO_CreateDevice(nullptr, 0, "PciDmaRemovalDevice",
                                   kernel::device_type::Unknown);
  REQUIRE(device);

  pci_dma::Adapter adapter{};
  pci_dma::Initialize(adapter);
  pci_dma::g_busMasterEnabled = false;
  auto result = pci_dma::GetAdapter(*device, PciMasterDescription(), adapter);
  REQUIRE(result);
  kernel::PhysicalAddress physical{};
  const auto buffer = (*result)->AllocateCommonBuffer(
      *result, 4096, &physical, kernel::DmaAllocationFlags::None);
  REQUIRE(buffer);
  CHECK(test_host_pmm::FrameRunAllocated(physical, 1));

  const size_t unmapsBeforeRemoval = test_host_vmm::UnmapCalls();
  pci_dma::RemoveAdapter(*device, adapter);
  CHECK(test_host_vmm::UnmapCalls() == unmapsBeforeRemoval + 1);
  CHECK_FALSE(test_host_pmm::FrameRunAllocated(physical, 1));
  CHECK_FALSE(pci_dma::g_busMasterEnabled);
  CHECK(adapter.references == 0);
  CHECK(adapter.buffers == nullptr);
  CHECK_FALSE(pci_dma::GetAdapter(*device, PciMasterDescription(), adapter));
}
