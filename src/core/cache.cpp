// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include "cyclone/cache.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>  // getpid() for fork-safety detection in stop()
#endif

#include "../io/win_path.hpp"
#include "../optimization/optimization_engine.hpp"
#include "../ram_cache/ram_cache.hpp"
#include "cyclone/detail/expected_compat.hpp"
#include "cyclone/plugin/plugin.hpp"
#include "fork_gate.hpp"
#include "hit_tracker.hpp"
#include "steady_condition.hpp"
#include "thread_start.hpp"
#include "volume.hpp"

// Thread cancellation on glibc is a forced unwind (abi::__forced_unwind),
// which must not be swallowed: the runtime aborts the process if it is.
#if defined(__GLIBCXX__) && __has_include(<cxxabi.h>)
#include <cxxabi.h>
#define CYCLONE_CACHE_FORCED_UNWIND 1
#else
#define CYCLONE_CACHE_FORCED_UNWIND 0
#endif

namespace cyclone {

#ifdef CYCLONE_TEST_SEAMS
namespace {
std::atomic<long> g_pid_for_test{0};
}  // namespace

void set_pid_for_test(long pid) noexcept {
  g_pid_for_test.store(pid, std::memory_order_relaxed);
}
#endif

#ifndef _WIN32
namespace {
long current_pid() noexcept {
#ifdef CYCLONE_TEST_SEAMS
  if (const long pid = g_pid_for_test.load(std::memory_order_relaxed);
      pid != 0) {
    return pid;
  }
#endif
  return static_cast<long>(::getpid());
}
}  // namespace
#endif

// Background thread that periodically flushes persistent (mmap'd) cache
// directories to disk.  Owns the bounded power-loss window documented on
// Volume::sync_directory(): without it, directory durability would ride
// along on the opt-in HitTracker flush fsync — which only fires when hits were
// actually flushed and disappears entirely when hit tracking is disabled.
class DirectorySyncer {
 public:
  DirectorySyncer(std::chrono::milliseconds interval,
                  std::function<void()> sync_fn)
      : _interval(bounded_interval(interval)), _sync_fn(std::move(sync_fn)) {}

  ~DirectorySyncer() { stop(); }

  DirectorySyncer(const DirectorySyncer &) = delete;
  DirectorySyncer &operator=(const DirectorySyncer &) = delete;

  void start() {
    if (_running.exchange(true)) {
      return;  // Already running
    }
    // Before the thread exists: its passes are fork-gated (see thread_func).
    install_fork_handlers();
    try {
      _thread = start_library_thread([this] { thread_func(); });
    } catch (...) {
      _running.store(false);  // Not started: stop() has nothing to do
      throw;
    }
  }

  void stop() {
    if (!_running.exchange(false)) {
      return;  // Already stopped
    }

    // UNBOUNDED join: deliberately not a bounded-join-then-leak pattern.
    // A leaked-but-still-RUNNING sync thread dereferences the Cache's volume
    // list and this object's members after teardown frees them: with the
    // previous 5-second deadline, a
    // sync pass stalled in msync/fsync past the deadline was abandoned
    // alive and then read a destroyed Volume's stripe vector
    // (ASan-confirmed heap-use-after-free at Volume::sync_directory).
    // The join always completes: the wake below ends the thread's wait at
    // once and a sync pass is one finite msync+fsync sweep.  The
    // fork-inherited "thread does not exist in this process" case never
    // reaches here — Cache::stop() release()s the whole syncer on that
    // path.
    //
    // The thread blocks on _wake_cv until the next sync is due, so it has
    // to be woken: _running is already false; lock and unlock, then
    // notify, so the wake cannot fall between its predicate check and its
    // wait.
    {
      std::lock_guard<std::mutex> lock(_wake_mutex);
    }
    _wake_cv.notify_all();
    if (_thread.joinable()) {
      _thread.join();
    }

    // Final sync so a clean stop leaves the directory durable.
    _sync_fn();
  }

 private:
  void thread_func() {
    while (_running.load()) {
      const auto sleep_end = std::chrono::steady_clock::now() + _interval;

      // Wait out the interval in one blocking wait that stop() ends early,
      // not in 100 ms polling slices: an idle handle then wakes once per
      // sync, and the sync cadence (the power-loss window) is unchanged.
      // The mutex is held only for the wait, never across a sync pass.
      {
        std::unique_lock<std::mutex> lock(_wake_mutex);
        _wake_cv.wait_until(lock, sleep_end,
                            [this] { return !_running.load(); });
      }

      if (!_running.load()) {
        break;
      }

      // One fork-gated pass per sync: the pass holds a shard of the cache
      // gate (shared) for the whole msync/fsync sweep, and a child forked
      // meanwhile would inherit that shard locked by a thread it does not
      // have, then block for good the first time it takes the gate
      // exclusively.  fork() waits for the sweep instead.  A false pass
      // means stop() was called while a fork was pending: skip the sweep,
      // stop() runs the final sync itself.
      ForkGatedPass pass(_running);
      if (!pass) {
        break;
      }

      // Catch all exceptions to prevent silent thread death (mirrors
      // HitTracker::flush_thread_func).
      try {
        _sync_fn();
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // Continue the loop — losing one sync cycle is acceptable.
      }
    }
  }

  std::chrono::milliseconds _interval;
  std::function<void()> _sync_fn;
  std::atomic<bool> _running{false};
  // Only the sync thread and stop() take _wake_mutex.  A forked child
  // never does: Cache::stop() abandons the syncer there unstopped.
  std::mutex _wake_mutex;
  SteadyCondition _wake_cv;
  std::thread _thread;
};

// Sharded reader gate for the cache-level rwlock.  The gate is taken SHARED
// on every public operation (it is the teardown/start gate, see stop()), so
// a single shared_mutex's reader count becomes a cross-core cache-line
// bounce that serializes concurrent readers on the hot read path.  Readers
// therefore take a shared lock on only the shard picked by their thread id;
// exclusive holders (start / stop / add_volume / reset_stats) take ALL
// shards in index order.  Semantics are identical to the former single
// shared_mutex — an exclusive holder still excludes every reader — only the
// reader-side cache-line sharing changes.  alignas keeps each shard's
// reader count on its own cache line pair (adjacent-line prefetcher).
struct alignas(128) GateShard {
  std::shared_mutex m;
};
inline constexpr size_t kGateShards = 16;

// RAII exclusive hold over all gate shards (lock in index order, unlock in
// reverse).  Replaces std::unique_lock on the former single mutex.
class GateExclusive {
 public:
  explicit GateExclusive(std::array<GateShard, kGateShards> &gate)
      : _gate(gate) {
    for (auto &shard : _gate) {
      shard.m.lock();
    }
  }
  ~GateExclusive() {
    for (size_t i = kGateShards; i-- > 0;) {
      _gate[i].m.unlock();
    }
  }
  GateExclusive(const GateExclusive &) = delete;
  GateExclusive &operator=(const GateExclusive &) = delete;

 private:
  std::array<GateShard, kGateShards> &_gate;
};

Task<std::expected<size_t, CacheError>> ReadHandle::read(
    std::span<std::byte> buffer) {
  if (!_impl) {
    co_return make_unexpected(CacheError::NotInitialized);
  }
  const std::span<const std::byte> content = _impl->content();
  if (_read_offset >= content.size()) {
    co_return size_t{0};
  }
  const size_t n = std::min(buffer.size(), content.size() - _read_offset);
  std::copy_n(content.begin() + static_cast<std::ptrdiff_t>(_read_offset), n,
              buffer.begin());
  _read_offset += n;
  co_return n;
}

Task<std::expected<std::vector<std::byte>, CacheError>> ReadHandle::read_all() {
  if (!_impl) {
    co_return make_unexpected(CacheError::NotInitialized);
  }
  const std::span<const std::byte> content = _impl->content();
  const size_t start = std::min(_read_offset, content.size());
  std::vector<std::byte> rest(
      content.begin() + static_cast<std::ptrdiff_t>(start), content.end());
  _read_offset = content.size();
  co_return rest;
}

Task<std::expected<size_t, CacheError>> WriteHandle::write(
    std::span<const std::byte> data) {
  if (!_impl) {
    co_return make_unexpected(CacheError::NotInitialized);
  }
  co_return _impl->write(data);
}

Task<std::expected<void, CacheError>> WriteHandle::close() {
  if (!_impl) {
    co_return std::expected<void, CacheError>{};
  }
  auto result = _impl->close();
  _impl.reset();
  co_return result;
}

Task<std::expected<void, CacheError>> UpdateHandle::close() {
  if (!_impl) {
    co_return std::expected<void, CacheError>{};
  }
  auto result = _impl->close();
  _impl.reset();
  co_return result;
}

struct Cache::Impl {
  CacheConfig config;
  // All volumes, in add order.  Maintenance loops (open/close, hit-count
  // flush, periodic directory sync, stats/capacity aggregation) iterate this
  // vector so they naturally cover the small-tier volume too.
  std::vector<std::shared_ptr<Volume>> volumes;
  // Routing views into `volumes` (raw pointers remain valid: volumes are
  // never removed).  Tier::kDefault hash-routes over default_volumes ONLY —
  // the small volume must never participate in default routing, otherwise a
  // fraction of untagged keys would land in (and churn) the small tier.
  std::vector<Volume *> default_volumes;
  // Size-weighted routing table over default_volumes, rebuilt by start()
  // once every volume is open (an unsized volume learns its size there):
  // route_cum_bytes[i] is the stripe bytes of default volumes 0..i.  Fixed
  // while running (add_volume() is Busy then).  See select_volume().
  std::vector<uint64_t> route_cum_bytes;
  // The dedicated Tier::kSmall volume; nullptr = small tier disabled (kSmall
  // operations then fall back to default routing).
  Volume *small_volume = nullptr;
  // One entry per element of `volumes`, same order: the caller-configured
  // path alongside the actual (structural-fingerprinted) on-disk path.
  // Append-only, recorded at the add_volume_locked() commit point -- the
  // sole place the fingerprint rewrite happens (Cache::volume_files()).
  std::vector<VolumeFileInfo> volume_files;
  std::shared_ptr<RamCache> ram_cache;
  std::shared_ptr<HitTracker> hit_tracker;
  // per-volume read-handle anchor sets (see VolumeReadAnchor in
  // volume.hpp).  Built in start() after each volume opens, installed into
  // the volume as a raw slot view, detached + cleared in stop() phase 3 —
  // all under the exclusive gate, so no read is in flight across either
  // transition.  Outstanding handles hold their own anchor refs and are
  // unaffected by the clear.
  std::vector<std::vector<std::shared_ptr<VolumeReadAnchor>>> read_anchors;
  std::unique_ptr<PluginManager> plugin_manager;
  std::unique_ptr<OptimizationEngine> optimization_engine;
  std::unique_ptr<DirectorySyncer> directory_syncer;
  std::atomic<bool> running{false};
  // True while stop() is mid-teardown.  stop() releases `mutex` between its
  // phases (the DirectorySyncer join must not run under it — its sync pass
  // takes the shared lock), so this flag is what makes teardown
  // single-flight; `running` stays true until teardown completes, keeping
  // start()/add_volume() Busy-gated exactly as before.  Guarded by the gate
  // (exclusive).
  bool stopping = false;
  // PID of the process that start()ed the background threads. Used by stop() to
  // detect a forked child (which inherited the Cache object but not the
  // threads) so it can abandon the thread-owning components instead of
  // deadlocking in their destructors. 0 = never started / not applicable (e.g.
  // Windows).
  std::atomic<long> owner_pid{0};
  // fork_epoch() of the process that start()ed the background threads.
  // While `running`, it differs from the current epoch exactly in a forked
  // child that inherited them (see engine_inherited_across_fork()).  The
  // cheap counterpart of owner_pid, for a path that runs per write.
  std::atomic<uint32_t> owner_epoch{0};
  // Set by stop() in a forked child once it has abandoned the thread-owning
  // components.  From then on this Cache is finished in this process: a
  // later stop() (the destructor's) returns at once, without touching a
  // lock, and start() refuses.
  std::atomic<bool> abandoned_after_fork{false};
  // Sharded cache-level gate (see GateShard above).  Readers:
  // std::shared_lock on reader_gate(); exclusive: GateExclusive over all
  // shards.
  mutable std::array<GateShard, kGateShards> gate;

  // The shard this thread's shared acquisitions use.  Thread-affine so a
  // reader thread always touches the same shard's cache line.  Assigned
  // round-robin at first use: hashing thread::id gives random PERMANENT
  // assignments, and by birthday statistics a handful of long-lived server
  // threads would likely share a shard for the process lifetime;
  // round-robin guarantees the spread at identical per-access cost.
  std::shared_mutex &reader_gate() const {
    static std::atomic<size_t> next_shard{0};
    thread_local const size_t shard_idx =
        next_shard.fetch_add(1, std::memory_order_relaxed) % kGateShards;
    return gate[shard_idx].m;
  }

  // True in a forked child that inherited a STARTED engine: its threads do
  // not exist here, and its queue and counters are guarded by locks this
  // process cannot trust (the engine's cache work is fork-gated, its own
  // bookkeeping is not).  False once the cache was stopped before the fork
  // (the engine is then merely stopped) or was started by this process.
  [[nodiscard]] bool engine_inherited_across_fork() const noexcept {
    return running.load(std::memory_order_acquire) &&
           owner_epoch.load(std::memory_order_acquire) != fork_epoch();
  }

  CacheStats stats;
  AtomicFlushStats
      flush_stats;  // Thread-safe counters for hit tracker callbacks
  // CacheStats fields of the same names.  Atomic: reclaim_cache_files() adds
  // to the first through a const Cache.
  std::atomic<uint64_t> reclaimed_bytes{0};
  std::atomic<uint64_t> lock_degraded_opens{0};

  // The parts of a teardown (see Cache::stop() for the protocol), shared by
  // stop() and a start() that failed.
  //
  // Phase 1; the caller holds the gate exclusively and has set `stopping`.
  // Returns the syncer, for finish_teardown() to join.
  [[nodiscard]] std::unique_ptr<DirectorySyncer> begin_teardown() {
    // Quiesce the optimization engine's intake UNDER the lock: request_stop()
    // flips it off and stops its WorkQueue without joining, so once we release
    // the lock no concurrent Cache operation can feed it (the workers are
    // joined outside the lock, in phase 2).  Doing this under the lock is what
    // keeps teardown safe against in-flight writers (a regression
    // "Concurrent stop with in-flight writes"); the workers themselves must be
    // joined outside the lock because they re-enter via read_sync()'s shared
    // lock.
    if (optimization_engine) {
      optimization_engine->request_stop();
    }

    // Stop the hit tracker fully here: its flush thread never takes
    // the cache gate, so joining it under the exclusive lock neither deadlocks
    // nor races a concurrent operation (all of them are excluded by this
    // lock).  Its final flush runs against still-open volumes.
    if (hit_tracker) {
      hit_tracker->stop();
    }

    // Detach the syncer; it is joined in phase 2, outside the lock (its sync
    // pass takes the shared lock).  Volumes stay open until phase 3.
    return std::move(directory_syncer);
  }

  // Phases 2 and 3; the caller does NOT hold the gate.
  void finish_teardown(std::unique_ptr<DirectorySyncer> syncer) {
    // Phase 2: join the threads whose bodies re-enter the Cache under the
    // shared lock.  Safe to touch these pointers without the lock: `stopping`
    // is set and start()/add_volume() are gated, so nothing mutates them.
    if (optimization_engine) {
      optimization_engine->join_threads();
    }
    if (syncer) {
      syncer->stop();
      syncer.reset();
    }

    // Phase 3: no background thread can reach the volumes anymore.
    GateExclusive lock(gate);

    // latch every outstanding anchor as torn BEFORE the stripes
    // are freed by close() — handles from this generation gate their
    // stripe-touching paths (release_borrow, the checked renews) on it, and
    // the latch survives a later start() re-arming Volume::_teardown.
    for (auto &anchor_set : read_anchors) {
      for (auto &anchor : anchor_set) {
        anchor->torn.store(true, std::memory_order_seq_cst);
      }
    }
    for (auto &volume : volumes) {
      volume->set_read_anchors(nullptr, 0);  // detach before close
      volume->close();
    }
    // Drop the Cache's anchor refs; handles still open keep their own and
    // continue to pin the closed Volume + its mapping until they close.
    // (Kept installed on the fork-child stop() path, where no gate is
    // held: reads are already denied by running=false there, and leaving
    // the slots intact is safer for any straggler thread in the child.)
    read_anchors.clear();

    running = false;
    stopping = false;
  }

  // The open volumes as reclaim_directory() takes them; nullopt when the
  // file of one is not known or belongs to another process (attach_only), in
  // which case nothing may be removed.  The caller holds the gate.
  [[nodiscard]] std::optional<std::vector<ReclaimLiveVolume>>
  reclaim_live_volumes() const {
    std::vector<ReclaimLiveVolume> live;
    live.reserve(volumes.size());
    for (size_t i = 0; i < volumes.size(); ++i) {
      const Volume &volume = *volumes[i];
      if (!volume.is_open() || volume.config().attach_only) {
        return std::nullopt;
      }
      ReclaimLiveVolume entry;
      entry.configured_path = volume_files[i].configured_path;
      entry.file_path = volume_files[i].file_path;
      entry.tier = volume_files[i].tier;
      entry.lock_degraded = volume.lock_degraded_open();
      if (volume.config().owner) {
        entry.owner_uid = volume.config().owner->uid;
      }
      const auto identity = volume.backing_identity();
      if (!identity) {
        return std::nullopt;
      }
      entry.identity = *identity;
      live.push_back(std::move(entry));
    }
    return live;
  }
};

Cache::Cache() : _impl(std::make_unique<Impl>()) {
  // From the first Cache on, a fork() is visible to the library (fork_epoch)
  // and waits for the background passes (see fork_gate.hpp).
  install_fork_handlers();
  _impl->plugin_manager = std::make_unique<PluginManager>();
}

Cache::Cache(const CacheConfig &config) : Cache() {
  _impl->config = config;

  if (config.ram_cache_size > 0) {
    _impl->ram_cache =
        RamCache::create(config.ram_cache_type, config.ram_cache_size);
  }

  if (config.enable_hit_tracking) {
    HitTrackerConfig hit_config;
    hit_config.flush_interval = config.hit_flush_interval;
    hit_config.flush_threshold = config.hit_flush_threshold;
    hit_config.enable_background_flush = true;
    _impl->hit_tracker = std::make_shared<HitTracker>(hit_config);
  }

  if (config.alternate_selector) {
    _impl->plugin_manager->set_alternate_selector(config.alternate_selector);
  }

  if (config.optimization_config.enabled) {
    _impl->optimization_engine =
        std::make_unique<OptimizationEngine>(config.optimization_config, this);
  }
}

Cache::~Cache() { stop(); }

std::expected<std::unique_ptr<Cache>, CacheError> Cache::create(
    const CacheConfig &config) {
  auto cache = std::make_unique<Cache>(config);
  return cache;
}

namespace {

// On-disk file suffix for the small-tier volume, appended to the default
// volume's path so integrators only configure one path.
constexpr const char *kSmallTierPathSuffix = ".small";

struct SmallTierSizes {
  size_t default_size;
  size_t small_size;
};

// Small-tier carve-out sizing (CacheConfig::small_tier_percent).
//
// Returns the (default, small) volume sizes, or nullopt when the small tier
// cannot be enabled for this total.  There is no logging facility, so a
// too-small total gracefully disables the tier (single-volume behavior)
// instead of failing — kSmall operations then fall back to default routing.
//
// Rules:
//   - percent is clamped to [1, 50].
//   - The small volume is sized in WHOLE stripes: k stripes of
//     kMinStripeSize plus the volume header, with k the configured share
//     rounded to the nearest stripe count.  Its explicit-stripe geometry
//     (compute_stripe_geometry in volume.cpp) rounds the stripe count down,
//     leaving any tail unused, so sizing it to anything but a whole number of
//     stripes plus the header wasted up to one stripe of configured space.
//     The default volume takes the rest on the auto geometry, which tiles it
//     with no tail.
//   - k is at least min_stripes: 1, except in multi-process mode where it is
//     total_processes: stripe i is writable only by process
//     i % total_processes, so a small volume with fewer stripes than
//     processes would leave some processes permanently unable to write
//     small-tier entries (their writes would all be rejected NotOwned and
//     dropped — strictly worse than the default tier, where every process
//     owns its 1/N share of stripes).  Growing the stripe count to
//     total_processes restores exactly the default tier's per-process write
//     ownership model; the cost is a larger small-volume floor.
//   - The remainder must leave the default volume at least one
//     kMinStripeSize stripe: k shrinks toward min_stripes until it does, and
//     the tier is disabled when even min_stripes does not fit.
std::optional<SmallTierSizes> compute_small_tier_sizes(
    size_t total_size, uint32_t percent, const MultiProcessConfig &mp_config) {
  if (percent == 0 || total_size == 0) {
    return std::nullopt;
  }
  const uint32_t pct = std::clamp<uint32_t>(percent, 1, 50);

  const size_t min_stripes =
      mp_config.enabled ? std::max<size_t>(mp_config.total_processes, 1) : 1;
  const size_t default_floor = kMinStripeSize + VolumeHeader::kSize;

  // total_size / 100 first to avoid overflow on very large totals.
  const size_t share = total_size / 100 * pct;
  size_t stripes =
      std::max((share + kMinStripeSize / 2) / kMinStripeSize, min_stripes);
  const auto small_size = [&] {
    return stripes * kMinStripeSize + VolumeHeader::kSize;
  };
  while (stripes > min_stripes && (total_size < small_size() ||
                                   total_size - small_size() < default_floor)) {
    --stripes;
  }
  if (total_size < small_size() || total_size - small_size() < default_floor) {
    return std::nullopt;  // Too small to host both tiers — disable gracefully.
  }
  return SmallTierSizes{total_size - small_size(), small_size()};
}

// Opens a volume for Cache::start().  A failure another process causes for a
// moment (Volume::OpenRetry) is retried; every other one, above all a reset
// refused for a live peer, is returned at once.  The last attempt accepts an
// open without the lifetime lock when the lock call keeps failing with an
// error that proves nothing: a cache without it is better than no cache.
//
// A file that was removed during its open is not worth a pause for an opener
// that may create it: it is gone, and the next open finds or creates another
// one.  Where a cleanup runs while the cache is opened and closed all the time,
// that can happen more often in a row than there are retries.  So such an open
// is repeated at once and does not count as a retry, until `deadline` and at
// most `reopens_left` times, which all volumes of a start share.  After that it
// is retried like the others.  An opener that only attaches (without a size, or
// attach_only) always pauses: the owner needs time to create the file again.
//
// The wait for other openers ends at the deadline of the whole start
// (CacheConfig::open_wait_limit), and running into it is not retried.  So other
// processes can delay a start by at most that, plus the five pauses here for
// each volume and the time the opens themselves take.
constexpr int kOpenRetries = 5;
constexpr std::chrono::milliseconds kOpenRetryDelay{20};
constexpr int kReopensPerStart = 100;

std::expected<void, CacheError> open_with_retries(
    Volume &volume, std::chrono::steady_clock::time_point deadline,
    int &reopens_left) {
  int retries_left = kOpenRetries;
  for (;;) {
    volume.set_unlocked_open_on_ambiguous_lock(retries_left == 0);
    auto result = volume.open();
    if (result) {
      return result;
    }
    const Volume::OpenRetry reason = volume.last_open_retry();
    if (reason == Volume::OpenRetry::kFileRemoved && reopens_left > 0 &&
        std::chrono::steady_clock::now() < deadline) {
      --reopens_left;
      continue;
    }
    if (retries_left == 0 || reason == Volume::OpenRetry::kNone) {
      return result;
    }
    --retries_left;
    std::this_thread::sleep_for(kOpenRetryDelay);
  }
}

const char *reclaim_class_name(ReclaimClass cls) {
  switch (cls) {
    case ReclaimClass::kSupersededFormat:
      return "other cache file format";
    case ReclaimClass::kLegacy:
      return "legacy file name";
    case ReclaimClass::kOrphan:
      return "no longer used";
  }
  return "unknown";
}

uint64_t total_bytes(const std::vector<ReclaimedFile> &files) {
  uint64_t bytes = 0;
  for (const ReclaimedFile &file : files) {
    bytes += file.bytes;
  }
  return bytes;
}

}  // namespace

std::expected<void, CacheError> Cache::add_volume(const std::string &path,
                                                  size_t size) {
  VolumeConfig config;
  config.path = path;
  config.size = size;
  return add_volume(config);
}

std::expected<void, CacheError> Cache::add_volume(const VolumeConfig &config) {
#ifdef _WIN32
  // Converting such a path throws, here or at the first use of the file.
  if (std::wstring wide; !utf8_path_to_wide(config.path, wide)) {
    std::fprintf(stderr, "cyclone: the volume path is not valid UTF-8\n");
    return make_unexpected(CacheError::InvalidConfiguration);
  }
#endif

  GateExclusive lock(_impl->gate);

  if (_impl->running || _impl->stopping) {
    return make_unexpected(CacheError::Busy);
  }

  // Which file to attach to follows from the size.  Without one the newest
  // file would be taken, which attach_only promises not to do.  And without
  // multi-process mode the directories are not shared: this cache would not
  // see the owner's entries and would write over them.
  if (config.attach_only &&
      (config.size == 0 || !_impl->config.multi_process_config.enabled)) {
    return make_unexpected(CacheError::InvalidConfiguration);
  }

  // Small-object tier carve-out: when configured, the FIRST added default
  // volume is split into a default volume (remainder) and a physically
  // separate small volume at "<path>.small".  Each volume is its own file
  // with its own header/directory, so there is no on-disk format change:
  // existing caches open unchanged when the feature is off.  When the
  // feature is turned ON for an existing cache, the old volume file keeps
  // its (resharded) data as the default tier; entries previously written to
  // the default volume are simply one-time cold-start misses when later read
  // with Tier::kSmall.
  //
  // Requires an explicit size: with size == 0 the volume size is only
  // resolved from the file at open(), too late to compute the split — the
  // tier stays disabled in that case.
  if (_impl->volumes.empty() && config.tier == Tier::kDefault &&
      _impl->config.small_tier_percent > 0) {
    auto sizes =
        compute_small_tier_sizes(config.size, _impl->config.small_tier_percent,
                                 _impl->config.multi_process_config);
    if (sizes) {
      VolumeConfig default_config = config;
      default_config.size = sizes->default_size;
      auto result = add_volume_locked(default_config);
      if (!result) {
        return result;
      }

      VolumeConfig small_config = config;
      small_config.tier = Tier::kSmall;
      small_config.path = config.path + kSmallTierPathSuffix;
      small_config.size = sizes->small_size;
      // Minimum-size stripes maximize the stripe count, which (a) spreads
      // per-process write ownership in multi-process mode and (b) keeps the
      // wraparound/eviction granularity fine for small objects.
      small_config.stripe_size = kMinStripeSize;
      return add_volume_locked(small_config);
    }
    // compute_small_tier_sizes() declined the split: fall through to
    // single-volume behavior with the small tier disabled.
  }

  return add_volume_locked(config);
}

std::expected<void, CacheError> Cache::add_volume_locked(
    const VolumeConfig &config) {
  // Multi-process durability is provided by the periodic DirectorySyncer
  // (Volume::sync_directory), NOT by a per-write fsync.  Forcing sync_on_write
  // in multi-process mode made every metadata write fsync the shared volume
  // inode, collapsing concurrent writers into serialized jbd2 journal commits
  // (an fsync convoy) that stalled the integrator's serving path.
  // The periodic sync bounds the crash-loss window and the CRC-32C read
  // gauntlet (forced on below) downgrades any torn/unsynced entry to a cache
  // miss, so dropping the per-write fsync loses no durability guarantee that
  // matters for a reconstructible best-effort cache.  Integrators may still
  // opt into per-write fsync explicitly via VolumeConfig::sync_on_write.
  VolumeConfig vol_config = config;
  // Structural-fingerprint the cache filename (upgrade safety): encode on-disk
  // FORMAT + GEOMETRY into the name so peers whose binaries disagree on layout
  // resolve to DIFFERENT files and never share one on-disk ring during an
  // overlapping upgrade (see fingerprint_cache_path in volume.cpp).  This is
  // the SOLE volume chokepoint -- the default, ".small" and single-volume
  // configs each arrive here with their OWN fully-resolved {size, stripe_size}
  // and the C API routes through add_volume() -> here -- so fingerprinting
  // once, before the Volume is constructed/opened below, covers every mode
  // uniformly.  The ".small" sibling arrives path-suffixed with its own small
  // size + minimum stripe_size, so it gets its own distinct geohash.
  // mmap_directory tracks multi_process_config.enabled, which selects the
  // mmap'd on-disk directory.
  vol_config.path = fingerprint_cache_path(
      vol_config.path, vol_config.size, vol_config.stripe_size,
      _impl->config.multi_process_config.enabled, vol_config.tier);
  vol_config.verify_checksum_on_read = _impl->config.verify_checksum_on_read;
  // Large-document readahead threshold: configured on CacheConfig, applied
  // by the volume's disk read path (see VolumeConfig::readahead_min_bytes).
  vol_config.readahead_min_bytes = _impl->config.readahead_min_bytes;
  vol_config.cold_readahead_min_bytes = _impl->config.cold_readahead_min_bytes;
  vol_config.sequential_readahead_bytes =
      _impl->config.sequential_readahead_bytes;
  // Tail fill on write (opt-in): configured on CacheConfig, applied by the
  // volume's write path (see VolumeConfig::fill_large_document_tail).
  vol_config.fill_large_document_tail = _impl->config.fill_large_document_tail;
  // Write-behind (opt-in): applied by the volume's commit paths after the
  // commit (see VolumeConfig::write_behind).
  vol_config.write_behind = _impl->config.write_behind;
  // Lease-pinning knobs are configured on CacheConfig.
  vol_config.read_lease_duration = _impl->config.read_lease_duration;
  vol_config.lease_wrap_ceiling = _impl->config.lease_wrap_ceiling;
  // Alternate-chain shadow bound: the kill switch is configured on
  // CacheConfig (see VolumeConfig::unlink_superseded_alternates).
  vol_config.unlink_superseded_alternates =
      _impl->config.unlink_superseded_alternates;
  // Eviction mode: configured on CacheConfig, persisted per volume at
  // creation (see VolumeConfig::wrap_retention).
  vol_config.wrap_retention = _impl->config.wrap_retention;
  // Per-object size bound: configured on CacheConfig, enforced by the
  // volume at the write entry (see VolumeConfig::max_object_size).
  vol_config.max_object_size = _impl->config.max_object_size;
  // Cross-process RAM coherence: configured on CacheConfig, enforced
  // by the volume's read path (see VolumeConfig::cross_process_ram_coherence).
  vol_config.cross_process_ram_coherence =
      _impl->config.cross_process_ram_coherence;
  if (_impl->config.multi_process_config.enabled) {
    // Force read-side checksum verification: a persistent directory can
    // surface a torn 10-byte DirEntry after a crash/power loss, and the CRC-32C
    // check in the read gauntlet is what downgrades such an entry to a cache
    // miss instead of serving garbage.  (enable_checksum is already
    // hard-required for multi-process in start().)
    vol_config.verify_checksum_on_read = true;
  }

  if (vol_config.tier == Tier::kSmall && _impl->small_volume != nullptr) {
    return make_unexpected(CacheError::InvalidConfiguration);
  }

  // Pass multi-process config from CacheConfig to Volume
  auto volume =
      std::make_shared<Volume>(vol_config, _impl->config.multi_process_config);

  // The small volume deliberately does NOT share the RAM cache: RAM cache
  // entries are keyed by (CacheKey, AlternateId) with no tier dimension, so
  // sharing would let the same key cross tiers (breaking the physical
  // keyspace separation) and a default-tier overwrite would invalidate a
  // small-tier RAM entry.  Small-tier reads are served through the mmap'd
  // volume (OS page cache); integrators targeting this tier typically front
  // it with their own in-memory layer anyway.
  if (_impl->ram_cache && vol_config.tier == Tier::kDefault) {
    volume->set_ram_cache(_impl->ram_cache);
  }

  // Same exclusion for the hit tracker: its keyspace is (CacheKey,
  // AlternateId) with no tier dimension, and the flush callback resolves
  // first-match-wins across volumes — with the same key in both tiers,
  // small-tier read hits would be applied to the DEFAULT entry's persisted
  // hit count while the small entry's never flush.  Hit prioritization also
  // serves nothing on the small tier (FIFO-wrap metadata; no hit-driven
  // policy consumes the counts there).
  if (_impl->hit_tracker && vol_config.tier == Tier::kDefault) {
    volume->set_hit_tracker(_impl->hit_tracker);
  }

  Volume *raw = volume.get();
  _impl->volumes.push_back(std::move(volume));
  _impl->volume_files.push_back(
      {config.path, vol_config.path, vol_config.tier});
  if (vol_config.tier == Tier::kSmall) {
    _impl->small_volume = raw;
  } else {
    _impl->default_volumes.push_back(raw);
  }
  return {};
}

std::expected<void, CacheError> Cache::start() {
  // A forked child that already stop()ped this inherited Cache: the
  // components it abandoned cannot be brought back (see stop()), and the
  // gate may not be touched.  A child that wants background threads of its
  // own creates a new Cache.
  if (_impl->abandoned_after_fork.load(std::memory_order_acquire)) {
    return make_unexpected(CacheError::Closed);
  }

  std::expected<void, CacheError> started;
  std::unique_ptr<DirectorySyncer> syncer;
  {
    GateExclusive lock(_impl->gate);

    if (_impl->running || _impl->stopping) {
      return make_unexpected(CacheError::Busy);
    }

    try {
      started = start_locked();
#if CYCLONE_CACHE_FORCED_UNWIND
    } catch (abi::__forced_unwind &) {
      throw;  // Thread cancellation; must not be swallowed.
#endif
    } catch (...) {
      // Out of threads or memory.
      started = make_unexpected(CacheError::InternalError);
    }
    if (started) {
      return started;
    }

    // Undo what did start, as stop() does.  `stopping` keeps every other
    // start() and add_volume() out until that is done.
    _impl->stopping = true;
    syncer = _impl->begin_teardown();
  }
  _impl->finish_teardown(std::move(syncer));
  return started;
}

std::expected<void, CacheError> Cache::start_locked() {
  // Validate multi-process configuration
  const auto &mp_config = _impl->config.multi_process_config;
  if (mp_config.enabled) {
    if (!mp_config.is_valid()) {
      return make_unexpected(CacheError::InvalidConfiguration);
    }
    // Multi-process requires checksums for torn read detection
    if (!_impl->config.enable_checksum) {
      return make_unexpected(CacheError::InvalidConfiguration);
    }
  }

  // Validate the optimization engine's config up front as well, before any
  // volume is opened or background thread started (OptimizationEngine::
  // start() re-checks it; see OptimizationConfig::is_valid()).
  if (_impl->optimization_engine &&
      !_impl->config.optimization_config.is_valid()) {
    return make_unexpected(CacheError::InvalidConfiguration);
  }

  // Two ways to ask for old files to be removed, with different rules.
  if (_impl->config.gc_superseded_on_start &&
      _impl->config.reclaim_policy != ReclaimPolicy::kOff) {
    return make_unexpected(CacheError::InvalidConfiguration);
  }

  // The files beside a volume this cache only attaches to are its owner's.
  if ((_impl->config.gc_superseded_on_start ||
       _impl->config.reclaim_policy != ReclaimPolicy::kOff) &&
      std::ranges::any_of(_impl->volumes, [](const auto &volume) {
        return volume->config().attach_only;
      })) {
    return make_unexpected(CacheError::InvalidConfiguration);
  }

  // One limit for all volumes together.
  std::chrono::milliseconds open_wait = _impl->config.open_wait_limit;
  if (open_wait <= std::chrono::milliseconds::zero()) {
    uint64_t bytes = 0;
    for (const auto &volume : _impl->volumes) {
      bytes += volume->initialization_bytes();
    }
    open_wait = Volume::automatic_open_wait(bytes);
  }
  // A limit beyond the clock's range must not wrap around.
  constexpr std::chrono::hours kNoLimit{24 * 365};
  const auto open_deadline =
      std::chrono::steady_clock::now() +
      std::min<std::chrono::milliseconds>(open_wait, kNoLimit);

  int reopens_left = kReopensPerStart;
  for (auto &volume : _impl->volumes) {
    volume->set_open_wait(open_deadline, open_wait);
    auto result = open_with_retries(*volume, open_deadline, reopens_left);
    if (!result) {
      return result;  // start() closes the volumes
    }
    if (volume->lock_degraded_open()) {
      _impl->lock_degraded_opens.fetch_add(1, std::memory_order_relaxed);
      std::fprintf(stderr,
                   "cyclone: opened volume %s without a working lock on it: "
                   "the lock call keeps failing; other processes may not see "
                   "that the file is in use\n",
                   volume->config().path.c_str());
    }
  }

#ifndef _WIN32
  // Opt-in startup disk hygiene: reclaim SUPERSEDED structural-fingerprint
  // cache files (see gc_superseded_volumes in volume.cpp).  Runs ONLY here --
  // AFTER every volume above opened+locked (a partial open already returned
  // above, so GC never runs on a partial cache), and BEFORE _impl->running is
  // published -- so the live keep-set and the per-volume shared lifetime locks
  // are all in place.  POSIX-only and fail-closed: it never deletes a
  // live/locked/legacy/ foreign file and never fails start().
  if (_impl->config.gc_superseded_on_start) {
    std::vector<Volume *> live;
    live.reserve(_impl->volumes.size());
    for (auto &volume : _impl->volumes) {
      live.push_back(volume.get());
    }
    gc_superseded_volumes(live);
  }
#endif

  // CacheConfig::reclaim_policy, at the same point and for the same reason:
  // every volume is open and locked.  Never orphans: another cache may be
  // about to open its file in this directory.
  if (_impl->config.reclaim_policy == ReclaimPolicy::kSuperseded) {
    if (const auto live = _impl->reclaim_live_volumes()) {
      std::set<std::string> dirs;
      for (const ReclaimLiveVolume &volume : *live) {
        const std::string dir =
            path_to_utf8(utf8_to_path(volume.configured_path).parent_path());
        dirs.insert(dir.empty() ? "." : dir);
      }
      for (const std::string &dir : dirs) {
        const auto removed =
            reclaim_directory(dir, *live, /*complete=*/false, ReclaimOptions{});
        for (const ReclaimedFile &file : removed) {
          std::fprintf(
              stderr, "cyclone: removed old cache file %s (%llu bytes, %s)\n",
              file.path.c_str(), static_cast<unsigned long long>(file.bytes),
              reclaim_class_name(file.cls));
        }
        _impl->reclaimed_bytes.fetch_add(total_bytes(removed),
                                         std::memory_order_relaxed);
      }
    }
  }

  // Size-weighted default routing (select_volume): every volume is open
  // here, so an unsized one has its size.
  _impl->route_cum_bytes.clear();
  _impl->route_cum_bytes.reserve(_impl->default_volumes.size());
  uint64_t cum_bytes = 0;
  for (const Volume *volume : _impl->default_volumes) {
    cum_bytes += volume->stripe_bytes();
    _impl->route_cum_bytes.push_back(cum_bytes);
  }

  // (re)build the read-handle anchors — every open() above may
  // have created a fresh MappedFile, so anchors from a previous
  // start()/stop() cycle would pin the wrong mapping.
  _impl->read_anchors.clear();
  _impl->read_anchors.reserve(_impl->volumes.size());
  for (auto &volume : _impl->volumes) {
    _impl->read_anchors.push_back(volume->make_read_anchors());
    auto &slots = _impl->read_anchors.back();
    volume->set_read_anchors(slots.data(), slots.size());
  }

  // Start hit tracker with flush callback
  // Implement actual hit count persistence
  if (_impl->hit_tracker) {
    auto *impl = _impl.get();  // Capture raw pointer for callback

    // Register batch-done callback BEFORE start() to avoid a data race:
    // start() spawns the background flush thread, which reads
    // _batch_done_callback in flush_now().  Setting the callback after start()
    // would be a race.
    //
    // The fsync after a flush cycle is opt-in
    // (CacheConfig::fsync_after_hit_flush, default off).  Hit counts are
    // stored through the shared volume mapping, so peers that map the same
    // file see them at once on Linux, macOS and Windows.  Durability is owned
    // by the DirectorySyncer below, in multi-process mode only: a pass every
    // directory_sync_interval and a final pass on stop() (Volume::close()
    // does not sync).  Otherwise hit counts reach disk through ordinary
    // writeback.  Readers validate magic, key and CRC, so an unsynced hit
    // count can only be lost, never misread.  A per-cycle fsync
    // forced writeback of every dirty page in the volume once per
    // hit_flush_interval for no correctness gain.  It remains for volume files
    // shared through a filesystem without coherent shared mappings (some
    // network and virtualised filesystems).  Do not drop the DirectorySyncer
    // because of this one, or the other way round: they serve different
    // purposes.
    if (_impl->config.fsync_after_hit_flush) {
      _impl->hit_tracker->set_batch_done_callback([impl]() {
        for (auto &volume : impl->volumes) {
          (void)volume->fsync_volume();  // Best-effort; ignore errors
        }
        impl->flush_stats.hit_flush_fsyncs.fetch_add(1,
                                                     std::memory_order_relaxed);
      });
    }

    _impl->hit_tracker->start(
        [impl](const CacheKey &key, AlternateId alternate_id,
               uint32_t hit_delta, int64_t last_access_ms) {
          // Find the volume containing this key and update the hit count.
          // Default-tier volumes only: hit tracking is not wired on the
          // small tier (see add_volume_locked), and the tracker keyspace has
          // no tier dimension — resolving against the small volume could
          // misattribute a default-tier delta to a same-key small entry.
          // The first volume that has the key takes the delta.  In a cache
          // with several volumes that can be a stale copy, written before
          // keys were routed by size, until it ages out.
          for (auto *volume : impl->default_volumes) {
            auto result = volume->update_hit_count_sync(
                key, alternate_id, hit_delta, last_access_ms);
            if (result.has_value()) {
              impl->flush_stats.hit_flush_successes.fetch_add(
                  1, std::memory_order_relaxed);
              impl->flush_stats.hit_flush_total_delta.fetch_add(
                  hit_delta, std::memory_order_relaxed);
              return true;  // Persisted.
            }
            if (result.error() == CacheError::Busy) {
              // The document is here, but the cross-process write lock was
              // contended or a wrap raced the resolve, so the delta was
              // DROPPED (hit counts are best-effort by contract).  Count the
              // drop honestly -- do NOT inflate successes/total_delta with a
              // delta that never landed -- and stop: it is handled, not
              // lost-to-eviction, so there is no point trying other volumes.
              impl->flush_stats.hit_flush_lock_contended.fetch_add(
                  1, std::memory_order_relaxed);
              return true;
            }
            // Not found in this volume - try the next.
          }
          // Key not found in any volume - this can happen if the document was
          // evicted
          impl->flush_stats.hit_flush_failures.fetch_add(
              1, std::memory_order_relaxed);
          return false;
        });
  }

  // Start periodic directory sync for persistent (mmap'd) directories.
  // This is an owned duty, not a side effect: the opt-in HitTracker flush
  // fsync (fsync_after_hit_flush, default off) happens to cover the directory
  // on Linux, but only when it is on, hit tracking is enabled AND hits were
  // flushed that cycle.  See Volume::sync_directory().
  if (mp_config.enabled && _impl->config.directory_sync_interval.count() > 0) {
    auto *impl = _impl.get();  // Capture raw pointer for callback
    _impl->directory_syncer = std::make_unique<DirectorySyncer>(
        _impl->config.directory_sync_interval, [impl]() {
          // Hold the volume-list lock (shared) across the whole pass:
          // volume close and list mutation happen under the exclusive
          // lock, so a sync pass can never observe a dying Volume.  Cache
          // teardown joins this thread OUTSIDE the lock (see
          // Cache::stop()), so this acquisition cannot deadlock with it.
          std::shared_lock lock(impl->reader_gate());
          for (auto &volume : impl->volumes) {
            (void)volume->sync_directory();  // Best-effort; counts errors
          }
        });
    _impl->directory_syncer->start();
  }

  // Start optimization engine
  if (_impl->optimization_engine) {
    // The config was validated above, so only a thread that cannot be started
    // fails here, with an exception.
    auto engine_started = _impl->optimization_engine->start();
    if (!engine_started) {
      return engine_started;
    }
  }

#ifndef _WIN32
  // Record the process that owns the just-started background threads, so a
  // forked child can detect in stop() that it does not own them (see stop()).
  _impl->owner_pid.store(static_cast<long>(::getpid()),
                         std::memory_order_relaxed);
#endif
  _impl->owner_epoch.store(fork_epoch(), std::memory_order_release);

  _impl->running = true;
  return {};
}

void Cache::stop() {
#ifndef _WIN32
  // Fork-safety (regression tests "Cache teardown is fork-safe in a forked
  // child" and tests/integration/test_fork_storm.cpp): if this is not the
  // process that start()ed the background threads, we were inherited across
  // fork(). The threads do not exist in this process, and the condition
  // variables inside the thread-owning components (OptimizationEngine + its
  // WorkQueue) were fork-copied while threads in the owning process waited
  // on them. Running their destructors here calls pthread_cond_destroy on
  // such a condvar, which blocks forever; joining a thread that does not
  // exist never returns either. Abandon (leak) those components so their
  // destructors never run; the OS reclaims the memory on process exit, and
  // the owning process performs the real teardown.
  //
  // We intentionally do NOT take the cache gate on this path, or on any
  // later call: nothing here needs it, and a child must never depend on the
  // state of a lock it inherited. (The fork gate keeps the library's own
  // threads from holding it across a fork; an application thread still
  // could.) That is why the "already abandoned" check comes FIRST: the
  // destructor calls stop() again after an explicit stop(), by then
  // `running` is false, and falling through to the ordinary path below
  // would take the gate exclusively.
  //
  // owner_pid is written under the gate in start() and not changed while
  // the cache runs; it is atomic so this gate-free read is race-free.
  //
  // A PID can be reused (a grandchild in a PID namespace may get its
  // ancestor's), so the fork epoch decides as well: it moves in every forked
  // child whatever the PIDs say.  The PID comparison stays for a process
  // whose fork handlers could not be registered (the epoch then never moves).
  if (_impl->abandoned_after_fork.load(std::memory_order_acquire)) {
    return;
  }
  const long owner_pid = _impl->owner_pid.load(std::memory_order_relaxed);
  if (_impl->running &&
      ((owner_pid != 0 && owner_pid != current_pid()) ||
       _impl->owner_epoch.load(std::memory_order_acquire) != fork_epoch())) {
    if (_impl->abandoned_after_fork.exchange(true, std::memory_order_acq_rel)) {
      return;  // Another thread of this child got here first.
    }
    // unique_ptr::release() abandons the OptimizationEngine without destroying
    // it (skips ~OptimizationEngine -> ~WorkQueue -> pthread_cond_destroy).
    (void)_impl->optimization_engine.release();
    // Same for the DirectorySyncer: its thread does not exist in this
    // process, so stop() would spin against a join that can never happen.
    (void)_impl->directory_syncer.release();
    // For the shared_ptr, stash a copy on the heap so the refcount never
    // reaches zero here and ~HitTracker (which would join a thread that does
    // not exist in this process) never runs.
    if (_impl->hit_tracker) {
      new std::shared_ptr<HitTracker>(_impl->hit_tracker);
      _impl->hit_tracker.reset();
    }
    _impl->running = false;
    return;
  }
#endif

  // Teardown protocol (fixes a latent thread-teardown race + deadlock
  // class).  Two hazards, resolved across three phases:
  //
  //   * DEADLOCK — the optimization workers and the directory syncer re-enter
  //     the Cache under the cache gate (workers via read_sync()'s shared lock,
  //     the syncer's pass via its own shared lock).  Joining them while this
  //     thread holds the EXCLUSIVE lock deadlocks.  So their joins run in
  //     phase 2, with no lock held.  (The older bounded join masked this by
  //     abandoning a stalled thread on timeout — which then dereferenced
  //     volumes freed by ~Cache: the heap-UAF this fix removes.)
  //   * RACE with in-flight operations — but the join must not run so late
  //     that a concurrent writer feeds a half-torn-down engine.  So intake is
  //     quiesced UNDER the lock in phase 1 (engine->request_stop()), before
  //     the lock is dropped for the phase-2 joins.
  //
  // Phases: (1) under the lock — claim teardown, quiesce engine intake, fully
  // stop the hit tracker (its thread never takes the cache gate), detach the
  // syncer; (2) no lock — join the engine workers/monitor and the syncer;
  // (3) under the lock — close volumes and clear the flags.
  std::unique_ptr<DirectorySyncer> syncer;
  {
    GateExclusive lock(_impl->gate);

    if (!_impl->running || _impl->stopping) {
      return;
    }
    _impl->stopping = true;  // Single-flight; `running` stays true so
                             // start()/add_volume() remain Busy-gated.

    syncer = _impl->begin_teardown();
  }
  _impl->finish_teardown(std::move(syncer));
}

bool Cache::is_running() const { return _impl->running; }

// Route a key to its volume.  Tier::kSmall goes to the dedicated small
// volume when the small tier is enabled; otherwise (and for Tier::kDefault)
// keys hash-route over the default-role volumes only — the small volume
// never participates in default hash routing.  The fallback lets integrators
// pass a tier unconditionally regardless of configuration.
//
// Default routing is weighted by size and independent of the stripe choice:
// the volume comes from route_hash() (a mix of the whole digest), the stripe
// inside it from segment_hash() (digest bytes 0..3).  Routing both on
// segment_hash() modulo a count let a volume reach only
// 1/gcd(volumes, stripes) of its stripes.  The hash is mapped onto the total
// stripe bytes and the key goes to the first volume whose cumulative stripe
// bytes exceed that point, so each volume takes a share of keys equal to its
// share of the space.  Every process sharing the files must therefore add
// the same volumes, in the same order, with the same sizes.  A single default
// volume, which is what the C API creates, skips all of it.
static Volume *select_volume(const std::vector<Volume *> &default_volumes,
                             const std::vector<uint64_t> &route_cum_bytes,
                             Volume *small_volume, const CacheKey &key,
                             Tier tier) {
  if (tier == Tier::kSmall && small_volume != nullptr) {
    return small_volume;
  }
  if (default_volumes.size() <= 1) {
    return default_volumes.empty() ? nullptr : default_volumes.front();
  }
  if (route_cum_bytes.size() != default_volumes.size() ||
      route_cum_bytes.back() == 0) {
    return default_volumes.front();  // not started (callers check running)
  }
  return default_volumes[route_default_volume(key.route_hash(),
                                              route_cum_bytes)];
}

// Acquire shared lock, verify running, select volume — common guard for all
// public sync API methods.  Returns the volume or an error.
std::expected<std::pair<std::shared_lock<std::shared_mutex>, Volume *>,
              CacheError>
Cache::lock_and_select(const CacheKey &key, Tier tier) const {
  std::shared_lock lock(_impl->reader_gate());
  // Deny new operations the moment teardown is claimed (stopping), not just
  // after it completes (running).  stop() drops the exclusive lock between its
  // phases to join background threads; gating on `stopping` here
  // ensures no new WriteHandle/ReadHandle is granted during that window, so a
  // handle's lock-free commit can never race Volume::close() destroying the
  // stripe it writes.  (All five operation entry points share this gate.)
  if (!_impl->running || _impl->stopping) {
    return make_unexpected(CacheError::NotInitialized);
  }
  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }
  return std::pair{std::move(lock), volume};
}

Task<std::expected<ReadHandle, CacheError>> Cache::open_read(
    const CacheKey &key, Tier tier) {
  std::shared_lock lock(_impl->reader_gate());
  if (!_impl->running || _impl->stopping) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume == nullptr) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  co_return co_await volume->open_read(key);
}

Task<std::expected<WriteHandle, CacheError>> Cache::open_write(
    const CacheKey &key, Tier tier) {
  return open_write(key, 0, tier);
}

Task<std::expected<WriteHandle, CacheError>> Cache::open_write(
    const CacheKey &key, uint64_t content_length, Tier tier) {
  std::shared_lock lock(_impl->reader_gate());
  if (!_impl->running || _impl->stopping) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume == nullptr) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  co_return co_await volume->open_write(key, content_length);
}

Task<std::expected<UpdateHandle, CacheError>> Cache::open_update(
    const CacheKey &key) {
  (void)key;
  co_return make_unexpected(CacheError::NotInitialized);
}

Task<std::expected<void, CacheError>> Cache::remove(const CacheKey &key,
                                                    Tier tier) {
  std::shared_lock lock(_impl->reader_gate());
  if (!_impl->running || _impl->stopping) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume == nullptr) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  co_return co_await volume->remove(key);
}

Task<std::expected<bool, CacheError>> Cache::exists(const CacheKey &key,
                                                    Tier tier) {
  std::shared_lock lock(_impl->reader_gate());
  if (!_impl->running || _impl->stopping) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume == nullptr) {
    co_return make_unexpected(CacheError::NotInitialized);
  }

  co_return co_await volume->exists(key);
}

std::expected<ReadHandle, CacheError> Cache::read_sync_unrecorded(
    const CacheKey &key, Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->read_sync(key);
}

std::expected<WriteHandle, CacheError> Cache::write_alternate_sync_unrecorded(
    const CacheKey &key, AlternateId alternate_id, uint64_t content_length,
    Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->write_alternate_sync(key, alternate_id, content_length);
}

std::expected<ReadHandle, CacheError> Cache::read_sync(const CacheKey &key,
                                                       Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  auto result = guard->second->read_sync(key);
  if (result && _impl->optimization_engine) {
    // Feed the load monitor from the hot read path: two relaxed atomic
    // increments on this thread's counter shard.  Without this its counters
    // stay zero and load shedding can never engage.
    _impl->optimization_engine->load_monitor().record_read_complete(
        result->content_length());
  }
  return result;
}

std::expected<WriteHandle, CacheError> Cache::write_sync(const CacheKey &key,
                                                         Tier tier) {
  return write_sync(key, 0, tier);
}

std::expected<WriteHandle, CacheError> Cache::write_sync(
    const CacheKey &key, uint64_t content_length, Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  auto result = guard->second->write_sync(key, content_length);
  if (result && _impl->optimization_engine) {
    // The commit runs later, on close(): the handle reports a successful
    // commit to the load monitor.  The reference is weak because a write
    // handle may outlive the Cache and its engine; a commit that lands
    // afterwards simply goes uncounted.
    Volume::set_commit_observer(
        *result, _impl->optimization_engine->load_monitor_shared());
  }
  return result;
}

std::expected<void, CacheError> Cache::remove_sync(const CacheKey &key,
                                                   Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->remove_sync(key);
}

std::expected<bool, CacheError> Cache::exists_sync(const CacheKey &key,
                                                   Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->exists_sync(key);
}

std::expected<std::vector<AlternateInfo>, CacheError>
Cache::list_alternates_sync(const CacheKey &key, Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->list_alternates_sync(key);
}

std::expected<WriteHandle, CacheError> Cache::write_alternate_sync(
    const CacheKey &key, AlternateId alternate_id, uint64_t content_length,
    Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  auto result =
      guard->second->write_alternate_sync(key, alternate_id, content_length);
  if (result && _impl->optimization_engine) {
    // Same load-monitor reporting as write_sync().
    Volume::set_commit_observer(
        *result, _impl->optimization_engine->load_monitor_shared());
  }
  return result;
}

std::expected<ReadHandle, CacheError> Cache::read_alternate_sync(
    const CacheKey &key, const StorageAlternateSelector &selector,
    const AlternateSelectionContext &ctx, Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  auto result = guard->second->read_alternate_sync(key, selector, ctx);
  if (result && _impl->optimization_engine) {
    // Same load-monitor reporting as read_sync().
    _impl->optimization_engine->load_monitor().record_read_complete(
        result->content_length());
  }
  return result;
}

std::expected<void, CacheError> Cache::remove_alternate_sync(
    const CacheKey &key, AlternateId alternate_id, Tier tier) {
  auto guard = lock_and_select(key, tier);
  if (!guard) return make_unexpected(guard.error());
  return guard->second->remove_alternate_sync(key, alternate_id);
}

void Cache::evict_from_ram_cache(const CacheKey &key, AlternateId id,
                                 Tier tier) {
  std::shared_lock lock(_impl->reader_gate());
  // With the small tier enabled, kSmall is intentionally a no-op: the small
  // volume has no RAM cache wired (see add_volume_locked).  With the tier
  // disabled, kSmall falls back to default routing like every other op.
  if (tier == Tier::kSmall && _impl->small_volume != nullptr) {
    return;
  }
  Volume *volume = select_volume(_impl->default_volumes, _impl->route_cum_bytes,
                                 _impl->small_volume, key, tier);
  if (volume != nullptr) {
    volume->evict_from_ram_cache(key, id);
  }
}

#ifdef CYCLONE_HTTP_PLUGIN
Task<std::expected<ReadHandle, CacheError>> Cache::open_read_http(
    const CacheKey &key, std::span<const std::byte> request_headers) {
  (void)request_headers;
  co_return co_await open_read(key);
}
#endif

CacheStats Cache::stats() const {
  std::shared_lock lock(_impl->reader_gate());
  CacheStats result = _impl->stats;

  // Snapshot atomic flush stats (updated from hit tracker background thread)
  result.hit_flush_successes =
      _impl->flush_stats.hit_flush_successes.load(std::memory_order_relaxed);
  result.hit_flush_failures =
      _impl->flush_stats.hit_flush_failures.load(std::memory_order_relaxed);
  result.hit_flush_total_delta =
      _impl->flush_stats.hit_flush_total_delta.load(std::memory_order_relaxed);
  result.hit_flush_fsyncs =
      _impl->flush_stats.hit_flush_fsyncs.load(std::memory_order_relaxed);
  if (_impl->hit_tracker) {
    result.hit_overload_drops = _impl->hit_tracker->dropped_overflow_hits();
  }
  result.hit_flush_lock_contended =
      _impl->flush_stats.hit_flush_lock_contended.load(
          std::memory_order_relaxed);

  result.reclaimed_bytes =
      _impl->reclaimed_bytes.load(std::memory_order_relaxed);
  result.lock_degraded_opens =
      _impl->lock_degraded_opens.load(std::memory_order_relaxed);

  bool have_wrap = false;
  for (const auto &volume : _impl->volumes) {
    auto vs = volume->stats();
    result.disk_cache_hits += vs.reads;
    // bytes_read and bytes_written are not currently tracked per-operation.
    // VolumeStats tracks reads/writes (count) and bytes_used (total), but
    // not per-operation byte counts.
    result.current_entries += vs.entry_count;
    result.current_bytes += vs.bytes_used;
    result.stripe_count += vs.stripe_count;
    result.stripe_bytes += vs.stripe_bytes;
    TierStats &tier = volume->config().tier == Tier::kSmall
                          ? result.small_tier
                          : result.default_tier;
    tier.entries += vs.entry_count;
    tier.bucket_full_evictions += vs.volume_bucket_full_evictions;
    tier.tag_collision_evictions += vs.volume_tag_collision_evictions;
    result.evictions += vs.evictions;
    result.directory_syncs += vs.directory_syncs;
    result.directory_sync_failures += vs.directory_sync_failures;
    result.fsyncs += vs.fsyncs;
    result.readahead_hints_issued += vs.readahead_hints_issued;
    result.cold_readahead_hints += vs.cold_readahead_hints;
    result.sequential_readahead_hints += vs.sequential_readahead_hints;
    result.recent_write_hint_skips += vs.recent_write_hint_skips;
    result.write_behind_ranges += vs.write_behind_ranges;
    result.write_behind_us += vs.write_behind_us;

    // Wrap-cadence telemetry: sum wrap counts; take the minimum interval
    // across volumes; last_* comes from the most recently wrapped volume.
    result.write_buffer_wraps += vs.wrap_count;
    if (vs.min_wrap_interval_ns != 0 &&
        (result.min_wrap_interval_ns == 0 ||
         vs.min_wrap_interval_ns < result.min_wrap_interval_ns)) {
      result.min_wrap_interval_ns = vs.min_wrap_interval_ns;
    }
    if (vs.wrap_count > 0 &&
        (!have_wrap || vs.last_wrap_age_ns < result.last_wrap_age_ns)) {
      have_wrap = true;
      result.last_wrap_age_ns = vs.last_wrap_age_ns;
      result.last_wrap_interval_ns = vs.last_wrap_interval_ns;
    }

    // Read-lease counters (process-local, summed across volumes).
    result.wraps_deferred_by_lease += vs.wraps_deferred_by_lease;
    result.writes_dropped_by_lease += vs.writes_dropped_by_lease;
    result.borrows_outstanding += vs.borrows_outstanding;
    result.wraps_forced_past_lease += vs.wraps_forced_past_lease;

    // Full-bucket evictions (process-local, summed).
    result.tag_collision_evictions += vs.tag_collision_evictions;
    result.bucket_full_evictions += vs.bucket_full_evictions;

    // Volumes whose reset gate degraded on a lock-less filesystem (gauge).
    result.volumes_with_degraded_reset_gate += vs.reset_gate_degraded;
    result.volumes_without_whole_file_map += vs.whole_file_map_failed;

    // Reset provenance (monotonic counters, summed across volumes).
    result.resets_under_degraded_gate += vs.resets_under_degraded_gate;
    result.resets_gate_verified += vs.resets_gate_verified;

    // Alternate-chain shadow bound (process-local, summed) -- except the
    // depth, which is a high-water MARK and therefore maxed, not summed.
    result.alternate_shadows_unlinked += vs.alternate_shadows_unlinked;
    result.alternate_splice_deferred += vs.alternate_splice_deferred;
    result.alternate_chain_resets += vs.alternate_chain_resets;
    result.alternate_max_chain_depth = std::max(
        result.alternate_max_chain_depth, vs.alternate_max_chain_depth);
    result.alternate_wrap_refusals += vs.alternate_wrap_refusals;

    // Cross-process RAM coherence (process-local, summed).
    result.ram_coherence_rejections += vs.ram_coherence_rejections;
    result.ram_coherence_put_rejections += vs.ram_coherence_put_rejections;

    // Wrap retention (process-local, summed).
    result.frontier_advances += vs.frontier_advances;
    result.advances_deferred_by_lease += vs.advances_deferred_by_lease;
    result.early_advances_skipped += vs.early_advances_skipped;
    result.retained_hits += vs.retained_hits;
    result.stamp_rejections += vs.stamp_rejections;
    result.alternates_carried_forward += vs.alternates_carried_forward;
    result.alternate_carry_bytes += vs.alternate_carry_bytes;
    result.alternates_carry_dropped += vs.alternates_carry_dropped;
    result.directory_read_timeouts += vs.directory_read_timeouts;
  }

  if (_impl->ram_cache) {
    auto rs = _impl->ram_cache->stats();
    result.ram_cache_hits = rs.hits;
    result.ram_cache_misses = rs.misses;
    result.ram_cache_bytes = rs.bytes_used;
  }

  return result;
}

void Cache::reset_stats() {
  GateExclusive lock(_impl->gate);
  _impl->stats = CacheStats{};
  _impl->flush_stats.hit_flush_successes.store(0, std::memory_order_relaxed);
  _impl->flush_stats.hit_flush_failures.store(0, std::memory_order_relaxed);
  _impl->flush_stats.hit_flush_total_delta.store(0, std::memory_order_relaxed);
  _impl->flush_stats.hit_flush_fsyncs.store(0, std::memory_order_relaxed);
  _impl->flush_stats.hit_flush_lock_contended.store(0,
                                                    std::memory_order_relaxed);
  _impl->reclaimed_bytes.store(0, std::memory_order_relaxed);
  _impl->lock_degraded_opens.store(0, std::memory_order_relaxed);
}

// reclaim_cache_files()'s way into a Cache.
struct ReclaimAccess {
  // The files of a started cache; nullopt when they are not known.
  static std::optional<std::vector<ReclaimLiveVolume>> live_volumes(
      const Cache &cache) {
    // Gate-free first: a forked child that stopped its inherited cache may
    // not touch the gate (see Cache::stop()).
    if (!cache._impl->running) {
      return std::nullopt;
    }
    std::shared_lock lock(cache._impl->reader_gate());
    if (!cache._impl->running) {
      return std::nullopt;
    }
    return cache._impl->reclaim_live_volumes();
  }
  static void add_reclaimed(const Cache &cache, uint64_t bytes) {
    cache._impl->reclaimed_bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
};

std::vector<ReclaimedFile> reclaim_cache_files(const std::string &dir,
                                               const LiveSet &live,
                                               const ReclaimOptions &options) {
  std::vector<ReclaimLiveVolume> volumes;
  try {
    for (const Cache *cache : live.caches) {
      if (cache == nullptr) {
        return {};
      }
      auto files = ReclaimAccess::live_volumes(*cache);
      if (!files) {
        return {};  // a cache whose files are not known could lose one
      }
      volumes.insert(volumes.end(), std::make_move_iterator(files->begin()),
                     std::make_move_iterator(files->end()));
    }
  } catch (const std::exception &) {
    return {};
  }
  auto removed = reclaim_directory(dir, volumes, live.complete, options);
  if (!live.caches.empty()) {
    ReclaimAccess::add_reclaimed(*live.caches.front(), total_bytes(removed));
  }
  return removed;
}

const CacheConfig &Cache::config() const { return _impl->config; }

size_t Cache::volume_count() const {
  std::shared_lock lock(_impl->reader_gate());
  return _impl->volumes.size();
}

std::vector<VolumeFileInfo> Cache::volume_files() const {
  std::shared_lock lock(_impl->reader_gate());
  return _impl->volume_files;
}

bool Cache::small_tier_active() const {
  std::shared_lock lock(_impl->reader_gate());
  return _impl->small_volume != nullptr;
}

bool Cache::cross_process_ram_coherence_active() const {
  std::shared_lock lock(_impl->reader_gate());
  return _impl->config.cross_process_ram_coherence &&
         _impl->config.multi_process_config.enabled &&
         _impl->ram_cache != nullptr;
}

uint64_t Cache::total_capacity() const {
  std::shared_lock lock(_impl->reader_gate());
  uint64_t total = 0;
  for (const auto &volume : _impl->volumes) {
    total += volume->capacity();
  }
  return total;
}

uint64_t Cache::bytes_used() const {
  std::shared_lock lock(_impl->reader_gate());
  uint64_t used = 0;
  for (const auto &volume : _impl->volumes) {
    used += volume->bytes_used();
  }
  return used;
}

PluginManager &Cache::plugin_manager() { return *_impl->plugin_manager; }

const PluginManager &Cache::plugin_manager() const {
  return *_impl->plugin_manager;
}

// In a forked child that inherited a started engine the accessors return
// nullptr from the first call on, not only after stop(): see
// Impl::engine_inherited_across_fork().
OptimizationEngine *Cache::optimization_engine() {
  if (_impl->engine_inherited_across_fork()) {
    return nullptr;
  }
  return _impl->optimization_engine.get();
}

const OptimizationEngine *Cache::optimization_engine() const {
  if (_impl->engine_inherited_across_fork()) {
    return nullptr;
  }
  return _impl->optimization_engine.get();
}

}  // namespace cyclone
