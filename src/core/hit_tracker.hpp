// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "cyclone/alternate.hpp"
#include "cyclone/key.hpp"
#include "thread_shard.hpp"

namespace cyclone {

// Key for tracking hits per-alternate (per-alternate tracking)
struct HitTrackingKey {
  CacheKey key;
  AlternateId alternate_id = AlternateId::Original;

  bool operator==(const HitTrackingKey& other) const {
    return key == other.key && alternate_id == other.alternate_id;
  }
};

}  // namespace cyclone

// Hash specialization for HitTrackingKey
template <>
struct std::hash<cyclone::HitTrackingKey> {
  size_t operator()(const cyclone::HitTrackingKey& k) const noexcept {
    // Combine key hash with alternate_id
    size_t h1 = std::hash<cyclone::CacheKey>{}(k.key);
    size_t h2 = std::hash<uint8_t>{}(static_cast<uint8_t>(k.alternate_id));
    return h1 ^ (h2 << 1);
  }
};

namespace cyclone {

// Record of pending hits for a single alternate
struct HitRecord {
  uint32_t delta = 0;          // Hits accumulated since last flush
  int64_t last_access_ms = 0;  // Most recent access timestamp (ms since epoch)
};

// Callback for flushing hit records to persistent storage
// Now receives full CacheKey and AlternateId for document lookup
// Parameters: key, alternate_id, hit_delta, last_access_ms
// Returns: true if flush succeeded
using HitFlushCallback =
    std::function<bool(const CacheKey& key, AlternateId alternate_id,
                       uint32_t hit_delta, int64_t last_access_ms)>;

// Callback invoked once at the end of flush_now() after all per-key callbacks
// complete (only when at least one key was flushed successfully).  Cache uses
// it for the opt-in per-cycle fsync (CacheConfig::fsync_after_hit_flush);
// peers do not need it to see hit counts, which are stored through the shared
// mapping.
using HitFlushBatchDoneCallback = std::function<void()>;

// Configuration for the hit tracker
struct HitTrackerConfig {
  std::chrono::milliseconds flush_interval{
      1000};                           // How often to flush (default 1s)
  uint32_t flush_threshold{10000};     // Flush key if hits exceed this
  bool enable_background_flush{true};  // Enable background flush thread
  size_t max_pending_entries{100000};  // Max entries before forced flush
  // Longest the flush thread waits while nothing is pending.  An idle
  // tracker does no sweep and takes no lock: the thread blocks until a hit
  // makes the set non-empty, an over-limit hand-off, stop(), or this
  // timeout, whichever comes first.  Only a safety net: the first pending
  // hit wakes the thread directly, so this bounds nothing a caller sees.
  std::chrono::milliseconds max_idle_wait{60000};
};

// In-memory hit tracker with periodic flush to disk.
// Accumulates hit counts in memory and periodically flushes them to persistent
// storage to minimize write amplification while still maintaining hit
// statistics. Tracks hits per-alternate.
class HitTracker {
 public:
  using Config = HitTrackerConfig;

  explicit HitTracker(const Config& config = Config{});
  ~HitTracker();

  HitTracker(const HitTracker&) = delete;
  HitTracker& operator=(const HitTracker&) = delete;

  // Start the background flush thread (if enabled in config)
  void start(HitFlushCallback callback);

  // Register a callback invoked once after each flush_now() cycle completes.
  // Typically used to batch a single fsync per cycle.
  void set_batch_done_callback(HitFlushBatchDoneCallback callback);

  // Stop the background flush thread and perform final flush
  void stop();

  // Record a cache hit for the given key and alternate.
  //
  // Bounded work on the reading thread, in order: the stripe-lock bracket
  // above; past max_pending_entries a hand-off (flush_soon) -- never a
  // synchronous full flush; past twice that, the hit is dropped and counted
  // (dropped_overflow_hits) so the pending set stays memory-bounded.
  void record_hit(const CacheKey& key,
                  AlternateId alternate_id = AlternateId::Original);

  // Get pending hit count for a key/alternate (for testing/debugging)
  uint32_t pending_hits(const CacheKey& key,
                        AlternateId alternate_id = AlternateId::Original) const;

  // Force an immediate flush of all pending hits
  void flush_now();

  // Flush hits for a specific key/alternate (e.g., before eviction)
  void flush_key(const CacheKey& key,
                 AlternateId alternate_id = AlternateId::Original);

  // Flush all alternates for a specific key
  void flush_all_alternates(const CacheKey& key);

  // Get number of entries with pending hits
  size_t pending_count() const;

  // Hits dropped without recording because the pending set was at its hard
  // bound (twice max_pending_entries) and no flush could drain it fast
  // enough.  Hit statistics are best-effort; this counts the sacrifice
  // that keeps the reader's memory bounded.
  uint64_t dropped_overflow_hits() const {
    return _overflow_drops.load(std::memory_order_relaxed);
  }

  // Get total pending hits across all entries
  uint64_t total_pending_hits() const;

  // Number of hit deltas the flush callback reported as not stored.
  uint64_t flush_failures() const {
    return _flush_failures.load(std::memory_order_relaxed);
  }

  const Config& config() const { return _config; }

  // Number of times the background flush thread has woken from a wait
  // (test and diagnostics hook: an idle tracker should wake at most once
  // per max_idle_wait).
  uint64_t wakeups() const { return _wakeups.load(std::memory_order_relaxed); }

  // Stripe geometry, exposed so a test can pick one key per stripe.
  static constexpr size_t stripe_count() noexcept { return kNumStripes; }
  static size_t stripe_of(const CacheKey& key) { return stripe_index(key); }

 private:
  void flush_thread_func();

  // Twice the configured bound: the hard cap of the pending set.  Past it,
  // and only once that has held for longer than the grace window below
  // without a sweep draining it, record_hit drops further hits (counted in
  // _overflow_drops) instead of recording them.
  size_t hard_pending_cap() const { return 2 * _config.max_pending_entries; }

  // How long an overflow past the hard cap may go undrained before hits
  // are dropped: comfortably above the time a handed-off sweep needs to
  // start (the hand-off wakes the flush thread at once), far below any
  // acceptable unbounded-growth window.
  static constexpr uint64_t kOverCapGraceNs =
      uint64_t{250} * 1000 * 1000;  // 250 ms

  // Arms and answers the grace window (see the .cpp).  Called only on the
  // over-cap path, never on the fast path.
  bool over_cap_past_grace();

  // What a reader that pushed the pending set past max_pending_entries
  // does about it.  With a flush thread, it only asks for an early sweep
  // (the flag plus a wake-up, so the sweep starts at once) -- a full
  // 4096-stripe sweep plus per-key callbacks never runs on the reading
  // thread.  Without one, at most ONE reader at a time
  // sweeps (the exchange gate); the rest proceed, and the next over-limit
  // reader re-opens the gate.
  void flush_soon();

  // Wakes the flush thread if it is waiting (see _wake_mutex).  A no-op
  // without a flush thread, and in a forked child, where the thread does
  // not exist and the wake mutex may have been inherited locked.
  void wake_flush_thread();

  Config _config;
  HitFlushCallback _flush_callback;
  std::atomic<uint64_t> _flush_failures{0};
  HitFlushBatchDoneCallback _batch_done_callback;

  // Sharded pending-hit accumulation.  record_hit() runs on EVERY cache read,
  // so a single mutex here serializes all readers (throughput stops scaling
  // and even regresses past a few threads).  Striping by CacheKey lets readers
  // touching different keys proceed in parallel; all alternates of one key land
  // in the same stripe so flush_all_alternates() stays single-stripe.  Each
  // stripe mutex is a LEAF lock: never held across a flush callback, and never
  // two at once, preserving the read-path lock ordering (volume stripe->mutex
  // then this leaf).
  //
  // Stripe count and padding: with 64 unpadded stripes every
  // reader thread still hashed onto every stripe, so each lock/unlock was
  // an RMW on a cache line shared with all other readers and record_hit
  // remained a measured scaling ceiling at high core counts.  4096 stripes
  // padded to kShardPad make a same-line collision between two concurrent
  // readers rare (~64 threads over 4096 lines), while key-striping keeps
  // exactly ONE record per (key, alternate) — a per-THREAD scheme was
  // tried and reverted: it duplicated hot keys' records across stripes,
  // which breaks the max_pending_entries memory bound at high thread
  // counts and turns the bound check into a forced-flush storm.
  static constexpr size_t kNumStripes = 4096;
  struct alignas(kShardPad) Stripe {
    mutable std::mutex mutex;
    std::unordered_map<HitTrackingKey, HitRecord> pending;
  };
  // Heap-backed (not an inline member) for the same reason as
  // Volume::_checksum_cache (see the static_assert below volume.hpp's
  // Volume): at 4096 alignas(kShardPad) stripes this array is 512 KB with
  // libc++/libstdc++ and ~1 MB with MSVC (std::mutex is 80 bytes there, so
  // Stripe rounds up to 2*kShardPad).  Inline it made sizeof(HitTracker)
  // overflow a 1 MB thread stack (the Windows default) the moment a
  // HitTracker was stack-allocated, crashing before any test assertion.
  std::unique_ptr<std::array<Stripe, kNumStripes>> _stripes =
      std::make_unique<std::array<Stripe, kNumStripes>>();
  static size_t stripe_index(const CacheKey& key) {
    return std::hash<CacheKey>{}(key) % kNumStripes;
  }

  // Exact count of pending records across all stripes, maintained on
  // insert/erase under the owning stripe's mutex and read lock-free by
  // record_hit.  Replaces the old per-stripe size share
  // (max_pending_entries / kNumStripes), which at 4096 stripes would round
  // to ~24 entries and let ordinary hash variance trigger forced flushes.
  std::atomic<size_t> _pending_entries{0};

  std::atomic<uint64_t> _overflow_drops{0};

  // Steady-clock nanoseconds of the first sighting of the pending set past
  // hard_pending_cap() since the last completed sweep (0 = under the cap).
  // See over_cap_past_grace.
  std::atomic<uint64_t> _over_cap_since{0};

  // Set by an over-limit reader (flush_soon), cleared by the flush thread
  // right before its sweep, so an overflow arriving DURING the sweep re-arms
  // the early wake-up instead of being lost.
  std::atomic<bool> _flush_soon{false};
  // The single-observer gate of flush_soon's no-flush-thread path.
  std::atomic<bool> _flush_in_progress{false};

  std::atomic<bool> _running{false};
  std::thread _flush_thread;

  // The flush thread's wait.  It blocks on _wake_cv instead of polling, so
  // an idle tracker costs no wake-ups.  A waker changes the state the
  // thread waits on (_pending_entries leaving zero, _flush_soon, _running)
  // first, then locks and unlocks _wake_mutex, then notifies, so a wake-up
  // is never lost between the thread's predicate check and its wait.
  // _wake_mutex is a LEAF lock held only around that check and the wait:
  // never across a sweep, a callback or another lock.  Readers take it
  // only when the pending set leaves zero (at most once per flush cycle)
  // or on an over-limit hand-off, never on an ordinary hit.
  std::mutex _wake_mutex;
  std::condition_variable _wake_cv;
  // True once the flush thread exists; _thread_epoch is the fork epoch it
  // was started in (and _thread_pid its process).  A forked child sees
  // another epoch or PID and never touches
  // the wake mutex (see wake_flush_thread).
  std::atomic<bool> _has_flush_thread{false};
  uint32_t _thread_epoch = 0;
  long _thread_pid = 0;
  std::atomic<uint64_t> _wakeups{0};
};

// HitTracker is embedded in heap-allocated owners in production, but tests
// (and embedders) may construct one on the stack.  Keep it small enough
// that a stack instance cannot blow a 1 MB thread stack (the Windows
// default): the 4096-stripe pending-hit array is heap-backed for exactly
// this reason (see _stripes).  Same guard pattern as Volume.
static_assert(sizeof(HitTracker) < size_t{64} * 1024,
              "sizeof(HitTracker) must stay well under a 1 MB stack");

}  // namespace cyclone
