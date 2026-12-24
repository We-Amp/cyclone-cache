// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <cstddef>
#include <cstring>
#include <span>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef CYCLONE_TEST_SEAMS
#include <atomic>
#endif

namespace cyclone {

// Filling a slot through the mapped volume (Windows; POSIX fills with
// pwrite).  Overwriting a page that is not in memory first reads it from
// disk.  When that read fails there is no error to return: Windows raises
// EXCEPTION_IN_PAGE_ERROR at the instruction that touched the page, which ends
// the process if nobody handles it.
//
// This covers the fill only.  A failed read of a mapped document or of a
// mapped directory page still ends the process, as SIGBUS does on POSIX.

// Runs fn(arg).  False when a mapped page it touched could not be read; every
// other exception passes through.  `fn` must own nothing that needs cleaning
// up: it is left where it stopped.  Only the MSVC and clang-cl compilers have
// the construct this needs; elsewhere it is a plain call.
inline bool run_guarding_page_errors(void (*fn)(void*), void* arg) {
#ifdef _MSC_VER
  __try {
    fn(arg);
  } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
#else
  fn(arg);
#endif
  return true;
}

// `head`, then `tail`, then `zeros` zero bytes, written from `to` on.
struct MappedFill {
  std::byte* to = nullptr;
  std::span<const std::byte> head;
  std::span<const std::byte> tail;
  size_t zeros = 0;
};

#if defined(CYCLONE_TEST_SEAMS) && defined(_MSC_VER)
// TEST-SEAM BUILDS ONLY.  While set, a fill fails after its head as if the
// next page could not be read.
inline std::atomic<bool> g_mapped_fill_fault_for_test{false};
#endif

// Not inlined: clang-cl guards the calls in a __try block, not the
// instructions in it.
#ifdef _MSC_VER
__declspec(noinline)
#endif
inline void
copy_mapped_fill(void* arg) {
  const auto& fill = *static_cast<const MappedFill*>(arg);
  if (!fill.head.empty()) {
    std::memcpy(fill.to, fill.head.data(), fill.head.size());
  }
#if defined(CYCLONE_TEST_SEAMS) && defined(_MSC_VER)
  if (g_mapped_fill_fault_for_test.load()) {
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 0, nullptr);
  }
#endif
  if (!fill.tail.empty()) {
    std::memcpy(fill.to + fill.head.size(), fill.tail.data(), fill.tail.size());
  }
  if (fill.zeros != 0) {
    std::memset(fill.to + fill.head.size() + fill.tail.size(), 0, fill.zeros);
  }
}

// False when a page under the fill could not be read; part of it may have
// been written then.
inline bool fill_mapped(MappedFill fill) {
  return run_guarding_page_errors(&copy_mapped_fill, &fill);
}

}  // namespace cyclone
