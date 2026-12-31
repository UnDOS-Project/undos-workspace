#include <catch2/catch_test_macros.hpp>

// HAL-free timer queue from the kernel source tree.
#include "../../../kernel/Components/Executive/src/timer_queue.hpp"

using kernel::timer::TimerEntry;
using kernel::timer::TimerQueue;

namespace {
struct FireLog {
  TimerEntry *fired[8]{};
  int count{0};
  void operator()(TimerEntry &e) { fired[count++] = &e; }
};

TimerEntry make(int64_t deadline, int64_t period = 0) {
  TimerEntry e;
  e.deadline_ns = deadline;
  e.period_ns = period;
  return e;
}
} // namespace

TEST_CASE("Timer queue fires in deadline order, ties in insertion order", "[timer]") {
  TimerQueue q;
  auto a = make(30), b = make(10), c = make(20), d = make(20);
  q.Insert(a);
  q.Insert(b);
  q.Insert(c);
  q.Insert(d);
  FireLog log;
  q.Expire(25, log);
  REQUIRE(log.count == 3);
  REQUIRE(log.fired[0] == &b);
  REQUIRE(log.fired[1] == &c);
  REQUIRE(log.fired[2] == &d);
  REQUIRE(a.armed);
  REQUIRE_FALSE(b.armed);
  q.Expire(30, log);
  REQUIRE(log.count == 4);
  REQUIRE(q.head == nullptr);
}

TEST_CASE("Timer queue cancel prevents firing and is idempotent", "[timer]") {
  TimerQueue q;
  auto a = make(10), b = make(20);
  q.Insert(a);
  q.Insert(b);
  REQUIRE(q.Remove(a));
  REQUIRE_FALSE(q.Remove(a));
  auto never = make(5);
  REQUIRE_FALSE(q.Remove(never));
  FireLog log;
  q.Expire(100, log);
  REQUIRE(log.count == 1);
  REQUIRE(log.fired[0] == &b);
}

TEST_CASE("Periodic timer re-arms at deadline + period", "[timer]") {
  TimerQueue q;
  auto p = make(10, 10);
  q.Insert(p);
  FireLog log;
  q.Expire(10, log);
  REQUIRE(log.count == 1);
  REQUIRE(p.armed);
  REQUIRE(p.deadline_ns == 20);
  q.Expire(19, log);
  REQUIRE(log.count == 1);
}

TEST_CASE("Periodic overrun fires once and skips ahead", "[timer]") {
  TimerQueue q;
  auto p = make(10, 10);
  q.Insert(p);
  FireLog log;
  q.Expire(45, log);
  REQUIRE(log.count == 1);
  REQUIRE(p.deadline_ns == 50);
  q.Expire(50, log);
  REQUIRE(log.count == 2);
  REQUIRE(p.deadline_ns == 60);
}

TEST_CASE("Re-arming a queued entry moves it instead of duplicating", "[timer]") {
  TimerQueue q;
  auto a = make(10), b = make(20);
  q.Insert(a);
  q.Insert(b);
  a.deadline_ns = 30;
  q.Insert(a);
  REQUIRE(q.head == &b);
  REQUIRE(b.next == &a);
  REQUIRE(a.next == nullptr);
  FireLog log;
  q.Expire(100, log);
  REQUIRE(log.count == 2);
}

TEST_CASE("Periodic timer cancelled from its fire callback is not re-armed", "[timer]") {
  TimerQueue q;
  auto p = make(10, 10);
  q.Insert(p);
  int fired = 0;
  q.Expire(10, [&](TimerEntry &e) {
    ++fired;
    e.period_ns = 0;
  });
  REQUIRE(fired == 1);
  REQUIRE_FALSE(p.armed);
  REQUIRE(q.head == nullptr);
}
