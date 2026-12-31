#include "console_mirror_test_hooks.hpp"
#include "kernel_log_store.hpp"
#include "kernel_log_store_test_support.hpp"
#include "smp_test_hooks.hpp"
#include "task_manager_scheduler_hal_hooks.hpp"

#include <kernel/konsole.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

namespace {
struct StoreOnlyFixture {
  StoreOnlyFixture() {
    test_smp::Reset();
    test_sched_hal::SetHardwareInterruptDepth(0);
    test_kernel_log::Reset();
    test_console_mirror::Reset();
  }
  ~StoreOnlyFixture() {
    test_sched_hal::SetHardwareInterruptDepth(0);
    test_smp::Reset();
  }
};
}

TEST_CASE_METHOD(StoreOnlyFixture,
                 "kernel log producers retain records without device mirroring",
                 "[kernel-log][console-mirror]") {
  KE_PrintBuffer("early record", 12);
  test_sched_hal::SetHardwareInterruptDepth(1);
  KE_PrintBuffer("interrupt record", 16);
  test_sched_hal::SetHardwareInterruptDepth(0);
  KE_PrintBuffer("runtime record", 14);

  REQUIRE(test_console_mirror::WriteCount() == 0);

  std::vector<uint8_t> bytes(kernel::log::kSnapshotBufferMaximum);
  size_t length = 0;
  uint32_t required = 0;
  REQUIRE_FALSE(kernel::log::GetSnapshot(
      {bytes.data(), bytes.size()}, 0, length, required));
  const std::string snapshot(reinterpret_cast<const char *>(bytes.data()),
                             length);
  REQUIRE(snapshot.find("early record\r\n") != std::string::npos);
  REQUIRE(snapshot.find("interrupt record\r\n") != std::string::npos);
  REQUIRE(snapshot.find("runtime record\r\n") != std::string::npos);
  REQUIRE(test_console_mirror::WriteCount() == 0);
}
