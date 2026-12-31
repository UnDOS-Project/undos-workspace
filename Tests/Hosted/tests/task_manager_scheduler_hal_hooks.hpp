#pragma once

#include <stddef.h>
#include <stdint.h>

#include <kernel/memory/address.hpp>

namespace test_sched_hal {

void Reset() noexcept;
void SetRoot(kernel::PhysicalAddress root) noexcept;
void SetStack(kernel::VirtualAddress stack) noexcept;
void SetSavedStack(kernel::VirtualAddress stack) noexcept;
void SetHardwareInterruptDepth(uint32_t depth) noexcept;
kernel::PhysicalAddress DestroyedRoot() noexcept;
kernel::PhysicalAddress RootDuringDestroy() noexcept;
bool InterruptsEnabledDuringDestroy() noexcept;
size_t SwitchCount() noexcept;
size_t AddressSpaceSwitchCount() noexcept;
kernel::VirtualAddress SwitchFrom(size_t index) noexcept;
kernel::VirtualAddress SwitchTo(size_t index) noexcept;
bool OutgoingThreadWasRetained(size_t index) noexcept;

}  // namespace test_sched_hal
