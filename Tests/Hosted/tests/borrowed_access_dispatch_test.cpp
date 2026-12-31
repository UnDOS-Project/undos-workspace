#include <catch2/catch_test_macros.hpp>

#include <kernel/virtual_memory.hpp>
#include <undos/syscalls/syscalls.h>

#include "object_manager.hpp"
#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"
#include "stdkrn.hpp"
#include <syscalls/syscalls.hpp>

#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KThreadObject.hpp>

#include <cstring>

// Generated dispatchers that map a user field through KE_VMM_MapBorrowed must
// request the access that matches the field direction.
namespace {
constexpr size_t UNDOS_MAX_MAPPED_BUFFER_SIZE = 64 * 1024 * 1024;
constexpr size_t UNDOS_INLINE_COPY_MAX = 256;

size_t g_mapCalls = 0;
kernel::vmm::UserAccess g_lastAccess = kernel::vmm::UserAccess::Read;
const void *g_readOnly = nullptr;
size_t g_handlerCalls = 0;

kernel::VmmRegionResult Map(kernel::VirtualAddress address, size_t, kernel::vmm::AddressSpace &,
                            kernel::vmm::UserAccess access) noexcept {
  ++g_mapCalls;
  g_lastAccess = access;
  if (access == kernel::vmm::UserAccess::Write && address.as_ptr() == g_readOnly)
    return kstd::unexpected(kernel::KernelError::InvalidAddress);
  return address;
}

[[maybe_unused]] kstd::error_code Unmap(kernel::VirtualAddress, size_t, kernel::vmm::AddressSpace &) noexcept {
  return {};
}

kstd::error_code CopyFrom(kernel::vmm::AddressSpace &, void *dst, const void *src,
                          size_t size) noexcept {
  __builtin_memcpy(dst, src, size);
  return {};
}

kstd::error_code CopyTo(kernel::vmm::AddressSpace &, void *dst, const void *src,
                        size_t size) noexcept {
  __builtin_memcpy(dst, src, size);
  return {};
}

kstd::error_code CreateRegion(__KRN_GFX_CREATEREGION_V1 &&) {
  ++g_handlerCalls;
  return {};
}

kstd::error_code GetInfo(__KRN_PROC_GETINFO_V1 &&args) {
  ++g_handlerCalls;
  if (args.commandLine) args.commandLine.get()[0] = 'x';
  args.commandLine_len = 1;
  return {};
}

struct DispatchThread {
  DispatchThread() {
    EnsureObjectManagerInitialized();
    auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
        kstd::static_string<64>("borrowed-access-process"));
    REQUIRE(createdProcess);
    process = *createdProcess;
    auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
        kstd::static_string<64>("borrowed-access-thread"));
    REQUIRE(createdThread);
    thread = *createdThread;
    thread->owner_process = process.get();
    test_sched::SetCurrentThread(thread);
    g_mapCalls = 0;
    g_handlerCalls = 0;
  }
  ~DispatchThread() {
    test_sched::SetCurrentThread(nullptr);
    g_readOnly = nullptr;
  }
  kernel::KObjectPtr<kernel::KProcessObject> process;
  kernel::KObjectPtr<kernel::KThreadObject> thread;
};
}// namespace

#define KE_VMM_MapBorrowed Map
#define KE_VMM_UnmapBorrowed Unmap
#define KE_VMM_CopyFromUser CopyFrom
#define KE_VMM_CopyToUserspace CopyTo
#define handle_CreateRegion_V1 CreateRegion
#define handle_GetInfo_V1 GetInfo
#include "generated_create_region_dispatch.inc"
#include "generated_get_info_dispatch.inc"
#undef handle_GetInfo_V1
#undef handle_CreateRegion_V1
#undef KE_VMM_CopyToUserspace
#undef KE_VMM_CopyFromUser
#undef KE_VMM_UnmapBorrowed
#undef KE_VMM_MapBorrowed

TEST_CASE("Generated dispatch maps an IN dynarray with read access",
          "[dispatch][borrowed]") {
  DispatchThread current;
  struct Rect rects[UNDOS_INLINE_COPY_MAX / sizeof(struct Rect) + 1]{};
  __SYS_GFX_CREATEREGION_V1 wire{};
  wire.rects = rects;
  wire.rectsLength = sizeof(rects) / sizeof(rects[0]);
  // A read-only source is fine for an IN field.
  g_readOnly = rects;
  REQUIRE_FALSE(Dispatch_CreateRegion_V1(&wire, sizeof(wire), 0));
  REQUIRE(g_mapCalls == 1);
  REQUIRE(g_lastAccess == kernel::vmm::UserAccess::Read);
  REQUIRE(g_handlerCalls == 1);
}

TEST_CASE("Generated dispatch maps an OUT string with write access",
          "[dispatch][borrowed]") {
  DispatchThread current;
  char commandLine[8] = "abcdefg";
  __SYS_PROC_GETINFO_V1 wire{};
  wire.commandLine = commandLine;
  wire.commandLineLength = sizeof(commandLine);
  REQUIRE_FALSE(Dispatch_GetInfo_V1(&wire, sizeof(wire), 0));
  REQUIRE(g_mapCalls == 1);
  REQUIRE(g_lastAccess == kernel::vmm::UserAccess::Write);
  REQUIRE(g_handlerCalls == 1);
  REQUIRE(commandLine[0] == 'x');
  REQUIRE(wire.commandLineLength == 1);

  // A read-only destination fails before the handler runs.
  std::memcpy(commandLine, "abcdefg", sizeof(commandLine));
  __SYS_PROC_GETINFO_V1 readOnly{};
  readOnly.commandLine = commandLine;
  readOnly.commandLineLength = sizeof(commandLine);
  g_readOnly = commandLine;
  REQUIRE(Dispatch_GetInfo_V1(&readOnly, sizeof(readOnly), 0) ==
          kernel::KernelError::InvalidAddress);
  REQUIRE(g_handlerCalls == 1);
  REQUIRE(commandLine[0] == 'a');
  REQUIRE(readOnly.commandLineLength == sizeof(commandLine));
}
