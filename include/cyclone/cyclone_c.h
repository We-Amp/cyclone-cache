// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#ifndef CYCLONE_C_H
#define CYCLONE_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* This header must compile as C11 as well as C++, so every type below is a
 * typedef rather than a C++ alias declaration. */
// NOLINTBEGIN(modernize-use-using)

/* --------------------------------------------------------------------------
 * Error codes
 * -------------------------------------------------------------------------- */

/*
 * Error code.  Spelled as a fixed-width typedef plus an anonymous enum of
 * constants rather than an enum type: C11 has no enum-base syntax, so a plain
 * C `enum` would be int-sized while the C++ `enum : uint8_t` it replaces is
 * one byte.  uint8_t is exactly one byte in both languages, so the ABI is
 * identical either side of the boundary.  Two consequences for C++ callers:
 * it is not a distinct type (any integer converts to it without a cast), and
 * streaming it prints a character -- log it as static_cast<unsigned>(err).
 */
typedef uint8_t CycloneError;
enum {
  CYCLONE_OK = 0,      /* Success */
  CYCLONE_NOT_FOUND,   /* Entry not found (also used by exists() for "does not
                          exist") */
  CYCLONE_EXISTS,      /* Entry already exists */
  CYCLONE_NO_SPACE,    /* No room for the write.  Either for the moment: open
                          read handles protect the bytes it would replace (try
                          again later), or the limit on fetches in flight is
                          reached.  Or for good: the object does not fit in one
                          stripe of the cache, or is over 4 GiB.  A full disk is
                          CYCLONE_IO_ERROR. */
  CYCLONE_IO_ERROR,    /* I/O operation failed; also a full disk or quota */
  CYCLONE_CORRUPTED,   /* Data corruption detected */
  CYCLONE_INVALID_KEY, /* Invalid cache key */
  CYCLONE_INVALID_ARGUMENT, /* Invalid function argument (NULL pointer,
                               zero-length key, etc.) */
  CYCLONE_NOT_INITIALIZED,  /* Cache not started or shutting down */
  CYCLONE_INTERNAL_ERROR,   /* Unexpected internal error (should not occur in
                               normal use) */
  CYCLONE_RESET_REFUSED_LIVE_PEER, /* Cache reset refused: another process
                                      still has this cache open; drain it and
                                      retry.  This enum is APPEND-ONLY: new
                                      codes go at the tail, existing values
                                      never renumber. */
  CYCLONE_OBJECT_TOO_LARGE,        /* Write content exceeds the configured
                                      max_object_size */
  CYCLONE_BUSY, /* Transient contention; retry.  From a read or exists: a
                  writer held the key's directory bucket for the whole wait
                  budget (5 ms), so whether the key is present is UNKNOWN --
                  not a miss.  From a write, delete or hit-count update: a
                  contended or raced lock (previously reported as
                  CYCLONE_INTERNAL_ERROR). */

  /* The codes below were previously reported as CYCLONE_INTERNAL_ERROR.  A
     caller should treat a code it does not recognise as a failure. */

  /* An operation gave up after its time budget.  From
     cyclone_cache_drain_pending(): fetches were still outstanding at the
     deadline. */
  CYCLONE_TIMEOUT,
  /* Multi-process mode: the write was refused because another process owns
     the key's stripe.  Expected, not a failure: the owning process writes
     the key. */
  CYCLONE_NOT_OWNED,
  /* The cache file was written in a format this library cannot open. */
  CYCLONE_INCOMPATIBLE_VERSION
};

/* --------------------------------------------------------------------------
 * Storage tiers
 * -------------------------------------------------------------------------- */

/*
 * Storage tier for key-routed operations (see the *_tier function variants
 * and CycloneCacheConfig::small_tier_percent).  The two tiers are physically
 * separate keyspaces: the same key written to both tiers refers to two
 * independent entries.
 */
typedef uint8_t CycloneTier;
enum {
  CYCLONE_TIER_DEFAULT = 0, /* Hash-routed default (payload) volume — the
                               behavior of the tier-less functions */
  CYCLONE_TIER_SMALL = 1    /* Dedicated small-object volume, isolated from
                               default-tier eviction churn.  Falls back to
                               the default tier when the small tier is
                               disabled, so callers may pass it
                               unconditionally. */
};

/* --------------------------------------------------------------------------
 * Opaque handles
 * -------------------------------------------------------------------------- */

typedef struct CycloneCacheHandle CycloneCacheHandle;
typedef struct CycloneReadHandle CycloneReadHandle;

/* --------------------------------------------------------------------------
 * Configuration
 * -------------------------------------------------------------------------- */

typedef struct {
  const char *cache_path; /* UTF-8, on Windows too.  Two processes that have
                             the same path open need enable_mmap_directory */
  uint64_t cache_size_bytes;
  uint64_t ram_cache_size_bytes; /* In-memory (RAM) tier size in bytes, copied
                                    verbatim to CacheConfig::ram_cache_size.
                                    There is NO sentinel mapping here, so 0
                                    means the RAM tier is DISABLED -- not the
                                    256 MB C++ default.  A
                                    zero-initialised config therefore runs
                                    disk-only; pass an explicit size to get a
                                    RAM tier.  This is the opposite convention
                                    from max_object_size below, where C 0 means
                                    "the library default": for a size knob a
                                    zero-byte cache is the natural reading of
                                    zero, and remapping it would silently
                                    change every config that passes 0 today. */
  int enable_checksum;           /* Copied verbatim to
                                    CacheConfig::enable_checksum (C++
                                    default TRUE).  Every document is
                                    written with a CRC-32C and verified on
                                    read whatever this says; 0 does not
                                    turn either off.  Its only effect:
                                    multi-process mode
                                    (enable_mmap_directory) refuses to start
                                    when it is 0, so set it to 1. */
  uint32_t num_segments;
  uint32_t max_in_flight_requests; /* Max concurrent miss handler calls.  0 is
                                      NOT unlimited: the bridge maps 0 to the
                                      default limit of 10000, so a C caller
                                      cannot disable the limit by passing 0. */
  int enable_mmap_directory; /* Non-zero: use mmap'd directory for cross-process
                                sharing */
  uint32_t small_tier_percent;  /* 0 = small tier disabled (default).  When > 0
                                   (clamped to 1..50), this percentage of
                                   cache_size_bytes is carved out into a
                                   physically separate small-object volume
                                   (stored at "<cache_path>.small") that only
                                   CYCLONE_TIER_SMALL operations route to.  If
                                   cache_size_bytes is too small to host both
                                   tiers, the tier is silently disabled and
                                   CYCLONE_TIER_SMALL falls back to the default
                                   tier — check cyclone_cache_small_tier_active()
                                   after create.
                                   ABI note: this trailing field extends the
                                   struct (same additive precedent as
                                   enable_mmap_directory).  There is NO
                                   mixed-version ABI safety for a distributed
                                   shared library: a caller compiled against an
                                   older header passes a smaller struct and the
                                   library would read garbage here.  Recompile
                                   against this header when adopting. */
  int disable_alternate_unlink; /* KILL SWITCH, default off (0 = the unlink is
                                   ENABLED, which is what you want).  Non-zero
                                   stops alternate writes from splicing the
                                   superseded same-id chain node out, restoring
                                   the unbounded-shadow behaviour in which a
                                   key refreshed enough times becomes
                                   permanently unwritable.  Stated in the
                                   negative deliberately: a zero-initialised
                                   config must land on the SAFE setting.  The
                                   wrap-frontier link refusal and the
                                   single-id chain reset stay active either
                                   way.  Same trailing-field ABI note as
                                   small_tier_percent above. */
  uint64_t max_object_size; /* Per-object content-size bound in bytes.  Sentinel
                               semantics, deliberately different from the C++
                               CacheConfig::max_object_size (where 0
                               disables):
                                 0          = the library default
                                              (64 MB) — NOT "disabled",
                                              so a zero-initialised config
                                              lands on the safe bounded
                                              setting;
                                 UINT64_MAX = the bound is disabled
                                              (maps to C++ 0);
                                 any other N = reject writes whose content
                                              exceeds N bytes with
                                              CYCLONE_OBJECT_TOO_LARGE; a
                                              write at exactly N bytes
                                              succeeds.
                               Note the asymmetry with
                               ram_cache_size_bytes above, which has no
                               sentinel mapping at all: there 0 means
                               DISABLED, here 0 means the default.
                               Same trailing-field ABI note as
                               small_tier_percent above. */
  int enable_cross_process_ram_coherence;
  /* Non-zero: validate every RAM-cache hit against the shared directory's
     bucket version, so a peer process's re-record or purge is not served
     from this process's RAM tier.  Zero-initialised = OFF = the
     the historical behaviour, unchanged -- positive logic, because the C++
     default is already the safe one.

     Set it PER PROCESS, independently: it is a local statement ("validate
     my own RAM hits"), never a duty owed to peers.  No peer needs the same
     setting, and no peer needs to be restarted or upgraded first -- every
     directory mutation already publishes the signal this reads.

     Costs one shared-memory load per RAM hit.  Inert unless
     enable_mmap_directory is also set AND ram_cache_size_bytes > 0; call
     cyclone_cache_cross_process_ram_coherence_active() after create to
     confirm it took effect, and watch ram_coherence_rejections against
     ram_cache_hits in CycloneCacheStats to price it -- the signal is per
     BUCKET, so unrelated writes to the same bucket also invalidate.

     Same trailing-field ABI note as small_tier_percent above. */
  int disable_wrap_retention;
  /* Non-zero: FLUSH mode -- a wrap of a stripe's circular data area makes
     the whole previous pass unreadable at once.  Zero-initialised = the
     library default, which is wrap RETENTION (CacheConfig::wrap_retention:
     the previous pass stays readable until the forward fill needs its
     bytes).  Stated in the negative so a zero-initialised config lands on
     the default; set it to 1 to opt out.

     The mode is persisted in the volume when it is CREATED.  An open whose
     mode disagrees with the file goes through the same live-peer reset gate
     as a format change: refused with CYCLONE_RESET_REFUSED_LIVE_PEER while
     another process holds the volume, a cold reset otherwise.  With
     cache_size_bytes == 0 (attach to an existing volume) it is always
     refused, with CYCLONE_INVALID_ARGUMENT.
     Every process sharing a cache must therefore pass the same value.

     Same trailing-field ABI note as small_tier_percent above: there is NO
     mixed-version ABI safety.  A caller compiled against an older header
     passes a smaller struct and the library reads garbage here; recompile
     against this header when adopting it. */
} CycloneCacheConfig;

/* --------------------------------------------------------------------------
 * Statistics
 * -------------------------------------------------------------------------- */

typedef struct {
  uint64_t ram_cache_hits;
  uint64_t ram_cache_misses;
  uint64_t disk_cache_hits;
  uint64_t disk_cache_misses;
  uint64_t bytes_read;
  uint64_t bytes_written;
  uint64_t evictions;
  uint64_t current_size;
  uint64_t current_entries;

  /* Wrap-cadence telemetry (append-only extension; see CacheStats in
   * cache.hpp for full semantics). Intervals are steady-clock ns, 0 until
   * a volume has wrapped at least twice; in multi-process mode the
   * interval fields are per-process while write_buffer_wraps and
   * last_wrap_age_ns are shared. Appending here is safe only because
   * embedders compile against vendored headers in lockstep with this
   * library; a separately-compiled old caller passing its old, smaller
   * struct would be unsafe (the struct is caller-allocated and
   * cyclone_cache_stats() writes all fields). */
  uint64_t write_buffer_wraps;
  uint64_t last_wrap_interval_ns;
  uint64_t min_wrap_interval_ns;
  uint64_t last_wrap_age_ns;

  /* Lease-based region pinning counters (append-only extension,
   * same lockstep-compilation caveat as above).  All three are
   * process-local: the writer that defers/drops/forces is the one that
   * counts. */
  uint64_t wraps_deferred_by_lease; /* Wraps deferred by a live read lease */
  uint64_t writes_dropped_by_lease; /* Fills dropped by deferred wraps */
  uint64_t wraps_forced_past_lease; /* Wraps forced past lease_wrap_ceiling */

  /* Directory entries evicted because a different key colliding on the
   * (bucket, 12-bit tag) pair had to land in a completely full bucket
   * (append-only extension, same lockstep-compilation caveat as above).
   * Process-local: the writer that evicts is the one that counts. */
  uint64_t tag_collision_evictions;

  /* Live disk-hit borrows (open read handles) across all volumes at the
   * instant the stats call ran (append-only extension, same
   * lockstep-compilation caveat as above).  A GAUGE, not a counter; in
   * multi-process mode it includes borrows held by ALL processes
   * (saturating at 255 per stripe). */
  uint64_t borrows_outstanding;

  /* Cross-process reset gate.  NOTE: a prior field (volumes_coexisting_with_
   * live_peer) was REMOVED here -- this struct is compiled in lockstep with its
   * consumers (vendored build), so rebuild ALL consumers; a stale prebuilt
   * artifact would read this gauge from the wrong offset.  GAUGE over
   * currently-open volumes:
   *   volumes_with_degraded_reset_gate: the reset gate is not in effect (the
   *     filesystem lacks working byte-range locks, so an incompatible open
   *     resets even under a live peer).  Nonzero on ANY platform => use a
   *     filesystem with working advisory locks if live-peer safety matters.
   *     The gate is implemented on Windows too, so nonzero is NOT expected
   *     there either (it was, when the gate was POSIX-only; in practice a
   *     Windows filesystem where LockFileEx genuinely fails tends to fail
   *     the blocking init lock first, so open() fails with an I/O error
   *     before the gate can degrade). */
  uint64_t volumes_with_degraded_reset_gate;

  /* Directory entries evicted because a bucket was completely full of
   * current-phase entries with no tag collision to displace -- the entry
   * nearest the wrap cursor is replaced so the write still lands (append-only
   * extension, same lockstep-compilation caveat as above). Disjoint from
   * tag_collision_evictions.  Process-local: the writer that evicts is the one
   * that counts. */
  uint64_t bucket_full_evictions;

  /* Reset provenance (append-only extension at the TAIL, same lockstep-
   * compilation caveat as above -- rebuild ALL consumers).  Both are monotonic
   * COUNTERS since process start, summed across volumes, and are NOT cleared by
   * close/reopen (unlike volumes_with_degraded_reset_gate, which is a gauge).
   *
   *   resets_under_degraded_gate: THE ALARM.  A cache reset ran on some volume
   *     while the reset gate was NOT in effect, so a live peer MAY have been
   *     wiped out from under itself.  Expected 0; investigate any nonzero value
   *     together with volumes_with_degraded_reset_gate (the fix is a filesystem
   *     with working byte-range locks).  Deliberately does NOT count a reset of
   *     a FRESHLY CREATED cache file: a brand-new inode cannot be shared with a
   *     peer, so a routine `rm cyclone.dat` + reload is not an alarm and must
   *     not read as one.
   *
   *   resets_gate_verified: the healthy upgrade path.  A reset ran with the
   *     exclusive lifetime lock proven held, i.e. no live peer had the volume
   *     open.  Together the two say how many real wipes happened and how many
   *     of them were actually protected. */
  uint64_t resets_under_degraded_gate;
  uint64_t resets_gate_verified;

  /* Alternate-chain shadow bound (append-only extension at the TAIL, same
   * lockstep-compilation caveat as above -- rebuild ALL consumers).
   * Process-local; see CacheStats in cache.hpp for the full semantics.
   * Aggregated across volumes: every counter is SUMMED unless its per-field
   * note says otherwise -- alternate_max_chain_depth is a high-water MARK
   * and is maxed, not summed.
   *
   *   alternate_shadows_unlinked: superseded same-id chain nodes spliced out
   *     by an alternate write.  Re-recording an alternate id prepends a new
   *     document; this counts the superseded copies removed from the chain,
   *     i.e. the depth bound working.
   *   alternate_splice_deferred: superseded nodes LEFT LINKED because the
   *     splice could not proceed (contention, or a wrap racing the write).
   *     The write itself always succeeded -- the mechanism is best-effort by
   *     contract.  A rising ratio against the counter above is the leading
   *     indicator that chain depth is creeping up again.
   *   alternate_chain_resets: chains reset at the traversal cap because every
   *     visible node was a superseded copy of the id being written -- the
   *     backstop that keeps a heavily-refreshed key writable.  Nonzero in
   *     steady state is an alert, not routine.
   *   alternate_max_chain_depth: HIGH-WATER MARK (a max, NOT a sum) of the
   *     physical chain depth an alternate write saw before prepending.
   *     Expect it to settle at the number of distinct alternate ids the
   *     workload stores per key.
   *   alternate_wrap_refusals: writes whose allocation wrapped the circular
   *     buffer and that therefore refused to link their new head to the
   *     pre-wrap chain, starting a fresh chain instead and orphaning the
   *     stale one.  Neither shadow counter above moves on a refusal,
   *     so without this counter a refusal is indistinguishable from an
   *     ordinary wrap.  In practice flush mode only: with wrap retention the
   *     write carries the chain forward (alternates_carried_forward). */
  uint64_t alternate_shadows_unlinked;
  uint64_t alternate_splice_deferred;
  uint64_t alternate_chain_resets;
  uint64_t alternate_max_chain_depth;
  uint64_t alternate_wrap_refusals;

  /* Cross-process RAM coherence (append-only extension at the TAIL,
   * same lockstep-compilation caveat as above -- rebuild ALL consumers).
   * Process-local, summed across volumes; see CacheStats in cache.hpp for
   * the full semantics.  Both stay 0 unless
   * enable_cross_process_ram_coherence is set AND the mmap directory is in
   * use -- which is how a C-API-only consumer tells the feature apart from a
   * no-op.
   *
   *   ram_coherence_rejections: RAM hits discarded because a process mutated
   *     the key's directory bucket since the entry was admitted.  Mind the
   *     arithmetic -- the RAM cache counts the hit BEFORE the volume rejects
   *     it:
   *       true_served_ram_hits    = ram_cache_hits - ram_coherence_rejections
   *       false_invalidation_rate = ram_coherence_rejections / ram_cache_hits
   *     A high ratio means bucket granularity is costing you; the honest
   *     responses are a smaller RAM tier, better write partitioning, or
   *     turning the knob back off.
   *   ram_coherence_put_rejections: RAM inserts declined because the bucket
   *     moved during the read that would have populated the entry.  A
   *     saving or a one-read deferral: cross-process the entry would have
   *     failed its first validation; single-process the declined copy is
   *     stale when the publish landed after the reader's probe (it would
   *     have replaced the newer copy with the superseded one) but fresh
   *     when it landed between the reader's version sample and its probe,
   *     costing the next read one extra disk read (about 0.5% of writes
   *     under one hot key; hit rate unchanged).  Either way the same
   *     crowding signal.  Counted in single-process mode too, where the
   *     same re-check is the read path's publish guard. */
  uint64_t ram_coherence_rejections;
  uint64_t ram_coherence_put_rejections;

  /* Wrap retention (append-only extension at the TAIL, same lockstep-
   * compilation caveat as above -- rebuild ALL consumers).  Process-local,
   * summed across volumes; all stay 0 in flush mode.  Full semantics on
   * CacheStats in cache.hpp.
   *   frontier_advances: gated moves of the clean frontier that published.
   *   advances_deferred_by_lease: mandatory advances deferred by a live
   *     borrow of a chunk they would expose (each dropped its fill; also in
   *     writes_dropped_by_lease).  The retention counterpart of
   *     wraps_deferred_by_lease.
   *   early_advances_skipped: optional runway advances skipped because a
   *     chunk was borrowed (never drops a fill).
   *   retained_hits: disk hits served from the retained previous pass.
   *   stamp_rejections: candidates whose pass stamp contradicted their
   *     class (stale survivors; a lost timeline after power loss). */
  uint64_t frontier_advances;
  uint64_t advances_deferred_by_lease;
  uint64_t early_advances_skipped;
  uint64_t retained_hits;
  uint64_t stamp_rejections;

  /* Alternate carry-forward under wrap retention (append-only extension at
   * the TAIL, same lockstep-compilation caveat as above -- rebuild ALL
   * consumers).  Process-local, summed across volumes; all stay 0 in flush
   * mode.  Full semantics on CacheStats in cache.hpp.
   *   alternates_carried_forward: alternates of a retained chain rewritten
   *     into the current pass by an alternate write, so they keep
   *     resolving beside the new head.
   *   alternate_carry_bytes: bytes those rewrites cost.
   *   alternates_carry_dropped: visible retained alternates a carry did not
   *     keep (over its count or byte cap, or unreadable when copied). */
  uint64_t alternates_carried_forward;
  uint64_t alternate_carry_bytes;
  uint64_t alternates_carry_dropped;

  /* Directory probes that spent the whole seqlock wait budget because a
   * writer held the key's directory bucket; a read or exists then returned
   * CYCLONE_BUSY (append-only extension at the TAIL, same lockstep-
   * compilation caveat as above: cyclone_cache_stats() writes the whole
   * struct, so rebuild every consumer against this header).  Process-local,
   * summed across volumes.  Expected near 0; see CYCLONE_BUSY. */
  uint64_t directory_read_timeouts;

  /* Per-tier directory statistics (CacheStats::default_tier / small_tier;
   * append-only extension at the TAIL, same lockstep-compilation caveat as
   * above).  *_entries: directory entries the tier holds.  The eviction
   * counts are the bucket_full_evictions / tag_collision_evictions events
   * of that tier; in multi-process mode (enable_mmap_directory) they are
   * CUMULATIVE ACROSS PROCESSES since the volume was created or last reset
   * (kept in the shared directory), otherwise process-local.  The small_tier_*
   * fields stay 0 when the small tier is off. */
  uint64_t default_tier_entries;
  uint64_t default_tier_bucket_full_evictions;
  uint64_t default_tier_tag_collision_evictions;
  uint64_t small_tier_entries;
  uint64_t small_tier_bucket_full_evictions;
  uint64_t small_tier_tag_collision_evictions;

  /* Old cache files (append-only extension at the TAIL, same lockstep-
   * compilation caveat as above; see CacheStats in cache.hpp).
   *   reclaimed_bytes: bytes of old cache files removed for this cache
   *     (cyclone_cache_set_reclaim_policy(), and
   *     cyclone_reclaim_cache_files() calls that name it first).
   *   lock_degraded_opens: volume opens that went ahead without the
   *     cross-process lifetime lock (or with a fallback for the lock that
   *     orders openers) because the lock call kept failing with an error
   *     that does not prove the filesystem lacks locks.
   *     Expected 0. */
  uint64_t reclaimed_bytes;
  uint64_t lock_degraded_opens;
} CycloneCacheStats;

/* --------------------------------------------------------------------------
 * Thread Safety
 * --------------------------------------------------------------------------
 *
 * All functions are thread-safe unless noted otherwise.
 * - Multiple threads may call read/write/exists/delete concurrently.
 * - cyclone_cache_set_miss_handler() may be called while reads are in flight;
 *   the new handler takes effect for subsequent misses only.
 * - Callbacks (CycloneReadCallback, CycloneMissDoneCallback) may be invoked
 *   from any thread, including the calling thread or internal worker threads.
 * - Callbacks the application passes in (CycloneReadCallback,
 *   CycloneMissHandler) must not throw a C++ exception.  The library
 *   contains one so that it does not cross a C frame, but the operation that
 *   called the callback is cut short: remaining waiters of that read may go
 *   unanswered and the fetched value is not stored.
 * - Do not call cyclone_cache_destroy() while other operations are in progress
 *   on other threads; call cyclone_cache_drain_pending() first to ensure
 *   graceful shutdown.
 * - No function declared here, and no done callback passed to a miss
 *   handler, lets a C++ exception escape.  A failure inside the library that
 *   raises one (memory exhaustion, in practice) is reported as
 *   CYCLONE_INTERNAL_ERROR, or 0 from the functions returning int.
 *
 * fork() (POSIX)
 *
 * A process may fork() while a cache is started; a forking server's parent
 * opens the cache and its workers use the inherited handle.
 * - fork() waits for a background pass of the library that is in flight (at
 *   most one pass: normally microseconds, an fsync of the volume at worst),
 *   so the child never inherits a lock held by a library thread.
 * - In the child the handle reads and writes as before, without background
 *   threads: pending hit counts are written when a threshold is reached
 *   instead of on a timer, and the periodic directory sync is the parent's.
 * - cyclone_cache_destroy() in the child joins no thread and never blocks
 *   on a lock a library thread of the parent held; the child may also exit
 *   without calling it.  It still drains first, like every destroy (see
 *   cyclone_cache_drain_pending()): if the application had asynchronous
 *   reads with a miss handler in flight at the fork, their entries were
 *   copied into the child, nothing completes them there, and the destroy
 *   waits out the drain's 30 seconds.  Worse, if a done callback of the
 *   parent was storing a fetched value at the instant of the fork, the
 *   child inherits that write-back as still under way; nothing ends it in
 *   the child, and the child's destroy, which waits for every write-back
 *   under way before closing the cache, never returns.  So fork only when
 *   no asynchronous read with a miss handler is in flight and no done
 *   callback is running (a server parent that forks before it serves has
 *   neither), or let such a child exit without destroying.  The destroy
 *   ends the child's use of the handle only: the parent's cache keeps
 *   running.  A child that wants background threads of its own creates a
 *   cache of its own with cyclone_cache_create().
 * - Parent and child may both go on using the cache only when it was created
 *   with enable_mmap_directory.  Without it each has its own copy of the
 *   directory and of the write position from the fork on: they do not see
 *   each other's entries and write over each other's documents.  Opening,
 *   forking and leaving the cache to one of them (a parent that exits) is
 *   fine either way.
 * - Not covered: other threads of the application that are inside a cache
 *   call at the instant of the fork, and children made with vfork() or a
 *   direct clone().  Read and write handles open at the fork stay the
 *   parent's.
 */

/* --------------------------------------------------------------------------
 * Core synchronous API
 * -------------------------------------------------------------------------- */

CycloneError cyclone_cache_create(const CycloneCacheConfig *config,
                                  CycloneCacheHandle **out);
void cyclone_cache_destroy(CycloneCacheHandle *cache);

CycloneError cyclone_cache_read(CycloneCacheHandle *cache, const char *key,
                                size_t key_len, CycloneReadHandle **out);
CycloneError cyclone_cache_read_data(CycloneReadHandle *handle,
                                     const char **data, size_t *data_len);
void cyclone_cache_read_close(CycloneReadHandle *handle);

CycloneError cyclone_cache_write(CycloneCacheHandle *cache, const char *key,
                                 size_t key_len, const char *data,
                                 size_t data_len);
CycloneError cyclone_cache_delete(CycloneCacheHandle *cache, const char *key,
                                  size_t key_len);
/*
 * Check if an entry exists in the cache.
 * Returns:
 *   CYCLONE_OK         - Entry exists
 *   CYCLONE_NOT_FOUND  - Entry does not exist (this is NOT an error condition)
 *   CYCLONE_BUSY       - Unknown: a writer held the key's directory bucket
 *                        for the whole wait budget; retry
 *   CYCLONE_INVALID_ARGUMENT - Invalid parameters
 */
CycloneError cyclone_cache_exists(CycloneCacheHandle *cache, const char *key,
                                  size_t key_len);
CycloneError cyclone_cache_stats(CycloneCacheHandle *cache,
                                 CycloneCacheStats *out);

/* --------------------------------------------------------------------------
 * Removing old cache files
 * --------------------------------------------------------------------------
 *
 * An upgrade that changes the cache file format, or a change of the cache
 * size, starts a new file next to the old one.  These functions remove the
 * old ones; nothing is removed unless one of them is called.  Which files,
 * and what is checked before each removal, is documented in
 * cyclone/reclaim.hpp.  In short: only names the cache itself generates (and
 * its legacy file name), never a file any process has open, only on a
 * filesystem known to be local.
 */

typedef uint8_t CycloneReclaimPolicy;
enum {
  CYCLONE_RECLAIM_OFF = 0, /* Remove nothing (the default) */
  /* Remove files of another cache file format, older or newer, and the
   * legacy un-fingerprinted file. */
  CYCLONE_RECLAIM_SUPERSEDED = 1
};

/*
 * Applies a reclaim policy to a cache (CacheConfig::reclaim_policy).
 * cyclone_cache_create() also starts the cache, so the policy takes effect in
 * this call: CYCLONE_RECLAIM_SUPERSEDED removes the old files once, before it
 * returns, and prints one line per file on stderr.  Each call with it runs
 * another pass, also when the policy was set before.  Call it right after
 * cyclone_cache_create(), and only for a directory used by this cache alone
 * (or by caches configured with the same sizes).  Not a CycloneCacheConfig
 * field, so that a caller built against another header version can never turn
 * deletion on by accident.
 *
 * CYCLONE_INVALID_ARGUMENT for a NULL cache or an unknown policy.  A file
 * that cannot be removed is not an error.
 */
CycloneError cyclone_cache_set_reclaim_policy(CycloneCacheHandle *cache,
                                              CycloneReclaimPolicy policy);

typedef uint8_t CycloneReclaimClass;
enum {
  CYCLONE_RECLAIM_CLASS_SUPERSEDED_FORMAT = 0,
  CYCLONE_RECLAIM_CLASS_LEGACY = 1,
  CYCLONE_RECLAIM_CLASS_ORPHAN = 2
};

/* Called once per removed file, on the calling thread, after the last
 * removal.  `path` is valid during the call only. */
typedef void (*CycloneReclaimCallback)(void *user_data, const char *path,
                                       uint64_t bytes, CycloneReclaimClass cls);

/*
 * Removes old cache files from the directory `dir`
 * (cyclone::reclaim_cache_files()).
 *   caches/num_caches:  the live set: caches whose files must stay.  Their
 *                       names say which files in `dir` are candidates, so an
 *                       empty set removes nothing.
 *   complete:           non-zero: no cache outside the set uses `dir`, in
 *                       this process or another one.
 *   include_orphans:    non-zero: also remove files of the current format
 *                       that no cache of the set uses (another size).
 *   incomplete_floor_s: with complete == 0, remove such a file only when it
 *                       has not been written for this many seconds (0: no
 *                       age check; on Windows a nonzero value keeps them
 *                       all).  86400 is the C++ default.
 *   on_removed:         may be NULL; receives user_data and each file.
 *
 * CYCLONE_INVALID_ARGUMENT for a NULL dir or a NULL cache.  A file that
 * cannot be removed is not an error.
 */
CycloneError cyclone_reclaim_cache_files(
    const char *dir, CycloneCacheHandle *const *caches, size_t num_caches,
    int complete, int include_orphans, uint64_t incomplete_floor_s,
    CycloneReclaimCallback on_removed, void *user_data);

/* --------------------------------------------------------------------------
 * Tier-aware synchronous API
 * --------------------------------------------------------------------------
 *
 * Additive variants of the core operations that take an explicit storage
 * tier.  Passing CYCLONE_TIER_DEFAULT behaves exactly like the tier-less
 * function of the same name; the tier-less functions are unchanged.
 * cyclone_cache_read_async() always operates on the default tier.
 */

CycloneError cyclone_cache_read_tier(CycloneCacheHandle *cache, const char *key,
                                     size_t key_len, CycloneTier tier,
                                     CycloneReadHandle **out);
CycloneError cyclone_cache_write_tier(CycloneCacheHandle *cache,
                                      const char *key, size_t key_len,
                                      const char *data, size_t data_len,
                                      CycloneTier tier);
CycloneError cyclone_cache_delete_tier(CycloneCacheHandle *cache,
                                       const char *key, size_t key_len,
                                       CycloneTier tier);
/* Same return convention as cyclone_cache_exists(). */
CycloneError cyclone_cache_exists_tier(CycloneCacheHandle *cache,
                                       const char *key, size_t key_len,
                                       CycloneTier tier);

/*
 * Returns non-zero when the small-object tier is enabled (a dedicated small
 * volume exists), 0 otherwise — including when small_tier_percent was set
 * but cache_size_bytes was below the sizing floor and the tier was silently
 * disabled.  Callers that require the tier should check this after
 * cyclone_cache_create().  Returns 0 for a NULL cache.
 */
int cyclone_cache_small_tier_active(CycloneCacheHandle *cache);

/*
 * Returns non-zero when cross-process RAM-cache coherence is actually
 * in effect: enable_cross_process_ram_coherence was set AND
 * enable_mmap_directory was set AND ram_cache_size_bytes > 0.  Enabling the
 * knob without the other two is silently inert -- there is either nothing to
 * validate or no shared signal to validate against -- so callers that require
 * the guarantee should check this after cyclone_cache_create() rather than
 * trust the config field.  Returns 0 for a NULL cache.
 */
int cyclone_cache_cross_process_ram_coherence_active(CycloneCacheHandle *cache);

/* --------------------------------------------------------------------------
 * Miss callback hook (async read with request coalescing)
 * -------------------------------------------------------------------------- */

/*
 * Completion callback: the miss handler calls this when it has fetched the
 * data (or failed). The cache then stores the result and notifies all
 * coalesced waiters.
 *   user_data:  opaque pointer passed through from the internal context
 *   data/data_len: fetched value (NULL/0 on failure)
 *   err:        CYCLONE_OK on success, error code on failure
 */
typedef void (*CycloneMissDoneCallback)(void *, const char *, size_t,
                                        CycloneError);

/*
 * Miss handler: called by the cache when a read misses and no fetch is
 * already in flight for this key. The handler should initiate an async
 * fetch and call done_cb(done_user_data, ...) when complete.
 *   key/key_len:        the cache key that missed
 *   handler_user_data:  opaque pointer registered with set_miss_handler
 *   done_cb:            completion callback the handler MUST call exactly once.
 *                       Calling it more than once is undefined behaviour,
 *                       before and after cyclone_cache_destroy(); after
 *                       destroy the single call is still safe (see
 *                       cyclone_cache_drain_pending()). Do not call
 *                       cyclone_cache_destroy() from inside a callback.
 *   done_user_data:     opaque pointer to pass back to done_cb
 */
typedef void (*CycloneMissHandler)(const char *, size_t, void *,
                                   CycloneMissDoneCallback, void *);

/*
 * Register a miss handler. When set, cyclone_cache_read_async() will invoke
 * this handler on cache miss instead of returning CYCLONE_NOT_FOUND.
 * Pass NULL handler to clear.
 */
CycloneError cyclone_cache_set_miss_handler(CycloneCacheHandle *cache,
                                            CycloneMissHandler handler,
                                            void *handler_user_data);

/*
 * Async read callback: called exactly once with the result.
 *   user_data:  opaque pointer passed to cyclone_cache_read_async
 *   data/data_len: the cached (or fetched) value (NULL/0 on error)
 *   err:        CYCLONE_OK on success, error code on failure
 *
 * IMPORTANT: The data pointer is only valid for the duration of this callback.
 * If you need to retain the data, copy it before returning from the callback.
 */
typedef void (*CycloneReadCallback)(void *, const char *, size_t, CycloneError);

/*
 * Async read that uses the miss handler on cache miss.
 * - Cache hit: invokes read_cb immediately with the data.
 * - Cache miss + miss handler set:
 *     - No fetch in flight for this key: invokes miss handler
 *     - Fetch already in flight: coalesces (waits for in-flight fetch)
 *     - When fetch completes: stores result, invokes read_cb for ALL waiters
 * - Cache miss + no miss handler: invokes read_cb with CYCLONE_NOT_FOUND,
 *   or with CYCLONE_BUSY when the read could not tell whether the key is
 *   present (see CYCLONE_BUSY), or with CYCLONE_IO_ERROR / CYCLONE_CORRUPTED
 *   when the stored entry could not be read.  With a miss handler set, those
 *   cases take the miss path like any other non-hit.
 * - Cache shutting down: invokes read_cb with CYCLONE_NOT_INITIALIZED.
 * Returns CYCLONE_OK when read_cb has been or will be called.  Any other
 * return (CYCLONE_INVALID_ARGUMENT, CYCLONE_INTERNAL_ERROR) means read_cb
 * has not been called and will not be, with one exception: callbacks must
 * not throw, and a read_cb that throws has already been called when
 * CYCLONE_INTERNAL_ERROR is returned.  A miss handler that throws before
 * it completes the fetch makes the call return CYCLONE_INTERNAL_ERROR
 * without calling read_cb, and reads that coalesced onto its fetch
 * meanwhile get CYCLONE_INTERNAL_ERROR; if the fetch was already completed
 * (or a timed-out drain already answered the read), the call returns
 * CYCLONE_OK and read_cb has been or will be called.
 */
CycloneError cyclone_cache_read_async(CycloneCacheHandle *cache,
                                      const char *key, size_t key_len,
                                      CycloneReadCallback read_cb,
                                      void *read_user_data);

/*
 * Drain all in-flight miss handler invocations. Blocks until all pending
 * fetches complete or timeout_ms elapses. After this call, new read_async
 * calls return CYCLONE_NOT_INITIALIZED.
 * Returns CYCLONE_OK when everything completed, or CYCLONE_TIMEOUT when the
 * deadline passed first: the reads still waiting were then answered with
 * CYCLONE_NOT_INITIALIZED, and the miss handler's fetches may still call
 * their done callback later.  That late call is safe, also after
 * cyclone_cache_destroy(): it answers no one again, and after a destroy it
 * stores nothing.
 * Called automatically by cyclone_cache_destroy(), which then waits for
 * any write-back of a fetched value already under way before closing the
 * cache.
 */
CycloneError cyclone_cache_drain_pending(CycloneCacheHandle *cache,
                                         uint32_t timeout_ms);

// NOLINTEND(modernize-use-using)

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* CYCLONE_C_H */
