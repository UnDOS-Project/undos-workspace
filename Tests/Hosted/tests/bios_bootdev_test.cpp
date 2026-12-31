#include <catch2/catch_test_macros.hpp>

#include <kernel/hal/x86/bootdev.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/scheduler.hpp>
#include "../../../kernel-hal-x86-old/v86.hpp"

#include <atomic>
#include <chrono>
#include <thread>

namespace {
hal::x86::BiosCallStatus first_status;
unsigned calls;
uint16_t functions[3];
uint16_t drives[3];
bool edd_supported;
bool geometry_supported;
bool mock_claimed;
bool alias_available = true;
alignas(8) uint8_t scratch[0x9000];
bool rejected_nested_claim;
std::atomic<bool> block_bios{false};
std::atomic<bool> bios_entered{false};
std::atomic<bool> release_bios{false};
std::atomic<unsigned> yields{0};
thread_local bool interrupts_enabled = true;
thread_local bool in_interrupt = false;
}

UNDOS_HAL_API_DEF uintptr_t HAL_CPU_SaveAndDisableInterrupts() noexcept {
  const uintptr_t state = interrupts_enabled ? 0x200 : 0;
  interrupts_enabled = false;
  return state;
}
UNDOS_HAL_API_DEF void HAL_CPU_RestoreInterrupts(uintptr_t state) noexcept {
  interrupts_enabled = (state & 0x200) != 0;
}
UNDOS_HAL_API_DEF bool HAL_CPU_InHardwareInterrupt() noexcept { return in_interrupt; }
UNDOS_HAL_API_DEF bool HAL_ATOMIC_CompareExchange32(
    kernel::VirtualAddress address, uint32_t &expected, uint32_t desired,
    PlatformMemoryOrder) noexcept {
  return __atomic_compare_exchange_n(address.as_ptr<uint32_t>(), &expected, desired,
                                     false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
UNDOS_HAL_API_DEF void HAL_ATOMIC_Store32(kernel::VirtualAddress address,
                                           uint32_t value, PlatformMemoryOrder) noexcept {
  __atomic_store_n(address.as_ptr<uint32_t>(), value, __ATOMIC_RELEASE);
}
UNDOS_KERNEL_API_DEF void KE_SCHED_Yield() noexcept {
  ++yields;
  std::this_thread::yield();
}

hal::x86::BiosClaim::BiosClaim() noexcept {
  if (!mock_claimed) {
    mock_claimed = true;
    owned_ = true;
  }
}
hal::x86::BiosClaim::~BiosClaim() { release(); }
void hal::x86::BiosClaim::release() noexcept {
  if (!owned_) return;
  owned_ = false;
  mock_claimed = false;
}
volatile uint8_t *hal::x86::bios_scratch_alias() noexcept {
  return alias_available ? scratch : nullptr;
}
hal::x86::BiosCallStatus hal::x86::exec_bios_disk_int(BiosClaim &claim,
                                                      HAL_x86_BiosRegs &regs) noexcept {
  if (!claim.owns()) return BiosCallStatus::Busy;
  BiosClaim nested;
  rejected_nested_claim = !nested.owns();
  return exec_bios_int(0x13, regs);
}

hal::x86::BiosCallStatus hal::x86::exec_bios_int(uint8_t interrupt_number,
                                                HAL_x86_BiosRegs &regs) noexcept {
  if (interrupt_number != 0x13 || calls >= 3) return BiosCallStatus::MonitorFailure;
  functions[calls++] = regs.ax;
  drives[calls - 1] = regs.dx & 0xffu;
  if (block_bios.exchange(false)) {
    bios_entered = true;
    while (!release_bios.load()) std::this_thread::yield();
  }
  if (calls == 1 && first_status != BiosCallStatus::Completed) return first_status;
  if (regs.ax == 0x4100) {
    if (edd_supported) {
      regs.bx = 0xAA55;
      regs.cx = 1;
    } else {
      regs.flags |= 1;
    }
  } else if (regs.ax == 0x0800) {
    if (geometry_supported) {
      regs.cx = 0x0101;
      regs.dx = 2;
    } else {
      regs.flags |= 1;
    }
  } else if (regs.ax == 0x4200) {
    for (unsigned i = 0; i < 512; ++i) scratch[0x10 + i] = static_cast<uint8_t>(i);
  }
  return BiosCallStatus::Completed;
}

TEST_CASE("boot device does not retry failed BIOS entry as CHS", "[bios-bootdev]") {
  for (const auto status : {hal::x86::BiosCallStatus::Busy,
                            hal::x86::BiosCallStatus::Unavailable,
                            hal::x86::BiosCallStatus::MonitorFailure}) {
    first_status = status;
    calls = 0;
    edd_supported = false;
    geometry_supported = true;
    uint8_t out[512]{};
    REQUIRE_FALSE(HAL_BOOTDEV_ReadSectors(0x81, 7, 1, {out, sizeof(out)}));
    REQUIRE(calls == 1);
    REQUIRE(functions[0] == 0x4100);
  }
}

TEST_CASE("boot device falls back only after completed EDD rejection", "[bios-bootdev]") {
  first_status = hal::x86::BiosCallStatus::Completed;
  calls = 0;
  edd_supported = false;
  geometry_supported = true;
  uint8_t out[512]{};
  REQUIRE(HAL_BOOTDEV_ReadSectors(0x81, 0, 1, {out, sizeof(out)}));
  REQUIRE(calls == 3);
  REQUIRE(functions[0] == 0x4100);
  REQUIRE(functions[1] == 0x0800);
  REQUIRE(drives[0] == 0x81);
  REQUIRE(drives[1] == 0x81);
  REQUIRE(drives[2] == 0x81);

  calls = 0;
  edd_supported = true;
  REQUIRE(HAL_BOOTDEV_ReadSectors(0x81, 7, 1, {out, sizeof(out)}));
  REQUIRE(calls == 2);
}

TEST_CASE("boot device holds one claim across probe, scratch and BIOS read", "[bios-bootdev]") {
  first_status = hal::x86::BiosCallStatus::Completed;
  calls = 0;
  edd_supported = true;
  rejected_nested_claim = false;
  uint8_t out[512]{};
  REQUIRE(HAL_BOOTDEV_ReadSectors(0x81, 7, 1, {out, sizeof(out)}));
  REQUIRE(calls == 2);
  REQUIRE(functions[0] == 0x4100);
  REQUIRE(functions[1] == 0x4200);
  REQUIRE(drives[0] == 0x81);
  REQUIRE(drives[1] == 0x81);
  REQUIRE(rejected_nested_claim);
  REQUIRE(scratch[0] == 0x10);
  REQUIRE(scratch[2] == 1);
  REQUIRE(scratch[8] == 7);
  REQUIRE(out[0] == 0);
  REQUIRE(out[255] == 255);
  REQUIRE(out[511] == 255);
  REQUIRE_FALSE(mock_claimed);
}

TEST_CASE("boot device does not enter firmware without claim and scratch alias", "[bios-bootdev]") {
  calls = 0;
  {
    hal::x86::BiosClaim owner;
    REQUIRE(owner.owns());
    uint16_t count = 0;
    REQUIRE_FALSE(HAL_BOOTDEV_GetHardDiskCount(count));
    REQUIRE(calls == 0);
  }
  alias_available = false;
  uint16_t count = 0;
  REQUIRE_FALSE(HAL_BOOTDEV_GetHardDiskCount(count));
  REQUIRE(calls == 0);
  REQUIRE_FALSE(mock_claimed);
  alias_available = true;
}

TEST_CASE("concurrent boot disk operations wait for the scratch transaction", "[bios-bootdev]") {
  first_status = hal::x86::BiosCallStatus::Completed;
  calls = 0;
  edd_supported = true;
  geometry_supported = true;
  yields = 0;
  bios_entered = false;
  release_bios = false;
  block_bios = true;
  bool first = false;
  bool second = false;
  uint8_t out[512]{};
  uint16_t count = 0;
  std::thread owner([&] { first = HAL_BOOTDEV_GetHardDiskCount(count); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!bios_entered.load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  const bool entered = bios_entered.load();
  std::thread waiter([&] { second = HAL_BOOTDEV_ReadSectors(0x80, 7, 1, {out, sizeof(out)}); });
  while (yields.load() == 0 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::yield();
  const bool waited = yields.load() != 0;

  bool irq_result = true;
  std::thread irq([&] {
    in_interrupt = true;
    interrupts_enabled = false;
    uint16_t irq_count = 0;
    irq_result = HAL_BOOTDEV_GetHardDiskCount(irq_count);
  });
  irq.join();
  release_bios = true;
  owner.join();
  waiter.join();
  REQUIRE(entered);
  REQUIRE(waited);
  REQUIRE_FALSE(irq_result);
  REQUIRE(first);
  REQUIRE(second);
  REQUIRE(calls == 3);
  REQUIRE(functions[1] == 0x4100);
  REQUIRE(functions[2] == 0x4200);
  REQUIRE(out[255] == 255);
}

TEST_CASE("boot disk count comes from BIOS geometry response", "[bios-bootdev]") {
  first_status = hal::x86::BiosCallStatus::Completed;
  calls = 0;
  geometry_supported = true;
  uint16_t count = 0;
  REQUIRE(HAL_BOOTDEV_GetHardDiskCount(count));
  REQUIRE(count == 2);
  REQUIRE(functions[0] == 0x0800);
  REQUIRE(drives[0] == 0x80);
}
