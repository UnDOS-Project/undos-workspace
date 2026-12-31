#pragma once

#include <stdint.h>

namespace test_kernel_log {
void Reset() noexcept;
bool HoldStoreGate() noexcept;
void ReleaseStoreGate() noexcept;
void SetProducerActive(uint32_t cpuId, bool active) noexcept;
}
