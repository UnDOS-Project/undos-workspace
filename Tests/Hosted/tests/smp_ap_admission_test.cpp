#include <Kernel.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../kernel/Components/Executive/src/smp.hpp"
#include "../../../kernel/Components/Executive/src/scheduler/CpuContext.hpp"
#include "../../../kernel/Components/Executive/src/scheduler/Scheduler.hpp"
#include "../../../kernel/Source/src/kernel_log_store.hpp"
#include "kernel_log_store_test_support.hpp"
#include "smp_test_hooks.hpp"

namespace kernel::sched {
void init_ap(uint32_t cpuId) noexcept {
  const bool appended = kernel::log::Append("AP");
  _exit(cpuId == 1 && appended && !test_smp::InterruptsEnabled() ? 43 : 44);
}

kstd::expected<VirtualAddress, kstd::error_code>
alloc_kernel_stack(size_t) noexcept {
  return kstd::unexpected(KernelError::OutOfMemory);
}
}

UNDOS_HAL_API_DEF void HAL_CPU_Halt() noexcept {
  const auto &contexts = kernel::cpu::contexts();
  const bool offline = contexts.size() > 1 && !contexts[1].online;
  _exit(offline && !test_smp::InterruptsEnabled() ? 42 : 45);
}

UNDOS_KERNEL_API_DEF [[noreturn]] void KE_SCHED_Terminate() noexcept {
  _exit(46);
}

TEST_CASE("AP scheduler initialization can log without CPU admission",
          "[smp][kernel-log]") {
  const pid_t child = fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    test_kernel_log::Reset();
    test_smp::Reset();
    test_smp::SetCurrentCpuId(1);
    HAL_CPU_DisableInterrupts();
    kernel::smp::ap_entry(1);
  }
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 43);
}
