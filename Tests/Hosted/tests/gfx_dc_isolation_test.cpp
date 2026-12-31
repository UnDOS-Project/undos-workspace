#include "gfx/process_state.hpp"
#include "gfx/screen_internal.hpp"
#include <catch2/catch_test_macros.hpp>
#include <kernel/gfx/screen.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <kernel/object_manager.hpp>
#include <syscalls/syscalls.hpp>

#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"

namespace {
using kernel::KObjectPtr;
using kernel::HDC;
using kernel::KProcessObject;

KObjectPtr<KProcessObject> MakeProcess(const char *name, uint32_t pid, uint64_t incarnation) {
  EnsureObjectManagerInitialized();
  auto created = kernel::CreateKObject<KProcessObject>(kstd::static_string<64>(name));
  REQUIRE(created);
  auto process = *created;
  process->pid = pid;
  process->incarnation = incarnation;
  process->state = KProcessObject::State::Running;
  return process;
}

bool Resolves(KProcessObject *process, HDC hdc) {
  kernel::gfx::SceneGuard scene;
  return kernel::gfx::find_dc_locked(process, hdc) != nullptr;
}

// Closes every DC of the test processes so the global table stays clean.
struct SweepOnExit {
  KProcessObject &a;
  KProcessObject &b;
  ~SweepOnExit() {
    (void) kernel::gfx::CloseAllOwnedBy(kernel::gfx::key_of(a));
    (void) kernel::gfx::CloseAllOwnedBy(kernel::gfx::key_of(b));
  }
};
}// namespace

TEST_CASE("GFX DC handles resolve only in the owner process", "[gfx][dc][isolation]") {
  auto a = MakeProcess("dc-isolation-a", 9101, 1);
  auto b = MakeProcess("dc-isolation-b", 9102, 2);
  SweepOnExit sweep{*a, *b};

  const auto created = kernel::gfx::CreateDC(a.get());
  REQUIRE(created);
  const kernel::HDC hdc = *created;

  SECTION("another process cannot find, use or close the DC") {
    REQUIRE_FALSE(kernel::gfx::DCExists(b.get(), hdc));
    REQUIRE_FALSE(Resolves(b.get(), hdc));
    REQUIRE(kernel::gfx::CloseDC(b.get(), hdc) == kernel::KernelError::InvalidHandle);
    kernel::user::UDamage damage{};
    bool incomplete = false;
    kernel::DetachedDC released;
    REQUIRE(kernel::gfx::CloseWindowDC(b.get(), hdc, damage, incomplete, released) ==
            kernel::KernelError::InvalidHandle);
    REQUIRE(kernel::gfx::DCExists(a.get(), hdc));
  }

  SECTION("generated syscalls reject a DC of another process") {
    auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
        kstd::static_string<64>("dc-isolation-b-thread"));
    REQUIRE(createdThread);
    auto thread = *createdThread;
    thread->owner_process = b.get();
    test_sched::SetCurrentThread(thread);
    struct ResetThread {
      ~ResetThread() { test_sched::SetCurrentThread(nullptr); }
    } reset;

    __KRN_GFX_MOVETO_V1 moveTo{};
    moveTo.dc = hdc;
    moveTo.x = 5;
    REQUIRE(handle_MoveTo_V1(static_cast<__KRN_GFX_MOVETO_V1 &&>(moveTo)) ==
            kernel::KernelError::InvalidHandle);

    __KRN_GFX_DELETEDC_V1 deleteDc{};
    deleteDc.dc = hdc;
    REQUIRE(handle_DeleteDC_V1(static_cast<__KRN_GFX_DELETEDC_V1 &&>(deleteDc)) ==
            kernel::KernelError::InvalidHandle);

    const auto own = kernel::gfx::CreateDC(b.get());
    REQUIRE(own);
    __KRN_GFX_BITBLT_V1 blit{};
    blit.dstDC = *own;
    blit.srcDC = hdc;
    blit.width = blit.height = 1;
    REQUIRE(handle_BitBlt_V1(static_cast<__KRN_GFX_BITBLT_V1 &&>(blit)) ==
            kernel::KernelError::InvalidHandle);
    // Control: both handles of B pass the handle check, then fail for the missing target.
    blit.srcDC = *own;
    REQUIRE(handle_BitBlt_V1(static_cast<__KRN_GFX_BITBLT_V1 &&>(blit)) ==
            kernel::KernelError::InvalidArgument);

    REQUIRE(kernel::gfx::DCExists(a.get(), hdc));
  }

  SECTION("a new incarnation of the same pid is a different owner") {
    auto reborn = MakeProcess("dc-isolation-a-reborn", a->pid, a->incarnation + 100);
    REQUIRE_FALSE(kernel::gfx::DCExists(reborn.get(), hdc));
    REQUIRE(kernel::gfx::CloseDC(reborn.get(), hdc) == kernel::KernelError::InvalidHandle);
    REQUIRE(kernel::gfx::DCExists(a.get(), hdc));
  }

  SECTION("a null process resolves nothing") {
    REQUIRE_FALSE(kernel::gfx::DCExists(nullptr, hdc));
    REQUIRE(kernel::gfx::CloseDC(nullptr, hdc) == kernel::KernelError::InvalidHandle);
  }

  SECTION("a stale HDC is rejected after close and slot reuse") {
    REQUIRE(kernel::gfx::CloseDC(a.get(), hdc) == kstd::error_code{});
    REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), hdc));
    REQUIRE(kernel::gfx::CloseDC(a.get(), hdc) == kernel::KernelError::InvalidHandle);

    const auto reused = kernel::gfx::CreateDC(a.get());
    REQUIRE(reused);
    REQUIRE(*reused != hdc);
    REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), hdc));
    REQUIRE(kernel::gfx::DCExists(a.get(), *reused));
    REQUIRE_FALSE(kernel::gfx::DCExists(b.get(), *reused));
  }

  SECTION("forged HDCs are rejected") {
    REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), hdc ^ 0x10000u));
    REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), (hdc & 0xffff0000u) | 0xffffu));
    if (hdc != 0) REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), 0));
    REQUIRE_FALSE(kernel::gfx::DCExists(a.get(), UINT32_MAX));
    REQUIRE(kernel::gfx::CloseDC(a.get(), hdc ^ 0x10000u) == kernel::KernelError::InvalidHandle);
    REQUIRE(kernel::gfx::DCExists(a.get(), hdc));
  }
}
