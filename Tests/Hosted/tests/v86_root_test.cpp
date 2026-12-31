#include <catch2/catch_test_macros.hpp>

#include "../../../kernel-hal-x86-old/v86_root.hpp"

namespace {
struct RootOps {
  uintptr_t current = 0x1000;
  uintptr_t fail_map = UINTPTR_MAX;
  uintptr_t fail_verify = UINTPTR_MAX;
  size_t mapped = 0;
  size_t verified = 0;
  bool disabled = false;
  bool restored = false;
  bool destroyed = false;
  bool fail_create = false;

  uintptr_t disable_interrupts() noexcept { disabled = true; return 0x202; }
  void restore_interrupts(uintptr_t state) noexcept { restored = state == 0x202; }
  uintptr_t current_root() noexcept { return current; }
  uintptr_t create_root() noexcept { return fail_create ? 0 : 0x2000; }
  void switch_root(uintptr_t root) noexcept { current = root; }
  void destroy_root(uintptr_t root) noexcept {
    destroyed = root == 0x2000 && current == 0x1000 && disabled && !restored;
  }
  bool map_identity(uintptr_t address, bool user, bool uncached) noexcept {
    if (address == fail_map) return false;
    if (current != 0x2000 || user != (address < 0x110000) ||
        uncached != (address >= 0xa0000 && address < 0xc0000)) return false;
    ++mapped;
    return true;
  }
  bool verify_identity(uintptr_t address, bool user, bool uncached) noexcept {
    if (address == fail_verify) return false;
    if (current != 0x2000 || user != (address < 0x110000) ||
        uncached != (address >= 0xa0000 && address < 0xc0000)) return false;
    ++verified;
    return true;
  }
};

struct ScratchOps {
  size_t maps = 0;
  size_t unmaps = 0;
  size_t fail_map = SIZE_MAX;
  size_t fail_verify = SIZE_MAX;
  bool reserve_failure = false;
  bool release_failure = false;
  bool released = false;
  uintptr_t reserve(size_t size) noexcept {
    return !reserve_failure && size == 9 * 4096 ? 0xc8000000 : 0;
  }
  bool map(uintptr_t virt, uintptr_t phys) noexcept {
    if (maps == fail_map) return false;
    if (virt != 0xc8000000 + maps * 4096 || phys != 0x10000 + maps * 4096)
      return false;
    ++maps;
    return true;
  }
  bool verify(uintptr_t virt, uintptr_t phys) noexcept {
    const auto index = (virt - 0xc8000000) / 4096;
    return index != fail_verify && index < maps && phys == 0x10000 + index * 4096;
  }
  void unmap(uintptr_t) noexcept { ++unmaps; }
  bool release(uintptr_t virt) noexcept {
    released = virt == 0xc8000000;
    return !release_failure;
  }
};
}

TEST_CASE("BIOS root preparation verifies all mappings before publication", "[v86-root]") {
  RootOps ops;
  REQUIRE(hal::x86::prepare_v86_root(ops) == 0x2000);
  REQUIRE(ops.current == 0x1000);
  REQUIRE(ops.mapped == 4096);
  REQUIRE(ops.verified == 4096);
  REQUIRE(ops.restored);
  REQUIRE_FALSE(ops.destroyed);
}

TEST_CASE("BIOS scratch preparation verifies mappings and unwinds failure", "[v86-root]") {
  using hal::x86::V86ScratchStatus;
  uintptr_t alias = 0;
  ScratchOps ready;
  REQUIRE(hal::x86::prepare_v86_scratch(ready, alias) == V86ScratchStatus::Ready);
  REQUIRE(alias == 0xc8000000);
  REQUIRE(ready.maps == 9);
  REQUIRE_FALSE(ready.released);

  ScratchOps map_failure;
  map_failure.fail_map = 4;
  REQUIRE(hal::x86::prepare_v86_scratch(map_failure, alias) == V86ScratchStatus::MapFailed);
  REQUIRE(alias == 0);
  REQUIRE(map_failure.unmaps == 4);
  REQUIRE(map_failure.released);

  ScratchOps verify_failure;
  verify_failure.fail_verify = 8;
  verify_failure.release_failure = true;
  REQUIRE(hal::x86::prepare_v86_scratch(verify_failure, alias) == V86ScratchStatus::CleanupFailed);
  REQUIRE(verify_failure.unmaps == 9);
  REQUIRE(alias == 0);

  ScratchOps no_region;
  no_region.reserve_failure = true;
  REQUIRE(hal::x86::prepare_v86_scratch(no_region, alias) == V86ScratchStatus::ReserveFailed);
  REQUIRE_FALSE(no_region.released);
}

TEST_CASE("BIOS root preparation restores caller and retires failed roots", "[v86-root]") {
  for (const bool verification : {false, true}) {
    RootOps ops;
    if (verification) ops.fail_verify = 0xa0000;
    else ops.fail_map = 0x10000;
    REQUIRE(hal::x86::prepare_v86_root(ops) == 0);
    REQUIRE(ops.destroyed);
    REQUIRE(ops.restored);
    REQUIRE(ops.current == 0x1000);
  }
  RootOps no_memory;
  no_memory.fail_create = true;
  REQUIRE(hal::x86::prepare_v86_root(no_memory) == 0);
  REQUIRE(no_memory.restored);
  REQUIRE(no_memory.current == 0x1000);
  REQUIRE_FALSE(no_memory.destroyed);
}
