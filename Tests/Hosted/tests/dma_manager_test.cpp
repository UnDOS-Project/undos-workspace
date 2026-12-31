#include <catch2/catch_test_macros.hpp>

#include <kernel/dma.hpp>
#include <kernel/io.hpp>
#include <kernel/kobject/KDriverObject.hpp>

#include "ob_test_support.hpp"

namespace {

kernel::DmaOperation g_fallbackAdapter{};
unsigned g_fallbackCalls = 0;

kstd::expected<kernel::DmaOperation *, kstd::error_code> FallbackProvider(
    const kernel::KDevicePtr<kernel::KDevice> &, const kernel::DmaDescription &) {
  ++g_fallbackCalls;
  return &g_fallbackAdapter;
}

kstd::expected<kernel::DmaOperation *, kstd::error_code> RejectMaster(
    const kernel::KDevicePtr<kernel::KDevice> &, const kernel::DmaDescription &) {
  return kstd::unexpected(kernel::KernelError::InvalidArgument);
}

kernel::DmaDescription Description(bool isMaster) {
  return {
      .width = kernel::DmaWidth::Width32Bit,
      .mode = kernel::DmaMode::Single,
      .isMaster = isMaster,
      .autoInitialize = false,
      .channel = 0,
      .port = 0,
      .maximumLength = 4096,
  };
}

struct ControllerRegistration {
  kernel::KDevicePtr<kernel::KDevice> controller;
  ~ControllerRegistration() {
    if (controller) (void) KE_DMA_RegisterController(controller, {});
  }
};

}// namespace

TEST_CASE("DMA manager does not send bus-master requests to the system ISA provider") {
  EnsureObjectManagerInitialized();
  g_fallbackCalls = 0;
  auto controller = KE_IO_CreateDevice(nullptr, 0, "DmaManagerController",
                                       kernel::device_type::Unknown);
  auto requester = KE_IO_CreateDevice(nullptr, 0, "DmaManagerRequester",
                                      kernel::device_type::Unknown);
  REQUIRE(controller);
  REQUIRE(requester);
  ControllerRegistration registration{*controller};
  REQUIRE_FALSE(KE_DMA_RegisterController(registration.controller, FallbackProvider));

  const auto master = KE_DMA_GetAdapter(registration.controller, Description(true));
  REQUIRE_FALSE(master);
  CHECK(master.error() == kernel::KernelError::NotFound);
  CHECK(g_fallbackCalls == 0);

  const auto nonMaster = KE_DMA_GetAdapter(*requester, Description(false));
  REQUIRE(nonMaster);
  CHECK(*nonMaster == &g_fallbackAdapter);
  CHECK(g_fallbackCalls == 1);
}

TEST_CASE("DMA manager stops the adapter walk on an invalid PCI bus-master request") {
  EnsureObjectManagerInitialized();
  g_fallbackCalls = 0;
  auto controller = KE_IO_CreateDevice(nullptr, 0, "DmaManagerRejectController",
                                       kernel::device_type::Unknown);
  REQUIRE(controller);
  ControllerRegistration registration{*controller};
  REQUIRE_FALSE(KE_DMA_RegisterController(registration.controller, FallbackProvider));

  auto driver = kernel::CreateKObject<kernel::KDriverObject>("DmaManagerRejectDriver").value();
  driver->GetDmaAdapter = RejectMaster;
  auto requester = KE_IO_CreateDevice(driver, 0, "DmaManagerRejectRequester",
                                     kernel::device_type::Unknown);
  REQUIRE(requester);

  const auto result = KE_DMA_GetAdapter(*requester, Description(true));
  REQUIRE_FALSE(result);
  CHECK(result.error() == kernel::KernelError::InvalidArgument);
  CHECK(g_fallbackCalls == 0);
}
