// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "cyclone/key.hpp"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <intrin.h>  // __yield
#endif

// TSan annotations for seqlock synchronization on DirEntry fields.
// Defined as no-ops when ThreadSanitizer is not active.
#ifndef CYCLONE_TSAN_ANNOTATIONS_DEFINED
#define CYCLONE_TSAN_ANNOTATIONS_DEFINED
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#include <sanitizer/tsan_interface.h>
#define CYCLONE_TSAN_ACQUIRE(addr) __tsan_acquire(addr)
#define CYCLONE_TSAN_RELEASE(addr) __tsan_release(addr)
#define CYCLONE_TSAN_ENABLED 1
#else
#define CYCLONE_TSAN_ACQUIRE(addr)
#define CYCLONE_TSAN_RELEASE(addr)
#endif
#elif defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#define CYCLONE_TSAN_ACQUIRE(addr) __tsan_acquire(addr)
#define CYCLONE_TSAN_RELEASE(addr) __tsan_release(addr)
#define CYCLONE_TSAN_ENABLED 1
#else
#define CYCLONE_TSAN_ACQUIRE(addr)
#define CYCLONE_TSAN_RELEASE(addr)
#endif
#endif

namespace cyclone {

// Compact 10-byte directory entry matching ATS layout for proven efficiency.
// The 40-bit offset is a BYTE offset into the stripe (see
// `stripe->offset + dir_entry.offset()` in volume.cpp), so a stripe can
// address up to 1 TiB.
struct alignas(2) DirEntry {
  static constexpr size_t kSize = 10;

  uint16_t _w[5] = {0, 0, 0, 0, 0};

  [[nodiscard]] uint64_t offset() const;
  void set_offset(uint64_t offset);

  [[nodiscard]] uint8_t big() const;
  void set_big(uint8_t big);

  [[nodiscard]] uint8_t size() const;
  void set_size(uint8_t size);

  [[nodiscard]] uint16_t tag() const;
  void set_tag(uint16_t tag);

  [[nodiscard]] bool phase() const;
  void set_phase(bool phase);

  [[nodiscard]] bool head() const;
  void set_head(bool head);

  [[nodiscard]] bool pinned() const;
  void set_pinned(bool pinned);

  // The serial of the fill that wrote the document this entry publishes
  // (Document::fill_serial).  A read serves the document only when its own
  // fill_serial matches.  Was the ATS-style bucket-chain `next` word, which
  // nothing ever linked.
  [[nodiscard]] uint16_t fill_serial() const;
  void set_fill_serial(uint16_t serial);

  [[nodiscard]] bool is_empty() const;
  void clear();

  [[nodiscard]] uint64_t approx_size() const;
  void set_approx_size(uint64_t bytes);
};

static_assert(sizeof(DirEntry) == DirEntry::kSize,
              "DirEntry must be exactly 10 bytes");

#ifdef CYCLONE_TSAN_ENABLED
// ThreadSanitizer dynamic annotations (provided by the TSan runtime).
extern "C" void AnnotateIgnoreReadsBegin(const char *file, int line);
extern "C" void AnnotateIgnoreReadsEnd(const char *file, int line);
#endif

// A seqlock reader's copy of a directory entry.  The copy may race a
// writer's store to the same entry; the reader re-checks the bucket version
// after the copy and discards it (and retries) when the version moved, so a
// torn copy is never used.  ThreadSanitizer models the version handshake
// (CYCLONE_TSAN_ACQUIRE/RELEASE) but not "copy, then discard", so under TSan
// the copy runs inside an ignore range.  Without TSan this is a plain copy.
inline DirEntry seqlock_copy(const DirEntry &entry) {
#ifdef CYCLONE_TSAN_ENABLED
  AnnotateIgnoreReadsBegin(__FILE__, __LINE__);
  DirEntry copy = entry;
  AnnotateIgnoreReadsEnd(__FILE__, __LINE__);
  return copy;
#else
  return entry;
#endif
}

// Outcome of the position leg of admission (see Stripe::admit_position in
// volume.hpp).  kCurrent = an entry of the pass the snapshot is in, sitting
// behind the write cursor.  kRetained (wrap retention only) = an entry of
// the PREVIOUS pass whose bytes lie at or beyond the clean frontier, i.e.
// not yet handed to the forward fill.
enum class AdmitClass : uint8_t { kReject, kCurrent, kRetained };

// How insert() tells admissible entries from dead ones, supplied by the
// stripe that owns the directory (doc/design/wrap-retention.md section
// 4.7).  refresh() is called INSIDE the insert's seqlock bracket (and, for
// the mmap directory, under phase_lock): it reloads the stripe's exposure
// generation and write cursor there, because in multi-process mode an
// independently opened writer can wrap or advance between the caller's
// election and the insert.
class InsertAdmission {
 public:
  virtual ~InsertAdmission() = default;
  virtual void refresh() = 0;
  [[nodiscard]] virtual AdmitClass classify(uint64_t relative_offset,
                                            bool phase) const = 0;
};

// Victim choice for an insert under an InsertAdmission (section 4.7):
//   1. the verified same-key entry, whatever its class (in place);
//   2. an empty slot;
//   3. an inadmissible slot (runway, previous pass behind the frontier,
//      current phase at or ahead of the cursor);
//   4. a tag collider (reported via *collision_evicted);
//   5. the oldest admissible entry: the retained one nearest the frontier
//      (lowest offset) if any, else the lowest-offset current one
//      (reported via *bucket_full_evicted).
// Returns the slot index and whether the slot held an entry (no count
// change) -- or -1 when the bucket is empty of candidates (impossible for a
// 4-slot bucket).  Shared by Directory and MmapDirectory.
struct InsertChoice {
  int slot = -1;
  bool replaces = false;  // slot held an entry: the count does not change
  bool verified = false;  // slot is the verified same-key entry
};
//
// Before 2, an entry with this tag already AT `new_offset` (the offset the
// caller just wrote) is taken over: its bytes are the ones the new document
// replaced, so it is dead, and leaving it beside the new entry would give
// the bucket two same-tag entries at one offset -- which a precise
// remove_at(tag, offset) cannot tell apart.  0 = no such check.
[[nodiscard]] InsertChoice choose_insert_slot(
    const DirEntry *bucket, size_t slots, uint16_t tag,
    uint64_t verified_offset, uint64_t match_any_tag,
    const InsertAdmission &adm, bool *collision_evicted,
    bool *bucket_full_evicted, uint64_t new_offset = 0);

// What a publishing writer saw when it resolved the key it is about to
// publish: the offset of every same-tag entry its directory probe handed it
// -- the key's own entries and any colliding foreign key's -- as admitted
// against the writer's snapshot.
//
// WHY A WRITER HANDS THIS OVER.  An alternate write resolves the key's chain
// first and publishes later, after its data is written; the stripe mutex it
// holds in between is per PROCESS.  Another process can publish or remove
// the same key in that window.  A publish made against the old state would
// then land beside the key's real entry (the entry it meant to update in
// place is gone), giving the key two heads -- and the next write of the key
// elects one and clears the other, silently dropping every alternate only
// the cleared chain held.  A plain write has the same window between its
// election of the entry to update in place and its insert, and without the
// check leaves two live entries for the key, the later write shadowed by the
// earlier one.  The insert therefore publishes only when the bucket still
// holds what the writer saw; see publish_view_is_current.
struct PublishView {
  std::span<const uint64_t> seen_offsets;
};

// True iff the bucket's entries for `tag` are still what `view` describes:
//   * the entry the writer verified (verified_offset, unless it is one of
//     the two sentinels) is still there; and
//   * no admitted same-tag entry has appeared that the writer's probe did
//     not see.  An entry at `new_offset` (the offset just written) is the
//     dead entry choose_insert_slot takes over, not a new one; an entry the
//     admission rejects resolves nothing and is ignored.
// A same-tag entry that DISAPPEARED (other than the verified one) is not a
// change that matters: nothing can resolve through it any more.
//
// Evaluated inside the same bracket as the insert, on memory only.  A false
// answer can be spurious -- a colliding foreign key published in the window
// looks the same as this key -- and costs the writer one more attempt, never
// correctness.  Shared by Directory and MmapDirectory.
[[nodiscard]] bool publish_view_is_current(
    const DirEntry *bucket, size_t slots, uint16_t tag,
    uint64_t verified_offset, uint64_t match_any_tag,
    uint64_t no_verified_entry, const InsertAdmission &adm,
    const PublishView &view, uint64_t new_offset);

// Waiting primitives shared by the seqlock readers (SeqlockReadWait) and the
// cross-process CAS locks of MmapDirectory (LockHolderWait).
namespace wait_detail {

// One CPU spin hint.
inline void cpu_pause() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
  _mm_pause();
#elif defined(__x86_64__)
  __builtin_ia32_pause();
#elif defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
  __yield();  // MSVC has no GNU inline assembly
#elif defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile("yield" ::: "memory");
#endif
}

// Sleep for about `d`.  std::this_thread::sleep_for on POSIX.  On Windows
// the default timer resolution is 15.6 ms, so sleep_for(10us) would sleep
// ~15.6 ms -- past every wait budget in this file.  There the sleep goes
// through a per-thread high-resolution waitable timer
// (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803+), which does not
// raise the process-global timer resolution the way timeBeginPeriod does;
// only where that timer cannot be created does it fall back to sleep_for.
// Out of line (directory.cpp): only waits that already missed their fast
// path get here.
void sleep_for(std::chrono::nanoseconds d);

// Exponential sleeping backoff toward a deadline: each sleep() sleeps the
// current step, never past the deadline, then doubles the step up to Max.
template <int64_t FirstUs, int64_t MaxUs>
class SleepBackoff {
 public:
  static constexpr std::chrono::microseconds kFirst{FirstUs};
  static constexpr std::chrono::microseconds kMax{MaxUs};

  void sleep(std::chrono::steady_clock::time_point now,
             std::chrono::steady_clock::time_point deadline) {
    const std::chrono::steady_clock::duration left = deadline - now;
    wait_detail::sleep_for(left < _step ? left : _step);
    if (_step < kMax) {
      _step *= 2;
    }
  }
  void reset() { _step = kFirst; }

 private:
  std::chrono::microseconds _step = kFirst;
};

}  // namespace wait_detail

// How long a lock-free directory reader waits out a writer (issue #21).
//
// A seqlock reader retries while its bucket is odd (a writer is mid-update)
// or its scan was torn (the version moved under it).  A fixed retry count
// alone is not enough: a writer descheduled INSIDE its odd window holds the
// bucket for a scheduling quantum, every retry lands in that window, and a
// reader that then gave up would report a key that is present as absent.
//
// So the wait has two phases:
//   1. Fast: kFastAttempts retries exactly as before, with no clock read
//      until an attempt has actually spun and yielded, so an uncontended or
//      briefly contended probe costs what it always did.  An attempt that
//      finds the bucket odd spins up to kSpinsPerAttempt pauses for it to
//      turn even, then yields.
//   2. Timed: past them the writer is presumed descheduled.  Spinning or
//      sched_yield cannot help a writer waiting on ANOTHER CPU's runqueue,
//      and would burn this thread's CPU (on an event-loop thread, every
//      connection's latency).  So the reader SLEEPS between attempts, with
//      exponential backoff from kFirstSleep to kMaxSleep, and makes one
//      version check per attempt, until kBudget of steady-clock time has
//      passed.
// The fast phase is itself bounded by wall time (kFastPhaseCap): a yield is
// the one step with no bound of its own -- under CPU oversubscription it
// costs a scheduling quantum (1-4 ms), so 100 clock-free attempts could
// park a reader for hundreds of milliseconds BEFORE the budget even
// started.  Past the cap the reader escalates to the sleeping phase, which
// is the designed response to a merely descheduled writer anyway.  The
// clock is read only after a spin AND a yield have both failed, so the
// uncontended probe still never pays for it.
// Only when the budget is spent does the probe give up, and it reports that
// as "unknown" (probe_each returns false, which the Volume turns into
// CacheError::Busy) -- never as a miss.
//
// kBudget is kept small on purpose: a false miss costs a refetch, while a
// reader parked on the bucket stalls its caller -- and PageSpeed's nginx
// module reads inline on its event loop -- so it is capped at 5 ms.  In the
// #21 reproduction (readers and writers on a shared key set, mmap
// directory, 12 CPU hogs on 10 cores, macOS) a descheduled writer held its
// bucket for up to ~4-5 ms; 2 ms still let some reads run out, 5 ms turned
// all but one in 240 s of runs into a successful read (see the PR for #21).
// A writer is never legitimately odd for longer than a few hundred
// nanoseconds of its own work, so the budget is only spent while a writer
// waits to be scheduled again, or on a bucket whose holder is stuck (a
// process that died mid-update); the next write to the bucket by its owner
// releases that one (Volume::writer_probe), and so does a reader that keeps
// finding the same holder there for the writers' bucket budget, 250 ms
// (MmapDirectory::reader_recover_stuck_bucket).
#if defined(_MSC_VER)
#define CYCLONE_SEQLOCK_COLD __declspec(noinline)
#else
#define CYCLONE_SEQLOCK_COLD __attribute__((noinline, cold))
#endif
class SeqlockReadWait {
 public:
  static constexpr size_t kFastAttempts = 100;
  static constexpr size_t kSpinsPerAttempt = 1000;
  static constexpr std::chrono::microseconds kBudget{5000};
  // Wall-clock bound of the clock-free fast phase (see the class comment):
  // far above any live writer's odd window (sub-microsecond), far below the
  // budget it would otherwise delay.
  static constexpr std::chrono::microseconds kFastPhaseCap{500};
  static constexpr std::chrono::microseconds kFirstSleep{10};
  static constexpr std::chrono::microseconds kMaxSleep{1000};

  // The bucket version to start an attempt from, via `load` (an acquire
  // load of the bucket's version).  An odd result means a writer is still
  // active: the caller skips the scan and retries.  In the fast phase an
  // odd version is waited on by spinning, then the CPU is yielded; in the
  // timed phase retry() already slept, so this is a single load.
  //
  // Only the first load is inline: the wait is out of line so the
  // uncontended probe stays as small as it was before the wait existed.
  template <typename LoadVersion>
  uint32_t even_version(LoadVersion &&load) {
    const uint32_t version = load();
    if ((version & 1) == 0) [[likely]] {
      return version;
    }
    return wait_for_even(version, load);
  }

  // Call after a failed attempt.  True: try again.  False: the budget is
  // spent and the probe must report Busy.  Only the clock-free fast-phase
  // count is inline.
  bool retry() {
    if (_attempts < kFastAttempts) [[likely]] {
      ++_attempts;
      return true;
    }
    return timed_retry();
  }

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY (see Volume::ReaderSeam).  Nonzero overrides
  // kBudget, in microseconds, so a test can spend the budget quickly or make
  // it effectively unbounded.  The counter records each probe that entered
  // the timed phase, i.e. got past the point the old fixed retry count gave
  // up at.
  static inline std::atomic<uint64_t> s_budget_us_for_test{0};
  static inline std::atomic<uint64_t> s_timed_waits_for_test{0};
#endif

 private:
  template <typename LoadVersion>
  CYCLONE_SEQLOCK_COLD uint32_t wait_for_even(uint32_t version,
                                              LoadVersion &load) {
    if (_attempts > kFastAttempts) {
      return version;  // Timed phase: retry() already slept
    }
    for (size_t spin = 0; spin < kSpinsPerAttempt; ++spin) {
      cpu_pause();
      version = load();
      if ((version & 1) == 0) {
        return version;
      }
    }
    std::this_thread::yield();
    if (fast_phase_past_cap()) {
      // A yield has no bound of its own (a scheduling quantum under
      // oversubscription): past the cap, leave the clock-free fast phase;
      // the next retry() arms the timed phase's deadline.  The current
      // attempt still completes normally -- an even version it observes is
      // as valid as any other.
      _attempts = kFastAttempts;
    }
    return version;
  }

  // True once kFastPhaseCap of wall time has passed since this wait's first
  // completed spin+yield.  Out of line with wait_for_even: it runs only on
  // the genuinely contended path, never on the inline uncontended one.
  CYCLONE_SEQLOCK_COLD bool fast_phase_past_cap() {
    const auto now = std::chrono::steady_clock::now();
    if (!_fast_started) {
      _fast_started = true;
      _fast_start = now;
      return false;
    }
    return now - _fast_start > kFastPhaseCap;
  }

  CYCLONE_SEQLOCK_COLD bool timed_retry() {
    const auto now = std::chrono::steady_clock::now();
    if (_attempts == kFastAttempts) {
      // Entering the timed phase: the old code gave up here.
      ++_attempts;
      _deadline = now + budget();
#ifdef CYCLONE_TEST_SEAMS
      s_timed_waits_for_test.fetch_add(1, std::memory_order_relaxed);
#endif
    } else if (now >= _deadline) {
      return false;
    }
    // Sleep, never past the deadline (one more attempt follows it).  Timer
    // slack can overshoot a short sleep, which only lengthens this wait;
    // wait_detail::sleep_for keeps that slack small on Windows too.
    _backoff.sleep(now, _deadline);
    return true;
  }

  static std::chrono::steady_clock::duration budget() {
#ifdef CYCLONE_TEST_SEAMS
    const uint64_t us = s_budget_us_for_test.load(std::memory_order_relaxed);
    if (us != 0) {
      return std::chrono::microseconds(us);
    }
#endif
    return kBudget;
  }

  static void cpu_pause() { wait_detail::cpu_pause(); }

  size_t _attempts = 0;
  bool _fast_started = false;
  std::chrono::steady_clock::time_point _fast_start{};
  std::chrono::steady_clock::time_point _deadline{};
  wait_detail::SleepBackoff<kFirstSleep.count(), kMaxSleep.count()> _backoff;
};

// How a writer waits on a cross-process lock that another writer holds
// (issue #27): the mmap directory's phase lock and per-bucket writer
// seqlock, and, between liveness probes, its write lock.
//
// The waiter sees the holder only as a value in shared memory that changes
// with every acquisition: an odd bucket version, or a lock token plus the
// lock's acquisition generation.  Such a lock used to be taken over after a
// fixed spin COUNT -- about 33 us for the phase lock on Apple M -- far below
// a scheduler quantum, so a holder that was merely descheduled was
// routinely treated as dead.  This bounds the wait by TIME instead, per
// holder:
//   1. Spin for kSpinFor, re-attempting between pause hints (the clock is
//      read once every kPollsPerClockRead polls).  A running holder's
//      critical section is well under a microsecond to a few microseconds.
//   2. Then sleep with exponential backoff (10 us doubling to 1 ms), never
//      past the deadline, and after each wake spin again for kWakeSpinFor,
//      so a lock a running peer frees within microseconds is caught rather
//      than sampled once per sleep.  Sleeping, not spinning: a descheduled
//      holder waits on a runqueue this thread's spinning cannot help, and
//      the waiter's CPU belongs to other work.
//   3. Once the SAME holder has held the lock for the whole budget, poll
//      continuously for kConfirmFor (a holder change or a free lock, which
//      the caller reports with restart(), still restarts everything).  Only
//      then does wait() report kExpired; the caller may recover the lock
//      from exactly that holder value (a CAS), or, for the write lock, first
//      consult its liveness proof.  A dead holder pays the confirmation
//      once.
// A different holder value, or a lock seen free, restarts all phases: the
// budget measures how long ONE holder has held the lock, not how long this
// waiter has been queued, so a waiter that sat through several short
// holders never presumes the latest one stuck.
//
// A capped wait (issue #27 review) also bounds how long the waiter queues
// behind holders that keep CHANGING: once the holders it has seen come and
// go add up to `cap`, wait() reports kGiveUp at the next change and the
// caller abandons its operation as Busy -- it never takes the lock over on
// the cap.  Time spent on the current holder does not count until that
// holder goes, so a stuck holder is still governed by the per-holder budget
// alone and a dead one is still recovered: the longest a capped wait lasts
// is about cap + budget + kConfirmFor.  The locks are not fair (a peer that
// re-acquires within nanoseconds wins against a sleeping waiter), and the
// cap is what keeps such a peer from stalling a writer indefinitely.
class LockHolderWait {
 public:
  enum class Step : uint8_t {
    kSpun,     // polled once more; attempt again
    kSlept,    // slept (and is now in a short spin window); attempt again
    kExpired,  // this holder has held the lock for the whole budget
    kGiveUp,   // capped: changing holders kept the lock for the whole cap
  };
  static constexpr std::chrono::microseconds kSpinFor{20};
  static constexpr std::chrono::microseconds kWakeSpinFor{5};
  static constexpr std::chrono::microseconds kConfirmFor{2000};
  static constexpr uint32_t kPollsPerClockRead = 64;

  // `cap` zero = uncapped (the caller cannot abandon its operation).
  explicit LockHolderWait(std::chrono::steady_clock::duration budget,
                          std::chrono::steady_clock::duration cap =
                              std::chrono::steady_clock::duration::zero())
      : _budget(budget), _cap(cap) {}

  // Call after an attempt found the lock held by `holder`.
  Step wait(uint64_t holder) {
    if (_started && holder == _holder) [[likely]] {
      if (++_polls % kPollsPerClockRead != 0) {
        wait_detail::cpu_pause();
        return Step::kSpun;
      }
      return timed_wait();
    }
    return new_holder(holder);
  }

  // The lock was seen free (the caller then lost the race for it): whoever
  // holds it next is a new holder.
  void restart() {
    if (_started) {
      _changed += std::chrono::steady_clock::now() - _first_seen;
    }
    _started = false;
  }

  // How long the current holder has been observed holding the lock.
  [[nodiscard]] std::chrono::steady_clock::duration held() const {
    return _started ? std::chrono::steady_clock::now() - _first_seen
                    : std::chrono::steady_clock::duration::zero();
  }

  // Sleeps taken so far, across holders (telemetry).
  [[nodiscard]] uint32_t sleeps() const { return _sleeps; }

 private:
  CYCLONE_SEQLOCK_COLD Step new_holder(uint64_t holder) {
    const auto now = std::chrono::steady_clock::now();
    if (_started) {
      _changed += now - _first_seen;  // The previous holder went away
    }
    if (_cap != std::chrono::steady_clock::duration::zero() &&
        _changed >= _cap) {
      _started = false;
      return Step::kGiveUp;
    }
    _started = true;
    _confirming = false;
    _holder = holder;
    _polls = 0;
    _first_seen = now;
    _deadline = now + _budget;
    _spin_until = now + kSpinFor;
    _backoff.reset();
    wait_detail::cpu_pause();
    return Step::kSpun;
  }

  CYCLONE_SEQLOCK_COLD Step timed_wait() {
    const auto now = std::chrono::steady_clock::now();
    if (now < _spin_until) {
      wait_detail::cpu_pause();
      return Step::kSpun;
    }
    if (now >= _deadline) {
      if (!_confirming) {
        // Budget spent: confirm by polling without a break.
        _confirming = true;
        _spin_until = now + kConfirmFor;
        wait_detail::cpu_pause();
        return Step::kSpun;
      }
      return Step::kExpired;
    }
    _backoff.sleep(now, _deadline);
    ++_sleeps;
    _spin_until = std::chrono::steady_clock::now() + kWakeSpinFor;
    return Step::kSlept;
  }

  std::chrono::steady_clock::duration _budget;
  std::chrono::steady_clock::duration _cap;
  std::chrono::steady_clock::duration _changed{};  // on holders that went
  bool _started = false;
  bool _confirming = false;
  uint64_t _holder = 0;
  uint32_t _polls = 0;
  uint32_t _sleeps = 0;
  std::chrono::steady_clock::time_point _first_seen{};
  std::chrono::steady_clock::time_point _deadline{};
  std::chrono::steady_clock::time_point _spin_until{};
  wait_detail::SleepBackoff<10, 1000> _backoff;
};

// In-memory (single-process) directory.
//
// Reader synchronization is a per-bucket SEQLOCK, mirroring MmapDirectory:
// readers never write shared state (a shared_mutex reader count is an atomic
// RMW on one shared cache line, which bounces across cores and serializes
// concurrent readers), they only LOAD the bucket's version counter and retry
// on a torn read.  Odd version = writer active.
//
// Writer mutual exclusion is NOT provided here: every mutator (insert /
// remove / remove_at / toggle_phase) is already serialized externally by the
// owning stripe's exclusive mutex (see Volume's commit/remove paths), so
// begin/end_bucket_write only publish the odd/even version transitions for
// readers — they do not lock against other writers.  clear() and
// deserialize() additionally require full quiescence (startup/reset only),
// as before.
class Directory {
 public:
  static constexpr size_t kEntriesPerBucket = 4;
  static constexpr size_t kMaxChainDepth =
      64;  // Limit chain traversal to prevent infinite loops
  // Seqlock read pacing (spins, retries, how long) is SeqlockReadWait's
  // call, shared with MmapDirectory.

  // Sentinels for insert()'s verified_offset parameter.  A DirEntry holds no
  // key material — only a 12-bit tag — so a same-tag entry in the bucket may
  // belong to a DIFFERENT key colliding on (bucket, tag).  Callers that can
  // read the stored documents (Volume) verify the full key first and pass
  // the verified entry's offset; only that entry may be updated in place.
  // Real offsets are 40-bit, so the top of the uint64_t range is free.
  //
  // kMatchAnyTag: legacy trust-the-tag behavior — any same-tag current-phase
  //   entry is updated in place.  Collision-destructive; only safe when the
  //   caller cannot collide (single-key tests).
  // kNoVerifiedEntry: no existing entry holds the inserted key — every
  //   same-tag entry is a colliding foreign key and must be preserved (or,
  //   when the bucket is completely full, evicted and reported via
  //   collision_evicted).
  static constexpr uint64_t kMatchAnyTag = UINT64_MAX;
  static constexpr uint64_t kNoVerifiedEntry = UINT64_MAX - 1;

  explicit Directory(size_t num_buckets);

  void clear();

  // First current-phase entry with this key's tag.  Test-only (no
  // production callers): a bucket a writer held past the wait budget reads
  // as nullopt here, where probe_each reports it.
  [[nodiscard]] std::optional<DirEntry> probe(const CacheKey &key) const;

  // Get all entries matching this key's tag in the bucket (for collision
  // handling).  Test-only, like probe().
  [[nodiscard]] std::vector<DirEntry> probe_all(const CacheKey &key) const;

  // Iterate over all matching entries without allocation (returns false to
  // stop).  Seqlock read: each matching entry is validated against the
  // bucket version before the callback runs, so the callback only ever sees
  // an entry that was consistent at validation time.  As in
  // MmapDirectory::probe_each, a version change after a callback already ran
  // retries the scan — callbacks must tolerate being invoked again for the
  // same entry (the Volume read paths do: candidate probing is idempotent).
  //
  // Returns true when the scan completed against a consistent bucket (or the
  // callback stopped it), false when a writer held the bucket for the whole
  // SeqlockReadWait budget: the bucket's contents are then UNKNOWN, and a
  // caller that found nothing must not report a miss (issue #21).
  template <typename Callback>
  bool probe_each(const CacheKey &key, Callback &&callback) const {
    return probe_each_impl<true>(key, std::forward<Callback>(callback));
  }

  // As probe_each, but yields tag matches of BOTH phases: the caller
  // classifies each entry against its own stripe snapshot (see
  // Stripe::probe_each / admit_position in volume.hpp).  A reader must never
  // mix the directory's own phase load into that decision -- the phase is
  // derived from the pass count in the snapshot instead.
  template <typename Callback>
  bool probe_each_all_phases(const CacheKey &key, Callback &&callback) const {
    return probe_each_impl<false>(key, std::forward<Callback>(callback));
  }

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY.  Publish / clear "writer active" on this key's
  // bucket, so a test can park a writer inside its odd window.  The caller
  // provides the writer serialization (holds the stripe mutex), exactly as
  // every production mutator does.
  void begin_bucket_write_for_test(const CacheKey &key) {
    begin_bucket_write(key.bucket_hash() % _num_buckets);
  }
  void end_bucket_write_for_test(const CacheKey &key) {
    end_bucket_write(key.bucket_hash() % _num_buckets);
  }
#endif

 private:
  template <bool kFilterPhase, typename Callback>
  bool probe_each_impl(const CacheKey &key, Callback &&callback) const {
    uint32_t bucket_idx = key.bucket_hash() % _num_buckets;
    uint16_t target_tag = key.tag();

    // Every failed attempt, including each `continue` below, goes through
    // wait.retry() in the loop condition.
    SeqlockReadWait wait;
    do {
      // Capture the phase INSIDE the retry loop: a retry triggered by a
      // concurrent toggle_phase() must rescan with the new phase, or
      // entries stamped after the flip would be invisibly skipped
      // (spurious miss).
      bool cur_phase = current_phase();

      // Wait for an even version before starting the scan.  An odd version
      // means a writer is currently mutating the bucket — waiting here
      // avoids wasting a full retry attempt on a guaranteed-inconsistent
      // read.
      const uint32_t version_before =
          wait.even_version([&] { return load_version(bucket_idx); });
      if ((version_before & 1) != 0) {
        continue;  // Writer still active: retry (wait.retry() paces it)
      }

      // Memory barrier to ensure we read entries after version
      std::atomic_thread_fence(std::memory_order_acquire);
      CYCLONE_TSAN_ACQUIRE(const_cast<uint32_t *>(&_versions[bucket_idx]));

      const DirEntry *bucket = &_entries[bucket_idx * kEntriesPerBucket];
      bool should_stop = false;

      for (size_t i = 0; i < kEntriesPerBucket && !should_stop; ++i) {
        const DirEntry entry = seqlock_copy(bucket[i]);

        if (entry.is_empty()) {
          continue;
        }
        // Skip stale entries from a previous GC phase
        if (kFilterPhase && entry.phase() != cur_phase) {
          continue;
        }
        if (entry.tag() == target_tag) {
          // Memory barrier before reading version again
          std::atomic_thread_fence(std::memory_order_acquire);

          uint32_t version_after = load_version(bucket_idx);
          if (version_before != version_after) {
            // Version changed during read - retry
            break;
          }

          if (!callback(entry)) {
            should_stop = true;
          }
        }
      }

      if (should_stop) {
        return true;
      }

      // Check version one more time
      std::atomic_thread_fence(std::memory_order_acquire);
      uint32_t version_after = load_version(bucket_idx);
      if (version_before == version_after) {
        return true;  // Consistent read achieved
      }
      // Version changed - retry
    } while (wait.retry());
    return false;  // A writer held the bucket past the budget: unknown
  }

 public:
  // Insert or update an entry.  verified_offset selects which same-tag
  // entry (if any) may be updated in place — see the sentinels above.  When
  // the bucket is full and a colliding foreign entry must be evicted to
  // land the write, *collision_evicted is set to true.  When the bucket is
  // full and nothing collides, the entry nearest the wrap cursor is evicted
  // instead and *bucket_full_evicted is set to true.
  //
  // With `admission` (the Volume always passes one): the victim order of
  // choose_insert_slot, the verified entry is updated in place whatever its
  // phase, and every OTHER entry with this key's tag at an offset listed in
  // `clear_offsets` is cleared in the same seqlock bracket (the uniqueness
  // rule: one resolvable entry per key; the caller verified those offsets
  // hold a stale or duplicate copy of this key).  Without it: the legacy
  // current-phase-only behaviour described above.  The published entry
  // carries `fill_serial` (see DirEntry::fill_serial), in place or new.
  bool insert(const CacheKey &key, uint64_t offset, uint64_t size,
              uint64_t verified_offset = kMatchAnyTag,
              bool *collision_evicted = nullptr,
              bool *bucket_full_evicted = nullptr,
              InsertAdmission *admission = nullptr,
              std::span<const uint64_t> clear_offsets = {},
              const PublishView *view = nullptr, bool *stale = nullptr,
              uint16_t fill_serial = 0);

  // WARNING: matches on the 12-bit tag only (a DirEntry holds no key
  // material), so a colliding foreign key's entry can be removed.
  // Collision-safe removal must verify the stored first_key and use
  // remove_at() — see Volume::remove_sync.  No production call sites.
  bool remove(const CacheKey &key);

  // Remove entry matching both tag and offset (precise removal for collision
  // safety)
  bool remove_at(const CacheKey &key, uint64_t target_offset);

  [[nodiscard]] size_t count() const {
    return _count.load(std::memory_order_relaxed);
  }
  [[nodiscard]] size_t capacity() const { return _entries.size(); }
  [[nodiscard]] size_t bucket_count() const { return _num_buckets; }

  // The phase new entries are stamped with.  Readers never use it: they
  // derive the phase from the pass in their stripe snapshot (see
  // Volume::snapshot); only insert() and the legacy probe paths load it.
  [[nodiscard]] bool current_phase() const {
    return _current_phase.load(std::memory_order_seq_cst);
  }
  void toggle_phase();
  // Store the phase outright (seq_cst).  The wrap derives it from the pass
  // (phase = pass & 1) instead of toggling; mutators are externally
  // serialized (class comment), like toggle_phase.
  void set_current_phase(bool phase) {
    _current_phase.store(phase, std::memory_order_seq_cst);
  }

  [[nodiscard]] std::span<const std::byte> serialize() const;
  void deserialize(std::span<const std::byte> data);

  // Seqlock version of `key`'s bucket (acquire load; odd = a writer is inside
  // its bracket).  It moves at every publish into the bucket, which is what
  // the read path's RAM-cache put re-checks it for: a sample taken before the
  // probe that no longer matches at put time means a same-key commit landed
  // during the read (Volume::read_alternate_sync).  MmapDirectory offers the
  // same accessor for the shared directory.
  [[nodiscard]] uint32_t bucket_version(const CacheKey &key) const {
    if (_num_buckets == 0) {
      return 0;
    }
    return load_version(key.bucket_hash() % _num_buckets);
  }

 private:
  [[nodiscard]] uint32_t load_version(size_t bucket_idx) const {
    return std::atomic_ref<uint32_t>(
               const_cast<uint32_t &>(_versions[bucket_idx]))
        .load(std::memory_order_acquire);
  }

  // Publish "writer active" (even → odd).  Caller must hold the external
  // writer serialization (stripe exclusive mutex); see the class comment.
  void begin_bucket_write(size_t bucket_idx);
  // Publish "writer done" (odd → even) after all entry mutations.
  void end_bucket_write(size_t bucket_idx);

  size_t _num_buckets;
  std::vector<DirEntry> _entries;
  // One seqlock version per bucket, accessed via std::atomic_ref (odd =
  // writer active).  Sized in the constructor and never resized.
  std::vector<uint32_t> _versions;
  std::atomic<size_t> _count{0};
  std::atomic<bool> _current_phase{false};
};

}  // namespace cyclone
