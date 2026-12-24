// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/hit_tracker.hpp"
#include "cyclone/alternate.hpp"
#include "cyclone/key.hpp"

using namespace cyclone;

// Record of a flushed hit for testing
struct FlushedHitRecord {
  CacheKey key;
  AlternateId alternate_id;
  uint32_t hit_delta;
  int64_t last_access_ms;
};

TEST_CASE("HitTracker basic operations", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  HitTracker tracker(config);

  SECTION("record_hit increments pending count") {
    CacheKey key("test-key");

    REQUIRE(tracker.pending_hits(key) == 0);

    tracker.record_hit(key);
    REQUIRE(tracker.pending_hits(key) == 1);

    tracker.record_hit(key);
    REQUIRE(tracker.pending_hits(key) == 2);

    tracker.record_hit(key);
    REQUIRE(tracker.pending_hits(key) == 3);
  }

  SECTION("pending_count tracks unique keys") {
    CacheKey key1("test-key-1");
    CacheKey key2("test-key-2");
    CacheKey key3("test-key-3");

    REQUIRE(tracker.pending_count() == 0);

    tracker.record_hit(key1);
    REQUIRE(tracker.pending_count() == 1);

    tracker.record_hit(key1);
    REQUIRE(tracker.pending_count() == 1);  // Same key, no new entry

    tracker.record_hit(key2);
    REQUIRE(tracker.pending_count() == 2);

    tracker.record_hit(key3);
    REQUIRE(tracker.pending_count() == 3);
  }

  SECTION("total_pending_hits sums all hits") {
    CacheKey key1("test-key-1");
    CacheKey key2("test-key-2");

    REQUIRE(tracker.total_pending_hits() == 0);

    tracker.record_hit(key1);
    tracker.record_hit(key1);
    tracker.record_hit(key2);

    REQUIRE(tracker.total_pending_hits() == 3);
  }
}

TEST_CASE("HitTracker per-alternate tracking", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  HitTracker tracker(config);

  CacheKey key("test-key");

  SECTION("tracks different alternates separately") {
    REQUIRE(tracker.pending_hits(key, AlternateId::Original) == 0);
    REQUIRE(tracker.pending_hits(key, AlternateId::Brotli) == 0);
    REQUIRE(tracker.pending_hits(key, AlternateId::Gzip) == 0);

    tracker.record_hit(key, AlternateId::Original);
    tracker.record_hit(key, AlternateId::Original);
    tracker.record_hit(key, AlternateId::Brotli);

    REQUIRE(tracker.pending_hits(key, AlternateId::Original) == 2);
    REQUIRE(tracker.pending_hits(key, AlternateId::Brotli) == 1);
    REQUIRE(tracker.pending_hits(key, AlternateId::Gzip) == 0);

    REQUIRE(tracker.pending_count() ==
            2);  // 2 unique (key, alternate_id) pairs
  }

  SECTION("flush_all_alternates flushes all alternates for key") {
    std::vector<FlushedHitRecord> flushed_records;

    tracker.start(
        [&](const CacheKey &k, AlternateId alt, uint32_t delta, int64_t ts) {
          flushed_records.push_back({k, alt, delta, ts});
          return true;
        });

    tracker.record_hit(key, AlternateId::Original);
    tracker.record_hit(key, AlternateId::Brotli);

    CacheKey other_key("other-key");
    tracker.record_hit(other_key, AlternateId::Original);

    REQUIRE(tracker.pending_count() == 3);

    tracker.flush_all_alternates(key);

    REQUIRE(tracker.pending_count() == 1);  // Only other_key remains
    REQUIRE(flushed_records.size() == 2);   // Both alternates of key flushed

    // Stop tracker before flushed_records goes out of scope
    // (destructor would otherwise call callback with invalid reference)
    tracker.stop();
  }
}

TEST_CASE("HitTracker flush operations", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  std::vector<FlushedHitRecord> flushed_records;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  SECTION("flush_now clears pending hits") {
    CacheKey key("test-key");

    tracker.record_hit(key);
    tracker.record_hit(key);
    tracker.record_hit(key);

    REQUIRE(tracker.pending_hits(key) == 3);
    REQUIRE(tracker.pending_count() == 1);

    tracker.flush_now();

    REQUIRE(tracker.pending_hits(key) == 0);
    REQUIRE(tracker.pending_count() == 0);
    REQUIRE(flushed_records.size() == 1);
    REQUIRE(flushed_records[0].hit_delta == 3);
    REQUIRE(flushed_records[0].alternate_id == AlternateId::Original);
  }

  SECTION("flush_key flushes specific key only") {
    CacheKey key1("test-key-1");
    CacheKey key2("test-key-2");

    tracker.record_hit(key1);
    tracker.record_hit(key1);
    tracker.record_hit(key2);

    REQUIRE(tracker.pending_count() == 2);

    tracker.flush_key(key1);

    REQUIRE(tracker.pending_hits(key1) == 0);
    REQUIRE(tracker.pending_hits(key2) == 1);
    REQUIRE(tracker.pending_count() == 1);
    REQUIRE(flushed_records.size() == 1);
    REQUIRE(flushed_records[0].hit_delta == 2);
  }
}

TEST_CASE("HitTracker threshold-based flush", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  config.flush_threshold = 5;

  std::vector<FlushedHitRecord> flushed_records;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  CacheKey key("test-key");

  SECTION("auto-flush when threshold reached") {
    // Record hits below threshold
    for (int i = 0; i < 4; ++i) {
      tracker.record_hit(key);
    }
    REQUIRE(flushed_records.empty());  // Not flushed yet

    // Hit threshold
    tracker.record_hit(key);
    REQUIRE(flushed_records.size() == 1);
    REQUIRE(flushed_records[0].hit_delta == 5);
    REQUIRE(tracker.pending_hits(key) == 0);  // Cleared after flush
  }
}

TEST_CASE("HitTracker background flush", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(50);

  std::vector<FlushedHitRecord> flushed_records;
  std::mutex flushed_mutex;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    std::lock_guard<std::mutex> lock(flushed_mutex);
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  CacheKey key("test-key");
  tracker.record_hit(key);
  tracker.record_hit(key);

  // Poll for the background flush.  A flush may land between the two
  // record_hit() calls, yielding two records of delta 1 instead of one of
  // delta 2, so sum the deltas; the deadline is generous for loaded CI
  // runners.
  auto flushed_hits = [&] {
    std::lock_guard<std::mutex> lock(flushed_mutex);
    uint64_t sum = 0;
    for (const auto &record : flushed_records) {
      REQUIRE(record.key == key);
      sum += record.hit_delta;
    }
    return sum;
  };
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (flushed_hits() < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // Checked before stop(): stop() does a final flush, so a pass here proves
  // the background thread flushed.
  REQUIRE(flushed_hits() == 2);

  tracker.stop();
}

TEST_CASE("HitTracker stop performs final flush", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  std::vector<FlushedHitRecord> flushed_records;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  CacheKey key("test-key");
  tracker.record_hit(key);
  tracker.record_hit(key);

  REQUIRE(flushed_records.empty());

  tracker.stop();

  REQUIRE(flushed_records.size() == 1);
  REQUIRE(flushed_records[0].hit_delta == 2);
}

TEST_CASE("HitTracker timestamp tracking", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  std::vector<FlushedHitRecord> flushed_records;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  auto before = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();

  CacheKey key("test-key");
  tracker.record_hit(key);

  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  tracker.record_hit(key);

  auto after = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
                   .count();

  tracker.flush_now();

  REQUIRE(flushed_records.size() == 1);
  int64_t last_access = flushed_records[0].last_access_ms;
  REQUIRE(last_access >= before);
  REQUIRE(last_access <= after);
}

TEST_CASE("HitTracker concurrent access", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  HitTracker tracker(config);

  constexpr int kNumThreads = 4;
  constexpr int kHitsPerThread = 1000;

  CacheKey key("concurrent-key");

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&]() {
      for (int j = 0; j < kHitsPerThread; ++j) {
        tracker.record_hit(key);
      }
    });
  }

  for (auto &t : threads) {
    t.join();
  }

  REQUIRE(tracker.pending_hits(key) == kNumThreads * kHitsPerThread);
}

TEST_CASE("HitTracker merges cross-thread records into one flush callback",
          "[hit_tracker]") {
  // Sharded-counters regression guard, implementation-agnostic: however
  // the
  // tracker shards its pending records internally, hits recorded from many
  // threads must flush as exactly ONE callback per (key, alternate) with
  // the full delta, and pending_count() must count distinct entries.
  HitTrackerConfig config;
  config.enable_background_flush = false;

  HitTracker tracker(config);

  std::vector<FlushedHitRecord> flushed;
  std::mutex flushed_mutex;
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    std::lock_guard<std::mutex> lock(flushed_mutex);
    flushed.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  constexpr int kNumThreads = 8;
  constexpr int kHitsPerThread = 500;
  CacheKey key("merge-key");

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&]() {
      for (int j = 0; j < kHitsPerThread; ++j) {
        tracker.record_hit(key);
      }
    });
  }
  for (auto &t : threads) {
    t.join();
  }

  REQUIRE(tracker.pending_hits(key) == kNumThreads * kHitsPerThread);
  REQUIRE(tracker.pending_count() == 1);  // distinct entries, not per-stripe

  tracker.flush_now();

  REQUIRE(flushed.size() == 1);
  REQUIRE(flushed[0].key == key);
  REQUIRE(flushed[0].hit_delta == kNumThreads * kHitsPerThread);
  REQUIRE(tracker.pending_hits(key) == 0);
  REQUIRE(tracker.pending_count() == 0);

  tracker.stop();
}

TEST_CASE("HitTracker bounds pending entries", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  config.max_pending_entries = 50;

  std::atomic<uint64_t> total_flushed{0};

  HitTracker tracker(config);
  tracker.start(
      [&](const CacheKey &, AlternateId, uint32_t hit_delta, int64_t) {
        total_flushed.fetch_add(hit_delta, std::memory_order_relaxed);
        return true;
      });

  // Record 100 unique keys — should trigger flush when exceeding 50
  for (int i = 0; i < 100; ++i) {
    CacheKey key("bounded-" + std::to_string(i));
    tracker.record_hit(key);

    // Pending count should never greatly exceed max_pending_entries
    // (there's a brief window where it can be max+1 before flush_now runs)
    REQUIRE(tracker.pending_count() <= config.max_pending_entries + 1);
  }

  tracker.stop();

  // All 100 hits should have been accounted for (pending + flushed)
  REQUIRE(total_flushed.load() + tracker.total_pending_hits() == 100);
}

TEST_CASE("HitTracker bounded flush preserves all hits", "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  config.max_pending_entries = 20;

  uint64_t total_flushed = 0;

  HitTracker tracker(config);
  tracker.start(
      [&](const CacheKey &, AlternateId, uint32_t hit_delta, int64_t) {
        total_flushed += hit_delta;
        return true;
      });

  constexpr int kTotalKeys = 200;
  constexpr int kHitsPerKey = 3;

  for (int i = 0; i < kTotalKeys; ++i) {
    CacheKey key("preserve-" + std::to_string(i));
    for (int j = 0; j < kHitsPerKey; ++j) {
      tracker.record_hit(key);
    }
  }

  // Final flush
  tracker.flush_now();

  // Total flushed should equal total recorded
  uint64_t remaining = tracker.total_pending_hits();
  REQUIRE(total_flushed + remaining ==
          static_cast<uint64_t>(kTotalKeys * kHitsPerKey));
}

TEST_CASE("HitTracker bounded under concurrent load",
          "[hit_tracker][concurrent]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  config.max_pending_entries = 500;

  std::atomic<uint64_t> total_flushed{0};

  HitTracker tracker(config);
  tracker.start(
      [&](const CacheKey &, AlternateId, uint32_t hit_delta, int64_t) {
        total_flushed.fetch_add(hit_delta, std::memory_order_relaxed);
        return true;
      });

  constexpr int kNumThreads = 4;
  constexpr int kKeysPerThread = 1000;

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int i = 0; i < kNumThreads; ++i) {
    threads.emplace_back([&, i]() {
      for (int j = 0; j < kKeysPerThread; ++j) {
        CacheKey key("concurrent-bounded-" + std::to_string(i) + "-" +
                     std::to_string(j));
        tracker.record_hit(key);
      }
    });
  }

  for (auto &t : threads) {
    t.join();
  }

  // Final flush
  tracker.flush_now();

  // All hits accounted for
  uint64_t remaining = tracker.total_pending_hits();
  REQUIRE(total_flushed.load() + remaining ==
          static_cast<uint64_t>(kNumThreads) * kKeysPerThread);
}

TEST_CASE("HitTracker stop is idempotent", "[hit_tracker]") {
  // Regression guard for the thread-lifecycle leak fix: stop() must be safe to
  // call repeatedly, and ~HitTracker after an explicit stop() must not crash,
  // hang, or double-join the flush thread.
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(50);

  std::vector<FlushedHitRecord> flushed_records;
  std::mutex flushed_mutex;

  SECTION("double stop after background flush is running") {
    HitTracker tracker(config);
    tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                      uint32_t hit_delta, int64_t last_access_ms) {
      std::lock_guard<std::mutex> lock(flushed_mutex);
      flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
      return true;
    });

    CacheKey key("idempotent-stop");
    tracker.record_hit(key);
    tracker.record_hit(key);

    // Let the flush thread actually run at least once.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // First stop joins the flush thread and performs a final flush.
    tracker.stop();

    // Second stop must be a no-op: no crash, no hang, returns promptly.
    tracker.stop();

    // A third stop, for good measure.
    tracker.stop();

    // Destructor runs here after an explicit stop -- must not double-join.
  }

  SECTION("destructor after explicit stop") {
    {
      HitTracker tracker(config);
      tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                        uint32_t hit_delta, int64_t last_access_ms) {
        std::lock_guard<std::mutex> lock(flushed_mutex);
        flushed_records.push_back(
            {key, alternate_id, hit_delta, last_access_ms});
        return true;
      });

      CacheKey key("dtor-after-stop");
      tracker.record_hit(key);

      tracker.stop();
      // tracker destroyed here -- ~HitTracker must tolerate an already-stopped,
      // already-joined thread.
    }

    // If we reach here without crash/hang, idempotent teardown works.
    REQUIRE(true);
  }
}

TEST_CASE("HitTracker stop returns within a bounded time", "[hit_tracker]") {
  // Regression guard against an unbounded or never-waking join: the flush
  // thread waits out the flush interval on a condition variable that
  // stop() notifies, so stop() must return well within a generous bound
  // even when the configured flush interval is long.
  HitTrackerConfig config;
  config.enable_background_flush = true;
  // Deliberately long interval -- a naive implementation that slept the whole
  // interval before noticing _running would blow past the bound below.
  config.flush_interval = std::chrono::seconds(30);

  std::atomic<uint64_t> total_flushed{0};

  HitTracker tracker(config);
  tracker.start(
      [&](const CacheKey &, AlternateId, uint32_t hit_delta, int64_t) {
        total_flushed.fetch_add(hit_delta, std::memory_order_relaxed);
        return true;
      });

  CacheKey key("bounded-stop");
  tracker.record_hit(key);

  // Ensure the flush thread has spun up and is parked in its sleep loop.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  auto begin = std::chrono::steady_clock::now();
  tracker.stop();
  auto elapsed = std::chrono::steady_clock::now() - begin;

  auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  INFO("stop() took " << elapsed_ms << " ms");

  // Real bound is the wake + drain; 2s is generous slack for loaded CI.
  REQUIRE(elapsed < std::chrono::seconds(2));

  // Final flush on stop() must still have drained the pending hit.
  REQUIRE(total_flushed.load() == 1);
}

TEST_CASE("HitTracker callback receives correct key and alternate",
          "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;

  std::vector<FlushedHitRecord> flushed_records;

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &key, AlternateId alternate_id,
                    uint32_t hit_delta, int64_t last_access_ms) {
    flushed_records.push_back({key, alternate_id, hit_delta, last_access_ms});
    return true;
  });

  CacheKey key1("test-key-1");
  CacheKey key2("test-key-2");

  tracker.record_hit(key1, AlternateId::Original);
  tracker.record_hit(key1, AlternateId::Brotli);
  tracker.record_hit(key2, AlternateId::Gzip);

  tracker.flush_now();

  REQUIRE(flushed_records.size() == 3);

  // Verify each record has correct key and alternate
  bool found_key1_original = false;
  bool found_key1_brotli = false;
  bool found_key2_gzip = false;

  for (const auto &record : flushed_records) {
    if (record.key == key1 && record.alternate_id == AlternateId::Original) {
      found_key1_original = true;
      REQUIRE(record.hit_delta == 1);
    }
    if (record.key == key1 && record.alternate_id == AlternateId::Brotli) {
      found_key1_brotli = true;
      REQUIRE(record.hit_delta == 1);
    }
    if (record.key == key2 && record.alternate_id == AlternateId::Gzip) {
      found_key2_gzip = true;
      REQUIRE(record.hit_delta == 1);
    }
  }

  REQUIRE(found_key1_original);
  REQUIRE(found_key1_brotli);
  REQUIRE(found_key2_gzip);
}

// Regression for the staged-teardown fix (the abandoned-thread UAF class).
//
// The old HitTracker::stop() joined the flush thread with a 5 s bounded wait
// and, on timeout, abandoned the still-running thread by leaking its
// std::thread object.  When a flush callback stalled (I/O pressure),
// stop() returned while the flush thread was still executing the callback,
// which iterates the Cache's volume list — so the leaked thread went on to
// dereference volumes the caller then destroyed (heap-use-after-free).
//
// The fix joins unconditionally: stop() must not return until the in-flight
// flush callback has finished.  This test forces a flush callback that is in
// flight on the background thread when stop() is called and blocks it past the
// former 5 s deadline; a correct stop() stays blocked in the join until the
// callback is released, whereas the old bounded-join+leak path would have
// returned (and leaked) at ~5 s.  Under ASan/TSan it additionally proves no
// thread survives stop().
TEST_CASE("HitTracker::stop() joins an in-flight flush thread (no leak)",
          "[hit_tracker][teardown][regression]") {
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(20);
  // Keep the inline flush paths in record_hit dormant so the ONLY callback
  // invocation comes from the background flush thread.
  config.flush_threshold = 1'000'000;
  config.max_pending_entries = 1'000'000;

  std::atomic<bool> callback_started{false};
  std::atomic<bool> release_callback{false};
  std::atomic<int> callback_invocations{0};

  HitTracker tracker(config);
  tracker.start([&](const CacheKey &, AlternateId, uint32_t, int64_t) {
    callback_invocations.fetch_add(1, std::memory_order_relaxed);
    callback_started.store(true, std::memory_order_release);
    // Block the flush thread inside the callback.  Finite safety cap (30 s) so
    // a broken test can never hang the suite; the assertions release it well
    // before then.
    auto safety = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!release_callback.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < safety) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  });

  // Get one pending entry that the background thread will flush ~20 ms later.
  tracker.record_hit(CacheKey("uaf-regression-key"));

  // Wait until the flush callback is actually in flight on the bg thread.
  // Generous deadline: on a loaded CI runner the first background flush (its
  // flush interval is 20 ms) need only START within this budget.
  auto started_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (!callback_started.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < started_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(callback_started.load(std::memory_order_acquire));

  // Call stop() on another thread so we can observe whether it returns early.
  std::atomic<bool> stop_returned{false};
  auto stop_begin = std::chrono::steady_clock::now();
  std::thread stopper([&] {
    tracker.stop();
    stop_returned.store(true, std::memory_order_release);
  });

  // Hold past the former 5 s bounded-join deadline WITHOUT releasing the
  // callback.  A correct unconditional join is still blocked here; the old
  // bounded-join+leak path would have returned at ~5 s.
  std::this_thread::sleep_for(std::chrono::milliseconds(5500));

  // Capture the discriminating observation, then release + join BEFORE
  // asserting: asserting while `stopper` is still joinable would std::terminate
  // (via ~thread) on failure instead of a clean Catch2 report (the
  // review).
  const bool returned_while_blocked =
      stop_returned.load(std::memory_order_acquire);
  release_callback.store(true, std::memory_order_release);
  stopper.join();
  auto stop_elapsed = std::chrono::steady_clock::now() - stop_begin;

  // A correct unconditional join stays blocked until the callback is released.
  REQUIRE_FALSE(returned_while_blocked);
  REQUIRE(stop_returned.load(std::memory_order_acquire));
  // stop() waited for the in-flight callback rather than abandoning it.
  REQUIRE(stop_elapsed >= std::chrono::milliseconds(5500));
  // Exactly one callback ran, on the background thread, and it completed.
  REQUIRE(callback_invocations.load(std::memory_order_relaxed) == 1);
}

TEST_CASE("HitTracker batch-done callback follows real flush results",
          "[hit_tracker]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  HitTracker tracker(config);

  std::atomic<bool> store_ok{false};
  int batch_done = 0;
  tracker.set_batch_done_callback([&]() { ++batch_done; });
  tracker.start([&](const CacheKey &, AlternateId, uint32_t, int64_t) {
    return store_ok.load();
  });

  CacheKey key("failing-flush");
  tracker.record_hit(key);
  tracker.flush_now();
  CHECK(batch_done == 0);
  CHECK(tracker.flush_failures() == 1);

  store_ok = true;
  tracker.record_hit(key);
  tracker.flush_now();
  CHECK(batch_done == 1);
}

// Records past the configured pending-entry bound must not run a full
// flush sweep on the reading thread (issue: record_hit -> flush_now on the
// hot read path).  With a flush thread, the overflow is handed off to it;
// the reader only pays a flag store.  Without one, at most one reader at a
// time sweeps.  Past twice the bound the pending set is capped by dropping
// and counting further records, so memory stays bounded even when the
// flush thread cannot drain.
TEST_CASE(
    "HitTracker overflow: a flush thread drains the overflow off the "
    "reading thread",
    "[hit_tracker][regression]") {
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(10000);
  config.max_pending_entries = 8;
  config.flush_threshold = 1000000;
  HitTracker tracker(config);

  std::atomic<int> flushed_delta{0};
  std::atomic<int> main_thread_flushes{0};
  const auto main_id = std::this_thread::get_id();
  tracker.start([&](const CacheKey &, AlternateId, uint32_t delta, int64_t) {
    flushed_delta.fetch_add(delta, std::memory_order_relaxed);
    if (std::this_thread::get_id() == main_id) {
      main_thread_flushes.fetch_add(1, std::memory_order_relaxed);
    }
    // A slow callback: an inline sweep on the reading thread is directly
    // visible as read latency.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return true;
  });

  // Push past the bound with unique keys, all from the reading (main)
  // thread, exactly as cache reads do.
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 40; ++i) {
    tracker.record_hit(CacheKey("overflow-handoff-" + std::to_string(i)));
  }
  const auto record_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();

  // No sweep ever ran on the reading thread, and recording 40 hits (32 of
  // them past the bound) stayed fast: one inline sweep per over-limit hit
  // with a 20 ms callback would cost hundreds of milliseconds.
  REQUIRE(main_thread_flushes.load() == 0);
  REQUIRE(record_ms < 200);

  // The hand-off drains everything within the flush thread's wake-up
  // window, losing nothing.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (flushed_delta.load() < 40 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(flushed_delta.load() == 40);
  REQUIRE(tracker.pending_count() == 0);
  REQUIRE(tracker.dropped_overflow_hits() == 0);

  tracker.stop();
}

TEST_CASE(
    "HitTracker overflow: without a flush thread at most one reader "
    "sweeps at a time",
    "[hit_tracker][concurrent][regression]") {
  HitTrackerConfig config;
  config.enable_background_flush = false;
  config.max_pending_entries = 8;
  config.flush_threshold = 1000000;
  HitTracker tracker(config);

  std::atomic<int> flushed_delta{0};
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
  tracker.start([&](const CacheKey &, AlternateId, uint32_t delta, int64_t) {
    const int now = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = max_in_flight.load(std::memory_order_relaxed);
    while (now > prev && !max_in_flight.compare_exchange_weak(
                             prev, now, std::memory_order_relaxed)) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    flushed_delta.fetch_add(delta, std::memory_order_relaxed);
    in_flight.fetch_sub(1, std::memory_order_acq_rel);
    return true;
  });

  constexpr int kThreads = 8;
  constexpr int kPerThread = 20;
  std::vector<std::thread> readers;
  for (int t = 0; t < kThreads; ++t) {
    readers.emplace_back([&, t] {
      for (int i = 0; i < kPerThread; ++i) {
        tracker.record_hit(CacheKey("overflow-gate-" + std::to_string(t) + "-" +
                                    std::to_string(i)));
      }
    });
  }
  for (auto &reader : readers) {
    reader.join();
  }

  // Every over-limit record_hit used to enter flush_now itself; with the
  // single-observer gate at most one sweep (and so one callback) runs at a
  // time.
  REQUIRE(max_in_flight.load() == 1);

  tracker.stop();  // final flush drains the rest
  const int recorded = kThreads * kPerThread;
  REQUIRE(flushed_delta.load() + tracker.dropped_overflow_hits() == recorded);
}

TEST_CASE(
    "HitTracker overflow: past the hard bound a hit on an already pending "
    "key is still counted and only new keys are dropped",
    "[hit_tracker][regression]") {
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(10000);
  config.max_pending_entries = 8;
  config.flush_threshold = 1000000;
  HitTracker tracker(config);

  // A callback that never returns until released: the first sweep stalls on
  // its first key, leaving every other stripe's entries pending and the set
  // over the hard bound (16) for good.
  std::atomic<bool> in_callback{false};
  std::atomic<bool> release{false};
  struct Releaser {
    std::atomic<bool> &flag;
    ~Releaser() { flag.store(true); }
  } releaser{release};
  tracker.start([&](const CacheKey &, AlternateId, uint32_t, int64_t) {
    in_callback.store(true);
    while (!release.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  });

  std::vector<CacheKey> keys;
  for (int i = 0; i < 40; ++i) {
    keys.emplace_back("overflow-existing-" + std::to_string(i));
    tracker.record_hit(keys.back());
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!in_callback.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(in_callback.load());
  REQUIRE(tracker.pending_count() > 16);

  // Arm the grace window with one more new key, let it lapse, then probe.
  tracker.record_hit(CacheKey("overflow-arm"));
  std::this_thread::sleep_for(std::chrono::milliseconds(400));

  // Pick a key that is still pending (the stalled sweep took one).
  const CacheKey *pending = nullptr;
  for (const auto &key : keys) {
    if (tracker.pending_hits(key) == 1) {
      pending = &key;
      break;
    }
  }
  REQUIRE(pending != nullptr);

  tracker.record_hit(*pending);
  REQUIRE(tracker.pending_hits(*pending) == 2);
  REQUIRE(tracker.dropped_overflow_hits() == 0);

  tracker.record_hit(CacheKey("overflow-new-key"));
  REQUIRE(tracker.pending_hits(CacheKey("overflow-new-key")) == 0);
  REQUIRE(tracker.dropped_overflow_hits() == 1);

  release.store(true);
  tracker.stop();
}

// =============================================================================
// Idle behaviour: the flush thread blocks instead of polling
// =============================================================================

TEST_CASE("HitTracker idle flush thread wakes at most once per max_idle_wait",
          "[hit_tracker][idle]") {
  // An idle tracker has nothing to sweep.  The flush thread used to wake
  // every 100 ms (and sweep all 4096 stripes once per flush interval) even
  // so; it now blocks until a hit, a hand-off, stop() or max_idle_wait.
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(10);
  config.max_idle_wait = std::chrono::milliseconds(200);

  std::atomic<uint64_t> callbacks{0};
  HitTracker tracker(config);
  tracker.start([&](const CacheKey &, AlternateId, uint32_t, int64_t) {
    callbacks.fetch_add(1, std::memory_order_relaxed);
    return true;
  });

  // The bound is taken from the window as MEASURED, not as requested: on a
  // loaded runner sleep_for overshoots, and a longer window legitimately
  // holds more idle timeouts.  Load cannot add wake-ups: each idle wait
  // starts its own max_idle_wait when the thread gets to it, so a
  // descheduled thread wakes less often, never more.  Only something that
  // ends the wait early (a hit, a hand-off, a lost predicate) could, and
  // nothing here does.
  const uint64_t before = tracker.wakeups();
  const auto begin = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(2000));
  const uint64_t woke = tracker.wakeups() - before;
  const auto elapsed = std::chrono::steady_clock::now() - begin;
  const uint64_t timeouts_in_window =
      static_cast<uint64_t>(elapsed / config.max_idle_wait);

  INFO("idle wake-ups in "
       << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
       << " ms: " << woke
       << " (idle timeouts in that window: " << timeouts_in_window << ")");
  // One wake per idle timeout in the window, plus one for a wait that
  // straddles each end.  Polling at the 10 ms flush interval would be
  // ~200 here.
  CHECK(woke <= timeouts_in_window + 2);
  CHECK(callbacks.load() == 0);

  tracker.stop();
}

TEST_CASE("HitTracker flushes a hit on an idle tracker within flush_interval",
          "[hit_tracker][idle]") {
  // The first hit after an idle period must wake the thread itself: with a
  // long max_idle_wait, a flush that waited for the idle timeout would
  // arrive a minute late.
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.flush_interval = std::chrono::milliseconds(50);
  config.max_idle_wait = std::chrono::seconds(60);

  std::atomic<uint64_t> flushed{0};
  HitTracker tracker(config);
  tracker.start(
      [&](const CacheKey &, AlternateId, uint32_t hit_delta, int64_t) {
        flushed.fetch_add(hit_delta, std::memory_order_relaxed);
        return true;
      });

  // Let the thread park in its idle wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  for (int round = 0; round < 3; ++round) {
    const uint64_t target = flushed.load() + 1;
    const auto begin = std::chrono::steady_clock::now();
    tracker.record_hit(CacheKey("idle-wake-" + std::to_string(round)));
    const auto deadline = begin + std::chrono::seconds(5);
    while (flushed.load() < target &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    INFO("round " << round << ": flushed after "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                         elapsed)
                         .count()
                  << " ms");
    // Checked before stop(): only the background thread can flush here.
    REQUIRE(flushed.load() == target);
    // Not before the interval (hits still batch), and nowhere near the idle
    // timeout.  The upper bound is slack for loaded CI runners.
    CHECK(elapsed >= std::chrono::milliseconds(40));
    CHECK(elapsed < std::chrono::seconds(5));
    // Back to idle before the next round.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  tracker.stop();
}

TEST_CASE("HitTracker stop() on an idle tracker does not wait max_idle_wait",
          "[hit_tracker][idle]") {
  HitTrackerConfig config;
  config.enable_background_flush = true;
  config.max_idle_wait = std::chrono::seconds(60);

  HitTracker tracker(config);
  tracker.start(
      [](const CacheKey &, AlternateId, uint32_t, int64_t) { return true; });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const auto begin = std::chrono::steady_clock::now();
  tracker.stop();
  const auto elapsed = std::chrono::steady_clock::now() - begin;
  INFO("stop() took "
       << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
       << " ms");
  REQUIRE(elapsed < std::chrono::seconds(2));
}

TEST_CASE("HitTracker: the longest flush interval still batches hits",
          "[hit_tracker]") {
  HitTrackerConfig config;
  config.flush_interval = std::chrono::milliseconds::max();
  config.max_idle_wait = std::chrono::milliseconds::max();
  std::atomic<int> flushed{0};
  HitTracker tracker(config);
  tracker.start([&](const CacheKey &, AlternateId, uint32_t, int64_t) {
    flushed.fetch_add(1);
    return true;
  });
  tracker.record_hit(CacheKey("k"));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(flushed.load() == 0);
  tracker.stop();
  CHECK(flushed.load() == 1);
}
