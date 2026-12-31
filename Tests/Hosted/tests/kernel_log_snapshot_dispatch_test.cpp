#include <catch2/catch_test_macros.hpp>
#include <kernel/virtual_memory.hpp>
#include <undos/syscalls/syscalls.h>

#include "kernel_log_store.hpp"
#include "kernel_log_store_test_support.hpp"
#include "smp_test_hooks.hpp"
#include "object_manager.hpp"
#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"
#include "stdkrn.hpp"
#include <syscalls/syscalls.hpp>

#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KThreadObject.hpp>

#include <stdlib.h>

namespace {

bool g_failMap = false;
size_t g_mapCalls = 0;
kernel::vmm::UserAccess g_lastAccess = kernel::vmm::UserAccess::Read;
// A destination the fake marks read-only: a Write map of it fails like the
// real checked map does.
const void *g_readOnly = nullptr;
bool g_failCopyFrom = false;
size_t g_copyToCalls = 0;
size_t g_failCopyToAt = 0;
constexpr size_t UNDOS_MAX_MAPPED_BUFFER_SIZE = 64 * 1024 * 1024;
constexpr size_t UNDOS_INLINE_COPY_MAX = 256;

[[maybe_unused]] kstd::error_code Unmap(kernel::VirtualAddress, size_t,
                       kernel::vmm::AddressSpace &) noexcept {
  return {};
}

kernel::VmmRegionResult Map(kernel::VirtualAddress address, size_t,
                            kernel::vmm::AddressSpace &,
                            kernel::vmm::UserAccess access) noexcept {
  ++g_mapCalls;
  g_lastAccess = access;
  if (access == kernel::vmm::UserAccess::Write && address.as_ptr() == g_readOnly) {
    return kstd::unexpected(kernel::KernelError::InvalidAddress);
  }
  if (g_failMap) {
    return kstd::unexpected(kernel::KernelError::InvalidAddress);
  }
  return address;
}

kstd::error_code CopyFrom(kernel::vmm::AddressSpace &, void *destination,
                          const void *source, size_t size) noexcept {
  if (g_failCopyFrom) {
    return kernel::KernelError::InvalidAddress;
  }
  __builtin_memcpy(destination, source, size);
  return {};
}

kstd::error_code CopyTo(kernel::vmm::AddressSpace &, void *destination,
                        const void *source, size_t size) noexcept {
  ++g_copyToCalls;
  if (g_failCopyToAt == g_copyToCalls) {
    return kernel::KernelError::InvalidAddress;
  }
  __builtin_memcpy(destination, source, size);
  return {};
}
}

#define KE_VMM_UnmapBorrowed Unmap
#define KE_VMM_MapBorrowed Map
#define KE_VMM_CopyFromUser CopyFrom
#define KE_VMM_CopyToUser CopyTo
#define KE_VMM_CopyToUserspace CopyTo
#include "generated_kernel_log_snapshot_dispatch.inc"
#undef KE_VMM_CopyToUser
#undef KE_VMM_CopyFromUser
#undef KE_VMM_MapBorrowed
#undef KE_VMM_UnmapBorrowed

TEST_CASE("generated kernel-log snapshot dispatch maps, bounds, and copies back",
          "[kernel-log-snapshot][dispatch]") {
  test_kernel_log::Reset();
  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("kernel-log-dispatch-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("kernel-log-dispatch-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct ResetThread {
    ~ResetThread() {
      test_sched::SetCurrentThread(nullptr);
      g_failMap = false;
      g_readOnly = nullptr;
      g_failCopyFrom = false;
      g_failCopyToAt = 0;
      g_copyToCalls = 0;
    }
  } reset;

  test_smp::SetCurrentCpuId(0);
  static char record[kernel::log::kRecordCapacity];
  for (auto &byte: record) byte = 'L';
  for (size_t i = 0; i < 3; ++i)
    REQUIRE(kernel::log::Append({record, sizeof(record) - 2}));

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 query{};
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(
      &query, sizeof(query), 0));
  REQUIRE(query.dataLength == 0);
  REQUIRE(query.requiredBytes >= 3 * sizeof(record));

  uint8_t sentinel = 0xA5;
  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 nonNullQuery{};
  nonNullQuery.data = &sentinel;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(
      &nonNullQuery, sizeof(nonNullQuery), 0));
  REQUIRE(nonNullQuery.dataLength == 0);
  REQUIRE(nonNullQuery.requiredBytes == query.requiredBytes);
  REQUIRE(sentinel == 0xA5);

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 partial{};
  partial.data = &sentinel;
  partial.dataLength = 1;
  partial.startByte = 3;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&partial, sizeof(partial), 0));
  REQUIRE(partial.dataLength == 1);
  REQUIRE(partial.requiredBytes == query.requiredBytes);
  REQUIRE(sentinel == 'L');

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 invalidNull{};
  invalidNull.dataLength = 1;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(
              &invalidNull, sizeof(invalidNull), 0) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(invalidNull.dataLength == 0);
  REQUIRE(invalidNull.requiredBytes == 0);

  auto *buffer = static_cast<uint8_t *>(
      malloc(kernel::log::kSnapshotBufferMaximum));
  REQUIRE(buffer != nullptr);
  for (size_t i = 0; i < kernel::log::kSnapshotBufferMaximum; ++i)
    buffer[i] = 0xA5;

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 oversized{};
  oversized.data = buffer;
  oversized.dataLength = kernel::log::kSnapshotBufferMaximum + 1;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(
              &oversized, sizeof(oversized), 0) ==
          kernel::KernelError::InvalidSize);
  REQUIRE(buffer[0] == 0xA5);

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 mapped{};
  mapped.data = buffer;
  mapped.dataLength = kernel::log::kSnapshotBufferMaximum;
  g_mapCalls = 0;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(
      &mapped, sizeof(mapped), 0));
  REQUIRE(g_mapCalls == 1);
  REQUIRE(g_lastAccess == kernel::vmm::UserAccess::Write);
  REQUIRE(mapped.dataLength == kernel::log::kSnapshotReadMaximum);
  REQUIRE(mapped.requiredBytes >= query.requiredBytes);
  REQUIRE(buffer[0] == 'L');
  REQUIRE(buffer[kernel::log::kSnapshotReadMaximum] == 0xA5);

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 tailQuery{};
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&tailQuery, sizeof(tailQuery), 0));
  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 tail{};
  tail.data = buffer;
  tail.dataLength = kernel::log::kSnapshotBufferMaximum;
  tail.startByte = tailQuery.requiredBytes - 1;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&tail, sizeof(tail), 0));
  REQUIRE(tail.dataLength == 1);
  REQUIRE(buffer[0] == '\n');
  REQUIRE(tail.requiredBytes == tailQuery.requiredBytes);

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 pastEnd{};
  pastEnd.data = &sentinel;
  pastEnd.dataLength = 1;
  pastEnd.startByte = UINT32_MAX;
  sentinel = 0xA5;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&pastEnd, sizeof(pastEnd), 0));
  REQUIRE(pastEnd.dataLength == 0);
  REQUIRE(pastEnd.requiredBytes >= query.requiredBytes);
  REQUIRE(sentinel == 0xA5);

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 mapFailure{};
  mapFailure.data = buffer;
  mapFailure.dataLength = kernel::log::kSnapshotBufferMaximum;
  g_failMap = true;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(
              &mapFailure, sizeof(mapFailure), 0) ==
          kernel::KernelError::InvalidAddress);
  g_failMap = false;

  // A read-only destination fails before the handler runs: nothing is
  // copied and the caller's length is not rewritten.
  for (size_t i = 0; i < kernel::log::kSnapshotBufferMaximum; ++i)
    buffer[i] = 0xA5;
  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 readOnly{};
  readOnly.data = buffer;
  readOnly.dataLength = kernel::log::kSnapshotBufferMaximum;
  g_readOnly = buffer;
  g_copyToCalls = 0;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(&readOnly, sizeof(readOnly), 0) ==
          kernel::KernelError::InvalidAddress);
  REQUIRE(g_copyToCalls == 0);
  REQUIRE(readOnly.dataLength == kernel::log::kSnapshotBufferMaximum);
  REQUIRE(readOnly.requiredBytes == 0);
  REQUIRE(buffer[0] == 0xA5);
  g_readOnly = nullptr;

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 copyInFailure{};
  g_failCopyFrom = true;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(
              &copyInFailure, sizeof(copyInFailure), 0) ==
          kernel::KernelError::InvalidAddress);
  g_failCopyFrom = false;

  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 copybackFailure{};
  copybackFailure.data = buffer;
  copybackFailure.dataLength = kernel::log::kSnapshotBufferMaximum;
  g_copyToCalls = 0;
  g_failCopyToAt = 1;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(
              &copybackFailure, sizeof(copybackFailure), 0) ==
          kernel::KernelError::InvalidAddress);
  REQUIRE(copybackFailure.dataLength == kernel::log::kSnapshotBufferMaximum);
  g_failCopyToAt = 0;
  free(buffer);
}

TEST_CASE("generated kernel-log snapshot dispatch fills the inline buffer",
          "[kernel-log-snapshot][dispatch]") {
  test_kernel_log::Reset();
  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("kernel-log-inline-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("kernel-log-inline-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct ResetThread {
    ~ResetThread() { test_sched::SetCurrentThread(nullptr); }
  } reset;

  test_smp::SetCurrentCpuId(0);
  kernel::log::Append("i");

  uint8_t output[32];
  for (auto &byte: output) byte = 0xA5;
  __SYS_DEBUG_GETKERNELLOGSNAPSHOT_V1 wire{};
  wire.data = output;
  wire.dataLength = sizeof(output);
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&wire, sizeof(wire), 0));
  REQUIRE(wire.dataLength == 3);
  REQUIRE(wire.requiredBytes == 3);
  REQUIRE(output[0] == 'i');
  REQUIRE(output[1] == '\r');
  REQUIRE(output[2] == '\n');
  REQUIRE(output[3] == 0xA5);

  wire.startByte = 1;
  wire.dataLength = 1;
  REQUIRE_FALSE(Dispatch_GetKernelLogSnapshot_V1(&wire, sizeof(wire), 0));
  REQUIRE(wire.dataLength == 1);
  REQUIRE(wire.requiredBytes == 3);
  REQUIRE(output[0] == '\r');

  g_copyToCalls = 0;
  g_failCopyToAt = 1;
  wire.dataLength = 1;
  REQUIRE(Dispatch_GetKernelLogSnapshot_V1(&wire, sizeof(wire), 0) ==
          kernel::KernelError::InvalidAddress);
  g_failCopyToAt = 0;
}
