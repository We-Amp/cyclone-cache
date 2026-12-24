// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <mutex>
#include <thread>

#include "core/steady_condition.hpp"

using namespace cyclone;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

TEST_CASE("An interval beyond the clock's range is bounded",
          "[steady_condition]") {
  CHECK(bounded_interval(Ms{30000}) == Ms{30000});
  CHECK(bounded_interval(Ms::max()) == kLongestInterval);
  CHECK(Clock::now() + bounded_interval(Ms::max()) > Clock::now());
}

#if CYCLONE_HAS_MONOTONIC_CONDITION
// The variable that replaces std::condition_variable where the C library has
// no pthread_cond_clockwait.  Built and tested wherever it can be, not only
// there.
TEST_CASE("The monotonic condition variable times out at its deadline",
          "[steady_condition]") {
  MonotonicCondition cond;
  std::mutex mutex;
  std::unique_lock lock(mutex);
  const auto began = Clock::now();
  int looks = 0;
  const bool woken = cond.wait_until(lock, began + Ms{1050}, [&looks] {
    ++looks;
    return false;
  });
  CHECK_FALSE(woken);
  CHECK(Clock::now() - began >= Ms{1050});
  CHECK(looks < 10);  // it slept; it did not poll
  CHECK(lock.owns_lock());
  // A deadline that has passed does not wait; the predicate still decides.
  CHECK_FALSE(cond.wait_until(lock, began, [] { return false; }));
  CHECK(cond.wait_until(lock, began, [] { return true; }));
}

TEST_CASE("The monotonic condition variable is woken before its deadline",
          "[steady_condition]") {
  MonotonicCondition cond;
  std::mutex mutex;
  bool ready = false;
  std::thread waker([&] {
    std::this_thread::sleep_for(Ms{50});
    {
      std::lock_guard lock(mutex);
      ready = true;
    }
    cond.notify_one();
  });
  bool woken = false;
  {
    std::unique_lock lock(mutex);
    woken = cond.wait_for(lock, Ms::max(), [&] { return ready; });
  }
  waker.join();
  CHECK(woken);
}
#endif
