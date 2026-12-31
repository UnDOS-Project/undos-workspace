#include "time_snapshot.hpp"

#include <catch2/catch_test_macros.hpp>

namespace {

struct Script {
  const volatile uint32_t *sequenceAddress{};
  const volatile uint32_t *lowAddress{};
  const volatile uint32_t *highAddress{};
  uint32_t sequenceValues[4]{};
  uint32_t lowValues[2]{};
  uint32_t highValues[2]{};
  size_t sequenceReads{};
  size_t lowReads{};
  size_t highReads{};
  PlatformMemoryOrder sequenceOrders[4]{};
};

uint32_t ReadWord(void *context, const volatile uint32_t &word,
                  PlatformMemoryOrder order) noexcept {
  auto &script = *static_cast<Script *>(context);
  if (&word == script.sequenceAddress) {
    script.sequenceOrders[script.sequenceReads] = order;
    return script.sequenceValues[script.sequenceReads++];
  }
  if (&word == script.lowAddress)
    return script.lowValues[script.lowReads++];
  if (&word == script.highAddress)
    return script.highValues[script.highReads++];
  return 0;
}

}

TEST_CASE("time snapshot accepts only stable even sequence samples",
          "[time][kernel-log]") {
  volatile uint32_t sequence = 10;
  volatile uint32_t low = 0;
  volatile uint32_t high = 0;
  Script stable{
      .sequenceAddress = &sequence,
      .lowAddress = &low,
      .highAddress = &high,
      .sequenceValues = {10, 10},
      .lowValues = {0x89ABCDEF},
      .highValues = {0x01234567},
  };
  uint64_t value = 0;
  REQUIRE(kernel::time::detail::TrySnapshotSystemTime(
      sequence, low, high, value, &ReadWord, &stable));
  REQUIRE(value == 0x0123456789ABCDEFull);
  REQUIRE(stable.sequenceReads == 2);
  REQUIRE(stable.lowReads == 1);
  REQUIRE(stable.highReads == 1);
  REQUIRE(stable.sequenceOrders[0] == PlatformMemoryOrder::Acquire);
  REQUIRE(stable.sequenceOrders[1] == PlatformMemoryOrder::Relaxed);

  Script odd{
      .sequenceAddress = &sequence,
      .lowAddress = &low,
      .highAddress = &high,
      .sequenceValues = {3, 5},
  };
  value = 0xA5A5A5A5A5A5A5A5ull;
  REQUIRE_FALSE(kernel::time::detail::TrySnapshotSystemTime(
      sequence, low, high, value, &ReadWord, &odd));
  REQUIRE(value == 0xA5A5A5A5A5A5A5A5ull);
  REQUIRE(odd.sequenceReads == 2);
  REQUIRE(odd.lowReads == 0);
  REQUIRE(odd.highReads == 0);
}

TEST_CASE("time snapshot discards torn halves and retries once",
          "[time][kernel-log]") {
  volatile uint32_t sequence = 0;
  volatile uint32_t low = 0;
  volatile uint32_t high = 0;
  Script changed{
      .sequenceAddress = &sequence,
      .lowAddress = &low,
      .highAddress = &high,
      .sequenceValues = {2, 4, 6, 6},
      .lowValues = {0x11111111, 0x89ABCDEF},
      .highValues = {0xAAAAAAAA, 0x01234567},
  };
  uint64_t value = 0;
  REQUIRE(kernel::time::detail::TrySnapshotSystemTime(
      sequence, low, high, value, &ReadWord, &changed));
  REQUIRE(value == 0x0123456789ABCDEFull);
  REQUIRE(changed.sequenceReads == 4);
  REQUIRE(changed.lowReads == 2);
  REQUIRE(changed.highReads == 2);

  Script unstable{
      .sequenceAddress = &sequence,
      .lowAddress = &low,
      .highAddress = &high,
      .sequenceValues = {8, 10, 12, 14},
      .lowValues = {1, 2},
      .highValues = {3, 4},
  };
  value = 0x5A5A5A5A5A5A5A5Aull;
  REQUIRE_FALSE(kernel::time::detail::TrySnapshotSystemTime(
      sequence, low, high, value, &ReadWord, &unstable));
  REQUIRE(value == 0x5A5A5A5A5A5A5A5Aull);
  REQUIRE(unstable.sequenceReads == 4);
  REQUIRE(unstable.lowReads == 2);
  REQUIRE(unstable.highReads == 2);
}
