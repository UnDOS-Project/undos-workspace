#include "kernel_log_store.hpp"
#include "kernel_log_store_test_support.hpp"

#include <kernel/konsole.hpp>
#include "smp_test_hooks.hpp"
#include <kernel/time.hpp>

#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <chrono>
#include <stdio.h>

namespace {

struct Output {
  uint8_t bytes[4 * kernel::log::kRecordCapacity + 512]{};
  size_t length{0};
};

void append_small_record(const char *text, size_t length) {
  kernel::log::Append({text, length});
}

kstd::error_code ReadAll(kstd::span<uint8_t> data, size_t &length,
                         uint32_t &required) {
  length = 0;
  for (;;) {
    size_t transferred = 0;
    const auto status = kernel::log::GetSnapshot(
        data.subspan(length), static_cast<uint32_t>(length),
        transferred, required);
    if (status) return status;
    length += transferred;
    if (length >= required) return {};
    if (transferred == 0) return kernel::KernelError::InvalidSize;
  }
}

}

UNDOS_KERNEL_API_DEF bool KE_TIME_TrySnapshotSystemTime(
    uint64_t &nanoseconds) noexcept {
  nanoseconds = 0;
  return true;
}

TEST_CASE("production kernel log store preserves record cuts",
          "[kernel-log][kernel-log-snapshot]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(32);
  append_small_record("out-of-range", 12);
  test_smp::SetCurrentCpuId(0);

  const char body[] = {'a', '\0', 'b', 'c'};
  const char record[] = {'[', 't', ']', ' ', 'a', '\0', 'b', 'c'};
  kernel::log::Append({record, sizeof(record)});

  size_t dataLength = 99;
  uint32_t requiredBytes = 99;
  REQUIRE_FALSE(kernel::log::GetSnapshot(
      {}, 0, dataLength, requiredBytes));
  constexpr size_t kExpectedBytes = 4 + sizeof(body) + 2;
  REQUIRE(dataLength == 0);
  REQUIRE(requiredBytes == kExpectedBytes);

  uint8_t sentinel[128];
  for (auto &byte: sentinel) byte = 0xA5;
  auto *largeBuffer =
      static_cast<uint8_t *>(malloc(kernel::log::kSnapshotBufferMaximum + 1));
  REQUIRE(largeBuffer != nullptr);
  for (size_t i = 0; i < kernel::log::kSnapshotBufferMaximum + 1; ++i)
    largeBuffer[i] = 0xA5;
  REQUIRE(kernel::log::GetSnapshot({nullptr, 1}, 0, dataLength, requiredBytes) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(dataLength == 0);
  REQUIRE(requiredBytes == 0);
  REQUIRE(kernel::log::GetSnapshot({largeBuffer,
                                   kernel::log::kSnapshotBufferMaximum + 1}, 0,
                                   dataLength, requiredBytes) ==
          kernel::KernelError::InvalidSize);
  REQUIRE(requiredBytes == 0);
  REQUIRE(largeBuffer[0] == 0xA5);

  REQUIRE_FALSE(kernel::log::GetSnapshot({sentinel, kExpectedBytes - 1}, 0,
                                         dataLength, requiredBytes));
  REQUIRE(dataLength == kExpectedBytes - 1);
  REQUIRE(requiredBytes == kExpectedBytes);
  REQUIRE(sentinel[kExpectedBytes - 1] == 0xA5);

  auto *snapshot = static_cast<uint8_t *>(malloc(kExpectedBytes));
  REQUIRE(snapshot != nullptr);
  REQUIRE_FALSE(kernel::log::GetSnapshot(
      {snapshot, kExpectedBytes}, 0, dataLength, requiredBytes));
  REQUIRE(dataLength == kExpectedBytes);
  size_t at = 0;
  for (size_t i = 0; i < 4; ++i) REQUIRE(snapshot[at++] == "[t] "[i]);
  for (const char byte: body) REQUIRE(snapshot[at++] == static_cast<uint8_t>(byte));
  REQUIRE(snapshot[at++] == '\r');
  REQUIRE(snapshot[at++] == '\n');
  for (uint32_t offset = 0; offset < kExpectedBytes; ++offset) {
    uint8_t partial[5]{};
    REQUIRE_FALSE(kernel::log::GetSnapshot(partial, offset, dataLength, requiredBytes));
    const size_t remaining = kExpectedBytes - offset;
    REQUIRE(dataLength == (remaining < sizeof(partial) ? remaining : sizeof(partial)));
    REQUIRE(requiredBytes == kExpectedBytes);
    REQUIRE(memcmp(partial, snapshot + offset, dataLength) == 0);
  }
  for (const uint32_t offset: {static_cast<uint32_t>(kExpectedBytes), UINT32_MAX}) {
    uint8_t end = 0xA5;
    REQUIRE_FALSE(kernel::log::GetSnapshot({&end, 1}, offset, dataLength, requiredBytes));
    REQUIRE(dataLength == 0);
    REQUIRE(requiredBytes == kExpectedBytes);
    REQUIRE(end == 0xA5);
  }
  free(snapshot);

  char maximumBody[kernel::log::kRecordCapacity - 2];
  for (auto &byte: maximumBody) byte = 'X';
  append_small_record(maximumBody, sizeof(maximumBody));
  REQUIRE_FALSE(kernel::log::GetSnapshot({}, 0, dataLength, requiredBytes));
  REQUIRE(requiredBytes >= kernel::log::kRecordCapacity);

  for (size_t i = 0; i < 256; ++i) append_small_record("r", 1);
  REQUIRE_FALSE(kernel::log::GetSnapshot({}, 0, dataLength, requiredBytes));
  REQUIRE(requiredBytes == 3 * kernel::log::kDescriptorCapacity);
  REQUIRE(requiredBytes < kernel::log::kPayloadCapacity);

  free(largeBuffer);
}

TEST_CASE("kernel log drops recursive and busy-gate appends",
          "[kernel-log][kernel-log-snapshot][percpu]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);

  append_small_record("outer", 5);
  test_kernel_log::SetProducerActive(0, true);
  REQUIRE_FALSE(kernel::log::Append("nested"));
  test_kernel_log::SetProducerActive(0, false);
  append_small_record("after", 5);

  uint8_t snapshot[kernel::log::kSnapshotBufferMaximum]{};
  size_t dataLength = 0;
  uint32_t requiredBytes = 0;
  REQUIRE_FALSE(ReadAll(snapshot, dataLength, requiredBytes));
  constexpr char kExpected[] = "outer\r\nafter\r\n";
  REQUIRE(dataLength == sizeof(kExpected) - 1);
  REQUIRE(memcmp(snapshot, kExpected, dataLength) == 0);

  uint8_t partial[6]{};
  REQUIRE_FALSE(kernel::log::GetSnapshot(partial, 5,
                                         dataLength, requiredBytes));
  REQUIRE(dataLength == sizeof(partial));
  REQUIRE(memcmp(partial, "\r\nafte", sizeof(partial)) == 0);

  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);
  REQUIRE(test_kernel_log::HoldStoreGate());
  REQUIRE_FALSE(kernel::log::Append("dropped"));
  dataLength = 99;
  requiredBytes = 99;
  snapshot[0] = 0xA5;
  const bool interruptsEnabled = test_smp::InterruptsEnabled();
  REQUIRE(kernel::log::GetSnapshot(
              snapshot, 0, dataLength, requiredBytes) == kernel::KernelError::Retry);
  REQUIRE(dataLength == 0);
  REQUIRE(requiredBytes == 0);
  REQUIRE(snapshot[0] == 0xA5);
  REQUIRE(test_smp::InterruptsEnabled() == interruptsEnabled);
  test_kernel_log::ReleaseStoreGate();

  append_small_record("resumed", 7);
  REQUIRE_FALSE(kernel::log::GetSnapshot(
      snapshot, 0, dataLength, requiredBytes));
  REQUIRE(dataLength == 9);
  REQUIRE(memcmp(snapshot, "resumed\r\n", 9) == 0);
}

TEST_CASE("kernel log rejects oversized records",
          "[kernel-log]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);
  char oversized[kernel::log::kRecordCapacity - 1]{};
  REQUIRE_FALSE(kernel::log::Append({oversized, sizeof(oversized)}));
  REQUIRE(kernel::log::Append("kept"));

  uint8_t output[64]{};
  size_t length = 0;
  uint32_t required = 0;
  REQUIRE_FALSE(kernel::log::GetSnapshot(output, 0, length, required));
  constexpr char expected[] = "kept\r\n";
  REQUIRE(length == sizeof(expected) - 1);
  REQUIRE(required == length);
  REQUIRE(memcmp(output, expected, length) == 0);
}

TEST_CASE("kernel log partial offsets follow ring wrap and eviction",
          "[kernel-log][kernel-log-snapshot]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);
  char body[kernel::log::kRecordCapacity - 2];
  for (auto &byte: body) byte = 'X';
  for (size_t i = 0; i < kernel::log::kDescriptorCapacity - 1; ++i)
    REQUIRE(kernel::log::Append({body, sizeof(body)}));
  REQUIRE(kernel::log::Append({body, sizeof(body) - 3}));
  REQUIRE(kernel::log::Append("cross"));

  uint8_t bytes[300]{};
  size_t length = 0;
  uint32_t required = 0;
  REQUIRE_FALSE(kernel::log::GetSnapshot(bytes, 0, length, required));
  REQUIRE(length == kernel::log::kSnapshotReadMaximum);
  REQUIRE(bytes[length] == 0);
  REQUIRE_FALSE(kernel::log::GetSnapshot(bytes, required - 7, length, required));
  REQUIRE(length == 7);
  REQUIRE(memcmp(bytes, "cross\r\n", 7) == 0);

  for (size_t i = 0; i < kernel::log::kDescriptorCapacity; ++i)
    REQUIRE(kernel::log::Append("r"));
  REQUIRE_FALSE(kernel::log::GetSnapshot({bytes, 3}, 0, length, required));
  REQUIRE(length == 3);
  REQUIRE(memcmp(bytes, "r\r\n", 3) == 0);
  REQUIRE(required == 3 * kernel::log::kDescriptorCapacity);
}

TEST_CASE("kernel log snapshot reads the full payload in partial reads",
          "[kernel-log][kernel-log-snapshot]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);
  char body[254];
  for (auto &byte: body) byte = 'M';
  for (size_t record = 0; record < kernel::log::kDescriptorCapacity; ++record) {
    append_small_record(body, sizeof(body));
  }

  size_t dataLength = 0;
  uint32_t requiredBytes = 0;
  REQUIRE_FALSE(kernel::log::GetSnapshot({}, 0, dataLength, requiredBytes));
  REQUIRE(requiredBytes == kernel::log::kPayloadCapacity);

  auto *buffer = static_cast<uint8_t *>(
      malloc(kernel::log::kSnapshotBufferMaximum + 1));
  REQUIRE(buffer != nullptr);
  for (size_t i = 0; i < kernel::log::kSnapshotBufferMaximum + 1; ++i)
    buffer[i] = 0xA5;
  REQUIRE(kernel::log::GetSnapshot(
              {buffer, kernel::log::kSnapshotBufferMaximum + 1}, 0, dataLength,
              requiredBytes) ==
          kernel::KernelError::InvalidSize);
  REQUIRE(dataLength == 0);
  REQUIRE(requiredBytes == 0);
  REQUIRE(buffer[0] == 0xA5);

  REQUIRE_FALSE(ReadAll({buffer, kernel::log::kSnapshotBufferMaximum},
                        dataLength, requiredBytes));
  REQUIRE(dataLength == kernel::log::kPayloadCapacity);
  constexpr size_t kBlockLength = kernel::log::kRecordCapacity;
  for (size_t record = 0; record < kernel::log::kDescriptorCapacity; ++record) {
    const size_t offset = record * kBlockLength;
    for (size_t i = 0; i < sizeof(body); ++i)
      REQUIRE(buffer[offset + i] == 'M');
    REQUIRE(buffer[offset + sizeof(body)] == '\r');
    REQUIRE(buffer[offset + sizeof(body) + 1] == '\n');
  }
  free(buffer);
}

TEST_CASE("kernel log accepts each valid CPU without admission",
          "[kernel-log][percpu]") {
  constexpr uint32_t cpuIds[] = {0, 1, 31};
  for (const uint32_t cpuId: cpuIds) {
    test_kernel_log::Reset();
    test_smp::SetCurrentCpuId(cpuId);
    test_smp::SetInterruptsEnabled(cpuId != 1);
    const bool interruptsWereEnabled = test_smp::InterruptsEnabled();
    const bool first = kernel::log::Append("first");
    const bool second = kernel::log::Append("second");
    const bool interruptsRestored =
        test_smp::InterruptsEnabled() == interruptsWereEnabled;

    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(interruptsRestored);
    uint8_t snapshot[64]{};
    size_t length = 0;
    uint32_t required = 0;
    REQUIRE_FALSE(kernel::log::GetSnapshot(
        snapshot, 0, length, required));
    REQUIRE(test_smp::InterruptsEnabled() == interruptsWereEnabled);
    test_smp::Reset();
    constexpr char expected[] = "first\r\nsecond\r\n";
    REQUIRE(length == sizeof(expected) - 1);
    REQUIRE(required == length);
    REQUIRE(memcmp(snapshot, expected, length) == 0);
  }
}

TEST_CASE("kernel log rejects invalid CPU IDs",
          "[kernel-log][percpu]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(32);
  REQUIRE_FALSE(kernel::log::Append("invalid"));
  REQUIRE_FALSE(kernel::log::Append("invalid"));
  test_smp::SetCurrentCpuId(0);
  append_small_record("retained", 8);

  Output output{};
  uint32_t required = 0;
  REQUIRE_FALSE(kernel::log::GetSnapshot(
      output.bytes, 0, output.length, required));
  constexpr char expected[] = "retained\r\n";
  REQUIRE(output.length == sizeof(expected) - 1);
  REQUIRE(memcmp(output.bytes, expected, sizeof(expected) - 1) == 0);
  test_smp::SetCurrentCpuId(0);
}

TEST_CASE("kernel log maximum append latency diagnostic",
          "[.kernel-log-latency]") {
  constexpr size_t kRepetitions = 128;
  constexpr size_t kSmallBodyLength = 254;
  constexpr size_t kShortBodyLength = 253;
  constexpr size_t kLargeBodyLength = kernel::log::kRecordCapacity - 2;
  static char smallBody[kSmallBodyLength];
  static char shortBody[kShortBodyLength];
  static char largeBody[kLargeBodyLength];
  for (char &byte: smallBody) byte = 's';
  for (char &byte: shortBody) byte = 't';
  for (char &byte: largeBody) byte = 'L';
  test_smp::SetCurrentCpuId(0);

  uint64_t maximumNanoseconds = 0;
  for (size_t repetition = 0; repetition < kRepetitions; ++repetition) {
    test_kernel_log::Reset();
    for (size_t record = 0; record < kernel::log::kDescriptorCapacity - 1;
         ++record) {
      REQUIRE(kernel::log::Append({smallBody, sizeof(smallBody)}));
    }
    REQUIRE(kernel::log::Append({shortBody, sizeof(shortBody)}));

    const auto start = std::chrono::steady_clock::now();
    REQUIRE(kernel::log::Append({largeBody, sizeof(largeBody)}));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    if (static_cast<uint64_t>(nanoseconds) > maximumNanoseconds)
      maximumNanoseconds = static_cast<uint64_t>(nanoseconds);
  }
  REQUIRE(maximumNanoseconds > 0);
  printf("kernel-log latency diagnostic: repetitions=%zu "
         "max-record=256 payload-wrap=1 eviction=1 "
         "max-append=%llu ns (host end-to-end upper bound)\n",
         kRepetitions,
         static_cast<unsigned long long>(maximumNanoseconds));
}

TEST_CASE("production logger normalizes lines and truncates whole records",
          "[kernel-log][kernel-log-format]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);

  const char lines[] = {'o', 'n', 'e', '\0', 'x', '\r', '\n',
                        't', 'w', 'o', '\n', '\r',
                        't', 'h', 'r', 'e', 'e', '\n'};
  KE_PrintBuffer(lines, sizeof(lines));

  constexpr char kPrefix[] = "[    0.000000] ";
  constexpr size_t prefixLength = sizeof(kPrefix) - 1;
  constexpr size_t truncationMarkerLength = sizeof("[...truncated]") - 1;
  constexpr size_t exactBodyLength =
      kernel::log::kRecordCapacity - prefixLength - 2;
  constexpr size_t truncatedBodyLength =
      exactBodyLength - truncationMarkerLength;
  char exactBody[exactBodyLength];
  char overlongBody[exactBodyLength + 1];
  char largeBody[5'000];
  for (auto &byte: exactBody) byte = 'E';
  for (auto &byte: overlongBody) byte = 'O';
  for (auto &byte: largeBody) byte = 'L';
  KE_PrintBuffer(exactBody, sizeof(exactBody));
  KE_PrintBuffer(overlongBody, sizeof(overlongBody));
  KE_PrintBuffer(largeBody, sizeof(largeBody));

  constexpr size_t kFormattedBytes =
      prefixLength * 3 + 5 + 3 + 5 + 2 * 3 +
      kernel::log::kRecordCapacity * 3;
  Output output{};
  uint32_t required = 0;
  REQUIRE_FALSE(ReadAll(output.bytes, output.length, required));
  REQUIRE(output.length == kFormattedBytes);

  size_t at = 0;
  for (size_t line = 0; line < 3; ++line) {
    for (size_t i = 0; i < prefixLength; ++i)
      REQUIRE(output.bytes[at++] == static_cast<uint8_t>(kPrefix[i]));
    const char *body = line == 0 ? lines : line == 1 ? lines + 7 : lines + 12;
    const size_t bodyLength = line == 0 ? 5 : line == 1 ? 3 : 5;
    for (size_t i = 0; i < bodyLength; ++i)
      REQUIRE(output.bytes[at++] == static_cast<uint8_t>(body[i]));
    REQUIRE(output.bytes[at++] == '\r');
    REQUIRE(output.bytes[at++] == '\n');
  }

  for (size_t i = 0; i < prefixLength; ++i)
    REQUIRE(output.bytes[at++] == static_cast<uint8_t>(kPrefix[i]));
  for (size_t i = 0; i < exactBodyLength; ++i)
    REQUIRE(output.bytes[at++] == 'E');
  REQUIRE(output.bytes[at++] == '\r');
  REQUIRE(output.bytes[at++] == '\n');

  for (const char fill: {'O', 'L'}) {
    for (size_t i = 0; i < prefixLength; ++i)
      REQUIRE(output.bytes[at++] == static_cast<uint8_t>(kPrefix[i]));
    for (size_t i = 0; i < truncatedBodyLength; ++i)
      REQUIRE(output.bytes[at++] == static_cast<uint8_t>(fill));
    constexpr char kTruncationMarker[] = "[...truncated]";
    for (size_t i = 0; i < sizeof(kTruncationMarker) - 1; ++i)
      REQUIRE(output.bytes[at++] ==
              static_cast<uint8_t>(kTruncationMarker[i]));
    REQUIRE(output.bytes[at++] == '\r');
    REQUIRE(output.bytes[at++] == '\n');
  }
  REQUIRE(at == output.length);
}

TEST_CASE("formatted logger overflow is truncated to one record",
          "[kernel-log][kernel-log-format]") {
  test_kernel_log::Reset();
  test_smp::SetCurrentCpuId(0);
  char input[300];
  for (auto &byte: input) byte = 'F';

  KE_Print("{}", kstd::string_view(input, sizeof(input)));

  uint8_t snapshot[512]{};
  size_t dataLength = 0;
  uint32_t requiredBytes = 0;
  REQUIRE_FALSE(ReadAll(snapshot, dataLength, requiredBytes));
  constexpr char kPrefix[] = "[    0.000000] ";
  constexpr char kTruncation[] = "[...truncated]";
  constexpr size_t bodyLength = kernel::log::kRecordCapacity -
                                (sizeof(kPrefix) - 1) -
                                (sizeof(kTruncation) - 1) - 2;
  REQUIRE(dataLength == kernel::log::kRecordCapacity);
  REQUIRE(memcmp(snapshot, kPrefix, sizeof(kPrefix) - 1) == 0);
  for (size_t i = 0; i < bodyLength; ++i)
    REQUIRE(snapshot[sizeof(kPrefix) - 1 + i] == 'F');
  REQUIRE(memcmp(snapshot + sizeof(kPrefix) - 1 + bodyLength,
                 kTruncation, sizeof(kTruncation) - 1) == 0);
  REQUIRE(snapshot[dataLength - 2] == '\r');
  REQUIRE(snapshot[dataLength - 1] == '\n');
}
