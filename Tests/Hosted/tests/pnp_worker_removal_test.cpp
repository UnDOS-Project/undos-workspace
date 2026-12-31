#include <catch2/catch_test_macros.hpp>

#include <kernel/pnp/pnp_manager.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "ob_test_support.hpp"
#include "pnp_internal.hpp"
#include "sched_test_hooks.hpp"

// Asynchronous removal on a real host thread. pnp_manager.cpp is not linked
// into the hosted tests (pnp_start_test.cpp owns the queue globals), so
// PnpWorker below replays PnPThread's loop verbatim over the same
// s_workQueue/s_workAvailable and CompleteStackRemoval path. With no current
// thread installed, hosted KE_SCHED_WaitForHeader polls, so every wait is
// bounded by the test deadlines below.

namespace {
using namespace std::chrono_literals;
using kernel::pnp::detail::CompleteStackRemoval;
using kernel::pnp::detail::s_queueLock;
using kernel::pnp::detail::s_workQueue;
using kernel::pnp::detail::PnpWorkItem;

constexpr auto kDeadline = 5s;

std::atomic<int> removeCalls{0};
std::atomic<bool> removeEntered{false};

kstd::error_code CountRemove(const kernel::KDevicePtr<kernel::KDevice> &) {
  removeEntered = true;
  ++removeCalls;
  // Widen the window in which a second remover could run the routine again.
  std::this_thread::sleep_for(20ms);
  return {};
}

class PnpWorker {
 public:
  PnpWorker() : thread_([this] { Run(); }) {}
  ~PnpWorker() {
    stop_ = true;
    thread_.join();
  }
  int Completed() const { return completed_; }
  bool Busy() const { return busy_; }

 private:
  void Run() {
    while (!stop_) {
      PnpWorkItem item;
      bool hasItem = false;
      {
        kstd::unique_lock guard(s_queueLock);
        if (!s_workQueue.empty()) {
          item = s_workQueue.front();
          s_workQueue.pop_front();
          hasItem = true;
          busy_ = true;
        }
      }
      if (hasItem) {
        if (!item.removal.empty()) {
          (void) CompleteStackRemoval(item.removal);
          ++completed_;
        }
        busy_ = false;
      } else {
        std::this_thread::sleep_for(1ms);
      }
    }
  }

  std::atomic<bool> stop_{false};
  std::atomic<bool> busy_{false};
  std::atomic<int> completed_{0};
  std::thread thread_;
};

template<typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout = kDeadline) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

kernel::KDevicePtr<kernel::KDevice> MakeStartedDevice(const char *name) {
  test_sched::SetCurrentThread(nullptr);
  EnsureObjectManagerInitialized();
  removeCalls = 0;
  removeEntered = false;
  {
    kstd::unique_lock guard(s_queueLock);
    s_workQueue.clear();
  }
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(name).value();
  driver->RemoveDevice = CountRemove;
  auto pdo = KE_IO_CreateDevice(driver, 0, {}, kernel::device_type::Unknown).value();
  pdo->pnpState = kernel::KPnpState::Started;
  return pdo;
}
}// namespace

TEST_CASE("PnP worker completes a reported removal", "[pnp][remove][worker]") {
  auto pdo = MakeStartedDevice("PnpWorkerRemoveBasic");
  REQUIRE(KE_IO_AcquireDevice(pdo->id));

  PnpWorker worker;
  REQUIRE_FALSE(KE_PNP_ReportRemovedDevice(pdo));
  REQUIRE(WaitUntil([&] { return worker.Completed() == 1; }));

  CHECK(removeCalls == 1);
  CHECK(pdo->pnpState == kernel::KPnpState::Removed);
  CHECK_FALSE(kernel::pnp::detail::IsRemovalInProgress(pdo->id));
  CHECK_FALSE(KE_IO_AcquireDevice(pdo->id));
  // KE_RES_GetAssignedResources is not checked: resource_manager.cpp is not
  // linked into KernelTests (pnp_start_test.cpp stubs KE_RES_*).
}

TEST_CASE("PnP worker removal drains an outstanding acquisition", "[pnp][remove][worker]") {
  auto pdo = MakeStartedDevice("PnpWorkerRemoveDrain");
  std::atomic<bool> held{false};
  std::atomic<bool> release{false};
  std::thread holder([&] {
    auto acquired = KE_IO_AcquireDevice(pdo->id);
    held = static_cast<bool>(acquired);
    while (!release) std::this_thread::sleep_for(1ms);
  });
  REQUIRE(WaitUntil([&] { return held.load(); }));

  PnpWorker worker;
  REQUIRE_FALSE(KE_PNP_ReportRemovedDevice(pdo));
  CHECK_FALSE(KE_IO_AcquireDevice(pdo->id));

  std::this_thread::sleep_for(100ms);
  CHECK(removeCalls == 0);
  CHECK(worker.Completed() == 0);
  CHECK(kernel::pnp::detail::IsRemovalInProgress(pdo->id));

  release = true;
  holder.join();
  REQUIRE(WaitUntil([&] { return worker.Completed() == 1; }));
  CHECK(removeCalls == 1);
  CHECK_FALSE(KE_IO_AcquireDevice(pdo->id));
}

TEST_CASE("RemoveDeviceAndWait waits for a removal claimed by the worker", "[pnp][remove][worker]") {
  auto pdo = MakeStartedDevice("PnpWorkerRemoveAndWait");
  std::atomic<bool> held{false};
  std::atomic<bool> release{false};
  std::thread holder([&] {
    auto acquired = KE_IO_AcquireDevice(pdo->id);
    held = static_cast<bool>(acquired);
    while (!release) std::this_thread::sleep_for(1ms);
  });
  REQUIRE(WaitUntil([&] { return held.load(); }));

  PnpWorker worker;
  REQUIRE_FALSE(KE_PNP_ReportRemovedDevice(pdo));
  // The worker owns the job and is blocked draining the holder.
  REQUIRE(WaitUntil([&] { return worker.Busy(); }));

  std::atomic<bool> returned{false};
  auto waiter = std::async(std::launch::async, [&] {
    const auto result = KE_PNP_RemoveDeviceAndWait(pdo);
    returned = true;
    return result;
  });
  std::this_thread::sleep_for(100ms);
  CHECK_FALSE(returned.load());
  CHECK(removeCalls == 0);

  release = true;
  holder.join();
  REQUIRE(waiter.wait_for(kDeadline) == std::future_status::ready);
  CHECK_FALSE(waiter.get());
  CHECK(removeCalls == 1);
  CHECK(pdo->pnpState == kernel::KPnpState::Removed);
  CHECK(WaitUntil([&] { return worker.Completed() == 1; }));
}

TEST_CASE("Concurrent removals of one stack run RemoveDevice once", "[pnp][remove][worker]") {
  auto pdo = MakeStartedDevice("PnpWorkerRemoveConcurrent");
  auto upper = KE_IO_CreateDevice(pdo->driverObject, 0, {}, kernel::device_type::Unknown).value();
  REQUIRE(KE_IO_AttachFilterDevice(upper, pdo));
  upper->pnpState = kernel::KPnpState::Started;

  PnpWorker worker;
  std::atomic<bool> go{false};
  auto first = std::async(std::launch::async, [&] {
    while (!go) std::this_thread::yield();
    return KE_PNP_RemoveDeviceAndWait(pdo);
  });
  auto second = std::async(std::launch::async, [&] {
    while (!go) std::this_thread::yield();
    return KE_PNP_RemoveDeviceAndWait(upper);
  });
  auto reported = std::async(std::launch::async, [&] {
    while (!go) std::this_thread::yield();
    return KE_PNP_ReportRemovedDevice(pdo);
  });
  go = true;

  REQUIRE(first.wait_for(kDeadline) == std::future_status::ready);
  REQUIRE(second.wait_for(kDeadline) == std::future_status::ready);
  REQUIRE(reported.wait_for(kDeadline) == std::future_status::ready);
  CHECK_FALSE(first.get());
  CHECK_FALSE(second.get());
  CHECK_FALSE(reported.get());
  REQUIRE(WaitUntil([&] {
    kstd::unique_lock guard(s_queueLock);
    return s_workQueue.empty() && !worker.Busy();
  }));
  // Two devices in the stack: each RemoveDevice exactly once.
  CHECK(removeCalls == 2);
  CHECK(pdo->pnpState == kernel::KPnpState::Removed);
  CHECK(upper->pnpState == kernel::KPnpState::Removed);
}
