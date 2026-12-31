#include <catch2/catch_test_macros.hpp>

#include "power_notify.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace {
void NoYield() {}

using List = kernel::power::NotificationList<std::mutex, NoYield, 4>;

struct Listener {
  std::string name;
  std::vector<std::string> *log;
  kstd::error_code fail{};
  kernel::PowerEvent failOn = kernel::PowerEvent::QuerySuspend;
};

const char *EventName(kernel::PowerEvent e) {
  switch (e) {
    case kernel::PowerEvent::QuerySuspend: return "Q";
    case kernel::PowerEvent::Suspending: return "S";
    case kernel::PowerEvent::Resumed: return "R";
    case kernel::PowerEvent::QueryShutdown: return "QS";
    case kernel::PowerEvent::ShuttingDown: return "SD";
  }
  return "?";
}

kstd::error_code Record(kernel::PowerEvent event, kernel::ShutdownAction, void *context) {
  auto *l = static_cast<Listener *>(context);
  l->log->push_back(std::string(EventName(event)) + ":" + l->name);
  return event == l->failOn ? l->fail : kstd::error_code{};
}

size_t Count(const std::vector<std::string> &log, const std::string &entry) {
  return static_cast<size_t>(std::count(log.begin(), log.end(), entry));
}
}// namespace

TEST_CASE("every listener gets each event once", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log}, b{"b", &log};
  REQUIRE(list.Register(Record, &a));
  REQUIRE(list.Register(Record, &b));

  CHECK(list.Broadcast(kernel::PowerEvent::Suspending, kernel::ShutdownAction::PowerOff) == 0);
  CHECK(log.size() == 2);
  CHECK(Count(log, "S:a") == 1);
  CHECK(Count(log, "S:b") == 1);
}

TEST_CASE("a QuerySuspend veto cancels only the listeners that agreed", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log}, b{"b", &log}, c{"c", &log};
  b.fail = kernel::KernelError::DeviceError;
  REQUIRE(list.Register(Record, &a));
  REQUIRE(list.Register(Record, &b));
  REQUIRE(list.Register(Record, &c));

  const auto status = list.QuerySuspend();
  CHECK(status == kstd::error_code(kernel::KernelError::DeviceError));
  CHECK(Count(log, "Q:b") == 1);
  CHECK(Count(log, "R:b") == 0);
  // Whoever was asked before the refusal is told the suspend was cancelled;
  // whoever was not asked hears nothing.
  for (const char *n: {"a", "c"}) {
    const std::string name(n);
    CHECK(Count(log, "Q:" + name) == Count(log, "R:" + name));
  }
}

TEST_CASE("no veto sends no Resumed", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log};
  REQUIRE(list.Register(Record, &a));
  CHECK_FALSE(list.QuerySuspend());
  CHECK(log == std::vector<std::string>{"Q:a"});
}

TEST_CASE("a listener error does not stop a shutdown broadcast", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log}, b{"b", &log};
  a.fail = kernel::KernelError::DeviceError;
  a.failOn = kernel::PowerEvent::ShuttingDown;
  REQUIRE(list.Register(Record, &a));
  REQUIRE(list.Register(Record, &b));

  size_t reported = 0;
  CHECK(list.Broadcast(kernel::PowerEvent::ShuttingDown, kernel::ShutdownAction::Reboot,
                       [&](const kstd::error_code &) { ++reported; })
        == 1);
  CHECK(reported == 1);
  CHECK(Count(log, "SD:a") == 1);
  CHECK(Count(log, "SD:b") == 1);
}

TEST_CASE("unregister and argument checks", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log}, b{"b", &log};
  CHECK_FALSE(list.Register(nullptr, &a));
  auto ha = list.Register(Record, &a);
  REQUIRE(ha);
  REQUIRE(list.Register(Record, &b));

  CHECK_FALSE(list.Unregister(*ha));
  CHECK(list.Unregister(*ha) == kstd::error_code(kernel::KernelError::InvalidArgument));
  CHECK(list.Unregister(nullptr) == kstd::error_code(kernel::KernelError::InvalidArgument));

  list.Broadcast(kernel::PowerEvent::Resumed, kernel::ShutdownAction::PowerOff);
  CHECK(log == std::vector<std::string>{"R:b"});
}

namespace {
List *g_list = nullptr;
kernel::KPowerNotification *g_self = nullptr;
kstd::error_code g_selfResult{};

kstd::error_code UnregisterSelf(kernel::PowerEvent, kernel::ShutdownAction, void *) {
  g_selfResult = g_list->Unregister(g_self);
  return {};
}
}// namespace

TEST_CASE("unregistering from inside the own callback returns Retry", "[power_notify]") {
  List list;
  g_list = &list;
  auto h = list.Register(UnregisterSelf, nullptr);
  REQUIRE(h);
  g_self = *h;
  list.Broadcast(kernel::PowerEvent::Suspending, kernel::ShutdownAction::PowerOff);
  CHECK(g_selfResult == kstd::error_code(kernel::KernelError::Retry));
  CHECK_FALSE(list.Unregister(*h));
}

TEST_CASE("the table reports a full condition", "[power_notify]") {
  List list;
  std::vector<std::string> log;
  Listener a{"a", &log};
  for (int i = 0; i < 4; ++i) REQUIRE(list.Register(Record, &a));
  const auto full = list.Register(Record, &a);
  REQUIRE_FALSE(full);
  CHECK(full.error() == kstd::error_code(kernel::KernelError::OutOfMemory));
}
