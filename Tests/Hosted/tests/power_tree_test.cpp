#include <catch2/catch_test_macros.hpp>
#include <kernel/device.hpp>
#include <kernel/driver.hpp>
#include <kernel/io.hpp>
#include <kernel/kobject/KDriverObject.hpp>
#include "ob_test_support.hpp"
#include "power_tree.hpp"

#include <string>
#include <vector>

namespace {
std::vector<std::string> g_log;
kernel::KDevice *g_failOn = nullptr;

std::string Tag(const kernel::KDevicePtr<kernel::KDevice> &d) {
  return std::string(d->hardwareId.data(), d->hardwareId.size());
}

kstd::error_code Suspend(const kernel::KDevicePtr<kernel::KDevice> &d) {
  if (d.get() == g_failOn) return kernel::KernelError::DeviceError;
  g_log.push_back("S:" + Tag(d));
  return {};
}

kstd::error_code Resume(const kernel::KDevicePtr<kernel::KDevice> &d) {
  g_log.push_back("R:" + Tag(d));
  return {};
}

// root(bus, no driver) -> busPdo -> busFdo(bus) -> leafA, leafB
struct PowerFixture {
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDeviceBus> root, busFdo;
  kernel::KDevicePtr<kernel::KDevice> busPdo, leafA, leafB;

  PowerFixture() {
    EnsureObjectManagerInitialized();
    g_log.clear();
    g_failOn = nullptr;
    driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
    driver->Suspend = Suspend;
    driver->Resume = Resume;
    root = KE_IO_CreateBus(nullptr, 0, {}, CreateDeviceFlags::None).value_or(nullptr);
    busPdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value_or(nullptr);
    busFdo = KE_IO_CreateBus(driver, 0, {}, CreateDeviceFlags::None).value_or(nullptr);
    leafA = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value_or(nullptr);
    leafB = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value_or(nullptr);
    busPdo->hardwareId = "pdo";
    busFdo->hardwareId = "fdo";
    leafA->hardwareId = "a";
    leafB->hardwareId = "b";
    REQUIRE_FALSE(KE_IO_AttachChildDevice(root, busPdo));
    REQUIRE(KE_IO_AttachFilterDevice(busFdo, busPdo));
    REQUIRE_FALSE(KE_IO_AttachChildDevice(busFdo, leafA));
    REQUIRE_FALSE(KE_IO_AttachChildDevice(busFdo, leafB));
    for (const auto &d: {busPdo, kernel::KDevicePtr<kernel::KDevice>(busFdo), leafA, leafB})
      d->pnpState = kernel::KPnpState::Started;
  }

  kernel::KDevicePtr<kernel::KDevice> Root() const { return kernel::KDevicePtr<kernel::KDevice>(root); }
};
}// namespace

TEST_CASE("Suspend runs children first and resume parents first", "[power]") {
  PowerFixture f;
  kernel::power::DeviceList suspended;
  REQUIRE_FALSE(kernel::power::SuspendTree(f.Root(), kernel::power::TreeMode::Suspend, suspended));
  CHECK(g_log == std::vector<std::string>{"S:a", "S:b", "S:fdo", "S:pdo"});
  CHECK(f.leafA->powerState == kernel::DevicePowerState::D3);
  CHECK(suspended.size() == 4);

  g_log.clear();
  CHECK(kernel::power::ResumeDevices(suspended) == 0);
  CHECK(g_log == std::vector<std::string>{"R:pdo", "R:fdo", "R:b", "R:a"});
  CHECK(f.leafA->powerState == kernel::DevicePowerState::D0);
  CHECK(suspended.empty());
}

TEST_CASE("A driver refusing suspend rolls back what was suspended", "[power]") {
  PowerFixture f;
  g_failOn = f.busFdo.get();
  kernel::power::DeviceList suspended;
  CHECK(kernel::power::SuspendTree(f.Root(), kernel::power::TreeMode::Suspend, suspended) ==
        kernel::KernelError::DeviceError);
  CHECK(g_log == std::vector<std::string>{"S:a", "S:b", "R:b", "R:a"});
  CHECK(suspended.empty());
  CHECK(f.leafA->powerState == kernel::DevicePowerState::D0);
  CHECK(f.busPdo->powerState == kernel::DevicePowerState::D0);
}

TEST_CASE("A started device without callbacks blocks suspend but not shutdown", "[power]") {
  PowerFixture f;
  auto bare = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
  f.leafB->driverObject = bare;

  kernel::power::DeviceList suspended;
  CHECK(kernel::power::SuspendTree(f.Root(), kernel::power::TreeMode::Suspend, suspended) ==
        kernel::KernelError::Unsupported);
  CHECK(g_log.empty());

  REQUIRE_FALSE(kernel::power::SuspendTree(f.Root(), kernel::power::TreeMode::Shutdown, suspended));
  CHECK(g_log == std::vector<std::string>{"S:a", "S:fdo", "S:pdo"});

  SECTION("devices that are not started are skipped") {
    kernel::power::ResumeDevices(suspended);
    g_log.clear();
    f.leafB->pnpState = kernel::KPnpState::Removed;
    REQUIRE_FALSE(kernel::power::SuspendTree(f.Root(), kernel::power::TreeMode::Suspend, suspended));
    CHECK(g_log == std::vector<std::string>{"S:a", "S:fdo", "S:pdo"});
  }
}
