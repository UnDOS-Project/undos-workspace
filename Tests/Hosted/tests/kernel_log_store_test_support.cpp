#include "kernel_log_store_test_support.hpp"

#include "../../../kernel/Source/src/kernel_log_store.cpp"

namespace test_kernel_log {
namespace {
uintptr_t gateIrqState{};
}

void Reset() noexcept {
  auto &store = kernel::log::s_store;
  __builtin_memset(store.payload, 0, sizeof(store.payload));
  __builtin_memset(store.descriptors, 0, sizeof(store.descriptors));
  store.gate = 0;
  store.head = 0;
  store.count = 0;
  store.retainedBytes = 0;
  store.nextAbsolute = 0;
  for (auto &active: kernel::log::s_producerActive) active = 0;
}

bool HoldStoreGate() noexcept {
  return kernel::log::LockStore(gateIrqState);
}

void ReleaseStoreGate() noexcept {
  kernel::log::UnlockStore(gateIrqState);
}

void SetProducerActive(uint32_t cpuId, bool active) noexcept {
  kernel::log::s_producerActive[cpuId] = active ? 1u : 0u;
}
}
