#include <undoscrt/process.h>
#include <undoscrt/stdio.h>
#include <undoscrt/string.h>
#include <stdio.h>
#include <userspace.h>
#include <undos/syscalls.h>

extern "C" int abi_shared_value();
extern "C" int abi_dependent_value();

static_assert(sizeof(int) == 4 && sizeof(long) == 4 && sizeof(void *) == 4);
static_assert(sizeof(long long) == 8 && sizeof(long double) == 12);

namespace {
unsigned phase;
int initialized_data = 73;
unsigned zero_data[32];

struct FpuWorker {
  HANDLE wait;
  HANDLE signal;
  int32_t value;
  uint16_t control;
};

[[noreturn]] void fpu_worker(uintptr_t argument) {
  auto &worker = *reinterpret_cast<FpuWorker *>(argument);
  uint16_t initial_control = 0;
  uint16_t initial_status = 0;
  uint32_t environment[7]{};
  asm volatile("fnstcw %0\n\tfnstsw %1\n\tfnstenv %2"
               : "=m"(initial_control), "=am"(initial_status), "=m"(environment));
  uint32_t result = initial_control == 0x037f && (initial_status & 0x3800) == 0 &&
                    (environment[2] & 0xffff) == 0xffff ? 0u : 1u;
  asm volatile("fldcw %0\n\tfildl %1" : : "m"(worker.control), "m"(worker.value));
  for (unsigned i = 0; i < 12; ++i) {
    if (UD_SYS_WaitForObjectV1(worker.wait, 2000) != SyscallReturnCode_OKAY) {
      result = 1;
      break;
    }
    int32_t actual = 0;
    uint16_t control = 0;
    asm volatile("fistl %0\n\tfnstcw %1" : "=m"(actual), "=m"(control));
    if (actual != worker.value || control != worker.control) result = 1;
    if (UD_SYS_SetEventV1(worker.signal) != SyscallReturnCode_OKAY) result = 1;
  }
  asm volatile("fstp %%st(0)" : : : "st");
  (void)UD_SYS_ExitThreadV1(result);
  for (;;) {}
}

[[noreturn]] void fail() {
  (void) UD_SYS_PrintV1("ABI probe: FAIL");
  crt_immediate_exit(255);
}

void check_fpu_threads() {
  HANDLE events[2]{};
  HANDLE threads[2]{};
  uint32_t ids[2]{};
  for (auto &event : events)
    if (UD_SYS_CreateEventV1(static_cast<EventFlags>(0), &event) != SyscallReturnCode_OKAY) fail();
  FpuWorker workers[2] = {
      {events[0], events[1], 17, 0x077f},
      {events[1], events[0], -23, 0x0b7f},
  };
  for (unsigned i = 0; i < 2; ++i)
    if (UD_SYS_CreateThreadV1(reinterpret_cast<uintptr_t>(&fpu_worker),
                              reinterpret_cast<uintptr_t>(&workers[i]), 0,
                              &threads[i], &ids[i]) != SyscallReturnCode_OKAY) fail();
  if (UD_SYS_SetEventV1(events[0]) != SyscallReturnCode_OKAY) fail();
  for (auto thread : threads) {
    uint32_t result = 1;
    if (UD_SYS_WaitForObjectV1(thread, 5000) != SyscallReturnCode_OKAY ||
        UD_SYS_GetExitCodeThreadV1(thread, &result) != SyscallReturnCode_OKAY ||
        result != 0) fail();
    if (UD_SYS_CloseV1(thread) != SyscallReturnCode_OKAY) fail();
  }
  for (auto event : events)
    if (UD_SYS_CloseV1(event) != SyscallReturnCode_OKAY) fail();
  (void)UD_SYS_PrintV1("ABI probe: x87 state isolation PASS");
}

struct Lifetime {
  Lifetime();
  ~Lifetime();
} lifetime;
}

extern "C" __attribute__((visibility("default"))) void abi_record(unsigned value) {
  if (phase + 1 != value) fail();
  phase = value;
  if (value == 8) (void) UD_SYS_PrintV1("ABI probe: lifecycle PASS");
}

namespace {
Lifetime::Lifetime() { abi_record(3); }
Lifetime::~Lifetime() { abi_record(5); }
void callback() { abi_record(4); }
__attribute__((destructor)) void finalize() { abi_record(6); }
}

extern "C" int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "--fpu-fault")) {
    const uint16_t control = 0x037e;
    puts("FPU probe: inducing fault");
    fflush(stdout);
    asm volatile("fldcw %0\n\tfldz\n\tfldz\n\tfdivp\n\tfwait" : : "m"(control));
    puts("FPU probe: fault was not delivered");
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "--fpu-probe")) {
    FpuCapability capability{};
    if (UD_SYS_QueryFpuV1(&capability) != SyscallReturnCode_OKAY) fail();
    if (capability == FpuCapability_Native) {
      check_fpu_threads();
      puts("FPU probe: native state isolation PASS");
    } else if (capability == FpuCapability_Unavailable) {
      puts("FPU probe: unavailable PASS");
    } else {
      fail();
    }
    return 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--immediate")) {
    if (atexit(fail)) fail();
    (void) UD_SYS_PrintV1("ABI probe: immediate exit PASS");
    _Exit(static_cast<int>(0x87654321u));
  }
  if (phase != 3 || initialized_data != 73 || abi_shared_value() != 73 || abi_dependent_value() != 73 ||
      argc != 4 || !argv || argv[argc] || strcmp(argv[0], "/System/abitest.elf") ||
      strcmp(argv[1], "two words") || strcmp(argv[2], "") || strcmp(argv[3], "last") ||
      !environ || environ[0]) fail();
  for (const auto value : zero_data) if (value) fail();
  FpuCapability capability{};
  if (UD_SYS_QueryFpuV1(&capability) != SyscallReturnCode_OKAY ||
      (capability != FpuCapability_Unavailable &&
       capability != FpuCapability_Native)) fail();
  if (capability == FpuCapability_Native) check_fpu_threads();
  uint32_t networkVersion = 0;
  if (UD_SYS_QueryNetworkVersionV1(&networkVersion) != SyscallReturnCode_OKAY || networkVersion != 1) fail();
  HANDLE handle = 0;
  if (crt_get_std_handle(static_cast<StdHandleSelector>(99), &handle) != -1) fail();
  for (unsigned i = 0; i < 3; ++i) {
    const auto selector = static_cast<StdHandleSelector>(i);
    HANDLE cached = 0;
    const int cache_result = crt_get_std_handle(selector, &cached);
    if (cache_result != 0 && cache_result != -1) fail();
    if (cache_result == -1 && selector == StdHandleSelector_Stdout &&
        crt_puts("unavailable") != -1) fail();
  }
  if (atexit(callback)) fail();
  (void) UD_SYS_PrintV1("ABI probe: arguments/data/environment/handles/FPU PASS");
  return 0x12345678;
}
