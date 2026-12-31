#include <catch2/catch_test_macros.hpp>
#include <kernel/boot/boot_info.hpp>
#include <kernel/hal_interface.hpp>
#include <kernel/konsole.hpp>
#include "../../../kernel-hal-x86-old/pmm.hpp"

#include <atomic>
#include <thread>

UNDOS_HAL_API_DEF uintptr_t HAL_CPU_SaveAndDisableInterrupts() noexcept { return 0; }
UNDOS_HAL_API_DEF void HAL_CPU_RestoreInterrupts(uintptr_t) noexcept {}
UNDOS_HAL_API_DEF bool HAL_ATOMIC_CompareExchange32(
    kernel::VirtualAddress address, uint32_t &expected, uint32_t desired,
    PlatformMemoryOrder) noexcept {
  return __atomic_compare_exchange_n(address.as_ptr<uint32_t>(), &expected, desired,
                                     false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
UNDOS_HAL_API_DEF void HAL_ATOMIC_Store32(
    kernel::VirtualAddress address, uint32_t value, PlatformMemoryOrder) noexcept {
  __atomic_store_n(address.as_ptr<uint32_t>(), value, __ATOMIC_RELEASE);
}
UNDOS_KERNEL_API_DEF void KE_PrintBuffer(const char *, size_t) noexcept {}

namespace {
constexpr uintptr_t kBase = 16u * 1024 * 1024;
constexpr size_t kPage = 4096;

void Initialize(size_t pages) {
  kernel::BootInfoT boot{};
  boot.page_size = kPage;
  boot.memory_regions[0] = {kernel::PhysicalAddress(kBase), pages * kPage,
                            kernel::MemoryRegionType::Available};
  hal::x86::init_pmm(boot);
}

uint64_t FreeBytes() {
  kernel::PhysicalMemoryUsage usage{};
  REQUIRE(HAL_PMM_QueryUsage(&usage));
  return usage.freeBytes;
}
}

TEST_CASE("PMM defers owned frame reuse until its last pin", "[pmm][pmm-pin]") {
  Initialize(2);
  REQUIRE(HAL_PMM_RegisterOwner(7));
  const auto pinned = HAL_PMM_AllocateFrames(1);
  const auto other = HAL_PMM_AllocateFrames(1);
  REQUIRE(pinned == kernel::PhysicalAddress(kBase));
  REQUIRE(other == kernel::PhysicalAddress(kBase + kPage));
  REQUIRE(hal::x86::assign_frame_owner(pinned, 7));
  REQUIRE(HAL_PMM_PinFrame(pinned));
  REQUIRE(HAL_PMM_PinFrame(pinned));
  REQUIRE(HAL_PMM_FreeOwnedFrames(7, pinned, 1));
  uint64_t owned = 9;
  REQUIRE(HAL_PMM_QueryOwnerFrames(7, &owned));
  REQUIRE(owned == 0);
  HAL_PMM_UnregisterOwner(7);
  REQUIRE_FALSE(HAL_PMM_PinFrame(pinned));
  HAL_PMM_FreeFrames(pinned, 1);
  REQUIRE(FreeBytes() == 0);
  REQUIRE_FALSE(HAL_PMM_AllocateFrames(1));
  REQUIRE(HAL_PMM_UnpinFrame(pinned));
  REQUIRE_FALSE(HAL_PMM_AllocateFrames(1));
  REQUIRE(HAL_PMM_UnpinFrame(pinned));
  REQUIRE_FALSE(HAL_PMM_UnpinFrame(pinned));
  REQUIRE(FreeBytes() == kPage);
  REQUIRE(HAL_PMM_AllocateFrames(1) == pinned);
}

TEST_CASE("PMM pin checks and owned range validation are atomic", "[pmm][pmm-pin]") {
  Initialize(2);
  REQUIRE(HAL_PMM_RegisterOwner(7));
  REQUIRE(HAL_PMM_RegisterOwner(8));
  const auto first = HAL_PMM_AllocateFrames(1);
  const auto second = HAL_PMM_AllocateFrames(1);
  REQUIRE(hal::x86::assign_frame_owner(first, 7));
  REQUIRE(hal::x86::assign_frame_owner(second, 8));
  REQUIRE_FALSE(HAL_PMM_PinFrame(kernel::PhysicalAddress(kBase + 1)));
  REQUIRE_FALSE(HAL_PMM_PinFrame(kernel::PhysicalAddress(kBase + 2 * kPage)));
  REQUIRE_FALSE(HAL_PMM_FreeOwnedFrames(7, first, 2));
  uint64_t firstOwned = 0;
  REQUIRE(HAL_PMM_QueryOwnerFrames(7, &firstOwned));
  REQUIRE(firstOwned == 1);
  REQUIRE(HAL_PMM_PinFrame(first));
  REQUIRE(HAL_PMM_UnpinFrame(first));
  REQUIRE(FreeBytes() == 0);
  REQUIRE(HAL_PMM_FreeOwnedFrames(7, first, 1));
  REQUIRE(FreeBytes() == kPage);
  REQUIRE_FALSE(HAL_PMM_PinFrame(first));
}

TEST_CASE("PMM range free retires pinned and unpinned frames independently",
          "[pmm][pmm-pin]") {
  Initialize(2);
  REQUIRE(HAL_PMM_RegisterOwner(21));
  const auto first = HAL_PMM_AllocateFrames(2);
  const auto second = first + kPage;
  REQUIRE(hal::x86::assign_frame_owner(first, 21));
  REQUIRE(hal::x86::assign_frame_owner(second, 21));
  REQUIRE(HAL_PMM_PinFrame(second));
  REQUIRE(HAL_PMM_FreeOwnedFrames(21, first, 2));
  uint64_t owned = 1;
  REQUIRE(HAL_PMM_QueryOwnerFrames(21, &owned));
  REQUIRE(owned == 0);
  HAL_PMM_UnregisterOwner(21);
  REQUIRE(FreeBytes() == kPage);
  REQUIRE(HAL_PMM_AllocateFrames(1) == first);
  REQUIRE_FALSE(HAL_PMM_AllocateFrames(1));
  REQUIRE(HAL_PMM_UnpinFrame(second));
  REQUIRE(FreeBytes() == kPage);
  REQUIRE(HAL_PMM_AllocateFrames(1) == second);
}

TEST_CASE("PMM rejects invalid mixed range without freeing valid frames", "[pmm][pmm-pin]") {
  Initialize(2);
  const auto first = HAL_PMM_AllocateFrames(2);
  const auto second = first + kPage;
  REQUIRE(hal::x86::free_frames_checked(first, 1));
  REQUIRE_FALSE(hal::x86::free_frames_checked(first, 2));
  REQUIRE(FreeBytes() == kPage);
  REQUIRE(HAL_PMM_PinFrame(second));
  REQUIRE(hal::x86::free_frames_checked(second, 1));
  REQUIRE_FALSE(hal::x86::free_frames_checked(second, 1));
  REQUIRE(HAL_PMM_AllocateFrames(1) == first);
  REQUIRE_FALSE(HAL_PMM_AllocateFrames(1));
  REQUIRE(HAL_PMM_UnpinFrame(second));
  REQUIRE(HAL_PMM_AllocateFrames(1) == second);
}

TEST_CASE("PMM pin overflow cannot wrap or release a live frame", "[pmm][pmm-pin]") {
  Initialize(1);
  const auto frame = HAL_PMM_AllocateFrames(1);
  for (uint32_t i = 0; i < UINT16_MAX; ++i) REQUIRE(HAL_PMM_PinFrame(frame));
  REQUIRE_FALSE(HAL_PMM_PinFrame(frame));
  HAL_PMM_FreeFrames(frame, 1);
  for (uint32_t i = 1; i < UINT16_MAX; ++i) REQUIRE(HAL_PMM_UnpinFrame(frame));
  REQUIRE_FALSE(HAL_PMM_AllocateFrames(1));
  REQUIRE(HAL_PMM_UnpinFrame(frame));
  REQUIRE(HAL_PMM_AllocateFrames(1) == frame);
}

TEST_CASE("PMM pin protects a frame while another thread frees it", "[pmm][pmm-pin]") {
  Initialize(1);
  const auto frame = HAL_PMM_AllocateFrames(1);
  REQUIRE(HAL_PMM_PinFrame(frame));
  std::atomic<bool> freed{false};
  std::thread releaser([&] {
    HAL_PMM_FreeFrames(frame, 1);
    freed = true;
  });
  while (!freed.load()) std::this_thread::yield();
  const auto premature = HAL_PMM_AllocateFrames(1);
  releaser.join();
  REQUIRE_FALSE(premature);
  REQUIRE(HAL_PMM_UnpinFrame(frame));
  REQUIRE(HAL_PMM_AllocateFrames(1) == frame);
}
