#include <catch2/catch_test_macros.hpp>

#include <kernel/io.hpp>
#include <kernel/resource.hpp>

#include <initializer_list>
#include <utility>

#include "ob_test_support.hpp"
#include "../../../drivers/gfx_wd90c24/wd_accel_grant.hpp"

// The KE_RES_* functions used here are the fake grant in pnp_start_test.cpp:
// a device's grant is exactly the requirements list handed to it. Other tests
// can leave grants (for example on the VGA block) and conflict checks enabled,
// so these grants hold only accelerator ports, which no other test uses.
namespace {
using wd_driver::WdAccelState;

int probeCalls = 0;
bool probeResult = true;

bool CountingProbe() {
  ++probeCalls;
  return probeResult;
}

kernel::KDevicePtr<kernel::KDevice> MakeGrantedPdo(std::initializer_list<std::pair<uint32_t, uint32_t>> ports) {
  EnsureObjectManagerInitialized();
  auto pdo = KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::Video, CreateDeviceFlags::MultipleAllowed).value();
  auto req = KE_RES_CreateRequirementsList(kernel::device_type::Video).value();
  auto alt = KE_RES_AddAlternative(req).value();
  for (const auto &[start, length]: ports)
    REQUIRE_FALSE(KE_RES_AddPort(alt, start, length, kernel::ResourceOption::Fixed, kernel::ResourceShare::DeviceExclusive));
  REQUIRE_FALSE(KE_RES_AssignResources(pdo, req));
  KE_RES_FreeRequirementsList(req);
  return pdo;
}

WdAccelState Resolve(const kernel::KDevicePtr<kernel::KDevice> &pdo, bool wanted = true) {
  probeCalls = 0;
  return wd_driver::Wd_ResolveAccelerator(pdo, wanted, CountingProbe);
}
}// namespace

TEST_CASE("gfx_wd90c24 probes the accelerator when the grant covers 0x23C0-0x23C3", "[gfx_wd90c24][resource]") {
  const auto pdo = MakeGrantedPdo({{0x23C0, 4}});
  probeResult = true;
  CHECK(Resolve(pdo) == WdAccelState::Usable);
  CHECK(probeCalls == 1);

  probeResult = false;
  CHECK(Resolve(pdo) == WdAccelState::Absent);
  CHECK(probeCalls == 1);
  probeResult = true;
  KE_RES_ReleaseResources(pdo);
}

TEST_CASE("gfx_wd90c24 does no accelerator I/O without the accelerator grant", "[gfx_wd90c24][resource]") {
  SECTION("PDO has no accelerator grant") {
    const auto pdo = MakeGrantedPdo({});
    CHECK(Resolve(pdo) == WdAccelState::NotGranted);
    KE_RES_ReleaseResources(pdo);
  }
  SECTION("grant covers the index port but not the data port") {
    const auto pdo = MakeGrantedPdo({{0x23C0, 2}});
    CHECK(Resolve(pdo) == WdAccelState::NotGranted);
    KE_RES_ReleaseResources(pdo);
  }
  SECTION("grant covers the data port but not the index port") {
    const auto pdo = MakeGrantedPdo({{0x23C2, 2}});
    CHECK(Resolve(pdo) == WdAccelState::NotGranted);
    KE_RES_ReleaseResources(pdo);
  }
  SECTION("grant was released") {
    const auto pdo = MakeGrantedPdo({{0x23C0, 4}});
    KE_RES_ReleaseResources(pdo);
    CHECK(Resolve(pdo) == WdAccelState::NotGranted);
  }
  CHECK(probeCalls == 0);
}

TEST_CASE("gfx_wd90c24 does no accelerator I/O when the HIVE disables the blitter", "[gfx_wd90c24][resource]") {
  const auto pdo = MakeGrantedPdo({{0x23C0, 4}});
  CHECK(Resolve(pdo, false) == WdAccelState::Disabled);
  CHECK(probeCalls == 0);
  KE_RES_ReleaseResources(pdo);
}
