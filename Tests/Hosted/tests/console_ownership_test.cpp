#include "console_mirror_test_hooks.hpp"
#include "kernel_log_store.hpp"
#include "kernel_log_store_test_support.hpp"
#include "ob_test_support.hpp"
#include <kernel/io.hpp>
#include <kernel/driver.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/konsole.hpp>
#include <kernel/pnp.hpp>
#include <kernel/tty/tty_device.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <thread>

namespace test_serial_ports {
size_t Accesses() noexcept;
void SetPresent(bool value) noexcept;
}

extern "C" void SerialTestDriverEntry(
    kernel::KObjectPtr<kernel::KDriverObject> &driver,
    const kernel::KConfigurationKeyPtr &driverConfig);

namespace {
kstd::error_code RecoveryRead(const kernel::KDevicePtr<kernel::KDevice> &,
                              uint64_t, kstd::span<uint8_t>,
                              size_t &transferred) {
  transferred = 0;
  return {};
}
}

TEST_CASE("concurrent TTY attachment and detach leave a consistent registry",
          "[console-ownership][console-registry]") {
  EnsureObjectManagerInitialized();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("AtomicAttachDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<RecoveryRead>;
  auto device = KE_IO_CreateDevice(driver, 0, "AtomicAttachDevice",
                                   kernel::device_type::Serial,
                                   CreateDeviceFlags::MultipleAllowed).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  std::atomic<bool> start{false};
  kstd::error_code attach{}, detach{};
  std::thread first([&] { while (!start.load()) std::this_thread::yield();
                          attach = KE_TTY_AttachDevice(vtty, device); });
  std::thread second([&] { while (!start.load()) std::this_thread::yield();
                           detach = KE_TTY_TryDetachDevice(vtty); });
  start = true;
  first.join();
  second.join();
  REQUIRE_FALSE(attach);
  REQUIRE_FALSE(detach);
  if (KE_TTY_GetAttachedDevice(vtty)) REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("TTY attachment rejects a full registry",
          "[console-ownership][console-registry]") {
  EnsureObjectManagerInitialized();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("AttachCapacityDriver").value();
  auto serial = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Serial).value();
  kernel::tty::VttyPtr target(new kernel::tty::KVtty());
  std::array<kernel::tty::VttyPtr, 16> vttys{};
  std::array<kernel::KDevicePtr<kernel::KDevice>, 16> devices{};
  for (size_t i = 0; i < vttys.size(); ++i) {
    vttys[i] = kernel::tty::VttyPtr(new kernel::tty::KVtty());
    devices[i] = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Serial).value();
    REQUIRE_FALSE(KE_TTY_AttachDevice(vttys[i], devices[i]));
  }
  REQUIRE_FALSE(KE_TTY_AttachDevice(vttys[0], devices[0]));
  REQUIRE(KE_TTY_AttachDevice(target, serial) ==
          kernel::KernelError::ResourceLimitExceeded);
  REQUIRE_FALSE(KE_TTY_GetAttachedDevice(target));
  for (const auto &vtty : vttys) REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("serial TTY attachment persists until explicitly detached",
          "[console-ownership][console-registry]") {
  EnsureObjectManagerInitialized();
  test_kernel_log::Reset();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("SerialPnpDriver").value();
  SerialTestDriverEntry(driver, {});
  auto pdo = KE_IO_CreateDevice(driver, 0, "SerialPnpPdo",
                                kernel::device_type::Serial,
                                CreateDeviceFlags::MultipleAllowed).value();
  REQUIRE_FALSE(driver->AddDevice(driver, pdo));
  driver->StartDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  auto device = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(device);
  REQUIRE_FALSE(KE_TTY_GetDeviceVtty(device));
  kernel::tty::VttyPtr original(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(original, device));
  size_t transferred = 99;
  REQUIRE(KE_IO_ControlDevice(device, 0x1234, {}, {}, transferred) ==
          kernel::KernelError::Unsupported);
  REQUIRE(transferred == 0);
  auto sink = KE_IO_CreateTtySinkStream(original).value();
  const uint8_t byte = 'x';
  REQUIRE_FALSE(sink->Write({&byte, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(pdo));
  REQUIRE(KE_TTY_GetDeviceVtty(device) == original);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(original));
  REQUIRE_FALSE(KE_TTY_GetDeviceVtty(device));
  REQUIRE(test_console_mirror::WriteCount() == 0);
  test_console_mirror::Reset();
}

TEST_CASE("serial startup uses its FDO above an existing filter", "[serial][console-registry]") {
  EnsureObjectManagerInitialized();
  auto enumerator = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  auto pdo = KE_IO_CreateDevice(enumerator, 0, {}, kernel::device_type::Unknown).value();
  auto other = KE_IO_CreateDevice(enumerator, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(other, pdo));

  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  SerialTestDriverEntry(driver, {});
  REQUIRE_FALSE(driver->AddDevice(driver, pdo));
  REQUIRE(KE_IO_AcquireUpperDevice(other->id).Ptr());
  test_serial_ports::SetPresent(true);
  REQUIRE_FALSE(driver->StartDevice(KE_IO_AcquireUpperDevice(other->id).Ptr()));
}

TEST_CASE("failed COM1 startup does not attach a TTY",
          "[serial][console-registry]") {
  EnsureObjectManagerInitialized();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("AbsentSerialDriver").value();
  SerialTestDriverEntry(driver, {});
  auto pdo = KE_IO_CreateDevice(driver, 0, "AbsentSerialPdo",
                               kernel::device_type::Serial,
                               CreateDeviceFlags::MultipleAllowed).value();
  REQUIRE_FALSE(driver->AddDevice(driver, pdo));
  test_serial_ports::SetPresent(false);
  driver->StartDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  test_serial_ports::SetPresent(true);
  auto device = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE(device);
  REQUIRE_FALSE(KE_TTY_GetDeviceVtty(device));
  REQUIRE(test_console_mirror::RebindCount() == 0);
}

TEST_CASE("failed COM1 restart leaves the TTY detached",
          "[serial][console-registry]") {
  EnsureObjectManagerInitialized();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("FailedRestartDriver").value();
  SerialTestDriverEntry(driver, {});
  auto pdo = KE_IO_CreateDevice(driver, 0, "FailedRestartPdo",
                                kernel::device_type::Serial,
                                CreateDeviceFlags::MultipleAllowed).value();
  REQUIRE_FALSE(driver->AddDevice(driver, pdo));
  driver->StartDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
  auto device = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
  REQUIRE_FALSE(KE_TTY_GetDeviceVtty(device));
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(pdo));
  const auto rebinds = test_console_mirror::RebindCount();
  // A removed device can no longer be acquired; restart it directly.
  REQUIRE_FALSE(KE_IO_AcquireUpperDevice(pdo->id));
  test_serial_ports::SetPresent(false);
  driver->StartDevice(device);
  test_serial_ports::SetPresent(true);
  REQUIRE_FALSE(KE_TTY_GetDeviceVtty(device));
  REQUIRE(test_console_mirror::RebindCount() == rebinds);
}

TEST_CASE("serial detach supports more than eight devices",
          "[console-ownership][console-registry]") {
  EnsureObjectManagerInitialized();
  test_kernel_log::Reset();
  test_console_mirror::Reset();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>("ManySerialDriver").value();
  SerialTestDriverEntry(driver, {});
  std::array<kernel::KDevicePtr<kernel::KDevice>, 12> detached{};
  for (auto &oldDevice : detached) {
    auto pdo = KE_IO_CreateDevice(driver, 0, "ManySerialPdo",
                                  kernel::device_type::Serial,
                                  CreateDeviceFlags::MultipleAllowed).value();
    REQUIRE_FALSE(driver->AddDevice(driver, pdo));
    driver->StartDevice(KE_IO_AcquireUpperDevice(pdo->id).Ptr());
    auto device = KE_IO_AcquireUpperDevice(pdo->id).Ptr();
    kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
    REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
    REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
    REQUIRE_FALSE(KE_PNP_RemoveDeviceAndWait(pdo));
    oldDevice = device;
  }
  for (const auto &device : detached) {
    REQUIRE(KE_IO_CreateDeviceStream(device));
  }
  test_console_mirror::Reset();
}
