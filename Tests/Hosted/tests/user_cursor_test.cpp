#include <catch2/catch_test_macros.hpp>

#include "object_manager.hpp"
#include "stdkrn.hpp"
#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"

#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <kernel/user/user.hpp>

using kernel::user::clamp_cursor;
using kernel::user::cursor_bounds;
using kernel::user::CursorPoint;
using kernel::user::URect;

TEST_CASE("cursor bounds use the clip inside the screen", "[user][cursor]") {
  const URect screen{.left = 0, .top = 0, .right = 640, .bottom = 480};
  REQUIRE(cursor_bounds(screen, nullptr) == screen);

  const URect clip{.left = 100, .top = 50, .right = 200, .bottom = 150};
  REQUIRE(cursor_bounds(screen, &clip) == clip);

  const URect partly{.left = -50, .top = 400, .right = 100, .bottom = 900};
  REQUIRE(cursor_bounds(screen, &partly) == URect{.left = 0, .top = 400, .right = 100, .bottom = 480});

  const URect outside{.left = 700, .top = 0, .right = 800, .bottom = 100};
  REQUIRE(cursor_bounds(screen, &outside) == screen);
}

TEST_CASE("cursor clamp is half-open and safe for large input", "[user][cursor]") {
  const URect screen{.left = 0, .top = 0, .right = 640, .bottom = 480};
  REQUIRE(clamp_cursor(320, 240, screen) == CursorPoint{320, 240});
  REQUIRE(clamp_cursor(-1, -1, screen) == CursorPoint{0, 0});
  REQUIRE(clamp_cursor(640, 480, screen) == CursorPoint{639, 479});
  REQUIRE(clamp_cursor(639, 479, screen) == CursorPoint{639, 479});
  REQUIRE(clamp_cursor(INT64_MAX, INT64_MIN, screen) == CursorPoint{639, 0});
  REQUIRE(clamp_cursor(static_cast<int64_t>(INT32_MAX) + 5, static_cast<int64_t>(INT32_MIN) - 5, screen) ==
          CursorPoint{639, 0});

  const URect clip{.left = 100, .top = 50, .right = 200, .bottom = 150};
  REQUIRE(clamp_cursor(0, 0, clip) == CursorPoint{100, 50});
  REQUIRE(clamp_cursor(200, 150, clip) == CursorPoint{199, 149});
  REQUIRE(clamp_cursor(150, 100, clip) == CursorPoint{150, 100});
}

TEST_CASE("cursor syscalls check arguments, owner and per-thread count", "[user][cursor]") {
  EnsureObjectManagerInitialized();
  auto createdProcess = kernel::CreateKObject<kernel::KProcessObject>(
      kstd::static_string<64>("cursor-process"));
  REQUIRE(createdProcess);
  auto process = *createdProcess;
  auto createdThread = kernel::CreateKObject<kernel::KThreadObject>(
      kstd::static_string<64>("cursor-thread"));
  REQUIRE(createdThread);
  auto thread = *createdThread;
  thread->owner_process = process.get();
  test_sched::SetCurrentThread(thread);
  struct Reset {
    kernel::KProcessObject &process;
    ~Reset() {
      kernel::user::on_process_exit(process);
      test_sched::SetCurrentThread(nullptr);
    }
  } reset{*process};

  const auto show = [](bool visible) {
    const auto count = kernel::user::show_cursor(visible);
    REQUIRE(count);
    return *count;
  };
  // ShowCursor starts at 0 for each thread.
  REQUIRE(show(false) == -1);
  REQUIRE(show(false) == -2);
  REQUIRE(show(true) == -1);
  REQUIRE(show(true) == 0);
  REQUIRE(show(true) == 1);

  // Release always succeeds; an empty or inverted rect is rejected before
  // the owner check; a process without the active window cannot clip.
  REQUIRE(kernel::user::clip_cursor(*process, nullptr) == kstd::error_code{});
  const URect inverted{.left = 50, .top = 10, .right = 10, .bottom = 60};
  REQUIRE(kernel::user::clip_cursor(*process, &inverted) == kernel::KernelError::InvalidArgument);
  const URect empty{.left = 10, .top = 10, .right = 10, .bottom = 60};
  REQUIRE(kernel::user::clip_cursor(*process, &empty) == kernel::KernelError::InvalidArgument);
  const URect box{.left = 10, .top = 10, .right = 60, .bottom = 60};
  REQUIRE(kernel::user::clip_cursor(*process, &box) == kernel::KernelError::AccessDenied);

  // The hosted kernel has no active display.
  REQUIRE(kernel::user::get_clip_cursor().Empty());
  REQUIRE(kernel::user::set_cursor_pos(5, 5) == kernel::KernelError::DeviceNotReady);

  const uint8_t andMask[]{0x80, 0x00};
  const uint8_t xorMask[]{0x00, 0x80};
  const kstd::span<const uint8_t> andPlane{andMask, sizeof(andMask)};
  const kstd::span<const uint8_t> xorPlane{xorMask, sizeof(xorMask)};
  const kstd::span<const uint8_t> emptyPlane{};
  REQUIRE(kernel::user::set_cursor_shape(3, 0, 0, 0, 0, emptyPlane, emptyPlane) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(kernel::user::set_cursor_shape(1, 0, 0, 0, 1, emptyPlane, emptyPlane) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(kernel::user::set_cursor_shape(1, 2, 0, 2, 1, andPlane, xorPlane) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(kernel::user::set_cursor_shape(1, 0, 0, 2, 1, emptyPlane, xorPlane) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(kernel::user::set_cursor_shape(1, 0, 0, 2, 1, andPlane, emptyPlane) ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(kernel::user::set_cursor_shape(0, 0, 0, 0, 0, emptyPlane, emptyPlane) ==
          kstd::error_code{});
  REQUIRE(kernel::user::set_cursor_shape(1, 1, 0, 2, 1, andPlane, xorPlane) ==
          kstd::error_code{});
  REQUIRE(kernel::user::set_cursor_shape(2, 0, 0, 0, 0, emptyPlane, emptyPlane) ==
          kstd::error_code{});
}
