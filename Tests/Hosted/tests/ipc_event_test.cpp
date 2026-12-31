#include <catch2/catch_test_macros.hpp>

#include <kernel/ipc.hpp>

#include "ob_test_support.hpp"

TEST_CASE("IPC event API signals and resets event objects", "[ipc][event]") {
  EnsureObjectManagerInitialized();
  auto created = KE_EVT_Create(false, false);
  REQUIRE(created);
  auto &event = **created;

  KE_EVT_Set(event);
  REQUIRE(event.header.TryAcquire());
  REQUIRE_FALSE(event.header.signalled);

  KE_EVT_Set(event);
  KE_EVT_Reset(event);
  REQUIRE_FALSE(event.header.TryAcquire());
}
