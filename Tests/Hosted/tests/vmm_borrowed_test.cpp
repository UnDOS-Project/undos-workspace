#include <catch2/catch_test_macros.hpp>

#include "stdkrn.hpp"

#include <kernel/hal_interface.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/mm/vmm.hpp>

#include "ob_test_support.hpp"
#include "smp_test_hooks.hpp"
#include "task_manager_scheduler_hal_hooks.hpp"

#include <cstdlib>
#include <cstring>

namespace test_host_vmm {
kernel::PhysicalAddress RootAtLastMap() noexcept;
void ResetMapCalls() noexcept;
size_t MapCalls() noexcept;
void FailMapAfter(size_t successful) noexcept;
void IgnoreUnmap(uintptr_t page) noexcept;
}// namespace test_host_vmm

namespace test_host_pmm {
uint32_t PinCount(kernel::PhysicalAddress frame) noexcept;
size_t TotalPins() noexcept;
void FailPinAfter(size_t successful) noexcept;
void ResetPins() noexcept;
}// namespace test_host_pmm

namespace {
using kernel::KernelError;
using kernel::vmm::ProtectFlags;
using kernel::vmm::UserAccess;
using kernel::vmm::VirtualAddressDescriptor;

constexpr size_t kPage = 4096;
constexpr auto kUserRW = ProtectFlags::READ | ProtectFlags::WRITE | ProtectFlags::USER;
constexpr auto kUserRO = ProtectFlags::READ | ProtectFlags::USER;
constexpr auto kKernelRW = ProtectFlags::READ | ProtectFlags::WRITE;
const kernel::PhysicalAddress kLowFrame(0x100000);
const kernel::PhysicalAddress kHighFrame(0x101000);
const kernel::PhysicalAddress kCallerRoot(0x9000);
const kernel::PhysicalAddress kSourceRoot(0x7000);

// Two user pages of an address space that is not the active one, so every
// access takes the borrowed-map path with its root switch. The address space
// limit is the end of the second page; the next page models kernel memory.
struct BorrowedUser {
  uint8_t *memory = static_cast<uint8_t *>(std::aligned_alloc(kPage, 3 * kPage));
  kernel::vmm::AddressSpace as{};
  VirtualAddressDescriptor low{};
  VirtualAddressDescriptor high{};
  bool vads;

  BorrowedUser(ProtectFlags lowPte, ProtectFlags highPte, bool withVads = true,
               ProtectFlags lowVad = kUserRW, ProtectFlags highVad = kUserRW)
      : vads(withVads) {
    EnsureObjectManagerInitialized();
    std::memset(memory, 0, 3 * kPage);
    test_sched_hal::SetRoot(kCallerRoot);
    test_host_pmm::ResetPins();
    as.translation_root = kSourceRoot;
    const auto base = kernel::VirtualAddress::from_ptr(memory);
    as.limit = base + 2 * kPage;
    low.start = base;
    low.end = base + kPage;
    low.flags = lowVad;
    high.start = base + kPage;
    high.end = base + 2 * kPage;
    high.flags = highVad;
    if (vads) {
      as.vads.insert(low);
      as.vads.insert(high);
    }
    REQUIRE(HAL_VMM_MapPage(low.start, kLowFrame, lowPte));
    REQUIRE(HAL_VMM_MapPage(high.start, kHighFrame, highPte));
    // A present kernel page right after the user range.
    REQUIRE(HAL_VMM_MapPage(base + 2 * kPage, kernel::PhysicalAddress(0x102000), kUserRW));
  }

  ~BorrowedUser() {
    const auto base = kernel::VirtualAddress::from_ptr(memory);
    HAL_VMM_UnmapPage(base);
    HAL_VMM_UnmapPage(base + kPage);
    HAL_VMM_UnmapPage(base + 2 * kPage);
    if (vads) {
      as.vads.remove(&low);
      as.vads.remove(&high);
    }
    test_host_pmm::ResetPins();
    test_sched_hal::Reset();
    std::free(memory);
  }

  kernel::VirtualAddress at(size_t offset) const {
    return kernel::VirtualAddress::from_ptr(memory) + offset;
  }

  // The borrowed walk leaves the caller's root, interrupts and the lock as
  // they were.
  void require_restored() const {
    REQUIRE(HAL_VMM_GetCurrentTranslationRoot() == kCallerRoot);
    REQUIRE(test_smp::InterruptsEnabled());
    REQUIRE(as.lock.debug_state() == 0);
  }
};

// Borrowed alias descriptors in the kernel address space. (Map calls are not
// counted: the kernel heap can map pages when it grows.)
size_t borrowed_vads() {
  size_t count = 0;
  KE_VMM_GetKernelAddressSpace().vads.each([&](kernel::vmm::VirtualAddressDescriptor *vad) {
    if (vad->kind != kernel::vmm::VadKind::Ordinary && vad->kind != kernel::vmm::VadKind::BorrowedFree)
      ++count;
  });
  return count;
}

void require_rejected(BorrowedUser &user, kernel::VirtualAddress addr, size_t size,
                      UserAccess access, KernelError error) {
  const size_t before = borrowed_vads();
  const auto mapped = KE_VMM_MapBorrowed(addr, size, user.as, access);
  REQUIRE_FALSE(mapped);
  REQUIRE(mapped.error() == error);
  REQUIRE(test_host_pmm::TotalPins() == 0);
  REQUIRE(borrowed_vads() == before);
  user.require_restored();
}
}// namespace

TEST_CASE("KE_VMM_MapPhysical maps under the target root from another active root",
          "[vmm]") {
  EnsureObjectManagerInitialized();
  test_sched_hal::SetRoot(kCallerRoot);
  kernel::vmm::AddressSpace as{};
  as.translation_root = kSourceRoot;
  const kernel::VirtualAddress page(0x40000000);
  REQUIRE(KE_VMM_MapPhysical(as, page, kLowFrame, kKernelRW) == KernelError::Success);
  REQUIRE(test_host_vmm::RootAtLastMap() == kSourceRoot);
  REQUIRE(HAL_VMM_GetPhysicalAddress(page) == kLowFrame);
  REQUIRE(HAL_VMM_GetCurrentTranslationRoot() == kCallerRoot);
  REQUIRE(test_smp::InterruptsEnabled());
  HAL_VMM_UnmapPage(page);

  kernel::vmm::AddressSpace rootless{};
  REQUIRE(KE_VMM_MapPhysical(rootless, page, kLowFrame, kKernelRW) == KernelError::InvalidState);
  REQUIRE(HAL_VMM_GetPhysicalAddress(page) == kernel::PhysicalAddress(0));
  test_sched_hal::Reset();
}

TEST_CASE("KE_VMM_MapBorrowed rejects ranges at or above the address-space limit",
          "[vmm][borrowed]") {
  BorrowedUser user(kUserRW, kUserRW);
  require_rejected(user, user.at(2 * kPage), 16, UserAccess::Read, KernelError::InvalidAddress);
  require_rejected(user, user.at(2 * kPage - 8), 16, UserAccess::Read, KernelError::InvalidAddress);
  require_rejected(user, user.at(2 * kPage), 16, UserAccess::Write, KernelError::InvalidAddress);

  kernel::vmm::AddressSpace unlimited{};
  unlimited.translation_root = kSourceRoot;
  const auto mapped = KE_VMM_MapBorrowed(user.at(0), 16, unlimited, UserAccess::Read);
  REQUIRE_FALSE(mapped);
  REQUIRE(mapped.error() == KernelError::InvalidAddress);
}

TEST_CASE("KE_VMM_MapBorrowed rejects kernel-only pages and invalid VADs",
          "[vmm][borrowed]") {
  SECTION("page entry without USER and no VAD") {
    BorrowedUser user(kKernelRW, kUserRW, false);
    require_rejected(user, user.at(0), 16, UserAccess::Read, KernelError::InvalidAddress);
    // The second page alone is a valid user page.
    const auto mapped = KE_VMM_MapBorrowed(user.at(kPage), 16, user.as, UserAccess::Read);
    REQUIRE(mapped);
    REQUIRE_FALSE(KE_VMM_UnmapBorrowed(*mapped, 16, user.as));
  }
  SECTION("VAD without USER") {
    BorrowedUser user(kUserRW, kUserRW, true, kKernelRW, kUserRW);
    require_rejected(user, user.at(0), 16, UserAccess::Read, KernelError::InvalidAddress);
  }
  SECTION("VAD that is not Ordinary") {
    BorrowedUser user(kUserRW, kUserRW);
    user.high.kind = kernel::vmm::VadKind::BorrowedActive;
    require_rejected(user, user.at(kPage - 8), 16, UserAccess::Read, KernelError::InvalidAddress);
    user.high.kind = kernel::vmm::VadKind::Ordinary;
  }
  SECTION("unmapped page") {
    BorrowedUser user(kUserRW, kUserRW);
    HAL_VMM_UnmapPage(user.high.start);
    require_rejected(user, user.at(0), 2 * kPage, UserAccess::Read, KernelError::InvalidAddress);
  }
}

TEST_CASE("KE_VMM_MapBorrowed checks write access and maps read aliases read-only",
          "[vmm][borrowed]") {
  SECTION("read-only page entry") {
    BorrowedUser user(kUserRW, kUserRO);
    require_rejected(user, user.at(kPage - 8), 16, UserAccess::Write, KernelError::InvalidAddress);
  }
  SECTION("read-only VAD over a writable page entry") {
    BorrowedUser user(kUserRW, kUserRW, true, kUserRW, kUserRO);
    require_rejected(user, user.at(kPage), 16, UserAccess::Write, KernelError::InvalidAddress);
  }
  SECTION("read access to a read-only page") {
    BorrowedUser user(kUserRW, kUserRO);
    const auto mapped = KE_VMM_MapBorrowed(user.at(kPage + 4), 16, user.as, UserAccess::Read);
    REQUIRE(mapped);
    user.require_restored();
    REQUIRE(test_host_pmm::PinCount(kHighFrame) == 1);
    auto flags = ProtectFlags::NONE;
    REQUIRE(HAL_VMM_QueryPage(*mapped, &flags));
    REQUIRE_FALSE(kernel::vmm::has_flag(flags, ProtectFlags::WRITE));
    REQUIRE(HAL_VMM_GetPhysicalAddress(mapped->align_down(kPage)) == kHighFrame);
    REQUIRE_FALSE(KE_VMM_UnmapBorrowed(*mapped, 16, user.as));
    REQUIRE(test_host_pmm::TotalPins() == 0);
  }
}

TEST_CASE("KE_VMM_MapBorrowed pins every source frame until unmap",
          "[vmm][borrowed]") {
  BorrowedUser user(kUserRW, kUserRW);
  const auto mapped = KE_VMM_MapBorrowed(user.at(kPage - 8), 16, user.as, UserAccess::Write);
  REQUIRE(mapped);
  user.require_restored();
  REQUIRE((mapped->value & (kPage - 1)) == kPage - 8);
  REQUIRE(test_host_pmm::PinCount(kLowFrame) == 1);
  REQUIRE(test_host_pmm::PinCount(kHighFrame) == 1);
  const auto alias = mapped->align_down(kPage);
  REQUIRE(HAL_VMM_GetPhysicalAddress(alias) == kLowFrame);
  REQUIRE(HAL_VMM_GetPhysicalAddress(alias + kPage) == kHighFrame);
  auto flags = ProtectFlags::NONE;
  REQUIRE(HAL_VMM_QueryPage(alias, &flags));
  REQUIRE(kernel::vmm::has_flag(flags, ProtectFlags::WRITE));

  REQUIRE_FALSE(KE_VMM_UnmapBorrowed(*mapped, 16, user.as));
  REQUIRE(test_host_pmm::TotalPins() == 0);
  REQUIRE_FALSE(HAL_VMM_GetPhysicalAddress(alias));
}

TEST_CASE("KE_VMM_MapBorrowed releases pins on every failure path",
          "[vmm][borrowed]") {
  BorrowedUser user(kUserRW, kUserRW);
  SECTION("second frame cannot be pinned") {
    test_host_pmm::FailPinAfter(1);
    require_rejected(user, user.at(0), 2 * kPage, UserAccess::Read, KernelError::InvalidAddress);
  }
  SECTION("alias mapping fails after one page") {
    test_host_vmm::FailMapAfter(1);
    const auto mapped = KE_VMM_MapBorrowed(user.at(0), 2 * kPage, user.as, UserAccess::Write);
    REQUIRE_FALSE(mapped);
    REQUIRE(test_host_pmm::TotalPins() == 0);
    // The reserved alias range went back to reuse.
    const auto again = KE_VMM_MapBorrowed(user.at(0), 2 * kPage, user.as, UserAccess::Write);
    REQUIRE(again);
    REQUIRE_FALSE(KE_VMM_UnmapBorrowed(*again, 2 * kPage, user.as));
    REQUIRE(test_host_pmm::TotalPins() == 0);
  }
  SECTION("an alias page that stays mapped keeps its pin") {
    const auto mapped = KE_VMM_MapBorrowed(user.at(0), 16, user.as, UserAccess::Read);
    REQUIRE(mapped);
    test_host_vmm::IgnoreUnmap(mapped->value);
    REQUIRE(KE_VMM_UnmapBorrowed(*mapped, 16, user.as));
    test_host_vmm::IgnoreUnmap(0);
    REQUIRE(test_host_pmm::PinCount(kLowFrame) == 1);
    HAL_VMM_UnmapPage(*mapped);
  }
}

TEST_CASE("KE_VMM_MapBorrowed rejects the kernel address space and unknown access",
          "[vmm][borrowed]") {
  BorrowedUser user(kUserRW, kUserRW);
  auto &kernelAs = KE_VMM_GetKernelAddressSpace();
  const auto fromKernel = KE_VMM_MapBorrowed(user.at(0), 16, kernelAs, UserAccess::Read);
  REQUIRE_FALSE(fromKernel);
  REQUIRE(fromKernel.error() == KernelError::InvalidArgument);
  require_rejected(user, user.at(0), 16, static_cast<UserAccess>(7), KernelError::InvalidArgument);
}

TEST_CASE("User copies to an inactive address space apply the borrowed checks",
          "[vmm][usercopy][borrowed]") {
  SECTION("read-only destination") {
    BorrowedUser user(kUserRW, kUserRO);
    const uint8_t value[16]{0xAA};
    REQUIRE(KE_VMM_CopyToUser(user.as, user.memory + kPage, value, sizeof(value)) ==
            KernelError::InvalidAddress);
    REQUIRE(test_host_pmm::TotalPins() == 0);
    user.require_restored();
    REQUIRE_FALSE(KE_VMM_CopyToUser(user.as, user.memory, value, sizeof(value)));
    REQUIRE(test_host_pmm::TotalPins() == 0);
  }
  SECTION("kernel-only source") {
    BorrowedUser user(kKernelRW, kUserRW, false);
    uint8_t in[16]{};
    REQUIRE(KE_VMM_CopyFromUser(user.as, in, user.memory, sizeof(in)) ==
            KernelError::InvalidAddress);
    REQUIRE(KE_VMM_CopyFromUser(user.as, in, user.memory + 2 * kPage, sizeof(in)) ==
            KernelError::InvalidAddress);
    REQUIRE_FALSE(KE_VMM_CopyFromUser(user.as, in, user.memory + kPage, sizeof(in)));
    REQUIRE(test_host_pmm::TotalPins() == 0);
    user.require_restored();
  }
}
