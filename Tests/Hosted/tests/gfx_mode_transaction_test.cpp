#include <Kernel.hpp>
#include <kernel/gfx.hpp>
#include <kernel/gfx/gfx.hpp>
#include <kernel/gfx/screen.hpp>
#include <kernel/gfx/video_present.hpp>
#include <kernel/kobject/KDisplay.hpp>
#include <kernel/kobject/KGraphicsAdapter.hpp>
#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KSurface.hpp>
#include <kernel/object_manager.hpp>
#include <catch2/catch_test_macros.hpp>

#include "ob_test_support.hpp"

namespace {
// Two 640x480 modes so a commit can change the mode on the same target.
kstd::expected<kernel::KDisplayModeInfo, kstd::error_code>
TwoModes(const kernel::KObjectPtr<kernel::KDisplay> &, size_t index) {
  if (index > 1) return kstd::unexpected(kernel::KernelError::OutOfRange);
  kernel::KDisplayModeInfo mode{};
  mode.width = 640;
  mode.height = 480;
  mode.pitch = 640;
  mode.bpp = 8;
  mode.refreshRate = 60;
  mode.modeIndex = index;
  return mode;
}

kstd::error_code PrepareTwoModes(const kernel::KObjectPtr<kernel::KDisplay> &display,
                                 size_t index,
                                 kernel::KDisplayModeReservation &reservation) {
  auto mode = TwoModes(display, index);
  if (!mode) return mode.error();
  auto backing = kernel::CreateAnonymousKObject<kernel::KMemoryBackingObject>();
  if (!backing) return backing.error();
  (*backing)->size = 640u * 480u;
  reservation = {};
  reservation.mode = *mode;
  reservation.modeIndex = index;
  reservation.binding.backing = *backing;
  return {};
}

kstd::error_code AcceptTarget(const kernel::KObjectPtr<kernel::KDisplay> &) {
  return {};
}

kstd::error_code NoMoreHeads(const kernel::KObjectPtr<kernel::KGraphicsAdapter> &,
                             const kernel::KGraphicsAdapterDisplayEnumInfo &,
                             kernel::KGraphicsAdapterDisplayInfo &) {
  return kernel::KernelError::OutOfRange;
}

// Owns a started adapter and the test displays bound to it. Starting the
// adapter creates the desktop source. Removing it retires the displays and
// clears the active path, so each run starts without an active target.
struct TestAdapter {
  kernel::KObjectPtr<kernel::KGraphicsAdapter> adapter;
  kernel::KObjectPtr<kernel::KDisplay> displays[2];
  size_t displayCount{};

  explicit TestAdapter(const char *prefix) {
    static unsigned counter = 0;
    ++counter;
    char name[48];
    snprintf(name, sizeof(name), "%sAdapter%u", prefix, counter);
    adapter = kernel::CreateKObject<kernel::KGraphicsAdapter>(name).value();
    adapter->ProbeDisplay = NoMoreHeads;
    kernel::gfx::start_adapter(adapter);
    REQUIRE(adapter->state == kernel::KGraphicsAdapter::State::Running);
  }

  ~TestAdapter() {
    KE_GFX_RemoveAdapter(adapter);
    for (size_t i = 0; i < displayCount; ++i) {
      if (displays[i]->surface)
        (void) KE_OB_RemoveObject(KE_OB_GetGfxDirectory(), displays[i]->surface);
      (void) KE_OB_RemoveObject(KE_OB_GetGfxDirectory(), displays[i]);
    }
  }

  kernel::KObjectPtr<kernel::KDisplay> AddDisplay(const char *prefix) {
    static uint32_t nextTargetId = 100000;
    static unsigned counter = 0;
    ++counter;
    char name[48];
    snprintf(name, sizeof(name), "%sDisplay%u", prefix, counter);
    auto display = kernel::CreateKObject<kernel::KDisplay>(name).value();
    display->adapter = adapter;
    display->isPresent = true;
    display->videoPresentTargetId = ++nextTargetId;
    display->GetModeInfo = TwoModes;
    display->PrepareMode = PrepareTwoModes;
    display->Validate = AcceptTarget;
    displays[displayCount++] = display;
    return display;
  }

  static void Publish(const kernel::KObjectPtr<kernel::KDisplay> &display) {
    REQUIRE_FALSE(KE_OB_InsertObject(KE_OB_GetGfxDirectory(), display));
  }
};

// Commits the desktop source to one target mode through the topology API.
kstd::expected<kernel::gfx::VideoPresentTargetResult, kstd::error_code>
CommitMode(const kernel::KObjectPtr<kernel::KDisplay> &target, uint32_t modeOrdinal) {
  kernel::gfx::VideoPresentTopologyInfo topology{};
  REQUIRE_FALSE(kernel::gfx::get_video_present_topology(topology));
  auto mode = kernel::gfx::video_present_target_mode(
      topology.generation, target->videoPresentTargetId, modeOrdinal);
  REQUIRE(mode);
  auto source = kernel::gfx::video_present_source_mode(
      topology.generation, kernel::DesktopSourceId, 0);
  REQUIRE(source);
  kernel::gfx::VideoPresentPathInfo path{};
  path.sourceId = kernel::DesktopSourceId;
  path.sourceModeId = source->modeId;
  path.targetId = target->videoPresentTargetId;
  path.targetModeId = mode->modeId;
  path.width = 640;
  path.height = 480;
  kernel::KObjectPtr<kernel::KDisplay> preparedTarget;
  kernel::KDisplayModeReservation reservation{};
  size_t index = 0;
  REQUIRE_FALSE(kernel::gfx::video_present_prepare_path(
      topology.generation, path, preparedTarget, index, reservation));
  return kernel::gfx::commit_video_present_path(
      topology.generation, path, preparedTarget, reservation);
}
}

namespace {
struct CrossTargetState {
  kernel::KObjectPtr<kernel::KDisplay> oldDisplay;
  kernel::KObjectPtr<kernel::KDisplay> newDisplay;
  kernel::KObjectPtr<kernel::KSurface> oldSurface;
  kernel::KDisplayActualState oldActual{true, true, 0};
  kernel::KDisplayActualState newActual{true, false, 0};
  bool disableFails{};
  bool programFails{};
  bool sameTarget{};
  bool programCalled{};
  bool revokedBeforeProgram{};
};
CrossTargetState *crossTarget;

kstd::expected<kernel::KDisplayActualState, kstd::error_code>
CrossQuery(const kernel::KObjectPtr<kernel::KDisplay> &display) {
  return display == crossTarget->oldDisplay ? crossTarget->oldActual
                                            : crossTarget->newActual;
}

kstd::error_code CrossDisable(const kernel::KObjectPtr<kernel::KDisplay> &display) {
  if (display == crossTarget->oldDisplay) {
    if (crossTarget->disableFails) return kernel::KernelError::DeviceError;
    crossTarget->oldActual.enabled = false;
  } else {
    crossTarget->newActual.enabled = false;
  }
  return {};
}

kstd::error_code CrossEnable(const kernel::KObjectPtr<kernel::KDisplay> &display) {
  if (display == crossTarget->oldDisplay) crossTarget->oldActual.enabled = true;
  else crossTarget->newActual.enabled = true;
  return {};
}

kstd::error_code CrossProgram(const kernel::KObjectPtr<kernel::KDisplay> &display,
                              kernel::KDisplayModeReservation &reservation) {
  crossTarget->programCalled = true;
  crossTarget->revokedBeforeProgram =
      !crossTarget->oldDisplay->surface &&
      !crossTarget->oldDisplay->isAttachedToDesktop &&
      !crossTarget->oldActual.enabled && crossTarget->oldSurface &&
      (crossTarget->oldSurface->flags & kernel::SurfaceFlags::Lost) &&
      !crossTarget->oldSurface->backing && !crossTarget->oldSurface->adapter;
  if (display == crossTarget->oldDisplay)
    crossTarget->oldActual.modeIndex = reservation.modeIndex;
  else
    crossTarget->newActual.modeIndex = reservation.modeIndex;
  return crossTarget->programFails ? kernel::KernelError::DeviceError
                                   : kernel::KernelError::Success;
}

kstd::error_code CrossRestore(const kernel::KObjectPtr<kernel::KDisplay> &display,
                              size_t index,
                              kernel::KDisplayModeReservation &) {
  if (display == crossTarget->oldDisplay) crossTarget->oldActual.modeIndex = index;
  else crossTarget->newActual.modeIndex = index;
  return {};
}

void CrossFinish(const kernel::KObjectPtr<kernel::KDisplay> &,
                 kernel::KDisplayModeReservation &, bool) {}

}

TEST_CASE("topology commit revokes a different active target before programming",
          "[gfx][mode-transaction]") {
  EnsureObjectManagerInitialized();
  // The state outlives the adapter: removing the adapter can still query targets.
  CrossTargetState state{};
  TestAdapter adapter("CrossTarget");
  state.oldDisplay = adapter.AddDisplay("CrossTargetOld");
  state.newDisplay = adapter.AddDisplay("CrossTargetNew");
  for (const auto &display : {state.oldDisplay, state.newDisplay}) {
    display->QueryActualState = CrossQuery;
    display->Disable = CrossDisable;
    display->Enable = CrossEnable;
    display->ProgramMode = CrossProgram;
    display->RestoreMode = CrossRestore;
    display->FinishMode = CrossFinish;
    TestAdapter::Publish(display);
  }
  crossTarget = &state;

  // Make the old target the active desktop path through a real commit.
  const auto activated = CommitMode(state.oldDisplay, 0);
  REQUIRE(activated);
  REQUIRE(activated->outcome == 0);
  REQUIRE(kernel::gfx::active_video_present_target() == state.oldDisplay);
  state.oldSurface = state.oldDisplay->surface;
  REQUIRE(state.oldSurface);
  const uint32_t activeGeneration = state.oldDisplay->modeGeneration;
  state.programCalled = false;
  state.revokedBeforeProgram = false;

  SECTION("successful transition") {}
  SECTION("previous hardware fails to disable") { state.disableFails = true; }
  SECTION("new hardware fails to program") { state.programFails = true; }
  SECTION("same-target mode readback does not restore stale backing") {
    state.sameTarget = true;
    state.programFails = true;
  }
  const auto desired = state.sameTarget ? state.oldDisplay : state.newDisplay;
  const auto result = CommitMode(desired, state.sameTarget ? 1 : 0);
  REQUIRE(result);
  REQUIRE_FALSE(state.oldDisplay->surface);
  REQUIRE_FALSE(state.oldDisplay->isAttachedToDesktop);
  REQUIRE(state.oldDisplay->modeGeneration > activeGeneration);
  if (state.disableFails) {
    REQUIRE_FALSE(state.programCalled);
    REQUIRE(result->outcome == 3);
    REQUIRE(state.oldDisplay->topologyDegraded);
  } else {
    REQUIRE(state.programCalled);
    REQUIRE(state.revokedBeforeProgram);
    if (state.programFails) {
      REQUIRE(result->outcome == 3);
      REQUIRE_FALSE(desired->surface);
      if (state.sameTarget) {
        REQUIRE(state.oldActual.known);
        REQUIRE(state.oldActual.enabled);
        REQUIRE(state.oldActual.modeIndex == 0);
        REQUIRE(state.oldDisplay->topologyDegraded);
      }
    } else {
      REQUIRE(result->outcome == 0);
      REQUIRE(state.newDisplay->surface);
      REQUIRE(kernel::gfx::active_video_present_target() == state.newDisplay);
    }
  }
  crossTarget = nullptr;
}

namespace {
struct FakeMode {
  kernel::KObjectPtr<kernel::KSurface> oldSurface;
  kernel::KDisplayActualState actual{true, true, 0};
  bool disableFails{};
  bool programFails{};
  bool badReadback{};
  bool restoreFails{};
  bool revokedBeforeDisable{};
  bool revokedBeforeProgram{};
  bool finished{};
  bool committed{};
  size_t restores{};
};
FakeMode *fake;

bool Revoked(const kernel::KObjectPtr<kernel::KDisplay> &display) {
  return !display->isAttachedToDesktop && !display->surface &&
         fake->oldSurface &&
         (fake->oldSurface->flags & kernel::SurfaceFlags::Lost) &&
         !fake->oldSurface->backing && !fake->oldSurface->adapter;
}

kstd::expected<kernel::KDisplayActualState, kstd::error_code>
Query(const kernel::KObjectPtr<kernel::KDisplay> &) {
  if (fake->badReadback && fake->actual.modeIndex == 1 && fake->actual.enabled)
    return kernel::KDisplayActualState{};
  return fake->actual;
}

kstd::error_code Disable(const kernel::KObjectPtr<kernel::KDisplay> &display) {
  fake->revokedBeforeDisable = Revoked(display);
  if (fake->disableFails) return kernel::KernelError::DeviceError;
  fake->actual.enabled = false;
  return {};
}

kstd::error_code Enable(const kernel::KObjectPtr<kernel::KDisplay> &) {
  fake->actual.enabled = true;
  return {};
}

kstd::error_code Program(const kernel::KObjectPtr<kernel::KDisplay> &display,
                         kernel::KDisplayModeReservation &reservation) {
  fake->revokedBeforeProgram = Revoked(display);
  fake->actual.modeIndex = reservation.modeIndex;
  return (fake->programFails && reservation.modeIndex == 1)
             ? kernel::KernelError::DeviceError
             : kernel::KernelError::Success;
}

kstd::error_code Restore(const kernel::KObjectPtr<kernel::KDisplay> &,
                         size_t index, kernel::KDisplayModeReservation &) {
  ++fake->restores;
  if (fake->restoreFails) {
    fake->actual.known = false;
    return kernel::KernelError::DeviceError;
  }
  fake->actual.modeIndex = index;
  return {};
}

void Finish(const kernel::KObjectPtr<kernel::KDisplay> &,
            kernel::KDisplayModeReservation &, bool committed) {
  fake->finished = true;
  fake->committed = committed;
}
}

TEST_CASE("display programming revokes old surface before hardware access",
          "[gfx][mode-transaction][console-ownership]") {
  EnsureObjectManagerInitialized();
  // The state outlives the adapter: removing the adapter can still query targets.
  FakeMode state{};
  fake = &state;
  TestAdapter adapter("ModeTest");
  auto display = adapter.AddDisplay("ModeTest");
  display->Disable = Disable;
  display->Enable = Enable;
  display->ProgramMode = Program;
  display->RestoreMode = Restore;
  display->FinishMode = Finish;
  display->QueryActualState = Query;
  TestAdapter::Publish(display);

  // Activate mode 0 through a real commit; that surface is the one to revoke.
  const auto activated = CommitMode(display, 0);
  REQUIRE(activated);
  REQUIRE(activated->outcome == 0);
  state.oldSurface = display->surface;
  REQUIRE(state.oldSurface);
  const uint32_t activeGeneration = display->modeGeneration;
  state.revokedBeforeDisable = false;
  state.revokedBeforeProgram = false;
  state.finished = false;
  state.committed = false;

  SECTION("successful programming installs a fresh surface") {}
  SECTION("disable failure leaves the display revoked") {
    state.disableFails = true;
  }
  SECTION("program failure stays revoked after known rollback") {
    state.programFails = true;
  }
  SECTION("unknown programmed state stays revoked after rollback") {
    state.badReadback = true;
  }
  SECTION("failed rollback with unknown hardware stays revoked") {
    state.programFails = true;
    state.restoreFails = true;
  }
  const auto result = CommitMode(display, 1);
  REQUIRE(result);
  const uint32_t outcome = result->outcome;
  REQUIRE(state.revokedBeforeDisable);
  REQUIRE(state.finished);
  REQUIRE(display->modeGeneration > activeGeneration);
  if (state.disableFails || state.programFails || state.badReadback) {
    REQUIRE(outcome == 3);
    REQUIRE(display->topologyDegraded);
    REQUIRE_FALSE(display->surface);
    REQUIRE_FALSE(display->isAttachedToDesktop);
    REQUIRE_FALSE(state.committed);
    if (state.programFails || state.badReadback) {
      REQUIRE(state.revokedBeforeProgram);
      REQUIRE(state.restores == 1);
      if (state.restoreFails) {
        REQUIRE_FALSE(state.actual.known);
      } else {
        REQUIRE(state.actual.known);
        REQUIRE(state.actual.enabled);
        REQUIRE(state.actual.modeIndex == 0);
      }
    }
  } else {
    REQUIRE(outcome == 0);
    REQUIRE(state.revokedBeforeProgram);
    REQUIRE(state.committed);
    REQUIRE(display->isAttachedToDesktop);
    REQUIRE(display->surface);
    REQUIRE(display->surface != state.oldSurface);
    REQUIRE(display->surface->backing);
    REQUIRE(display->currentMode.modeIndex == 1);
    REQUIRE_FALSE(display->topologyDegraded);
  }
  fake = nullptr;
}
