#pragma once

#include <kernel/hal_interface.hpp>

#include <stddef.h>
#include <string>

namespace test_console_mirror {

void Reset() noexcept;
void SetRebindBlocked(bool blocked) noexcept;
void SetDetachBusy(bool busy) noexcept;
size_t RebindCount() noexcept;
void SetFenceBackend(void *context,
                     bool (*fence)(void *, uint32_t) noexcept,
                     bool (*quiet)(void *, uint32_t) noexcept,
                     bool (*rebind)(void *, uint32_t) noexcept) noexcept;
void SetWriteLimit(size_t limit) noexcept;
void SetWriteObserver(void (*observer)(size_t) noexcept) noexcept;
size_t WriteCount() noexcept;
const std::string &Output() noexcept;

}
