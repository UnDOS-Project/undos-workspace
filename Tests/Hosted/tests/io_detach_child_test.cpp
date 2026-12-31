#include <catch2/catch_test_macros.hpp>
#include <kernel/device.hpp>
#include <kernel/driver.hpp>
#include <kernel/io.hpp>
#include <kernel/object_manager.hpp>
#include "ob_test_support.hpp"

#include <array>
#include <atomic>
#include <thread>

namespace {
struct DetachFixture {
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDeviceBus> bus;
  kernel::KDevicePtr<kernel::KDeviceBus> otherBus;
  kernel::KDevicePtr<kernel::KDevice> child;

  DetachFixture() {
    EnsureObjectManagerInitialized();
    driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
    bus = KE_IO_CreateBus(driver, 0, {}, CreateDeviceFlags::None).value_or(nullptr);
    otherBus = KE_IO_CreateBus(driver, 0, {}, CreateDeviceFlags::None).value_or(nullptr);
    child = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Volume).value_or(nullptr);
  }
};
}// namespace

TEST_CASE("Detach removes the child from its bus", "[io][detach]") {
  DetachFixture f;
  REQUIRE(f.child != nullptr);
  REQUIRE_FALSE(KE_IO_AttachChildDevice(f.bus, f.child));
  REQUIRE(KE_IO_GetParentBus(f.child).get() == f.bus.get());

  REQUIRE_FALSE(KE_IO_DetachChildDevice(f.bus, f.child));
  REQUIRE(KE_IO_GetParentBus(f.child).get() != f.bus.get());
  REQUIRE(KE_IO_GetParentBus(f.child) == nullptr);

  SECTION("re-attach after detach succeeds") {
    REQUIRE_FALSE(KE_IO_AttachChildDevice(f.otherBus, f.child));
    REQUIRE(KE_IO_GetParentBus(f.child).get() == f.otherBus.get());
  }
  SECTION("detaching twice is rejected") {
    REQUIRE(KE_IO_DetachChildDevice(f.bus, f.child) == kernel::KernelError::InvalidArgument);
  }
}

TEST_CASE("Detach from the wrong bus is rejected and changes nothing", "[io][detach]") {
  DetachFixture f;
  REQUIRE_FALSE(KE_IO_AttachChildDevice(f.bus, f.child));
  REQUIRE(KE_IO_DetachChildDevice(f.otherBus, f.child) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_IO_GetParentBus(f.child).get() == f.bus.get());
  REQUIRE(KE_IO_GetParentBus(f.child).get() == f.bus.get());
  REQUIRE(KE_IO_DetachChildDevice(nullptr, f.child) == kernel::KernelError::InvalidArgument);
}

TEST_CASE("Detach frees the device's \\Device name", "[io][detach]") {
  DetachFixture f;
  auto named = KE_IO_CreateDevice(f.driver, 0, "DetachNamed", kernel::device_type::Volume, CreateDeviceFlags::None).value_or(nullptr);
  REQUIRE(named != nullptr);
  REQUIRE_FALSE(KE_IO_AttachChildDevice(f.bus, named));

  // The name is taken while attached.
  REQUIRE_FALSE(KE_IO_CreateDevice(f.driver, 0, "DetachNamed", kernel::device_type::Volume, CreateDeviceFlags::None));

  REQUIRE_FALSE(KE_IO_DetachChildDevice(f.bus, named));
  REQUIRE(named->Name() == kstd::string_view{"DetachNamed"});
  REQUIRE_FALSE(named->deviceObject->device);

  auto again = KE_IO_CreateDevice(f.driver, 0, "DetachNamed", kernel::device_type::Volume, CreateDeviceFlags::None);
  REQUIRE(again);
  // Leave the directory clean for other tests.
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetDeviceDirectory(), (*again)->deviceObject));
}

TEST_CASE("Concurrent attachment of one child to different buses has one winner",
          "[io][topology][concurrency]") {
  DetachFixture f;
  std::atomic<bool> start{false};
  kstd::error_code firstStatus{}, secondStatus{};

  std::thread first([&] {
    while (!start.load()) std::this_thread::yield();
    firstStatus = KE_IO_AttachChildDevice(f.bus, f.child);
  });
  std::thread second([&] {
    while (!start.load()) std::this_thread::yield();
    secondStatus = KE_IO_AttachChildDevice(f.otherBus, f.child);
  });
  start = true;
  first.join();
  second.join();

  CHECK(static_cast<bool>(firstStatus) != static_cast<bool>(secondStatus));
  const auto parent = KE_IO_GetParentBus(f.child);
  REQUIRE(parent != nullptr);
  CHECK((parent.get() == f.bus.get() || parent.get() == f.otherBus.get()));
}

TEST_CASE("Filter attachment serializes competing targets and rejects invalid stacks",
          "[io][topology][concurrency]") {
  DetachFixture f;
  auto source = KE_IO_CreateDevice(f.driver, 0, {}, kernel::device_type::Unknown).value();
  std::atomic<bool> start{false};
  bool firstAttached = false;
  bool secondAttached = false;

  std::thread first([&] {
    while (!start.load()) std::this_thread::yield();
    firstAttached = static_cast<bool>(KE_IO_AttachFilterDevice(source, f.child));
  });
  std::thread second([&] {
    while (!start.load()) std::this_thread::yield();
    secondAttached = static_cast<bool>(KE_IO_AttachFilterDevice(source, f.otherBus));
  });
  start = true;
  first.join();
  second.join();

  REQUIRE(firstAttached != secondAttached);
  const auto target = firstAttached ? f.child : kernel::KDevicePtr<kernel::KDevice>(f.otherBus);
  CHECK(KE_IO_AcquireLowerDevice(source->id).Ptr().get() == target.get());
  CHECK(KE_IO_AcquireUpperDevice(target->id).Ptr().get() == source.get());
  CHECK(KE_IO_AttachFilterDevice(source, target).error() == kernel::KernelError::AlreadyAttached);
  CHECK(KE_IO_AttachFilterDevice(target, source).error() == kernel::KernelError::AlreadyAttached);
  CHECK(KE_IO_AttachFilterDevice(target, target).error() == kernel::KernelError::InvalidArgument);
}

TEST_CASE("Parent and filter attachment reject cycles without changing topology",
          "[io][topology]") {
  DetachFixture f;
  auto childBus = KE_IO_CreateBus(f.driver, 0, {}, CreateDeviceFlags::None).value();
  REQUIRE_FALSE(KE_IO_AttachChildDevice(f.bus, childBus));
  CHECK(KE_IO_AttachChildDevice(childBus, f.bus) == kernel::KernelError::InvalidArgument);
  CHECK(KE_IO_GetParentBus(f.bus) == nullptr);
  CHECK(KE_IO_GetParentBus(childBus).get() == f.bus.get());

  auto upper = KE_IO_CreateDevice(f.driver, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(upper, f.child));
  const auto stack = KE_IO_GetDeviceStack(f.child);
  REQUIRE(stack.size() == 2);
  CHECK(stack.front().get() == f.child.get());
  CHECK(stack.back().get() == upper.get());
  CHECK(KE_IO_AttachFilterDevice(f.child, upper).error() == kernel::KernelError::AlreadyAttached);
}

TEST_CASE("Stack snapshots remain coherent while filters are attached",
          "[io][topology][concurrency]") {
  DetachFixture f;
  constexpr size_t filterCount = 32;
  std::array<kernel::KDevicePtr<kernel::KDevice>, filterCount> filters{};
  for (auto &filter: filters)
    filter = KE_IO_CreateDevice(f.driver, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE_FALSE(KE_IO_AttachChildDevice(f.bus, f.child));

  std::atomic<bool> start{false};
  std::atomic<size_t> attached{0};
  std::atomic<bool> done{false};
  std::thread writer([&] {
    while (!start.load()) std::this_thread::yield();
    auto target = f.child;
    for (const auto &filter: filters) {
      if (!KE_IO_AttachFilterDevice(filter, target)) {
        done = true;
        return;
      }
      target = filter;
      ++attached;
    }
    done = true;
  });

  start = true;
  do {
    const auto stack = KE_IO_GetDeviceStack(f.child);
    CHECK(stack.size() >= 1);
    if (stack.empty()) continue;
    CHECK(stack.size() <= filterCount + 1);
    CHECK(stack.front().get() == f.child.get());
    size_t index = 0;
    auto it = stack.begin();
    ++it;
    for (; it != stack.end(); ++it, ++index) {
      if (index >= filterCount) {
        CHECK(false);
        break;
      }
      CHECK(it->get() == filters[index].get());
    }
    CHECK(index + 1 == stack.size());

    const auto treeSnapshot = KE_IO_GetDeviceTreeOrder(f.bus);
    CHECK(treeSnapshot.size() >= 2);
    CHECK(treeSnapshot.size() <= filterCount + 2);
    const size_t filtersInTree = treeSnapshot.size() >= 2 ? treeSnapshot.size() - 2 : 0;
    if (filtersInTree <= filterCount && treeSnapshot.size() >= 2) {
      auto treeIt = treeSnapshot.begin();
      for (size_t treeIndex = 0; treeIndex < filtersInTree; ++treeIndex, ++treeIt)
        CHECK(treeIt->get() == filters[filtersInTree - treeIndex - 1].get());
      CHECK(treeIt->get() == f.child.get());
      ++treeIt;
      CHECK(treeIt->get() == f.bus.get());
    }
    std::this_thread::yield();
  } while (!done.load());
  writer.join();

  CHECK(attached.load() == filterCount);
  const auto completeStack = KE_IO_GetDeviceStack(f.child);
  REQUIRE(completeStack.size() == filterCount + 1);
  const auto treeOrder = KE_IO_GetDeviceTreeOrder(f.bus);
  CHECK(treeOrder.size() == filterCount + 2);
}
