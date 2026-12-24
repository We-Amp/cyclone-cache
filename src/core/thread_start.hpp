// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <system_error>
#include <thread>
#include <utility>

#ifndef _WIN32
#include <pthread.h>

#include <csignal>
#endif

#ifdef CYCLONE_TEST_SEAMS
#include <atomic>
#endif

namespace cyclone {

#ifdef CYCLONE_TEST_SEAMS
// TEST-SEAM BUILDS ONLY.  n >= 0: the n-th library thread started from now on
// (0 = the next one) fails to start, once.  -1: none.
inline std::atomic<int> g_fail_thread_start_for_test{-1};
#endif

#ifndef _WIN32
// Blocks signals in the calling thread for its lifetime, then restores the
// caller's mask.  Those a thread raises by its own fault stay deliverable: a
// blocked one would end the process without running the application's crash
// handler.
class SignalsBlocked {
 public:
  SignalsBlocked() {
    sigset_t block;
    (void)sigfillset(&block);
    for (const int fault :
         {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGSYS}) {
      (void)sigdelset(&block, fault);
    }
    _blocked = ::pthread_sigmask(SIG_BLOCK, &block, &_previous) == 0;
  }
  ~SignalsBlocked() {
    if (_blocked) {
      (void)::pthread_sigmask(SIG_SETMASK, &_previous, nullptr);
    }
  }
  SignalsBlocked(const SignalsBlocked&) = delete;
  SignalsBlocked& operator=(const SignalsBlocked&) = delete;

 private:
  sigset_t _previous{};
  bool _blocked = false;
};
#endif

// Starts one of the library's own background threads.  Throws what
// std::thread throws (std::system_error when the process may not have more
// threads).
//
// The thread takes none of the signals sent to the process (POSIX): a new
// thread inherits its creator's mask, and one that blocks nothing can be
// picked to run the application's SIGTERM or SIGCHLD handler, or lose the
// signal to a thread that waits for it with sigwait().
template <typename Fn>
std::thread start_library_thread(Fn&& fn) {
#ifdef CYCLONE_TEST_SEAMS
  if (g_fail_thread_start_for_test.load() >= 0 &&
      g_fail_thread_start_for_test.fetch_sub(1) == 0) {
    throw std::system_error(
        std::make_error_code(std::errc::resource_unavailable_try_again));
  }
#endif
#ifndef _WIN32
  const SignalsBlocked blocked;
#endif
  return std::thread(std::forward<Fn>(fn));
}

}  // namespace cyclone
