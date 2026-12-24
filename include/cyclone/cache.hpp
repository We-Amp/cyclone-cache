// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <atomic>
#include <expected>
#include <memory>
#include <shared_mutex>
#include <string>
#include <vector>

#include "cyclone/alternate.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/handle.hpp"
#include "cyclone/key.hpp"
#include "cyclone/reclaim.hpp"
#include "cyclone/task.hpp"

namespace cyclone {

class Volume;
class PluginManager;
class OptimizationEngine;

// Directory statistics of one storage tier (see CacheStats::default_tier and
// CacheStats::small_tier).
struct TierStats {
  // Directory entries currently held by the tier's volumes (the tier's share
  // of CacheStats::current_entries).  Covers all processes in multi-process
  // mode: the count lives in the shared directory.
  uint64_t entries = 0;
  // Entries evicted because a bucket was full (bucket_full_evictions) or
  // full with a colliding tag (tag_collision_evictions); the same events as
  // the CacheStats fields of those names.  In multi-process (mmap-directory)
  // mode these are CUMULATIVE ACROSS PROCESSES: every writer adds to
  // counters in the shared directory, so they count since the volume was
  // created or last reset, whichever process evicted.  Otherwise process-local.
  // A rising bucket_full_evictions means the tier runs out of directory entries
  // before it runs out of space.
  uint64_t bucket_full_evictions = 0;
  uint64_t tag_collision_evictions = 0;
};

struct CacheStats {
  uint64_t ram_cache_hits = 0;
  uint64_t ram_cache_misses = 0;
  uint64_t disk_cache_hits = 0;
  uint64_t disk_cache_misses = 0;

  uint64_t bytes_read = 0;     // Not yet tracked per-operation (always 0)
  uint64_t bytes_written = 0;  // Not yet tracked per-operation (always 0)

  uint64_t current_entries = 0;
  uint64_t current_bytes = 0;
  uint64_t ram_cache_bytes = 0;

  // Stripe geometry summed across all disk volumes.  For a
  // single-volume cache stripe_count is that volume's stripe count and
  // stripe_bytes is the sum of its stripe sizes -- equal to the usable
  // (header-excluded) size on the auto path, or less by the dropped tail when
  // an explicit stripe_size leaves a partial last stripe.
  uint64_t stripe_count = 0;
  uint64_t stripe_bytes = 0;

  uint64_t evictions = 0;

  // Hit tracking flush diagnostics
  uint64_t hit_flush_successes = 0;
  uint64_t hit_flush_failures = 0;
  uint64_t hit_flush_total_delta = 0;  // Sum of all flushed hit deltas
  uint64_t hit_flush_fsyncs = 0;       // fsyncs after flush cycles (opt-in:
                                       // CacheConfig::fsync_after_hit_flush)
  // Deltas dropped because the cross-process write lock was contended or a
  // wrap raced the resolve; best-effort by contract, but surfaced so the
  // drop is observable rather than silently counted as a success.
  uint64_t hit_flush_lock_contended = 0;

  // Hits record_hit dropped without recording because the tracker's pending
  // set was at its hard bound (twice the configured maximum) and no flush
  // could drain it in time.  Best-effort like the contended drops above;
  // nonzero means the flush thread (or the reader-side sweeps, without one)
  // cannot keep up with the overflow.  Only hits that would add a NEW
  // pending entry are dropped, and the memory bound holds per grace window
  // (a quarter of a second), not instantaneously.
  uint64_t hit_overload_drops = 0;

  // Completed periodic directory syncs across all volumes (persistent mode;
  // see CacheConfig::directory_sync_interval)
  uint64_t directory_syncs = 0;
  // Periodic directory syncs that failed (a flush reported an error).  While
  // it grows, a crash can lose more than one interval of entries.  On a
  // filesystem that cannot flush, it grows with every interval and the
  // directory flush is skipped.
  uint64_t directory_sync_failures = 0;

  // Total raw fd fsyncs across all volumes (per-write + periodic +
  // init/removal).  Convoy instrument.
  uint64_t fsyncs = 0;

  // Wrap-cadence telemetry: how often the circular write buffer wraps back
  // to the start of a stripe's data area (aggregated across all volumes).
  // Sizing instrument for the eviction-vs-reader race.
  //
  // Units are deliberately nanoseconds on a steady clock (older stats in
  // this codebase use _ms on the wall clock).
  //
  // Semantics and caveats (see VolumeStats in src/core/volume.hpp for the
  // full discussion):
  // - Wraps happen per stripe but are counted per volume; on multi-stripe
  //   volumes the intervals measure inter-wrap spacing across the whole
  //   volume, not one buffer's wrap period. write_buffer_wraps is the
  //   primary signal.
  // - In multi-process (mmap-directory) mode, write_buffer_wraps and
  //   last_wrap_age_ns are shared across processes; the interval fields
  //   are per-process (only wraps performed by this process).
  // - last_wrap_interval_ns can be 0 while min_wrap_interval_ns > 0 when
  //   the most recently wrapped volume has wrapped exactly once.
  // - min <= last is not guaranteed when polled concurrently with a wrap.
  uint64_t write_buffer_wraps = 0;  // Total wraps since the volumes opened
  // Interval fields are 0 (undefined) until a volume has wrapped at least
  // twice. last_* fields describe the volume that wrapped most recently;
  // min is the smallest interval seen on any volume.
  uint64_t last_wrap_interval_ns = 0;
  uint64_t min_wrap_interval_ns = 0;
  // ns since the most recent wrap on any volume, at the time stats() was
  // called. Only meaningful when write_buffer_wraps > 0.
  uint64_t last_wrap_age_ns = 0;

  // Lease-based region pinning, aggregated
  // across all volumes.  All three are PROCESS-LOCAL — the writer that
  // defers/drops/forces is the one that counts — so in multi-process mode
  // each writer process reports its own view.
  uint64_t wraps_deferred_by_lease = 0;  // Wraps deferred by a live lease
  uint64_t writes_dropped_by_lease = 0;  // Fills dropped by deferred wraps
  uint64_t wraps_forced_past_lease = 0;  // Wraps forced past the
                                         // lease_wrap_ceiling (holds longer
                                         // than the ceiling are unprotected)

  // Live disk-hit borrows (open ReadHandles) across all volumes at the
  // instant stats() ran.  A GAUGE, not a counter; in
  // multi-process (mmap) mode it includes borrows held by ALL processes
  // (saturating at 255 per stripe).  Nonzero at cache-full means
  // wrap-needing fills are being deferred on the holders' behalf — the
  // signal that a consumer is holding handles open across its own writes.
  uint64_t borrows_outstanding = 0;

  // Directory entries evicted because a DIFFERENT key colliding on
  // (bucket, 12-bit tag) had to land in a completely full bucket — the
  // collider is replaced rather than silently updated in place (see
  // VolumeStats in src/core/volume.hpp).  Aggregated across all volumes;
  // PROCESS-LOCAL (the writer that evicts is the one that counts).
  uint64_t tag_collision_evictions = 0;

  // Number of currently-open disk volumes whose cross-process reset gate is
  // NOT in effect -- an incompatible open will reset even under a live peer.
  // A GAUGE.  Nonzero on ANY platform => the filesystem lacks working
  // byte-range locks (NFS/overlay, or an exotic Win32 redirector); move the
  // cache to one that has them if live-peer safety matters.  The gate is
  // implemented on Windows too, so nonzero is NOT expected there either (and
  // is nearly unreachable in practice: a filesystem where LockFileEx genuinely
  // fails typically fails the blocking init lock first, so open() fails with
  // IoError before the gate can degrade).
  uint64_t volumes_with_degraded_reset_gate = 0;

  // Volumes whose whole-file mapping failed at open and that run on the
  // slower per-operation mapping fallback (a gauge).  Nonzero usually means
  // address-space or memory-map limits; raise them for full speed.
  uint64_t volumes_without_whole_file_map = 0;

  // Directory entries evicted because a bucket was completely full of
  // current-phase entries with no tag collision to displace — the entry
  // nearest the wrap cursor is replaced so the write still lands (see
  // VolumeStats in src/core/volume.hpp).  Disjoint from
  // tag_collision_evictions.  Aggregated across all volumes; PROCESS-LOCAL
  // (the writer that evicts is the one that counts).  Appended at the tail to
  // match the field order of CycloneCacheStats (see cyclone_c.h:148-151).
  uint64_t bucket_full_evictions = 0;

  // Reset provenance COUNTERS, summed across volumes, monotonic since process
  // start and NOT cleared by close/reopen (unlike the gauge above).  Appended
  // at the tail to match the field order of CycloneCacheStats.
  //
  // THE ALARM: a cache reset ran on some volume while the reset gate was NOT in
  // effect, so a live peer MAY have been wiped.  Expected 0.  Deliberately does
  // NOT count a reset of a freshly created inode (no peer was possible), so a
  // routine `rm cyclone.dat` + reload never raises it.
  uint64_t resets_under_degraded_gate = 0;
  // The healthy upgrade path: a reset ran with the exclusive lifetime lock
  // proven held, i.e. no live peer had the volume open.
  uint64_t resets_gate_verified = 0;

  // Alternate-chain shadow bound; PROCESS-LOCAL, and appended at the tail to
  // match the field order of CycloneCacheStats.  Full semantics on
  // VolumeStats in src/core/volume.hpp.  Aggregated across volumes: every
  // counter is SUMMED unless its per-field note says otherwise --
  // alternate_max_chain_depth is a high-water MARK and is maxed, not summed.
  //
  //   alternate_shadows_unlinked: superseded same-id chain nodes spliced out
  //     by an alternate write -- the mechanism working.
  //   alternate_splice_deferred: superseded nodes left linked because the
  //     splice could not proceed (the write still succeeded).  The leading
  //     indicator that the depth bound is degrading.
  //   alternate_chain_resets: chains reset at the traversal cap because every
  //     visible node was a superseded copy of the id being written.  Nonzero
  //     in steady state is an alert.
  //   alternate_max_chain_depth: HIGH-WATER MARK (not a sum) of the physical
  //     chain depth seen by an alternate write before it prepended.  Expect it
  //     to settle at the number of distinct alternate ids stored per key.
  //   alternate_wrap_refusals: writes whose allocation wrapped the stripe and
  //     that therefore refused to link their new head to the pre-wrap chain,
  //     starting a fresh chain instead.  This is what a wrap-race
  //     event looks like post-migration.  In practice flush mode only: with
  //     wrap retention the write carries the chain forward instead
  //     (alternates_carried_forward below).
  uint64_t alternate_shadows_unlinked = 0;
  uint64_t alternate_splice_deferred = 0;
  uint64_t alternate_chain_resets = 0;
  uint64_t alternate_max_chain_depth = 0;
  uint64_t alternate_wrap_refusals = 0;

  // Cross-process RAM coherence (PROCESS-LOCAL, summed across volumes,
  // appended at the tail to match the field order of CycloneCacheStats).
  // Both stay 0 unless CacheConfig::cross_process_ram_coherence is set AND
  // the cache runs with the shared mmap directory -- which is how a consumer
  // tells the feature apart from a no-op.  Full semantics on VolumeStats in
  // src/core/volume.hpp.
  //
  //   ram_coherence_rejections: RAM hits discarded because a peer (or this
  //     process) mutated the key's directory bucket since the entry was
  //     admitted.  Nonzero PROVES the feature is doing work and quantifies
  //     real peer-write staleness.  Mind the arithmetic -- the RAM cache
  //     counts the hit before the volume rejects it:
  //       true_served_ram_hits    = ram_cache_hits - ram_coherence_rejections
  //       false_invalidation_rate = ram_coherence_rejections / ram_cache_hits
  //     A high ratio means BUCKET granularity is costing you (any write to
  //     the bucket invalidates, not just a re-record of your key); the honest
  //     responses are a smaller RAM tier, better write partitioning, or
  //     turning the knob back off.
  //   ram_coherence_put_rejections: RAM inserts declined because the bucket
  //     moved during the read that would have populated the entry.  A
  //     saving or a one-read deferral: cross-process the entry would have
  //     failed its first validation; single-process the declined copy is
  //     stale when the publish landed after the reader's probe (it would
  //     have replaced the newer copy with the superseded one) but FRESH
  //     when it landed between the reader's version sample and its probe,
  //     and that read's successor pays one extra disk read to populate
  //     (measured at about 0.5% of writes under one hot key; hit rate
  //     unchanged).  Either way the same crowding signal.  Counted in
  //     single-process mode too, where the same re-check is the read path's
  //     publish guard.
  uint64_t ram_coherence_rejections = 0;
  uint64_t ram_coherence_put_rejections = 0;

  // Large-document readahead hints issued on the disk read path, summed
  // across all volumes (see CacheConfig::readahead_min_bytes).  Counts the
  // hints that got past the per-document re-advise filter, so it is a
  // measure of hints issued rather than of large reads served (on Linux a
  // hint whose range is already fully resident stops at a mincore()
  // check).
  // PROCESS-LOCAL.  Appended at the tail so positional initialisation and
  // the layout of the fields above are unchanged; NOT mirrored in
  // CycloneCacheStats (the C API).
  uint64_t readahead_hints_issued = 0;

  // Wrap retention (CacheConfig::wrap_retention; PROCESS-LOCAL, summed
  // across volumes, appended at the tail).  All stay 0 in flush mode.  Full
  // semantics on VolumeStats in src/core/volume.hpp.
  //   frontier_advances: gated moves of the clean frontier that published.
  //   advances_deferred_by_lease: mandatory advances deferred by a live
  //     borrow of a chunk they would expose; each dropped its fill (also in
  //     writes_dropped_by_lease).  Watch it the way wraps_deferred_by_lease
  //     is watched in flush mode.
  //   early_advances_skipped: optional runway advances skipped because a
  //     chunk was borrowed (never drops a fill).
  //   retained_hits: disk hits served from the retained previous pass --
  //     what retention buys, directly.
  //   stamp_rejections: candidates whose pass stamp contradicted their
  //     class (stale survivors; lost timeline after power loss).
  uint64_t frontier_advances = 0;
  uint64_t advances_deferred_by_lease = 0;
  uint64_t early_advances_skipped = 0;
  uint64_t retained_hits = 0;
  uint64_t stamp_rejections = 0;

  // Alternate carry-forward (wrap retention; PROCESS-LOCAL, summed across
  // volumes, appended at the tail to match CycloneCacheStats).  All stay 0
  // in flush mode.  Full semantics on VolumeStats in src/core/volume.hpp.
  //   alternates_carried_forward: alternates of a RETAINED chain that an
  //     alternate write rewrote into the current pass beside its new head,
  //     so the key's other alternates keep resolving.
  //   alternate_carry_bytes: bytes those rewrites cost (the write
  //     amplification of the carry).
  //   alternates_carry_dropped: visible retained alternates a carry did not
  //     keep (over the count or byte cap, or unreadable when copied).
  uint64_t alternates_carried_forward = 0;
  uint64_t alternate_carry_bytes = 0;
  uint64_t alternates_carry_dropped = 0;

  // Directory probes that spent the whole seqlock wait budget because a
  // writer held the key's directory bucket; a lookup then returned
  // CacheError::Busy (PROCESS-LOCAL, summed across volumes, appended at the
  // tail to match CycloneCacheStats).  Expected near 0; full semantics on
  // VolumeStats in src/core/volume.hpp.
  uint64_t directory_read_timeouts = 0;

  // Readahead hints on reads that ran the CRC pass (see
  // CacheConfig::cold_readahead_min_bytes and sequential_readahead_bytes),
  // summed across volumes.  cold_readahead_hints: over one document below
  // readahead_min_bytes.  sequential_readahead_hints: extended past the
  // document because the read continued a sequential run of its stripe.
  // PROCESS-LOCAL, appended at the tail; NOT mirrored in CycloneCacheStats.
  uint64_t cold_readahead_hints = 0;
  uint64_t sequential_readahead_hints = 0;
  // CRC-pending reads that skipped the per-document hint because the
  // document was written recently (ends within 4 MiB behind its stripe's
  // write cursor) and so is almost certainly resident.  PROCESS-LOCAL.
  uint64_t recent_write_hint_skips = 0;

  // Write-behind (CacheConfig::write_behind; PROCESS-LOCAL, summed across
  // volumes, appended at the tail; NOT mirrored in CycloneCacheStats).  Both
  // stay 0 when it is off or the platform has no sync_file_range.
  //   write_behind_ranges: large documents whose write-back was started.
  //   write_behind_us: total time writers spent in those calls: how much the
  //     device held them back.
  uint64_t write_behind_ranges = 0;
  uint64_t write_behind_us = 0;

  // Per-tier directory statistics (appended at the tail).  default_tier
  // sums the default volumes, small_tier the small-object volume (all zero
  // when the small tier is off).  Mirrored in CycloneCacheStats as
  // default_tier_* and small_tier_*.
  TierStats default_tier;
  TierStats small_tier;

  // Bytes of old cache files this cache removed (CacheConfig::reclaim_policy
  // at start(), and reclaim_cache_files() calls that named it first in the
  // live set).  Mirrored in CycloneCacheStats.
  uint64_t reclaimed_bytes = 0;
  // Volume opens that went ahead without the cross-process lifetime lock (or
  // with a fallback for the lock that orders openers) because the lock call
  // kept failing with an error that does not prove the filesystem lacks locks
  // (for example ENOLCK), after start() retried.  Such an open works as before,
  // but a peer cannot see it.  Expected 0. Mirrored in CycloneCacheStats.
  uint64_t lock_degraded_opens = 0;
};

// Thread-safe counters for stats updated from background threads (hit tracker).
// Separated from CacheStats to avoid making the public struct harder to use.
struct AtomicFlushStats {
  std::atomic<uint64_t> hit_flush_successes{0};
  std::atomic<uint64_t> hit_flush_failures{0};
  std::atomic<uint64_t> hit_flush_total_delta{0};
  std::atomic<uint64_t> hit_flush_fsyncs{0};
  std::atomic<uint64_t> hit_flush_lock_contended{0};
};

// Identity of one open volume's backing file (see Cache::volume_files()).
struct VolumeFileInfo {
  // VolumeConfig::path as configured by the caller.  The automatic small-tier
  // carve-out volume appears with its derived "<configured path>.small".
  std::string configured_path;
  // Actual on-disk path after structural-fingerprint naming -- generally
  // "<stem>-<format major>-<geohash><ext>", or configured_path itself when an
  // existing legacy file at that path was adopted (see fingerprint_cache_path
  // in src/core/volume.cpp).
  std::string file_path;
  Tier tier = Tier::kDefault;
};

class Cache {
 public:
  Cache();
  explicit Cache(const CacheConfig &config);
  ~Cache();

  Cache(const Cache &) = delete;
  Cache &operator=(const Cache &) = delete;
  // Not movable either: the background threads and the optimization engine
  // hold its address.  Move the unique_ptr create() returns.

  static std::expected<std::unique_ptr<Cache>, CacheError> create(
      const CacheConfig &config);

  std::expected<void, CacheError> add_volume(const std::string &path,
                                             size_t size);
  std::expected<void, CacheError> add_volume(const VolumeConfig &config);

  // start() opens the volumes and starts the background threads (hit-count
  // flush, periodic directory sync, the optimization engine when enabled);
  // stop() joins them and closes the volumes.  The destructor calls stop().
  // When start() fails, whatever it had started is stopped again, and it can
  // be called once more; InternalError is a thread that could not be started
  // or memory that ran out.  The threads block the signals sent to the
  // process (POSIX), so the application's handlers never run on them.
  //
  // FORK CONTRACT (POSIX; Windows has no fork).  A process may fork() while
  // a Cache is running, which is what a forking server does: the parent
  // opens the cache, the workers it forks use the inherited object.
  //
  // What the library guarantees:
  //   - None of ITS threads is in the middle of a pass at the instant of a
  //     fork: fork() waits (in a pthread_atfork handler) for a background
  //     pass in flight and holds new ones off until it returns.  So a child
  //     never inherits a lock held by a thread that does not exist in it.
  //     The wait is one pass long at most -- normally microseconds, as long
  //     as an fsync of the volume when a directory sync is in flight.  It
  //     has no timeout.  A pass never runs application code: with the
  //     optimization engine, fork() waits for a worker's read of the source
  //     or write of the result, never for a plugin's transform().
  //   - The parent is unaffected by the fork: its threads carry on.
  //   - In the child, the inherited Cache reads and writes as before
  //     (read_sync, write_sync, exists, remove, stats, ...).  In
  //     multi-process mode the child shares the parent's process_index and
  //     the same volume file, and parent and children use the cache
  //     together.
  //   - The child has NO background threads, and none are started for it:
  //     pending hit counts are written when a per-key or total threshold is
  //     reached (CacheConfig::hit_flush_threshold) instead of on a timer,
  //     and the periodic directory sync is the parent's (it covers the
  //     shared mapping).  optimization_engine() returns nullptr.
  //   - stop() in the child joins nothing and takes no lock: it marks the
  //     inherited Cache finished and leaves the thread-owning parts to the
  //     parent.  Calling it again, destroying the Cache, or exiting without
  //     either is safe.  After it, start() returns CacheError::Closed and
  //     every operation NotInitialized; a child that wants a cache with
  //     background threads of its own creates a new Cache.
  //
  // What stays the application's responsibility:
  //   - Multi-process mode, when more than one of the processes goes on using
  //     the cache.  set_multi_process(0, 1) is enough.  Without it each
  //     process has its own copy of the directory and of the write position
  //     from the fork on: they do not see each other's entries and write
  //     over each other's documents.  Opening, forking and leaving the cache
  //     to one process (a parent that exits, as a daemon's does) is fine in
  //     either mode.
  //   - Its own threads.  If another application thread is inside a Cache
  //     call at the instant of the fork, the child may inherit a lock that
  //     thread held, as with any library.  Fork from a process whose other
  //     threads are not using the cache (a server parent has none).
  //   - Only fork() runs the handlers.  A child made with vfork(), or with
  //     clone() directly, must not touch the Cache; posix_spawn() and
  //     fork()+exec() are fine.
  //   - ReadHandles and WriteHandles open at the fork belong to the
  //     parent; the child must not use or close its copies.
  //   - Optimization plugins.  A plugin's code runs on a library thread but
  //     counts as the application's: what transform() does with the cache
  //     through its context is covered like a call from any other
  //     application thread, i.e. not at all if another thread forks at that
  //     instant.  A plugin that needs a helper process should start it with
  //     posix_spawn(), which runs no fork handlers.  A plain fork() in
  //     transform() works too, and waits for the background passes like any
  //     other fork.
  //     Either way the helper starts with the library thread's signal
  //     mask, which blocks nearly everything.  Reset it, with
  //     POSIX_SPAWN_SETSIGMASK or sigprocmask(), or the helper will not
  //     react to SIGTERM.
  std::expected<void, CacheError> start();
  void stop();

  [[nodiscard]] bool is_running() const;

  // All key-routed operations take an optional storage tier (see the Tier
  // documentation in config.hpp).  Tier::kDefault preserves the existing
  // behavior; Tier::kSmall routes to the dedicated small-object volume when
  // the small tier is enabled, and falls back to default routing otherwise.
  Task<std::expected<ReadHandle, CacheError>> open_read(
      const CacheKey &key, Tier tier = Tier::kDefault);
  Task<std::expected<WriteHandle, CacheError>> open_write(
      const CacheKey &key, Tier tier = Tier::kDefault);
  Task<std::expected<WriteHandle, CacheError>> open_write(
      const CacheKey &key, uint64_t content_length, Tier tier = Tier::kDefault);
  Task<std::expected<UpdateHandle, CacheError>> open_update(
      const CacheKey &key);
  Task<std::expected<void, CacheError>> remove(const CacheKey &key,
                                               Tier tier = Tier::kDefault);
  Task<std::expected<bool, CacheError>> exists(const CacheKey &key,
                                               Tier tier = Tier::kDefault);

  std::expected<ReadHandle, CacheError> read_sync(const CacheKey &key,
                                                  Tier tier = Tier::kDefault);
  std::expected<WriteHandle, CacheError> write_sync(const CacheKey &key,
                                                    Tier tier = Tier::kDefault);
  std::expected<WriteHandle, CacheError> write_sync(const CacheKey &key,
                                                    uint64_t content_length,
                                                    Tier tier = Tier::kDefault);
  std::expected<void, CacheError> remove_sync(const CacheKey &key,
                                              Tier tier = Tier::kDefault);
  std::expected<bool, CacheError> exists_sync(const CacheKey &key,
                                              Tier tier = Tier::kDefault);

  // Alternate chain operations
  std::expected<std::vector<AlternateInfo>, CacheError> list_alternates_sync(
      const CacheKey &key, Tier tier = Tier::kDefault);
  std::expected<WriteHandle, CacheError> write_alternate_sync(
      const CacheKey &key, AlternateId alternate_id, uint64_t content_length,
      Tier tier = Tier::kDefault);
  std::expected<ReadHandle, CacheError> read_alternate_sync(
      const CacheKey &key, const StorageAlternateSelector &selector,
      const AlternateSelectionContext &ctx, Tier tier = Tier::kDefault);
  std::expected<void, CacheError> remove_alternate_sync(
      const CacheKey &key, AlternateId alternate_id,
      Tier tier = Tier::kDefault);

  // Evict a specific (key, alternate) entry from the RAM cache.
  // No-op if RAM cache is disabled or the entry is not present.
  // (The small tier has no RAM cache, so kSmall is always a no-op there.)
  //
  // Best-effort hint only: unlike the remove/commit paths, this eviction
  // is NOT paired with a Stripe::remove_epoch bump, so it is not
  // synchronized with in-flight read-path repopulation — a concurrent read
  // that already probed the directory can re-put the entry after this call
  // returns (its conditional put's predicate still passes).  Callers
  // needing a no-resurrection guarantee must use remove_sync /
  // remove_alternate_sync instead.
  void evict_from_ram_cache(const CacheKey &key, AlternateId id,
                            Tier tier = Tier::kDefault);

#ifdef CYCLONE_HTTP_PLUGIN
  Task<std::expected<ReadHandle, CacheError>> open_read_http(
      const CacheKey &key, std::span<const std::byte> request_headers);
#endif

  [[nodiscard]] CacheStats stats() const;
  void reset_stats();

  [[nodiscard]] const CacheConfig &config() const;

  [[nodiscard]] size_t volume_count() const;

  // The backing file of every added volume, in add_volume() order (the
  // automatic small-tier carve-out appears as its own entry).  Structural-
  // fingerprint naming means file_path generally DIFFERS from the configured
  // path, and the mapping is stateful (an adopted legacy file keeps its raw
  // name) -- so embedders that touch the volume file itself (permission
  // fix-ups, reset-by-delete, opening a sendfile FD) must take file_path from
  // here rather than re-deriving it.  Populated by add_volume(); entries are
  // never removed for the life of the Cache.
  [[nodiscard]] std::vector<VolumeFileInfo> volume_files() const;
  [[nodiscard]] uint64_t total_capacity() const;
  [[nodiscard]] uint64_t bytes_used() const;

  // True when the small-object tier is enabled (a dedicated small volume
  // exists).  False either because small_tier_percent is 0 or because the
  // configured total was too small to host both tiers and the carve-out was
  // silently disabled (see CacheConfig::small_tier_percent) — integrators
  // that require the tier should assert this after add_volume().
  [[nodiscard]] bool small_tier_active() const;

  // True when cross-process RAM-cache coherence is actually in effect:
  // the knob is set AND the cache runs with the shared mmap directory AND a
  // RAM tier exists.  Enabling the knob without the other two is silently
  // inert (nothing to validate, or no shared signal to validate against), so
  // integrators that require the guarantee should assert this after
  // add_volume() rather than trust the config field.  See
  // CacheConfig::cross_process_ram_coherence.
  [[nodiscard]] bool cross_process_ram_coherence_active() const;

  PluginManager &plugin_manager();
  [[nodiscard]] const PluginManager &plugin_manager() const;

  // The background optimization engine, or nullptr unless
  // CacheConfig::optimization_config.enabled was true at create() (it is
  // false by default).  The engine is embedder-driven: Cyclone never calls
  // its on_write_complete() hook, so the embedder registers its
  // OptimizationPlugins here and calls
  // optimization_engine()->on_write_complete(...) after its own writes.
  // Valid for the Cache's lifetime once created; stop() stops the engine
  // but keeps the pointer valid until the Cache is destroyed.  The exception
  // is a forked child that inherited a running Cache: the engine's threads
  // do not exist there, so the accessor returns nullptr from the fork on
  // (see the fork contract at start()/stop()).  Do not carry an engine
  // pointer obtained before a fork into the child; on_write_complete() is
  // a no-op there, the engine's other methods are not safe to call.
  OptimizationEngine *optimization_engine();
  [[nodiscard]] const OptimizationEngine *optimization_engine() const;

 private:
  friend class OptimizationEngine;
  friend struct ReclaimAccess;

  [[nodiscard]] std::expected<
      std::pair<std::shared_lock<std::shared_mutex>, Volume *>, CacheError>
  lock_and_select(const CacheKey &key, Tier tier) const;

  // read_sync() / write_alternate_sync() for the optimization engine's own
  // work: identical, except that they are not reported to the engine's load
  // monitor (background work is not cache load).
  std::expected<ReadHandle, CacheError> read_sync_unrecorded(
      const CacheKey &key, Tier tier = Tier::kDefault);
  std::expected<WriteHandle, CacheError> write_alternate_sync_unrecorded(
      const CacheKey &key, AlternateId alternate_id, uint64_t content_length,
      Tier tier = Tier::kDefault);

  // add_volume() body without locking; callers hold _impl->mutex exclusively.
  std::expected<void, CacheError> add_volume_locked(const VolumeConfig &config);

  // start() body; the caller holds the gate exclusively and undoes whatever
  // was started when this fails or throws.
  std::expected<void, CacheError> start_locked();

  struct Impl;
  std::unique_ptr<Impl> _impl;
};

}  // namespace cyclone
