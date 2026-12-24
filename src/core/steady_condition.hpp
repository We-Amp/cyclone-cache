// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

#if !defined(_WIN32) && !defined(__APPLE__)
#include <pthread.h>
#include <time.h>

#include <cerrno>
#include <system_error>
#define CYCLONE_HAS_MONOTONIC_CONDITION 1
#else
#define CYCLONE_HAS_MONOTONIC_CONDITION 0
#endif

namespace cyclone {

// The longest interval a background thread waits for.  A longer one, up to
// milliseconds::max(), would overflow when it is added to the clock's current
// time, and the wait would end at once instead of never.
inline constexpr std::chrono::hours kLongestInterval{24 * 365};

inline std::chrono::milliseconds bounded_interval(
    std::chrono::milliseconds interval) {
  return std::min<std::chrono::milliseconds>(interval, kLongestInterval);
}

#if CYCLONE_HAS_MONOTONIC_CONDITION
// A condition variable whose timed waits run on CLOCK_MONOTONIC with any C
// library.  std::condition_variable needs pthread_cond_clockwait (glibc 2.30)
// for that.  Without it libstdc++ turns a steady_clock deadline into a
// wall-clock one, and a wall clock that is set back during the wait makes the
// wait longer by as much.  Waiting in short slices does not help: the slice
// in progress is prolonged in the same way.
class MonotonicCondition {
 public:
  MonotonicCondition() {
    pthread_condattr_t attr;
    int rc = ::pthread_condattr_init(&attr);
    if (rc == 0) {
      rc = ::pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
      if (rc == 0) {
        rc = ::pthread_cond_init(&_cond, &attr);
      }
      (void)::pthread_condattr_destroy(&attr);
    }
    if (rc != 0) {
      throw std::system_error(rc, std::generic_category());
    }
  }
  ~MonotonicCondition() { (void)::pthread_cond_destroy(&_cond); }
  MonotonicCondition(const MonotonicCondition&) = delete;
  MonotonicCondition& operator=(const MonotonicCondition&) = delete;

  void notify_one() noexcept { (void)::pthread_cond_signal(&_cond); }
  void notify_all() noexcept { (void)::pthread_cond_broadcast(&_cond); }

  template <typename Predicate>
  void wait(std::unique_lock<std::mutex>& lock, Predicate done) {
    while (!done()) {
      (void)::pthread_cond_wait(&_cond, lock.mutex()->native_handle());
    }
  }

  // As std::condition_variable: the predicate's value at the end of the wait.
  template <typename Predicate>
  bool wait_until(std::unique_lock<std::mutex>& lock,
                  std::chrono::steady_clock::time_point deadline,
                  Predicate done) {
    while (!done()) {
      const auto left = deadline - std::chrono::steady_clock::now();
      if (left <= std::chrono::steady_clock::duration::zero()) {
        return done();
      }
      const auto seconds =
          std::chrono::duration_cast<std::chrono::seconds>(left);
      struct timespec until{};
      (void)::clock_gettime(CLOCK_MONOTONIC, &until);
      until.tv_sec += static_cast<time_t>(seconds.count());
      until.tv_nsec += static_cast<long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(left - seconds)
              .count());
      if (until.tv_nsec >= 1'000'000'000L) {
        until.tv_nsec -= 1'000'000'000L;
        ++until.tv_sec;
      }
      (void)::pthread_cond_timedwait(&_cond, lock.mutex()->native_handle(),
                                     &until);
    }
    return true;
  }

  template <typename Predicate>
  bool wait_for(std::unique_lock<std::mutex>& lock,
                std::chrono::milliseconds duration, Predicate done) {
    return wait_until(
        lock, std::chrono::steady_clock::now() + bounded_interval(duration),
        done);
  }

 private:
  pthread_cond_t _cond;
};
#endif

// The condition variable for a wait with a steady_clock deadline.
#if CYCLONE_HAS_MONOTONIC_CONDITION && defined(__GLIBCXX__) && \
    !defined(_GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT)
using SteadyCondition = MonotonicCondition;
#else
using SteadyCondition = std::condition_variable;
#endif

}  // namespace cyclone
