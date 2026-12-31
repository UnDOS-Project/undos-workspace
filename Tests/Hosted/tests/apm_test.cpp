#include <catch2/catch_test_macros.hpp>

#include "../../../kernel/API/include/kernel/hal/x86/bios.hpp"
#include "../../../drivers/apm/apm_battery.hpp"
#include "../../../drivers/apm/apm_gdt.hpp"
#include "../../../drivers/apm/apm_low_memory.hpp"
#include "../../../kernel-hal-x86-old/v86_bios_policy.hpp"
#include "../../../kernel-hal-x86-old/v86_bios_registers.hpp"

namespace {
bool RejectApmSuspend(uint8_t interrupt_number,
                      const HAL_x86_BiosRegsEx &regs) noexcept {
  return !apm::IsInt15ApmSuspend(interrupt_number, regs.eax, regs.ecx);
}
}// namespace

TEST_CASE("APM BIOS policy rejects suspend before generic BIOS entry", "[apm]") {
  HAL_x86_BiosRegsEx suspend{};
  suspend.eax = apm::FnSetPowerState;
  suspend.ecx = apm::StateSuspend;
  REQUIRE_FALSE(hal::x86::bios_int_policy_allows(0x15, suspend, nullptr));
  REQUIRE_FALSE(hal::x86::bios_int_policy_allows(0x15, suspend, &RejectApmSuspend));
  REQUIRE(hal::x86::bios_int_policy_allows(0x10, suspend, nullptr));
  HAL_x86_BiosRegsEx other_int15{};
  other_int15.eax = apm::FnInstallationCheck;
  REQUIRE_FALSE(hal::x86::bios_int_policy_allows(0x15, other_int15, nullptr));

  suspend.ecx = apm::StateOff;
  REQUIRE(hal::x86::bios_int_policy_allows(0x15, suspend, &RejectApmSuspend));
  REQUIRE_FALSE(apm::ShouldFallbackToRealMode(apm::Connect32Result::Busy));
  REQUIRE(apm::ShouldFallbackToRealMode(apm::Connect32Result::MonitorFailure));
  REQUIRE_FALSE(apm::ShouldFallbackToRealMode(apm::Connect32Result::Unavailable));
  REQUIRE(apm::ShouldFallbackToRealMode(apm::Connect32Result::BiosRejected));
}

TEST_CASE("APM idle callbacks pair CPU Idle with CPU Busy only when required", "[apm]") {
  apm::IdleBusyPolicy policy;
  REQUIRE_FALSE(policy.busy_pending());
  policy.idle_completed(false);
  REQUIRE_FALSE(policy.busy_pending());
  policy.idle_completed(true);
  REQUIRE(policy.busy_pending());
  policy.busy_completed();
  REQUIRE_FALSE(policy.busy_pending());
}

TEST_CASE("APM version, status and event decoding remains driver-owned", "[apm]") {
  const auto version = apm::DecodeVersion(0x0102);
  REQUIRE(version.major == 1);
  REQUIRE(version.minor == 2);

  const auto status = apm::DecodePowerStatus(0x0103, 0x080A, 120);
  const auto battery = apm::ToBatteryReport(status);
  REQUIRE(status.ac == apm::AcLine::Online);
  REQUIRE(battery.percent == 10);
  REQUIRE((battery.flags & apm::status_flag::Charging) != 0);
  REQUIRE(apm::ToAcReport(status).flags == apm::status_flag::AcOnline);
  REQUIRE(apm::DecodeEvent(0x0003) == apm::Event::NormalResume);
  REQUIRE(apm::IsSuspendRequest(apm::DecodeEvent(0x0002)));
  REQUIRE(apm::NoEventPending(true, 0x8000));
}

TEST_CASE("APM GDT descriptors preserve the BIOS segment bases and BDA window", "[apm]") {
  constexpr uint32_t window = 0xD0000000;
  const auto code = apm::gdt::Code32(window, 0x1234);
  const auto code16 = apm::gdt::Code16(window, 0x5678);
  const auto data = apm::gdt::Data(window, 0x9ABC);
  const auto bda = apm::gdt::Bda(window);
  REQUIRE(code.base == window + 0x12340);
  REQUIRE(code.limit == 0xFFFF);
  REQUIRE(code.access == 0x9A);
  REQUIRE(code.granularity == 0x40);
  REQUIRE(code16.base == window + 0x56780);
  REQUIRE(code16.granularity == 0);
  REQUIRE(data.base == window + 0x9ABC0);
  REQUIRE(data.access == 0x92);
  REQUIRE(bda.base == window + 0x400);
  REQUIRE(bda.limit == 0xFBFF);
  REQUIRE(apm::gdt::SelCode32 == 0x30);
  REQUIRE(apm::gdt::SelBda == 0x40);
  REQUIRE(apm::gdt::SelData == 0x48);
}

TEST_CASE("APM low-memory mapper preserves cache attributes and rolls back", "[apm]") {
  size_t mapped = 0;
  size_t unmapped = 0;
  bool cache_range_ok = true;
  const bool success = apm::MapLowMemoryPages(
      [&](size_t i, size_t physical, kernel::vmm::ProtectFlags flags) {
        ++mapped;
        const bool uncached = physical >= 0xA0000 && physical < 0xC0000;
        cache_range_ok = cache_range_ok &&
            (uncached == kernel::vmm::has_flag(flags, kernel::vmm::ProtectFlags::NOCACHE)) &&
            ((flags & (kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::WRITE)) ==
             (kernel::vmm::ProtectFlags::READ | kernel::vmm::ProtectFlags::WRITE));
        return i != 255;
      },
      [&](size_t) { ++unmapped; });
  REQUIRE_FALSE(success);
  REQUIRE(mapped == 256);
  REQUIRE(unmapped == 255);
  REQUIRE(cache_range_ok);

  mapped = 0;
  unmapped = 0;
  REQUIRE(apm::MapLowMemoryPages(
      [&](size_t, size_t, kernel::vmm::ProtectFlags) { ++mapped; return true; },
      [&](size_t) { ++unmapped; }));
  REQUIRE(mapped == 256);
  REQUIRE(unmapped == 0);
}

TEST_CASE("wide BIOS transport is additive to the legacy register layout", "[apm][v86]") {
  static_assert(sizeof(HAL_x86_BiosRegs) == 18);
  static_assert(sizeof(HAL_x86_BiosRegsEx) == 36);
  HAL_x86_BiosRegsEx regs{};
  hal::x86::store_bios_register_result(regs, 1, 0xABCD1234, 3, 4, 5, 6,
                                       7, 8, 9, 10, 0x202);
  REQUIRE(regs.eax == 1);
  REQUIRE(regs.ebx == 0xABCD1234);
  REQUIRE(regs.ecx == 3);
  REQUIRE(regs.eflags == 0x202);
}
