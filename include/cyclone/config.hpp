// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#ifdef CYCLONE_TEST_SEAMS
#include <cstdlib>
#endif

namespace cyclone {

class CachePlugin;

// Default of CacheConfig::wrap_retention / VolumeConfig::wrap_retention:
// retention on (the previous pass stays readable until the forward fill needs
// its bytes).  Flush mode is the opt-out.  See VolumeConfig::wrap_retention.
inline constexpr bool kDefaultWrapRetention = true;

namespace detail {
// The default eviction mode.  Test builds only (CYCLONE_TEST_SEAMS, never
// defined for the release library) let CYCLONE_TEST_WRAP_RETENTION=0/1
// override the DEFAULT, so the whole suite can run in either mode; a config
// that sets the field explicitly is unaffected.
inline bool default_wrap_retention() {
#ifdef CYCLONE_TEST_SEAMS
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read-only, test builds only
  if (const char *forced = std::getenv("CYCLONE_TEST_WRAP_RETENTION")) {
    return forced[0] == '1';
  }
#endif
  return kDefaultWrapRetention;
}
}  // namespace detail

inline constexpr size_t operator""_KB(unsigned long long v) { return v * 1024; }
inline constexpr size_t operator""_MB(unsigned long long v) {
  return v * 1024 * 1024;
}
inline constexpr size_t operator""_GB(unsigned long long v) {
  return v * 1024 * 1024 * 1024;
}

enum class RamCacheType : std::uint8_t {
  LRU,
  CLFUS  // Scan-resistant
};

// Storage tier for key-routed operations.
//
// kDefault is the existing behavior: keys hash-route over the default
// (payload) volume(s).  kSmall routes to a physically separate small-object
// volume (see CacheConfig::small_tier_percent), so large-payload churn on the
// default tier can never evict small-tier entries.  The two tiers are
// separate keyspaces: the same key written to both tiers refers to two
// independent entries, and reads only see the tier they were issued against.
//
// When the small tier is not enabled (small_tier_percent == 0, or the
// configured cache is too small to host both tiers), kSmall operations fall
// back to default routing, so callers may pass a tier unconditionally.
enum class Tier : std::uint8_t {
  kDefault = 0,
  kSmall = 1,
};

// Multi-process configuration for stripe affinity
// When enabled, each process owns a subset of stripes and can only write to
// those stripes. All processes can read from all stripes via mmap, with torn
// read detection via CRC-32C.
//
// All processes sharing a volume must run on one host (one kernel: the
// shared directory is a memory map, and a writer's liveness is a byte-range
// lock on the volume file).  They need not share a PID namespace: a writer
// recovers the cross-process write lock from a holder only when the holder's
// liveness lock is gone, which the kernel guarantees whichever namespace or
// container the holder ran in.  Sharing one PID namespace is still
// recommended while builds from before that change (which used
// kill(pid, 0) / OpenProcess) share the volume.
struct MultiProcessConfig {
  bool enabled = false;        // Disabled by default for backward compatibility
  uint32_t process_index = 0;  // This process's index (0 to total_processes-1)
  uint32_t total_processes = 1;  // Total number of processes sharing the cache
  uint32_t max_read_retries =
      1;  // Max retries on checksum mismatch (torn read)

  // Builder methods
  MultiProcessConfig &set_enabled(bool val) {
    enabled = val;
    return *this;
  }
  MultiProcessConfig &set_process_index(uint32_t val) {
    process_index = val;
    return *this;
  }
  MultiProcessConfig &set_total_processes(uint32_t val) {
    total_processes = val;
    return *this;
  }
  MultiProcessConfig &set_max_read_retries(uint32_t val) {
    max_read_retries = val;
    return *this;
  }

  // Validation
  [[nodiscard]] bool is_valid() const {
    if (!enabled) return true;
    return total_processes > 0 && process_index < total_processes;
  }
};

struct OptimizationConfig {
  // Thread pool sizing
  size_t min_threads = 1;
  size_t max_threads = 0;  // 0 = auto (hardware_concurrency / 2)

  // Autoscaling thresholds (queue depth)
  size_t scale_up_threshold = 10;   // Scale up when queue > this per thread
  size_t scale_down_threshold = 2;  // Scale down when queue < this per thread
  std::chrono::milliseconds scale_check_interval{1000};

  // Resource limits (reserved for future use - not currently enforced)
  double max_cpu_usage = 0.5;  // Max fraction of CPU for optimization
  double max_io_bandwidth_fraction =
      0.3;  // Max fraction of I/O for optimization
  size_t max_queue_size = 10000;
  // A queued item's priority rises by one level for every interval it has
  // waited, so low priority work cannot be starved forever by a steady
  // stream of higher priority work.  Zero (or negative) disables aging.
  std::chrono::milliseconds priority_aging_interval{10000};
  size_t max_memory_bytes = 256_MB;

  // Load shedding: pause the pool and cancel deferrable queued work while
  // the estimated load is above load_high_watermark, and resume once it has
  // stayed below load_low_watermark for load_shedding_cooldown.  Off by
  // default.  The estimate is
  //   0.3 * min(1, ops_per_sec / baseline_ops_per_sec)
  //   + 0.7 * min(1, bytes_per_sec / baseline_bytes_per_sec)
  // over the cache's completed reads and writes, so with the default
  // baselines (100k ops/s, 500 MiB/s) about 100k reads/s of 4 KiB objects
  // already score 0.86, past the default high watermark.  Before enabling,
  // set the baselines to what this host sustains at full load.
  bool enable_load_shedding = false;
  double load_high_watermark = 0.8;  // Pause when load exceeds this
  double load_low_watermark = 0.5;   // Resume when load drops below this
  std::chrono::milliseconds load_shedding_cooldown{
      5000};  // Wait this long after load drops before resuming

  // LoadMonitor baseline capacities for load estimation (see above)
  double baseline_ops_per_sec = 100000.0;  // Ops/sec at 100% CPU
  double baseline_bytes_per_sec = 500_MB;  // Bytes/sec at 100% I/O

  // Priority settings
  bool prioritize_by_hit_count = true;
  uint32_t min_hits_before_optimize =
      2;  // Require N hits before queuing optimization

  // Enable the background optimization engine.  Off by default: the engine
  // is embedder-driven.  Nothing inside Cyclone feeds it -- the write path
  // does not call OptimizationEngine::on_write_complete() -- so an engine
  // nobody feeds would only start a LoadMonitor thread and min_threads idle
  // pool workers per Cache.  To use background optimization, set this to
  // true, register OptimizationPlugins on cache->optimization_engine(), and
  // call cache->optimization_engine()->on_write_complete(...) after each of
  // your own writes.  When false, Cache::optimization_engine() returns
  // nullptr and Cache::start() starts no engine threads.
  bool enabled = false;

  // Builder methods for fluent configuration
  OptimizationConfig &set_enabled(bool val) {
    enabled = val;
    return *this;
  }
  OptimizationConfig &set_min_threads(size_t val) {
    min_threads = val;
    return *this;
  }
  OptimizationConfig &set_max_threads(size_t val) {
    max_threads = val;
    return *this;
  }
  OptimizationConfig &set_scale_up_threshold(size_t val) {
    scale_up_threshold = val;
    return *this;
  }
  OptimizationConfig &set_scale_down_threshold(size_t val) {
    scale_down_threshold = val;
    return *this;
  }
  OptimizationConfig &set_scale_check_interval(std::chrono::milliseconds val) {
    // A non-positive interval would spin the monitoring thread in a
    // sleep_for(0) loop; clamp to a positive minimum.  is_valid() still
    // rejects a non-positive value set through the public field.
    scale_check_interval = std::max(val, std::chrono::milliseconds{1});
    return *this;
  }
  OptimizationConfig &set_max_cpu_usage(double val) {
    max_cpu_usage = val;
    return *this;
  }
  OptimizationConfig &set_max_io_bandwidth_fraction(double val) {
    max_io_bandwidth_fraction = val;
    return *this;
  }
  OptimizationConfig &set_priority_aging_interval(
      std::chrono::milliseconds val) {
    priority_aging_interval = val;
    return *this;
  }
  OptimizationConfig &set_max_queue_size(size_t val) {
    max_queue_size = val;
    return *this;
  }
  OptimizationConfig &set_max_memory_bytes(size_t val) {
    max_memory_bytes = val;
    return *this;
  }
  OptimizationConfig &set_load_high_watermark(double val) {
    load_high_watermark = val;
    // Ensure high > low invariant
    if (load_low_watermark >= load_high_watermark) {
      load_low_watermark = load_high_watermark * 0.6;
    }
    return *this;
  }
  OptimizationConfig &set_load_low_watermark(double val) {
    load_low_watermark = val;
    // Ensure high > low invariant
    if (load_low_watermark >= load_high_watermark) {
      load_high_watermark = load_low_watermark / 0.6;
    }
    return *this;
  }
  OptimizationConfig &set_prioritize_by_hit_count(bool val) {
    prioritize_by_hit_count = val;
    return *this;
  }
  OptimizationConfig &set_min_hits_before_optimize(uint32_t val) {
    min_hits_before_optimize = val;
    return *this;
  }
  OptimizationConfig &set_enable_load_shedding(bool val) {
    enable_load_shedding = val;
    return *this;
  }
  OptimizationConfig &set_load_shedding_cooldown(
      std::chrono::milliseconds val) {
    load_shedding_cooldown = val;
    return *this;
  }
  OptimizationConfig &set_baseline_ops_per_sec(double val) {
    baseline_ops_per_sec = val;
    return *this;
  }
  OptimizationConfig &set_baseline_bytes_per_sec(double val) {
    baseline_bytes_per_sec = val;
    return *this;
  }

  // Compute effective max threads (resolves 0 = auto)
  [[nodiscard]] size_t effective_max_threads() const {
    if (max_threads == 0) {
      size_t hw = std::thread::hardware_concurrency();
      // Automatic: never below min_threads, so a small host does not make
      // an otherwise valid min_threads setting unusable.
      return std::max(hw > 2 ? hw / 2 : size_t{1}, min_threads);
    }
    return max_threads;
  }

  // Validation, checked by OptimizationEngine::start() (Cache::start()
  // reports a failure as InvalidConfiguration).  A non-positive
  // scale_check_interval would spin the monitoring thread in a
  // sleep_for(0) loop, and an explicit max_threads below min_threads breaks
  // the pool's clamping.  With load shedding enabled, a non-positive (or
  // NaN) baseline cannot be measured against; without shedding such a
  // baseline stays allowed and is treated as "no contribution" (see
  // LoadMonitor::update_metrics()).
  [[nodiscard]] bool is_valid() const {
    if (scale_check_interval.count() <= 0) {
      return false;
    }
    if (max_threads != 0 && min_threads > max_threads) {
      return false;
    }
    if (enable_load_shedding &&
        (!(baseline_ops_per_sec > 0.0) || !(baseline_bytes_per_sec > 0.0))) {
      return false;
    }
    return true;
  }
};

// Which old cache files Cache::start() removes from the directories of its
// own volumes (CacheConfig::reclaim_policy).  See reclaim_cache_files in
// cyclone/reclaim.hpp for the proofs every removal passes.
enum class ReclaimPolicy : std::uint8_t {
  // Remove nothing (the default).
  kOff = 0,
  // Remove files of another cache file format (older or newer) that share a
  // volume's base name, and the un-fingerprinted file at a volume's
  // configured path (and its ".small" sibling).  Never a file of the current
  // format under another geometry: those are removed only by
  // reclaim_cache_files() with include_orphans.
  kSuperseded = 1,
};

struct CacheConfig {
  // In-memory (RAM) tier size.  0 disables the RAM tier outright: the cache
  // runs disk-only (see Cache::Cache, which only builds a RamCache when this
  // is > 0).  The C API copies CycloneCacheConfig::ram_cache_size_bytes here
  // verbatim with no sentinel mapping, so a zero-initialised C config gets no
  // RAM tier rather than this 256 MB default -- the opposite convention from
  // max_object_size below, where the C layer maps 0 to the default.
  size_t ram_cache_size = 256_MB;
  RamCacheType ram_cache_type = RamCacheType::CLFUS;
  // max_mapped_size and directory_entry_overhead have no effect: the cache
  // does not read them.  Kept so existing code that sets them still
  // compiles.
  size_t max_mapped_size = 256_MB;
  size_t directory_entry_overhead = 10;

  uint32_t num_segments = 4;
  // Per-object content-size bound, enforced at the volume write entry for
  // originals and alternates alike: a put whose content exceeds this
  // fails with CacheError::ObjectTooLarge before anything is buffered or
  // written; a put at exactly the bound succeeds.  0 disables the bound.
  // The C API deliberately reads zero the other way round (0 = this default,
  // UINT64_MAX = disabled), and differently again from ram_cache_size
  // above; see CycloneCacheConfig::max_object_size for that mapping.
  size_t max_object_size = 64_MB;
  // The five fields below (target_frag_size through gc_evacuate_threshold)
  // have no effect: the cache does not read them.  Kept so existing code
  // that sets them still compiles.
  size_t target_frag_size = 1_MB;
  double avg_object_size = 8_KB;
  double bucket_multiplier = 1.0;

  std::chrono::seconds gc_interval{60};
  double gc_evacuate_threshold = 0.8;

  // Every document is written with a CRC-32C whatever this says; whether
  // reads verify it is verify_checksum_on_read (forced on in multi-process
  // mode).  The only effect of enable_checksum today: with
  // multi_process_config.enabled, start() refuses to run
  // (InvalidConfiguration) when it is false.  The C API copies
  // CycloneCacheConfig::enable_checksum here verbatim, so a zero-initialised
  // C config sets it false; see CycloneCacheConfig::enable_checksum.
  bool enable_checksum = true;
  bool verify_checksum_on_read =
      true;  // Verify CRC-32C on every read (disable for perf)
  // enable_compression and io_queue_depth have no effect: the cache never
  // compresses what it stores and does not read either field.  Kept so
  // existing code that sets them still compiles.
  bool enable_compression = false;
  int io_queue_depth = 64;

  // Readahead threshold for the disk read path (0 = disabled).
  //
  // The volume mapping is opened MADV_RANDOM, which is right for small HTTP
  // objects (no readahead pollution) but turns a cold read of a large
  // document into one serial page fault per page.  When a document on the
  // disk hit path is at least this many bytes, the read issues a readahead
  // hint over exactly that document's byte range BEFORE the CRC
  // verification first touches it, so the kernel fetches the range with a
  // few large asynchronous I/Os instead of ~len/page_size serial ones.  The
  // advice is a best-effort hint: it takes no lock, reads no shared state,
  // and every error is ignored.  The open-time MADV_RANDOM is deliberately
  // left in place, so objects below the threshold keep their
  // fault-per-page, no-readahead behaviour.
  //
  // WHICH kernel call is platform-dependent, because MADV_WILLNEED is
  // portable in spelling but not in cost:
  //   Linux    madvise(MADV_WILLNEED) over the mapping, in 64 KiB chunks
  //            over the first 4 MiB and 512 KiB chunks after that.
  //   macOS    fcntl(F_RDADVISE) over the FILE range.  Darwin's
  //            MADV_WILLNEED is synchronous and serialises on the shared VM
  //            object, so with four processes reading one volume it costs
  //            most of the multi-process read throughput; F_RDADVISE is the
  //            native asynchronous readahead and is ~30x cheaper under that
  //            contention.  The default is therefore safe on macOS too.
  //   Windows  PrefetchVirtualMemory over the mapping.
  // See doc/architecture.md ("Readahead policy") for the measurements.
  size_t readahead_min_bytes = 256_KB;

  // Cold-read readahead (0 = off, and with it the sequential window below).
  //
  // A document at least this large and below readahead_min_bytes gets the
  // same readahead hint over its own byte range, but only on a read that is
  // about to run the CRC pass: verify_checksum_on_read is on and this
  // incarnation has not been verified in this process yet (first read
  // after a write, a restart, or an eviction from
  // the checksum-validation cache).  That is the read that makes Cyclone's
  // first content touch, and the one a cold document takes.  A warm
  // re-read whose checksum is already validated never reaches the hint, so
  // the warm path pays nothing for it: no clock read, no filter, no
  // syscall.  A read that does run the CRC pass over a document that is
  // already resident pays for a hint it did not need: on the Linux
  // benchmark machine about 2 us for a 64 KiB document read out of order
  // (one madvise()), and in a sequential run one short mincore() per
  // window (4-7 % of a resident read); on macOS one F_RDADVISE, about
  // 0.3 us.  A document written recently (ending within 4 MiB behind its
  // stripe's write cursor: the write-then-serve pattern of an optimized
  // alternate) is taken as resident and skips the hint, with no syscall.
  // With verification off the hint never fires, and small cold reads stay
  // unhinted.  Documents below this
  // size are untouched: the 16 KiB default leaves one- to three-page HTTP
  // objects on the open-time MADV_RANDOM behaviour, with no hint and no
  // detector.
  //
  // Why this gate and not a lower readahead_min_bytes: the large-document
  // hint runs on every read and relies on a per-document re-advise filter,
  // whose collisions cost a syscall on warm reads that take under a
  // microsecond at 64 KiB (measured 8-18 % slower warm view reads with the
  // threshold at 64 KiB).  See doc/kv-cache-benchmark.md, "Small cold
  // reads (issue #29)".
  size_t cold_readahead_min_bytes = 16_KB;

  // Sequential readahead window, in bytes (0 = off).
  //
  // On the same CRC-pending reads of documents of at least
  // cold_readahead_min_bytes (any size above it, including those that take
  // the large-document hint), a thread-local detector notes where each
  // stripe's last read ended.  When a read starts at (or just past) that
  // point -- one thread reading documents back in the order they were
  // appended to that stripe, as a KV tier does when a prompt prefix is
  // reused -- the hint is extended past the document by up to this many
  // bytes of the same stripe, so the next documents are in flight before
  // they are asked for.  The window is re-issued when less than half of it
  // is left ahead of the reader.  Keys hash across stripes, so an
  // insertion-order read-back alternates between them; the detector keeps
  // one entry per stripe and each stripe gets its own window.  The state is
  // per thread (no shared cache line) and is only a hint: a stale or
  // colliding entry costs one extra or one missing hint.
  size_t sequential_readahead_bytes = 1_MB;

  // Fill a large document's last page on write (opt-in, default off).
  //
  // When true, a document above 64 KiB is written together with zeros up to
  // the next 4 KiB boundary of the volume file, head, content and zeros in
  // one pwritev(), so the write never covers only part of its last page.
  // Documents stay packed and the cursor, capacity and on-disk format are
  // unchanged; the zeros land on dead bytes ahead of the cursor (clamped to
  // the clean frontier with wrap retention).  Objects up to 64 KiB are
  // written as before.  Not persisted: processes sharing a volume may
  // differ.  C++ only (not in the C API).
  //
  // Why: on ext4 (and XFS) a partly overwritten page that is not cached is
  // read from the device synchronously inside the write.  The last page of
  // a document written over the previous pass usually is such a page, and
  // under a busy device that read was the insert tail (issue #35).
  //
  // Trade-off, measured on a saturated NVMe (doc/kv-cache-benchmark.md,
  // "Insert tail"): with it on, the churn insert p99 roughly halves, but the
  // hit p99 at four threads rises 25-68 %.  The read it removes also acted
  // as admission control for writers, slowing inserts exactly when the
  // device was congested; without it reads queue longer.  Turn it on for
  // write-latency-sensitive, insert-heavy workloads that can afford the
  // read tail.  The default leaves writes byte-for-byte as before.
  bool fill_large_document_tail = false;

  // Start write-back of each large document as soon as it is written
  // (opt-in, default off; issue #43, doc/design/writer-admission-control.md).
  //
  // When true, after a document above 64 KiB has been written and
  // published, the writing thread asks the kernel to start writing its
  // bytes to the device (Linux: sync_file_range(SYNC_FILE_RANGE_WRITE),
  // which does not wait for completion and is not a durability barrier).
  // It runs after the commit, outside the stripe mutex and the
  // cross-process write lock.  Elsewhere it does nothing.  Not persisted;
  // C++ only (not in the C API).
  //
  // Why: without it, large inserts pile up hundreds of MiB of dirty page
  // cache that the kernel's flusher writes back in deep bursts, and a read
  // that misses the page cache queues behind them.  Submitting each
  // document's write-back from the writer keeps dirty data at a few MiB and
  // the write queue shallow, and makes the writer, not the flusher, the
  // thread the block layer holds back when the device queue is full or
  // blk-wbt throttles writes because reads miss their latency target: the
  // writer is admitted at the rate the device can take.  Measured with
  // fill_large_document_tail on a saturated NVMe (doc/kv-cache-benchmark.md,
  // "Writer admission"), it cuts both the hit p99 and the insert p99.
  //
  // Cost: the call can block while the device queue is full.  That is the
  // point on a worker thread, but an event-loop caller (nginx) should leave
  // it off.
  bool write_behind = false;

  // Hit tracking
  std::chrono::milliseconds hit_flush_interval{
      1000};  // How often to flush hit counts to disk
  uint32_t hit_flush_threshold{
      10000};                      // Flush key immediately if hits exceed this
  bool enable_hit_tracking{true};  // Enable persistent hit tracking

  // fsync every volume after each hit-count flush cycle (opt-in, default
  // off).  Hit counts are stored through the shared volume mapping, so
  // other processes that map the same file see them at once (Linux, macOS,
  // Windows) without a sync; durability of the directory and the data is
  // the DirectorySyncer's job in multi-process mode (a pass every
  // directory_sync_interval and a final pass on stop()), and readers
  // validate magic, key and CRC, so a lost hit count costs nothing but the
  // count.  The per-cycle fsync forced writeback of every dirty page in the
  // volume once per hit_flush_interval, which on a busy cache is steady
  // write I/O for no correctness gain.  Turn it on only where the volume
  // file is shared through a filesystem that does not keep shared mappings
  // coherent across clients without a sync.  CacheStats::hit_flush_fsyncs
  // counts these fsyncs and stays 0 while this is off.  C++ only (not in
  // the C API).
  bool fsync_after_hit_flush = false;

  // Small-object tier (opt-in, 0 = disabled).
  //
  // When > 0, the first added default volume is split: this percentage of its
  // configured size is carved out into a physically separate small-object
  // volume (stored next to the main volume file, at "<path>.small") that only
  // Tier::kSmall operations route to.  The default volume keeps the
  // remainder.  Values are clamped to [1, 50].  The small volume is sized in
  // whole 128 MB stripes (plus its header): the percentage is rounded to the
  // nearest stripe count, so every configured byte is usable.
  //
  // Sizing guards (applied at add_volume() time):
  //   - The small volume is never smaller than one minimum-size stripe
  //     (128 MB) plus the volume header.  In multi-process mode the floor
  //     grows to total_processes stripes so that every process owns at least
  //     one small-tier stripe (stripe ownership is stripe_index %
  //     total_processes; with fewer stripes than processes, some processes
  //     could never write to the small tier).
  //   - If the configured total cannot host BOTH the small-volume floor and
  //     one minimum-size stripe for the default volume, the small tier is
  //     silently disabled and the cache behaves exactly as a single volume
  //     (kSmall operations fall back to default routing).  Query
  //     Cache::small_tier_active() after add_volume() to detect this: false
  //     with a nonzero percent means the total was below the floor
  //     (~256 MB single-process; (total_processes + 1) x 128 MB
  //     multi-process).
  //
  // Multi-process deployments: all processes sharing the cache files MUST
  // pass the same small_tier_percent and total size — the volume geometry is
  // validated against the on-disk headers at open(), and a mismatch resets
  // the affected volume (see doc/multi-process.md).
  uint32_t small_tier_percent = 0;

  // Opt-in (default OFF) startup disk hygiene: on start(), after every volume
  // has opened+locked, delete SUPERSEDED structural-fingerprint cache files
  // (files from an earlier on-disk FORMAT/GEOMETRY that fingerprinting left
  // behind; see fingerprint_cache_path / gc_superseded_volumes in volume.cpp).
  // Safety-critical, so it is strictly additive and OFF by default: GC never
  // deletes a file a live peer holds, a legacy un-fingerprinted cyclone.dat, or
  // a foreign look-alike, and never fails start().  POSIX-only (a no-op on
  // Windows): live peers CAN exist across a Windows upgrade, but the safety
  // argument GC needs is not yet established there -- the Windows open path
  // drops its exclusive lock before taking the shared one, and the inode
  // revalidation that backstops that gap is itself POSIX-only (see
  // gc_superseded_volumes in volume.cpp).
  //
  // "Superseded" is a STRUCTURAL definition, not a provenance one: GC reclaims
  // ANY unheld, aged, valid-header, fingerprint-shaped file that shares a live
  // volume's base stem IN THAT VOLUME'S DIRECTORY.  It deliberately does not
  // try to tell an old file this cache wrote from a co-located FOREIGN but
  // valid Cyclone volume parked under a matching name -- such a foreign file
  // would also be reclaimed.  Enable ONLY when the cache directory is owned
  // exclusively by this cache path.
  //
  // DEPRECATED in favour of reclaim_policy, which also removes the legacy
  // un-fingerprinted file, runs on Windows and works on local filesystems only.
  // Kept with exactly its old behaviour; setting both is
  // CacheError::InvalidConfiguration at start().
  bool gc_superseded_on_start = false;

  // Old cache files start() removes, after every volume has opened (default
  // kOff).  kSuperseded removes, in the directory of each of this cache's
  // volumes, files of another cache file format (older or newer) with a
  // volume's base name and the un-fingerprinted file at a volume's
  // configured path (plus ".small").  A file is removed only when no process
  // has it open, it is a plain file with one link owned by the volume owner
  // (VolumeConfig::owner, else this process's user; a root process also
  // removes a root-owned file with a valid volume header), and it starts
  // with a volume header (or, for the legacy name, is empty).  Directories
  // on a filesystem that is not known to be local are skipped.  Failures are
  // silent skips; start() never fails because of reclaim.  One line per removed
  // file goes to stderr; CacheStats::reclaimed_bytes counts the bytes.
  //
  // Enable it only for a directory used by this cache alone (or by caches
  // configured with the same sizes): another cache that uses the same base
  // name in the same directory loses its files while it is not running.
  ReclaimPolicy reclaim_policy = ReclaimPolicy::kOff;

  // How long start() waits at most, for all volumes together, for other
  // processes that are opening them; then it fails with CacheError::Timeout.
  // Processes open a volume one after the other, and the first one
  // initializes it, so the others need this long only when they start together
  // on a new cache.
  //
  // 0 (default) = automatic: 30 seconds, plus the time to write what
  // initialization writes at 25 MB/s, and at most 5 minutes in all.  That is
  // the directories of all volumes, and on Windows also the whole file, whose
  // new part is filled with zeros.  So the first start on a very large new file
  // on a slow Windows disk can take longer than the automatic limit: set a
  // limit here then.  One set here is not capped.  Lower it when a start must
  // not take long, for example under a service manager with its own time limit.
  // A Timeout is worth another start(): by then the other process may be done.
  std::chrono::milliseconds open_wait_limit{0};

  // Unlink superseded alternates on write (default ON); propagated to every
  // volume added to this cache.  See VolumeConfig::unlink_superseded_alternates
  // for the full semantics -- it is a kill switch for the in-place chain
  // repoint, and the wrap-frontier link refusal / single-id chain reset stay
  // active regardless.
  bool unlink_superseded_alternates = true;

  // Wrap retention (eviction policy of the circular data area); propagated
  // to every volume added to this cache.  See VolumeConfig::wrap_retention.
  bool wrap_retention = detail::default_wrap_retention();

  // Cross-process RAM-cache coherence.  Default OFF; propagated to
  // every volume added to this cache.
  //
  // WHAT IT REMOVES.  The RAM tier is process-local while the directory is
  // shared, so a peer process that re-records or purges content leaves THIS
  // process serving the superseded bytes from its own RAM tier until its
  // LRU/CLFUS happens to evict them.  With this on, every RAM entry carries
  // the shared directory bucket version sampled when it was admitted, and
  // every RAM hit revalidates that stamp against the bucket's current
  // version: a mismatch drops the entry and falls through to disk.
  //
  // PROCESS-LOCAL DECLARATION, NOT A PROTOCOL.  Set it per process,
  // independently.  It needs no agreement from peers and no restart
  // ordering: every directory mutation already publishes the bucket-version
  // bump as part of the existing per-bucket seqlock, so a peer protects this
  // process whether or not it (or its binary) knows about this setting.
  //
  // COST.  One shared-memory acquire load per RAM hit, against a path that
  // already takes a RAM-cache lock and copies the document — small, but not
  // free.  When OFF, the read path is unchanged: no shared line is touched
  // and no atomic executes.
  //
  // INERT UNLESS IT CAN WORK.  Validation only engages on a volume backed by
  // the shared mmap directory (multi_process_config.enabled) and only when a
  // RAM tier exists (ram_cache_size > 0).  Enabling it in a single-process
  // cache changes nothing at all.  Query
  // Cache::cross_process_ram_coherence_active() after add_volume() to confirm
  // it took effect.
  //
  // GRANULARITY WARNING — this is why it is OFF by default.  The signal is
  // per BUCKET, not per entry: ANY directory write to the bucket a key hashes
  // to (an unrelated insert, an eviction, a collision replacement) invalidates
  // this process's RAM copy.  Hot keys are essentially unaffected; warm and
  // cold entries in a write-active cache are dropped often.  Watch
  // CacheStats::ram_coherence_rejections against ram_cache_hits to measure it
  // on your own workload (see doc/multi-process.md for the rate table).
  //
  // ASSUMES A FIXED VOLUME SET.  Key-to-volume routing depends on the
  // default volumes' sizes and their order (it is weighted by each volume's
  // stripe bytes; see select_volume in cache.cpp), so a key's stamp always
  // originates from the same volume's directory only while the default-volume
  // set is unchanged after start().  Do not add volumes to a running cache
  // with this enabled.  For the same reason every process sharing a set of
  // volume files must add the same volumes, in the same order, with the same
  // sizes.
  bool cross_process_ram_coherence = false;

  // Periodic sync of persistent (mmap'd) directories.  Only used when
  // multi_process_config.enabled — the only mode with an on-disk directory.
  // Bounds the power-loss window for published directory entries: entries
  // inserted since the last sync may be lost on power failure, and an in-place
  // overwrite whose new data was not yet synced may serve its prior value (see
  // the durability contract in Volume::sync_directory(), src/core/volume.cpp).
  // 0 = disabled (directory pages then reach disk only via OS writeback).
  //
  // Default 30s: since multi-process mode no longer forces per-write fsync
  // (it caused an fsync convoy on the shared inode), this periodic sync is the
  // durability mechanism.  30s aligns with the kernel's dirty-expire writeback
  // horizon (so the fsync mostly makes durable what writeback was already
  // flushing) and cuts journal-commit frequency ~30x vs the old 1s, while the
  // crash-loss / stale-hit window stays well inside the tolerance for a
  // reconstructible best-effort cache.
  std::chrono::milliseconds directory_sync_interval{30000};

  // Lease-based region pinning (borrow-scoped
  // since the write-starvation fix): every disk-borrow read (read_sync /
  // read_alternate_sync disk hit) registers itself in a per-stripe
  // outstanding-borrow count — dropped when the ReadHandle is closed or
  // destroyed — and stamps a per-stripe lease of this duration.  A writer
  // defers a circular write-buffer wrap (dropping the fill) only while
  // BOTH hold: the count is nonzero (a live ReadHandle still aliases the
  // stripe) AND the lease is unexpired, so the borrowed mmap bytes are
  // never overwritten in place under a live ReadHandle, while a
  // promptly-closed read costs writers nothing beyond its open window
  // (before the borrow gate the lease alone gated wraps, write-starving any
  // at-capacity stripe read more often than once per T).  RAM-cache hits and
  // misses never stamp or count.  The write-avoidance guard skips re-stamping
  // while the current lease still covers now + 3T/4, so the guaranteed
  // protection floor for an OPEN handle is 3T/4 — embedders holding a
  // borrow longer must call ReadHandle::renew_lease() at a cadence
  // <= 3T/4 (an open handle whose lease lapsed is unprotected; this is
  // also what lets a crashed holder's leaked state stop blocking writers
  // within T).  0 = leases disabled (pre-lease unprotected behavior).
  std::chrono::milliseconds read_lease_duration{5000};

  // Anti-starvation ceiling for the wrap gate: if a stripe's wrap has been
  // continuously deferred for longer than this, the writer wraps anyway
  // (counted in wraps_forced_past_lease) and resets the stripe's
  // outstanding-borrow count, so state leaked by a crashed
  // borrow holder starves the stripe for at most one ceiling episode.
  // The ceiling is per-STRIPE-EPISODE, NOT per-hold: the deferral clock
  // (wrap_deferred_since_ns) starts when ANY borrow first defers a wrap on
  // the stripe and runs until the episode ends (a permitted or forced
  // wrap), so a borrow taken late in an in-progress episode inherits an
  // already-elapsed clock and has less-than-ceiling — possibly near-zero —
  // headroom before a forced wrap. A holder must therefore not budget the
  // full ceiling; use ns_until_forced_wrap() (which reports the actual
  // remaining headroom) to decide when to copy. Borrows still aliasing at
  // the forced wrap are unprotected — bounded, observable via
  // ns_until_forced_wrap(), and part of the embedder contract.
  std::chrono::milliseconds lease_wrap_ceiling{60000};

  std::shared_ptr<CachePlugin> alternate_selector;

  // Background optimization configuration.  Opt-in (enabled defaults to
  // false) and embedder-driven; see OptimizationConfig::enabled.
  OptimizationConfig optimization_config;

  // Multi-process configuration
  MultiProcessConfig multi_process_config;

  // Preset for an LLM KV-cache tier: large documents (hundreds of KiB to
  // tens of MiB) written from worker threads.  Returns the library defaults
  // with exactly two fields changed:
  //
  //   fill_large_document_tail = true
  //   write_behind             = true
  //
  // Everything else keeps its default, including wrap_retention (on) and
  // every readahead setting; round 7 found no reason to change them.
  // Sizing stays the caller's: raise max_object_size and stripe_size for the
  // largest block, and consider ram_cache_size = 0 (README, "KV cache for
  // LLM inference").  The library defaults themselves are unchanged, and
  // the C API has no equivalent (neither option is in it).
  //
  // Evidence (doc/kv-cache-benchmark.md, round 7; Linux, one NVMe, 2 MiB
  // blocks, a 16 GiB tier in a 4 GiB cgroup, same-day LMDB): at four
  // threads the hit p99 is about 0.19x LMDB's on both access patterns
  // (8.6 / 9.6 ms against 46.6 / 49.4 ms), served GB/s is 1.55x and 1.66x
  // LMDB's, and the miss+insert p99 falls from 44-49 ms (defaults) to about
  // 11 ms.  At one thread the insert p99 falls from 17-19 ms to 4.6 ms.
  // The two options must go together: the tail fill alone lengthens the
  // hit tail and was round 7's only loss.
  //
  // Costs, measured in the same round:
  //   - The median hit is 6-22 % slower.
  //   - Bulk-load throughput (a fresh store filled once, kv_bench PUT) is
  //     18-31 % lower: a load that fits in the page cache's dirty headroom
  //     now pays for its own device writes.
  //   - write_behind is Linux-only (sync_file_range); elsewhere it does
  //     nothing, and the preset then only turns on the fill.
  //   - The write-back call can block the writing thread while the device
  //     queue is full or congested.
  //
  // NOT for event-loop callers such as nginx: a blocked write stalls every
  // connection on that loop.  Use it only where writes run on worker
  // threads.  PageSpeed keeps the library defaults.
  [[nodiscard]] static CacheConfig for_kv_tier() {
    CacheConfig config;
    config.fill_large_document_tail = true;
    config.write_behind = true;
    return config;
  }

  CacheConfig &set_ram_cache_size(size_t size) {
    ram_cache_size = size;
    return *this;
  }
  CacheConfig &set_ram_cache_type(RamCacheType type) {
    ram_cache_type = type;
    return *this;
  }
  // No effect; see max_mapped_size.
  CacheConfig &set_max_mapped_size(size_t size) {
    max_mapped_size = size;
    return *this;
  }
  CacheConfig &set_alternate_selector(std::shared_ptr<CachePlugin> plugin) {
    alternate_selector = std::move(plugin);
    return *this;
  }
  CacheConfig &set_num_segments(uint32_t n) {
    num_segments = n;
    return *this;
  }
  CacheConfig &set_enable_checksum(bool enable) {
    enable_checksum = enable;
    return *this;
  }
  CacheConfig &set_verify_checksum_on_read(bool verify) {
    verify_checksum_on_read = verify;
    return *this;
  }
  CacheConfig &set_readahead_min_bytes(size_t bytes) {
    readahead_min_bytes = bytes;
    return *this;
  }
  CacheConfig &set_cold_readahead_min_bytes(size_t bytes) {
    cold_readahead_min_bytes = bytes;
    return *this;
  }
  CacheConfig &set_sequential_readahead_bytes(size_t bytes) {
    sequential_readahead_bytes = bytes;
    return *this;
  }
  CacheConfig &set_fill_large_document_tail(bool enable) {
    fill_large_document_tail = enable;
    return *this;
  }
  CacheConfig &set_write_behind(bool enable) {
    write_behind = enable;
    return *this;
  }
  CacheConfig &set_fsync_after_hit_flush(bool enable) {
    fsync_after_hit_flush = enable;
    return *this;
  }
  CacheConfig &set_directory_sync_interval(std::chrono::milliseconds val) {
    directory_sync_interval = val;
    return *this;
  }
  CacheConfig &set_small_tier_percent(uint32_t percent) {
    small_tier_percent = percent;
    return *this;
  }
  CacheConfig &set_gc_superseded_on_start(bool enable) {
    gc_superseded_on_start = enable;
    return *this;
  }
  CacheConfig &set_reclaim_policy(ReclaimPolicy policy) {
    reclaim_policy = policy;
    return *this;
  }
  CacheConfig &set_open_wait_limit(std::chrono::milliseconds limit) {
    open_wait_limit = limit;
    return *this;
  }
  CacheConfig &set_wrap_retention(bool enable) {
    wrap_retention = enable;
    return *this;
  }
  CacheConfig &set_cross_process_ram_coherence(bool enable) {
    cross_process_ram_coherence = enable;
    return *this;
  }
  CacheConfig &set_read_lease_duration(std::chrono::milliseconds val) {
    read_lease_duration = val;
    return *this;
  }
  CacheConfig &set_lease_wrap_ceiling(std::chrono::milliseconds val) {
    lease_wrap_ceiling = val;
    return *this;
  }
  CacheConfig &set_multi_process(uint32_t process_index,
                                 uint32_t total_processes) {
    multi_process_config.enabled = true;
    multi_process_config.process_index = process_index;
    multi_process_config.total_processes = total_processes;
    return *this;
  }
  CacheConfig &set_multi_process_config(const MultiProcessConfig &config) {
    multi_process_config = config;
    return *this;
  }
};

struct VolumeConfig {
  // UTF-8, on Windows too (add_volume() refuses anything else there).
  // Processes that have one path open at the same time need multi-process
  // mode (CacheConfig::set_multi_process).  Without it they overwrite each
  // other's entries; such an open is not refused, so that a restart can
  // overlap, but it prints a warning.
  std::string path;
  // 0 = attach to an existing volume and take the size from it.  Such an open
  // never creates a volume and never resets one, at any start(): it fails with
  // InvalidConfiguration if the process mode, the eviction mode or the layout
  // of the file is not this cache's, and with IncompatibleVersion if the file
  // has another format number.  It can still start a single stripe with an
  // empty directory when that directory is damaged, as every open does.  A
  // volume created with an explicit stripe_size needs the same stripe_size
  // here.  The file is chosen by add_volume().
  size_t size = 0;

  // For a process that uses a volume another process owns, and knows its size.
  // With `size` set to the size the owner uses, start() opens the file that
  // belongs to that size and layout, whatever other cache files lie beside it.
  // Like an open with size 0 it never creates, extends or resets a volume, at
  // any start(); it does not initialize a damaged stripe directory either.
  // Default false: an open with a size creates and resets as needed.
  //
  // start() fails with
  //   - NotFound: no such file, or an empty one.  The owner has not created it
  //     yet, or uses another size, stripe_size, process mode or cache file
  //     format: each of these gives another file name.
  //   - Corrupted: no valid header, a file shorter than its header says, or a
  //     damaged stripe directory.
  //   - Timeout: another process is opening the volume and did not finish
  //     within CacheConfig::open_wait_limit.
  //   - InvalidConfiguration: the file records another eviction mode
  //     (wrap_retention), process mode or layout.
  //   - IncompatibleVersion: the file records another format number.
  //   - VolumeFileRefused: what has the volume's name is not a plain file the
  //     owner may have (a symbolic link, for example); see owner.
  // InvalidConfiguration and IncompatibleVersion are for a file whose content
  // does not fit its name, except the eviction mode, which is not part of the
  // name.  Try start() again after NotFound and Timeout.
  //
  // Needs multi-process mode (CacheConfig::set_multi_process) and a size:
  // without either add_volume() refuses attach_only (InvalidConfiguration).
  // Only in that mode do processes share a volume's entries; in any other this
  // cache would not see the owner's and would write over them.  With a small
  // tier, give the total size and small_tier_percent of the owner; both files
  // must exist.  Old cache files are the owner's to remove: start() refuses
  // attach_only together with reclaim_policy or gc_superseded_on_start
  // (InvalidConfiguration), and reclaim_cache_files() removes nothing when a
  // cache of its live set has such a volume.
  bool attach_only = false;

  // Which tier this volume serves.  kDefault volumes participate in the
  // hash routing used by Tier::kDefault operations; the (at most one)
  // kSmall volume exclusively serves Tier::kSmall operations.  Normally set
  // automatically by the CacheConfig::small_tier_percent carve-out — only
  // set explicitly when managing the small volume's size/path manually.
  Tier tier = Tier::kDefault;

  // 0 (default) = auto: derive the stripe count from the volume size, targeting
  // ~kAutoStripeTarget stripes floored at kMinStripeSize, so lease-based region
  // pinning (per-stripe) never pins the whole cache under mixed read/write. Set
  // a nonzero value to pin the stripe size explicitly.
  size_t stripe_size = 0;
  bool direct_io = false;
  bool sync_on_write = false;
  size_t max_fragments = 0;
  double ram_cache_proportion = 1.0;

  // Verify CRC-32C checksums on every read.  When false, read-side
  // verification is skipped (write-side checksums are still computed).
  // Safe to disable when using persistent mmap with a single writer (no
  // torn reads possible).
  bool verify_checksum_on_read = true;

  // Issue a readahead hint over a document's own byte range on the disk read
  // path when the document is at least this large (0 = disabled).  Normally
  // set from CacheConfig::readahead_min_bytes; see its documentation there
  // for the mechanism and why the open-time MADV_RANDOM stays.
  size_t readahead_min_bytes = 256_KB;

  // Cold-read readahead below readahead_min_bytes, and the sequential
  // readahead window (0 = off, each).  Normally set from the CacheConfig
  // fields of the same names; see their documentation there.
  size_t cold_readahead_min_bytes = 16_KB;
  size_t sequential_readahead_bytes = 1_MB;

  // Fill a large document's last page on write (opt-in).  Normally set from
  // CacheConfig::fill_large_document_tail; see its documentation there.
  bool fill_large_document_tail = false;

  // Start write-back of each large document as soon as it is written
  // (opt-in).  Normally set from CacheConfig::write_behind; see its
  // documentation there.
  bool write_behind = false;

  // Version compatibility behavior
  // If true (default): automatically reset/purge cache on version mismatch
  // If false: return IncompatibleVersion error instead
  // (An open with size 0 or attach_only never resets a volume; see there.)
  bool auto_reset_on_incompatible = true;

  // Unlink superseded alternates on write (default ON).  Re-recording an
  // alternate id prepends a new document; with this enabled the write also
  // splices the superseded same-id node(s) out of the chain, so the physical
  // chain depth stays bounded by the number of DISTINCT ids on the key
  // instead of growing with every refresh.  Normally set from
  // CacheConfig::unlink_superseded_alternates.
  //
  // This is a KILL SWITCH, not a tuning knob: it exists so a deployment can
  // disable the in-place chain repoint without a rebuild.  Turning it off
  // restores the unbounded-shadow behaviour, in which a key refreshed enough
  // times becomes permanently unwritable (TooManyAlternates).  The two
  // safety guards that ship with the mechanism -- the write-time
  // wrap-frontier link refusal and the single-id chain reset at the
  // traversal cap -- stay ACTIVE regardless of this setting.
  bool unlink_superseded_alternates = true;

  // Wrap retention.  When a stripe's write cursor wraps, keep the previous
  // pass readable until the forward fill actually needs its bytes: a clean
  // frontier moves ahead of the cursor in fixed chunks, and only the chunks
  // it is about to reuse are dropped.  When false (flush mode), a wrap makes
  // the whole previous pass unreadable at once.  Retention holds about twice
  // as much readable data per stripe; see doc/design/wrap-retention.md.
  // Default true (kDefaultWrapRetention); false is the opt-out.
  //
  // Applies when the volume is CREATED: the mode is persisted in the volume
  // header, and an open whose mode disagrees with the file goes through the
  // same live-peer reset gate as a format change (refused while a peer holds
  // the file, a cold reset otherwise, IncompatibleVersion with
  // auto_reset_on_incompatible off).  An open without a size or with
  // attach_only is refused with InvalidConfiguration instead.  All processes
  // sharing a cache must
  // therefore use the same setting.  A volume created by an earlier build
  // whose default was flush records flush, so the first default open by this
  // build resets it cold.  Normally set from CacheConfig::wrap_retention.
  bool wrap_retention = detail::default_wrap_retention();

  // Per-object content-size bound enforced at the write entry.
  // Normally set from CacheConfig::max_object_size; see its documentation
  // there.  0 disables the bound.
  size_t max_object_size = 64_MB;

  // Validate every RAM-cache hit against the shared directory's bucket
  // version, so a peer process's re-record or purge is not served from this
  // process's RAM tier.  Normally set from
  // CacheConfig::cross_process_ram_coherence; see its documentation there for
  // the full semantics, the cost, and the bucket-granularity warning.  Inert
  // unless this volume is backed by the shared mmap directory.
  bool cross_process_ram_coherence = false;

  // Lease-based region pinning parameters.  When the volume is
  // created via Cache::add_volume these are overwritten from the
  // CacheConfig fields of the same name (see their documentation there).
  std::chrono::milliseconds read_lease_duration{5000};
  std::chrono::milliseconds lease_wrap_ceiling{60000};

  // The user (and group) the volume file must belong to.  POSIX only;
  // ignored on Windows.  Unset (the default): no owner requirement.
  //
  // The volume must be a plain file owned by the configured user.  When
  // set, open() uses the file only if `uid` owns it; a process running as
  // root creates the file for `uid`:`gid` (and gives it a root-owned volume
  // an earlier root run left behind).  Otherwise open() reports
  // CacheError::VolumeFileRefused and does not use the file.
  //
  // Independent of this setting, a volume path that is not a plain file is
  // reported and not used.
  struct Owner {
    uint32_t uid = 0;
    uint32_t gid = 0;
  };
  std::optional<Owner> owner;
};

}  // namespace cyclone
