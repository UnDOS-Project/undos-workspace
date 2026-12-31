#include <catch2/catch_test_macros.hpp>

#include "../../../kernel/Components/Executive/src/ipc/shared_page_array.hpp"

namespace {
struct TestSharedBacking {
  kernel::PhysicalAddress *pages = nullptr;
  size_t pageCount = 0;
  kernel::SpinLock pagesLock;
};
} // namespace

TEST_CASE("shared section pages are installed lazily", "[ipc][section]") {
  TestSharedBacking section;
  kernel::PhysicalAddress page{};
  section.pages = &page;
  section.pageCount = 1;

  size_t allocations = 0;
  size_t initializations = 0;
  size_t frees = 0;
  const auto allocate = [&]() noexcept {
    ++allocations;
    return kernel::PhysicalAddress(0x1000);
  };
  const auto initialize = [&](kernel::PhysicalAddress physical) noexcept {
    ++initializations;
    return physical.value == 0x1000;
  };
  const auto free = [&](kernel::PhysicalAddress) noexcept { ++frees; };

  const auto first = kernel::ipc::get_or_allocate_shared_page(
      section, 0, allocate, initialize, free);
  REQUIRE(first);
  CHECK(first->value == 0x1000);
  CHECK(allocations == 1);
  CHECK(initializations == 1);
  CHECK(frees == 0);

  const auto second = kernel::ipc::get_or_allocate_shared_page(
      section, 0, allocate, initialize, free);
  REQUIRE(second);
  CHECK(second->value == 0x1000);
  CHECK(allocations == 1);
  CHECK(initializations == 1);
}

TEST_CASE("shared section page allocation frees a losing race", "[ipc][section]") {
  TestSharedBacking section;
  kernel::PhysicalAddress page{};
  section.pages = &page;
  section.pageCount = 1;

  size_t frees = 0;
  uintptr_t candidateFreed = 0;
  const auto result = kernel::ipc::get_or_allocate_shared_page(
      section, 0,
      []() noexcept { return kernel::PhysicalAddress(0x1000); },
      [&](kernel::PhysicalAddress) noexcept {
        kstd::unique_lock lock(section.pagesLock);
        section.pages[0] = kernel::PhysicalAddress(0x2000);
        return true;
      },
      [&](kernel::PhysicalAddress physical) noexcept {
        candidateFreed = physical.value;
        ++frees;
      });

  REQUIRE(result);
  CHECK(result->value == 0x2000);
  CHECK(frees == 1);
  CHECK(candidateFreed == 0x1000);
}