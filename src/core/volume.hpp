// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/types.h>  // dev_t, ino_t (Volume::backing_identity)
#endif
#if defined(_MSC_VER) && !defined(__clang__) && \
    (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>  // __umulh (FastDivU64)
#define CYCLONE_FASTDIV_UMULH 1
#endif

#include "cyclone/alternate.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/handle.hpp"
#include "cyclone/key.hpp"
#include "cyclone/reclaim.hpp"
#include "cyclone/task.hpp"
#include "directory.hpp"
#include "document.hpp"
#include "fork_gate.hpp"
#include "hit_tracker.hpp"
#include "mmap_directory.hpp"
#include "thread_shard.hpp"
#include "write_commit_observer.hpp"

namespace cyclone {

class MappedFile;
class RamCache;

// Minimum stripe size.  Volume::init_stripes() clamps any configured
// stripe_size below this to it; a volume whose usable size is smaller than
// one stripe gets a single stripe spanning the whole usable area.  Shared
// with cache.cpp, where the small-tier carve-out sizing uses it as the
// per-volume floor.
// LAYOUT-CONSTANT INVARIANT (fingerprint upgrade safety): kMinStripeSize,
// kAutoStripeGranularity, kAutoStripeTarget and kStripeAlign (in volume.cpp),
// kMinDirectoryBuckets, kMaxDirectoryBuckets and directory_target_entry_bytes
// (below) and VolumeHeader::kSize all shape the on-disk stripe/directory
// layout WITHOUT being visible to VolumeHeader::kFormatVersionMajor.
// fingerprint_cache_path()'s geohash mixes only the format major plus the
// DERIVED geometry (num_stripes, base_stripe_size, stripe_remainder,
// directory buckets); it cannot see these raw constants.  So changing ANY of
// them silently produces a different on-disk layout under the SAME
// fingerprint -- two incompatible layouts collide on one file and corrupt.
// Therefore: changing any layout constant REQUIRES bumping kFormatVersionMajor.
inline constexpr size_t kMinStripeSize =
    static_cast<const size_t>(128 * 1024 * 1024);  // 128MB

// Target stripe count when VolumeConfig::stripe_size is left at 0 (auto).
// Lease-based region pinning gates wraps at STRIPE granularity, so a
// single-stripe volume lets any live read borrow block every write to the whole
// cache under mixed read/write load (writes dropped -> hit rate collapses).
// Spreading the volume across several stripes keeps a hot borrow local to one
// stripe while writes to the others proceed.  The count is
// clamp(round(usable_size / kMinStripeSize), 1, kAutoStripeTarget) -- ROUNDED,
// so a volume in [kMinStripeSize, 2*kMinStripeSize) still splits into 2 -- and
// the whole usable region is then even-tiled across that many stripes (the
// last stripe absorbs the remainder, so no tail is wasted).
// Auto-path granularity: the target per-stripe size the auto stripe COUNT
// is derived from (count = clamp(round(usable / kAutoStripeGranularity), 1,
// kAutoStripeTarget)).  Lowered from 128MB to 32MB so small volumes
// (256MB-512MB) reach enough stripes to keep lease-based region pinning
// from dropping fills -- a 256MB cache goes from 2 stripes (~70%
// hit under mixed load) to 8 (~90%).  kMinStripeSize stays 128MB: it is the
// small-tier sizing floor in cache.cpp, a separate concern.
inline constexpr size_t kAutoStripeGranularity =
    static_cast<const size_t>(32 * 1024 * 1024);  // 32MB

inline constexpr size_t kAutoStripeTarget = 16;

// Directory capacity per stripe (format 10).  A stripe's directory has
// buckets x Directory::kEntriesPerBucket (4) entries.  It used to be a fixed
// 16,384 buckets (65,536 entries) whatever the stripe size, so a volume ran
// out of entries before it ran out of space unless the mean entry was large
// (2 KiB for a 128 MiB small-tier stripe).  The count now scales with the
// stripe: buckets = clamp(ceil(base_stripe_size / (4 * T)),
// kMinDirectoryBuckets, kMaxDirectoryBuckets), with T the target mean entry
// size of the volume's tier.  A pure function of the geometry and the tier, so
// every process derives the same count; it is mixed into the fingerprinted file
// name and persisted in VolumeHeader::directory_buckets.  Every stripe of a
// volume uses the base stripe size, so all directory spans are equal.
inline constexpr size_t kMinDirectoryBuckets = 16 * 1024;
inline constexpr size_t kMaxDirectoryBuckets = size_t{1} << 22U;
// T: 512 bytes for the small-object tier, 4 KiB for default volumes.
[[nodiscard]] constexpr size_t directory_target_entry_bytes(Tier tier) {
  return tier == Tier::kSmall ? 512 : 4096;
}
[[nodiscard]] constexpr size_t directory_buckets_for(size_t base_stripe_size,
                                                     Tier tier) {
  const size_t per_bucket =
      Directory::kEntriesPerBucket * directory_target_entry_bytes(tier);
  const size_t wanted = (base_stripe_size + per_bucket - 1) / per_bucket;
  return wanted < kMinDirectoryBuckets   ? kMinDirectoryBuckets
         : wanted > kMaxDirectoryBuckets ? kMaxDirectoryBuckets
                                         : wanted;
}
static_assert(directory_buckets_for(kMinStripeSize, Tier::kSmall) == 65536,
              "a 128 MiB small-tier stripe holds 262,144 entries");
static_assert(directory_buckets_for(64 * 1024 * 1024, Tier::kDefault) ==
                  kMinDirectoryBuckets,
              "a 1 GiB / 16-stripe default volume keeps the 16,384 floor");

// Volume file header - stored at offset 0 of each cache file
// Used for version compatibility detection and cache validation
struct VolumeHeader {
  static constexpr uint32_t kMagic = 0x43594C4E;  // "CYLN" in little-endian
  static constexpr size_t kSize = 64;  // Fixed size, room for future fields

  // Current format version - increment major on breaking changes
  // Version 3: Added mmap'd directory support for multi-process
  // Version 4: stripe_size=0 auto-derives the stripe count from the volume
  //   size (kAutoStripeTarget); the on-disk stripe geometry differs from a v3
  //   single-stripe volume, so v3 files auto-reset (rebuild) on open.
  // Version 5: finer auto-stripe granularity (kAutoStripeGranularity) changes
  //   the derived stripe count/offsets, and the persisted stripe_count below
  //   is now authoritative -- pre-v5 volumes auto-reset on open.
  // Version 7: alternate chains are now DEPTH-BOUNDED at write time (a write
  //   splices the superseded same-id node out).  No byte of the layout moved,
  //   so this is not a layout bump -- it is a deliberate clean slate.  A v6
  //   ring can carry chains a v6 binary built without the bound: chains deep
  //   enough to have wedged their key, and chains made cyclic by a link
  //   created across a wrap frontier (the write-time refusal added alongside
  //   the bound prevents new ones, but cannot un-make an existing one).
  //   Rather than ship repair code for state that is, by definition, already
  //   broken, the format major separates the two rings: a v7 binary resolves
  //   to a different fingerprinted filename and starts on a fresh volume.
  //   Consumers take a COLD CACHE on upgrade, and the superseded v6 file stays
  //   on disk until it is reclaimed (CacheConfig::gc_superseded_on_start, or a
  //   manual delete -- required BEFORE start on a space-constrained cache
  //   directory, and on Windows, where the GC is compiled out).
  // Version 8: the document checksum is CRC-32C (Castagnoli) instead of
  //   CRC-32/ISO-HDLC -- CRC-32C has hardware instructions on x86-64 (SSE4.2)
  //   as well as ARMv8, and the checksum is re-verified on every cold read.
  //   Again not a layout bump: no byte moved, but every pre-v8 document's
  //   stored checksum is computed over a different polynomial and would fail
  //   verification.  The format major separates the rings, so a v8 binary
  //   resolves to a different fingerprinted filename and starts cold rather
  //   than rejecting document after document.  Same consumer consequences as
  //   the v7 bump: COLD CACHE on upgrade, and the superseded v7 file stays on
  //   disk until it is reclaimed (CacheConfig::gc_superseded_on_start, or a
  //   manual delete).
  // Version 9: the document checksum also covers the fixed document header
  //   (every field that never changes after the write; the fields updated
  //   in place -- pass stamp, hit count, chain link, access time -- stay
  //   outside).  The document's sync_serial became fill_serial, the
  //   directory entry's unused next word its 16-bit twin, and
  //   next_alternate_offset carries the successor's serial in bits 48-63:
  //   a read uses a document only when the serial it was reached through
  //   agrees.  No byte of the layout moved, but every pre-v9 checksum
  //   covers less and would fail verification, so the bump leaves those
  //   rings behind exactly as v7 and v8 did: COLD CACHE on upgrade, and the
  //   superseded v8 file stays on disk until it is reclaimed
  //   (CacheConfig::gc_superseded_on_start, or a manual delete).
  // Version 10: the directory of each stripe is sized from the stripe
  //   (directory_buckets_for: target mean entry 512 bytes on the small-object
  //   tier, 4 KiB on default volumes) instead of a fixed 16,384 buckets, and
  //   the mmap directory carries cross-process eviction counters
  //   (MmapDirectory::kVersion 3).  A layout change: every stripe's data
  //   offset can move.  directory_buckets below is authoritative and mixed
  //   into the file name.  COLD CACHE on upgrade; the superseded v9 files
  //   are removed by CacheConfig::reclaim_policy where it is enabled.
  static constexpr uint16_t kFormatVersionMajor = 10;
  static constexpr uint16_t kFormatVersionMinor = 0;

  uint32_t magic = kMagic;
  uint16_t format_version_major = kFormatVersionMajor;
  uint16_t format_version_minor = kFormatVersionMinor;
  uint64_t creation_time = 0;  // Unix timestamp (seconds)
  uint64_t volume_size = 0;    // Configured volume size
  uint32_t directory_buckets =
      0;  // Directory buckets per stripe (v3+).  Authoritative since v10:
          // an open whose derived count disagrees resets (multi-process).
  uint8_t mmap_directory = 0;  // 1 if using mmap'd directory (v3+).
                               // Authoritative: an open in the other process
                               // mode resets through the live-peer gate, or
                               // is refused if it has no configured size.
  uint8_t reserved0[3] = {};   // pad so stripe_count is 8-byte aligned
  uint64_t stripe_count = 0;   // Persisted derived stripe count (v5+); 0 =
                               // unrecorded (pre-v5).  Authoritative: an
                               // open whose derived count disagrees resets.
  // Eviction mode, written at creation and AUTHORITATIVE: 0 = flush (wrap
  // retention off, and every file written before the field existed);
  // otherwise wrap retention with this volume's base chunk count N.  An open
  // whose configured mode disagrees resets through the live-peer gate (or is
  // refused if it has no configured size), so a retaining and a flushing
  // process never run on one ring (the mode is NOT in the filename: explicit
  // paths and the unsized resolver bypass it).
  uint16_t retain_chunks = 0;
  uint8_t reserved1[6] = {};  // pad so layout_fingerprint is 8-byte aligned
  // layout_fingerprint() of the volume's creator: everything that decides
  // where an entry goes.  0 = not recorded.  Authoritative: an open without a
  // configured size whose own layout is not this one is refused; one with a
  // size resets through the live-peer gate (multi-process).  Kept here as well
  // as in the file name, because a file can be renamed and a name configured.
  uint64_t layout_fingerprint = 0;
  uint8_t reserved[8] = {};  // Future use, zero-filled

  [[nodiscard]] bool is_valid() const { return magic == kMagic; }
  [[nodiscard]] bool is_compatible() const {
    return magic == kMagic && format_version_major == kFormatVersionMajor;
  }

  // Serialize header to buffer (must be at least kSize bytes)
  void serialize(std::byte *buffer) const;
  // Deserialize header from buffer (must be at least kSize bytes)
  static VolumeHeader deserialize(const std::byte *buffer);
};

static_assert(sizeof(VolumeHeader) == VolumeHeader::kSize,
              "VolumeHeader size must match kSize exactly");
static_assert(offsetof(VolumeHeader, retain_chunks) == 40,
              "retain_chunks is on-disk format (first reserved bytes)");
static_assert(offsetof(VolumeHeader, layout_fingerprint) == 48,
              "layout_fingerprint is on-disk format");
static_assert(
    std::is_trivially_copyable_v<VolumeHeader>,
    "VolumeHeader must be trivially copyable for memcpy serialization");

// Structural fingerprint of a cache-file path (upgrade safety).  Rewrites the
// filename to encode the on-disk FORMAT (VolumeHeader::kFormatVersionMajor) and
// GEOMETRY (derived stripe count / base stripe size / remainder) so that two
// processes whose binaries disagree on layout resolve to DIFFERENT files and
// can never share one on-disk ring during an overlapping upgrade (an old worker
// still serving while a new binary opens the cache).  Without this, a
// format/geometry bump makes the new binary reset() the shared file under the
// live old peer -> silent CRC-clean corruption; release ordering cannot fix it.
//
// The transform is idempotent (an already-fingerprinted path is returned
// unchanged) and deterministic (no time/rand).  Defined in volume.cpp next to
// compute_stripe_geometry.  Applied at the sole volume chokepoint,
// Cache::add_volume_locked.  Opt-in startup garbage-collection of the
// SUPERSEDED files this leaves behind is available via gc_superseded_volumes
// (below), gated on CacheConfig::gc_superseded_on_start (default off).
//
// `tier` selects the directory sizing (directory_buckets_for), which the
// hash covers: the ".small" volume passes Tier::kSmall.
std::string fingerprint_cache_path(const std::string &path, size_t size,
                                   size_t stripe_size, bool mmap_directory,
                                   Tier tier = Tier::kDefault);

// Resolution for the size < VolumeHeader::kSize (notably the size == 0
// "open at on-disk size") mode, which has no derivable geometry to
// fingerprint.  Sized peers of the CURRENT format major ALWAYS resolve to a
// fingerprinted name, so an unsized opener that kept the raw path would
// silently stop sharing their volume.  Preference order:
//   1. the newest sibling "<stem>-<current major>-<16 lowercase hex><ext>"
//      in `path`'s directory (mtime, then lexicographically-last on ties,
//      so the pick is deterministic);
//   2. `path` unchanged (pure-legacy deployments, or nothing to adopt).
// A raw-path file is never preferred over a current-major sibling: sized
// binaries of this major never write the raw path, so such a file is a
// pre-fingerprint leftover.  Siblings of OTHER format majors are never
// candidates -- a mixed-version overlap must keep resolving to its own
// format's file (the whole point of the fingerprint).  Called from
// fingerprint_cache_path; defined next to it in volume.cpp.
std::string resolve_unsized_cache_path(const std::string &path);

// Shared fingerprint-name classifier (external linkage; single definition backs
// BOTH the name generator's idempotency check and the superseded-file GC
// classifier, so the shape rule can never drift between them).  True iff `stem`
// ends with a "-<one-or-more-digits>-<16 lowercase hex>" fingerprint tail.
// `stem` is a filename STEM with the final extension already stripped (e.g. via
// std::filesystem::path::stem()); by that rule `cyclone-6-<hex>`(.dat) and
// `cyclone.dat-6-<hex>`(.small) match, while legacy `cyclone`(.dat) and
// `cyclone.dat`(.small) do not.  Defined in volume.cpp.
bool stem_is_fingerprinted(const std::string &stem);

// The BASE stem preceding a fingerprint tail: strips a trailing
// "-<digits>-<16 hex>" from `stem`, or returns `stem` unchanged when it carries
// no such tail.  The GC matches a candidate file's base stem against the live
// volumes' base stems (so a superseded `cyclone-6-<old>` matches the live
// `cyclone-6-<new>` on base `cyclone`).  Parse mirrors stem_is_fingerprinted
// (no <regex>).  Defined in volume.cpp.
std::string fingerprint_base_stem(const std::string &stem);

// The format major of a fingerprinted stem ("<base>-<M>-<16 hex>"), or
// nullopt when `stem` is not fingerprinted or M does not fit 32 bits.
std::optional<uint32_t> fingerprint_major(const std::string &stem);

// The filesystems reclaim works on: those known to be local, where the lock
// proof sees every process that has a file open.  Elsewhere locks can be per
// machine, so any other filesystem, known or not, is refused.  Linux statfs
// f_type magic, and the BSD/macOS f_fstypename.
bool reclaim_fs_magic_is_local(uint64_t f_type);
bool reclaim_fs_name_is_local(const std::string &f_fstypename);

// The filesystems known to write changed file data to new blocks, so that
// rewriting a part of a file needs free space.  Same two kinds of name.
bool fs_magic_is_copy_on_write(uint64_t f_type);
bool fs_name_is_copy_on_write(const std::string &f_fstypename);

// How many files one reclaim pass over a directory checks at most.
inline constexpr size_t kMaxReclaimCandidates = 1024;

// What tells one open file from every other on this machine: device and
// inode, or on Windows the volume serial number and the file index.
#ifndef _WIN32
using FileIdentity = std::pair<dev_t, ino_t>;
#else
using FileIdentity = std::pair<uint64_t, uint64_t>;
#endif

// A file that an open created, with its change time: an inode number can be
// used again.
struct CreatedFile {
  FileIdentity identity;
  int64_t changed_sec = 0;
  int64_t changed_nsec = 0;
  bool operator==(const CreatedFile &) const = default;
};

// Reclaim's owner rule (POSIX): the file belongs to one of `owners`, or to
// root when this process is root and the file has a valid volume header.
bool reclaim_owner_allows(const std::set<uint32_t> &owners, uint32_t file_uid,
                          uint32_t effective_uid, bool valid_header);

// One volume whose file must stay, as reclaim_directory() sees it.
struct ReclaimLiveVolume {
  std::string configured_path;  // VolumeFileInfo::configured_path
  std::string file_path;        // the on-disk (fingerprinted) path
  Tier tier = Tier::kDefault;
  std::optional<uint32_t> owner_uid;  // VolumeConfig::owner
  bool lock_degraded = false;         // Volume::lock_degraded_open()
  FileIdentity identity{};            // of the open file
};

// The bytes reset() writes to initialize a volume of this shape: the directory
// of every stripe.  The volume has to pass stripe_geometry_fits().
uint64_t directory_bytes(size_t volume_size, size_t explicit_stripe_size,
                         bool mmap_directory, Tier tier);

// The body of reclaim_cache_files() (cyclone/reclaim.hpp) for one directory,
// over plain data so it holds no Cache lock while it works.  `live` is every
// volume of the live set (in any directory: the keep-set is global), empty
// for a caller without one; the base names and legacy names come from those
// in `dir`.  include_orphans and the floor are applied as documented there.
// Defined in volume.cpp.
std::vector<ReclaimedFile> reclaim_directory(
    const std::string &dir, const std::vector<ReclaimLiveVolume> &live,
    bool complete, const ReclaimOptions &options);

#ifndef _WIN32
// POSIX opener-side inode re-validation (Volume::open_locked defense-in-depth):
// returns true iff `fd` and `path` still name the SAME live inode.  False when
// fstat(fd) fails, stat(path) fails (e.g. ENOENT), st_dev/st_ino differ, or the
// path's link count is 0 -- i.e. the file was unlinked or replaced out from
// under this opener.  Defined next to fingerprint_cache_path in volume.cpp.
bool inodes_match(int fd, const std::string &path);
#endif

// Frontier chunk geometry of one stripe (doc/design/wrap-retention.md D2):
// Q = max(1 MiB, round_up(ceil(A / 64), 8)), N = clamp(ceil(A / Q), 1, 64),
// for a data area of A bytes.  A PURE function of A -- never of
// max_object_size or any other per-process setting -- so every process
// mapping the stripe derives the same N and Q.  N = 1 (A <= 1 MiB) behaves
// like flush mode.
struct FrontierGeometry {
  uint32_t chunks = 1;      // N
  uint64_t chunk_size = 0;  // Q
};
inline constexpr uint64_t kMinFrontierChunk = uint64_t{1} << 20;  // 1 MiB
[[nodiscard]] constexpr FrontierGeometry retention_geometry(
    uint64_t data_area) {
  if (data_area == 0) {
    return {1, 0};
  }
  constexpr uint64_t kMaxChunks = 64;
  uint64_t q = (data_area + kMaxChunks - 1) / kMaxChunks;  // ceil(A / 64)
  q = (q + 7) & ~uint64_t{7};                              // round_up(., 8)
  if (q < kMinFrontierChunk) {
    q = kMinFrontierChunk;
  }
  uint64_t n = (data_area + q - 1) / q;  // ceil(A / Q)
  if (n < 1) {
    n = 1;
  }
  if (n > kMaxChunks) {
    n = kMaxChunks;
  }
  return {static_cast<uint32_t>(n), q};
}
static_assert(retention_geometry(uint64_t{32} << 20).chunks == 32 &&
                  retention_geometry(uint64_t{32} << 20).chunk_size ==
                      kMinFrontierChunk,
              "a 32 MiB stripe: Q = 1 MiB, N = 32 (design section 4.1)");
static_assert(retention_geometry(uint64_t{1} << 30).chunks == 64 &&
                  retention_geometry(uint64_t{1} << 30).chunk_size ==
                      uint64_t{16} << 20,
              "a 1 GiB stripe: Q = 16 MiB, N = 64");
static_assert(retention_geometry(uint64_t{1} << 20).chunks == 1,
              "a stripe of 1 MiB or less gets N = 1 (flush behaviour)");

// Exact unsigned 64-bit division by a divisor fixed at open, without a
// hardware divide.  The read hot path divides by N + 1 (the snapshot's
// pass/frontier split) and by Q (a document's chunk) on every probe; a
// 64-bit DIV costs 35-90 cycles on common x86 cores, which measured as an
// ~11 % single-thread read regression.  Reciprocal m = floor((2^64 - 1) / d)
// makes mulhi(n, m) either floor(n / d) or one less, for every n (the
// deficit n * (2^64 / d - m) / 2^64 is below 1); one compare corrects it.
// The high half of the 64 x 64 product comes from __umulh (MSVC x64/ARM64),
// unsigned __int128 (GCC/Clang on 64-bit targets), or -- on any other
// target, 32-bit ones included -- four 32 x 32 partial products
// (mulhi_portable, exact, pinned by the same test).
class FastDivU64 {
 public:
  constexpr FastDivU64() = default;
  constexpr explicit FastDivU64(uint64_t divisor)
      : _d(divisor == 0 ? 1 : divisor), _m(_d <= 1 ? 0 : ~uint64_t{0} / _d) {}

  [[nodiscard]] constexpr uint64_t divisor() const noexcept { return _d; }

  // High 64 bits of a * b from 32-bit partial products; the fallback where
  // neither __umulh nor unsigned __int128 exists.
  [[nodiscard]] static constexpr uint64_t mulhi_portable(uint64_t a,
                                                         uint64_t b) noexcept {
    constexpr uint64_t kLo = 0xFFFFFFFFULL;
    const uint64_t a_lo = a & kLo;
    const uint64_t a_hi = a >> 32U;
    const uint64_t b_lo = b & kLo;
    const uint64_t b_hi = b >> 32U;
    const uint64_t lo_lo = a_lo * b_lo;
    const uint64_t hi_lo = a_hi * b_lo;
    const uint64_t lo_hi = a_lo * b_hi;
    const uint64_t hi_hi = a_hi * b_hi;
    const uint64_t cross = (lo_lo >> 32U) + (hi_lo & kLo) + lo_hi;
    return hi_hi + (hi_lo >> 32U) + (cross >> 32U);
  }

  [[nodiscard]] uint64_t quot(uint64_t n) const noexcept {
    if (_d == 1) {
      return n;
    }
    uint64_t q = mulhi(n, _m);
    if (n - (q * _d) >= _d) {
      ++q;
    }
    return q;
  }

  // High 64 bits of a * b, on the fastest path the target has.  Public so
  // the CRC-validation cache's token mixer (Volume::checksum_token) shares
  // the one portable 64 x 64 -> 128 multiply instead of growing a second.
  [[nodiscard]] static uint64_t mulhi(uint64_t a, uint64_t b) noexcept {
#if defined(CYCLONE_FASTDIV_UMULH)
    return __umulh(a, b);
#elif defined(__SIZEOF_INT128__)
    __extension__ using U128 = unsigned __int128;
    return static_cast<uint64_t>((static_cast<U128>(a) * b) >> 64U);
#else
    return mulhi_portable(a, b);
#endif
  }

 private:
  uint64_t _d = 1;
  uint64_t _m = 0;
};

// Size-weighted default-volume routing (Cache's select_volume): the index of
// the first volume whose cumulative stripe bytes exceed the point the key's
// route_hash() maps to in [0, total).  `cum_bytes` holds the running sums of
// the default volumes' stripe bytes, in add order; it must be non-empty with
// a nonzero total.  Exposed for the routing tests.
[[nodiscard]] inline size_t route_default_volume(
    uint64_t route_hash, std::span<const uint64_t> cum_bytes) noexcept {
  const uint64_t point = FastDivU64::mulhi(route_hash, cum_bytes.back());
  size_t idx = 0;
  while (cum_bytes[idx] <= point) {  // a handful of volumes: a linear scan
    ++idx;
  }
  return idx;
}

// A reader's (or writer's) snapshot of one stripe -- Sigma in
// doc/design/wrap-retention.md.  Loaded by Volume::snapshot(): the epoch
// FIRST (seq_cst), then the write cursor (acquire).  Every admission
// decision for one probe or walk is made against the same snapshot.
//
// The epoch is ONE word, the exposure generation G = P * (N + 1) + f (see
// Stripe::chunks), so the pass P, the frontier index f and the phase can
// never be observed torn against each other.  The phase is DERIVED
// (phase = P & 1); a reader never loads the directory's own phase.
struct StripeSnapshot {
  uint64_t gen = 0;           // G: exposure generation
  uint64_t pass = 0;          // P = G / (N + 1)
  uint64_t frontier = 0;      // f = G mod (N + 1), clamped to N
  bool phase = false;         // P & 1: phase carried by this pass's entries
  uint64_t cursor_rel = 0;    // W: write cursor, relative to the stripe
  uint64_t frontier_rel = 0;  // F = min(S + f * Q, E), relative
};

// What a borrow must re-verify after it registered itself.  A borrow of a
// document from pass p whose first byte lies in chunk c is EXPOSED -- its
// bytes may be handed to the forward fill -- once G exceeds
// threshold = (p + 1) * (N + 1) + c.  The borrow, every renew and the
// strict renew check exactly that, so a wrap or an advance elsewhere in the
// stripe tears nothing (doc/design/wrap-retention.md section 4.4).  Opaque
// to the read handle: it only carries it back to the renew paths.
struct BorrowEpoch {
  uint64_t threshold = 0;
  friend bool operator==(const BorrowEpoch &, const BorrowEpoch &) = default;
};

// The directory entries one probe REJECTED on the position leg
// (Stripe::admit_position) against its snapshot, recorded so a lock-free
// reader that comes up empty can tell a genuine miss from a publish that
// raced its snapshot (Volume::probe_raced_publish).  Bounded by one bucket:
// the directory yields at most kEntriesPerBucket tag matches per scan, and a
// seqlock rescan re-yields the same slots, so offsets are de-duplicated.
// Filled only by the caller that passes one; the writers' probes (which run
// under the stripe mutex and must keep their single sample) never do.
struct ProbeRejects {
  static constexpr size_t kMax = Directory::kEntriesPerBucket;
  std::array<uint64_t, kMax> rel{};
  std::array<bool, kMax> phase{};
  size_t count = 0;
  void note(uint64_t relative_offset, bool entry_phase) noexcept {
    for (size_t i = 0; i < count; ++i) {
      if (rel[i] == relative_offset && phase[i] == entry_phase) {
        return;
      }
    }
    if (count < kMax) {
      rel[count] = relative_offset;
      phase[count] = entry_phase;
      ++count;
    }
  }
};

struct Stripe {
  uint64_t offset = 0;
  uint64_t size = 0;

  // Directory storage - only one is active at a time
  // In-memory directory (single-process mode)
  std::unique_ptr<Directory> directory;
  // Mmap'd directory (multi-process mode) - points into mapped file
  std::optional<MmapDirectory> mmap_directory;

  // Offset to the data area (after directory)
  uint64_t data_offset = 0;
  std::atomic<uint64_t> write_pos{0};

  // Frontier geometry (doc/design/wrap-retention.md section 4.1): the data
  // area A = size - data_start_rel() is cut into `chunks` (N) chunks of
  // `chunk_size` (Q) bytes; the last one may be short.  A pure function of
  // the stripe's own A (see Volume::init_stripes), so every process derives
  // the same values.  In flush mode N = 1 and Q = A: one chunk, one borrow
  // slot, and a wrap exposes everything at once.
  uint32_t chunks = 1;
  uint64_t chunk_size = 0;
  // Divide-free N + 1 and Q for the read hot path (set with them in
  // Volume::configure_frontier).
  FastDivU64 gen_div{2};
  FastDivU64 chunk_div{1};
  // Wrap retention on for this stripe's volume (VolumeConfig::wrap_retention
  // as persisted in VolumeHeader::retain_chunks).  Fixed at open.
  bool retain = false;

  // Exposure generation G for non-mmap stripes (the mmap counterpart lives
  // in the directory's retention region).  seq_cst; stored only under the
  // stripe mutex, inside the wrap-intent window.
  std::atomic<uint64_t> local_exposure_gen{0};

  // Multi-process: true if this process owns this stripe (can write)
  // When multi-process is disabled, all stripes are owned (true by default)
  bool owned = true;

  // Whether using mmap directory
  bool use_mmap_directory = false;

  // Position of this stripe in its volume (0-based), fixed at creation.
  // Keys the per-thread sequential-read detector (Volume::advise_cold_read);
  // placed in the padding after the two bools above, so no hot member moves.
  uint32_t index = 0;

  // Lease state for non-mmap (single-process) stripes: same
  // protocol as the shared header slot at offset 56, on a process-local
  // atomic.  Unused when use_mmap_directory (the shared slot is
  // authoritative there).  steady-clock ns; 0 = no lease.
  std::atomic<uint64_t> local_lease_expiry_ns{0};
  // Outstanding-borrow accounting for non-mmap stripes:
  // per-thread SHARDS of packed {generation:8, count:8} slots, each
  // running the same protocol as the shared header slot at offset 34 (see
  // borrow_slot in mmap_directory.hpp).  A single slot made every
  // disk-hit read do two seq_cst CASes on one stripe-global cache line
  // (acquire on read, release on handle close) — with few stripes this
  // was the dominant concurrent-read scaling ceiling found in profiling.  A
  // reader CASes only its own thread's shard; the wrap gate, which runs
  // on the rare at-capacity write path, sums all shards (the gate only
  // needs "is the total nonzero").  The Dekker pairing with the writer's
  // intent-store-then-count-load closes per shard: each reader's CAS and
  // the gate's load of THAT shard order against the intent flag exactly
  // as the single slot did (proof at Volume::allocate_write_slot).
  // Generations are per-shard; a BorrowToken records its shard so the
  // release and the generation check land on the slot that was acquired.
  //
  // Per CHUNK within each shard (wrap retention, doc/design section 4.2):
  // slot c counts this thread's borrows of documents starting in frontier
  // chunk c, so a gate that exposes chunks [f, t) sums only those slots
  // across the 64 shards -- the same 64 lines the stripe-wide gate summed.
  // 64 x u32 {generation:8, count:24} = 256 bytes = two kShardPad lines
  // per shard (16 KiB per stripe); a reader still CASes only its own
  // thread's lines.  The count is 24 bits, like the cross-process slots,
  // because a saturated slot is NOT safe for every holder: a borrow that
  // acquires at saturation rides along uncounted, and once the counted
  // holders close the slot reads 0 while it still aliases the bytes.  One
  // thread can plausibly hold 255 handles on one chunk (an event loop with
  // many in-flight zero-copy sends of one hot object); 2^24 - 1 cannot be
  // reached.  Unused when use_mmap_directory (the per-chunk cross-process
  // slots live in the directory's retention region there).
  struct alignas(kShardPad) BorrowShard {
    std::array<std::atomic<uint32_t>, MmapDirectory::kMaxChunks> slots{};
  };
  static_assert(sizeof(BorrowShard) == 2 * kShardPad,
                "one shard = two padded lines of per-chunk u32 slots");
  static constexpr size_t kBorrowShards = 64;
  // BorrowToken routes releases through a uint8_t shard index, and
  // thread_shard_index requires a power of two — both would corrupt
  // silently (decrements landing on the wrong shard) if this grew past
  // either bound.
  static_assert(kBorrowShards <= 256 &&
                    (kBorrowShards & (kBorrowShards - 1)) == 0,
                "kBorrowShards must be a power of two that fits uint8_t");
  std::array<BorrowShard, kBorrowShards> local_borrow_shards{};
  // Remove generation: bumped (under the exclusive stripe mutex) by
  // remove_sync / remove_alternate_sync AFTER their directory mutation
  // completes, and by the commit paths after they publish a head that
  // supersedes live content — in every case immediately before the
  // RAM-cache eviction that pairs with the bump.  Lock-free readers that
  // repopulate the RAM cache capture it before probing and re-check it in
  // their conditional put's predicate, evaluated under the same
  // RAM-cache write lock the eviction takes: a concurrent remove could
  // have already run its RAM invalidation BEFORE the put landed
  // (resurrection), so the put is rejected at insert time (with a post-put
  // re-check withdrawing the rare put whose predicate raced the bump
  // inside its own critical section).  The post-mutation placement is
  // load-bearing
  //: a bump at the TOP of a remove lets a reader sample the bumped
  // value and still probe the not-yet-removed entry, and nothing ever
  // withdraws that put.  The same placement means this generation covers
  // SURVIVAL only, not ordering: it moves after the publish, so a put made
  // against the pre-publish chain still passes it while the committer sits
  // between its publish and its bump.  The put's predicate therefore also
  // re-checks the key's directory bucket version, which moves AT the
  // publish (see read_alternate_sync).  PROCESS-LOCAL: in multi-process mode a
  // REMOTE process's removes are not reflected here — that exposure predates
  // the lock-free-reader work (non-owned-stripe reads never held the stripe
  // lock) and is unchanged by it.
  std::atomic<uint64_t> remove_epoch{0};
  // Non-mmap counterpart of the shared wrap_intent flag at header
  // offset 33: 1 while a writer is inside the wrap decision + publish
  // window (see Volume::allocate_write_slot).
  std::atomic<uint8_t> local_wrap_intent{0};

  // Anti-starvation bookkeeping: steady-clock ns of the first
  // deferred wrap of the current continuous-deferral episode; 0 = not
  // deferring.  Process-local by design — the writer that defers is the
  // one that eventually forces the wrap.  Mutated only under the stripe
  // write path locks.
  std::atomic<uint64_t> wrap_deferred_since_ns{0};
  // Lease-protocol STEP-3 non-mmap counterpart of the shared force-wrap
  // deadline (steady-clock ms; 0 = no deferred wrap).  Single-process
  // mode: reader and writer are the same process, so a process-local
  // atomic is authoritative.
  std::atomic<uint32_t> local_wrap_deferred_deadline_ms{0};

  // A full disk seen by this process's writers (Volume::wrap_on_full_disk):
  // since when (steady-clock ns; 0 = not) and in which pass that began, and
  // the start and end of the last refused document.  Guarded by `mutex`.
  uint64_t disk_full_since_ns = 0;
  uint64_t disk_full_pass = 0;
  uint64_t disk_full_offset = 0;
  uint64_t disk_full_end = 0;

  std::shared_mutex mutex;

  // Current write cursor (ABSOLUTE, i.e. stripe->offset..offset+size) for the
  // Phase-ABA positional guard below.  Read SHARED when an mmap
  // directory backs the stripe: a multi-process reader may NOT own the stripe,
  // so its process-local write_pos is stale (frozen at data_offset for a
  // non-owner) and only the shared cell is authoritative; the owner keeps the
  // two in sync every allocation, so the shared read is correct for it too.
  // One acquire load — O(1), lock-free.
  [[nodiscard]] uint64_t current_write_cursor() const {
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->get_shared_write_pos();
    }
    return write_pos.load(std::memory_order_acquire);
  }

  // Start of the data area, relative to the stripe (S in the design).
  [[nodiscard]] uint64_t data_start_rel() const noexcept {
    return data_offset - offset;
  }

  // Header-bounds leg shared by every admission: a node must start inside
  // the data area [S, E) with room for at least a document header.
  [[nodiscard]] bool in_data_area(uint64_t relative_offset) const noexcept {
    return relative_offset >= data_start_rel() && relative_offset < size &&
           relative_offset + Document::kHeaderSize <= size;
  }

  // Frontier chunk of a document starting at `relative_offset`:
  // c(o) = (o - S) / Q, clamped to [0, N - 1].
  [[nodiscard]] uint32_t chunk_of(uint64_t relative_offset) const noexcept {
    const uint64_t start = data_start_rel();
    if (chunks <= 1 || relative_offset <= start || chunk_size == 0) {
      return 0;
    }
    const uint64_t c = chunk_div.quot(relative_offset - start);
    return c >= chunks ? chunks - 1 : static_cast<uint32_t>(c);
  }

  // F for frontier index f: min(S + f * Q, E), relative to the stripe.
  [[nodiscard]] uint64_t frontier_rel_of(uint64_t f) const noexcept {
    const uint64_t start = data_start_rel();
    if (f >= chunks) {
      return size;
    }
    const uint64_t rel = start + f * chunk_size;
    return rel < size ? rel : size;
  }

  // The exposure generation G, seq_cst: the shared word in the directory's
  // retention region for mmap stripes, the process-local one otherwise.
  [[nodiscard]] uint64_t exposure_gen() const {
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->exposure_gen();
    }
    return local_exposure_gen.load(std::memory_order_seq_cst);
  }

  // The pass P encoded in a generation word.
  [[nodiscard]] uint64_t pass_of(uint64_t gen) const noexcept {
    return gen_div.quot(gen);
  }

  // Exposure threshold of a document from pass `pass` starting at
  // `relative_offset`: exposed once G > (p + 1) * (N + 1) + c(o).
  [[nodiscard]] uint64_t exposure_threshold(
      uint64_t pass, uint64_t relative_offset) const noexcept {
    return (pass + 1) * (static_cast<uint64_t>(chunks) + 1) +
           chunk_of(relative_offset);
  }

  // ADMISSION, position leg (doc/design/wrap-retention.md section 4.4): the
  // single predicate that decides whether a directory entry may be mapped,
  // against a snapshot of the stripe taken BEFORE the probe.  Every site
  // that resolves a directory entry goes through here (via probe_each
  // below): reads, chain-head lookups, the write elections, remove and the
  // hit-count probe.
  //
  // Phase-ABA positional guard, PROBE leg: a legitimate current-phase entry
  // was written this pass, so it sits strictly BEHIND the write cursor --
  // both commit paths publish the cursor past a document only after its
  // fill is durable (commit_write_slot, F6) and strictly before the entry
  // (or any chain pointer to it) is published.  A current-phase entry
  // at/ahead of the cursor is therefore a survivor of two phase toggles
  // whose bytes the ordinary forward fill will overwrite IN PLACE, with no
  // wrap event for the lease/epoch machinery to see.  The `<` (rejecting
  // `>=`) is load-bearing: at the exact tear boundary the cursor sits AT
  // the survivor's offset with the bytes still intact.  A torn/stale-low
  // cursor only WIDENS rejection (a benign miss), never admits a survivor.
  [[nodiscard]] AdmitClass admit_position(uint64_t relative_offset,
                                          bool entry_phase,
                                          const StripeSnapshot &snap) const {
    if (!in_data_area(relative_offset)) {
      return AdmitClass::kReject;
    }
    if (entry_phase == snap.phase) {
      return relative_offset < snap.cursor_rel ? AdmitClass::kCurrent
                                               : AdmitClass::kReject;
    }
    // Wrap retention: the previous pass stays readable in [F, E) -- the
    // bytes the clean frontier has not yet handed to the forward fill.
    // Everything below F_snap is runway or the current pass; every move of
    // F is gated per chunk, so a borrow admitted here is protected until the
    // advance that crosses its own chunk (design section 5.3).  There is no
    // previous pass before the first wrap.
    if (retain && snap.pass > 0 && relative_offset >= snap.frontier_rel) {
      return AdmitClass::kRetained;
    }
    return AdmitClass::kReject;
  }

  // The pass a document admitted as `cls` under `snap` must carry: P for
  // the current class, P - 1 for the retained class.
  [[nodiscard]] static uint64_t expected_pass(AdmitClass cls,
                                              const StripeSnapshot &snap) {
    return cls == AdmitClass::kRetained ? snap.pass - 1 : snap.pass;
  }

  // ADMISSION, chain-hop leg: may a walk follow a next_alternate_offset to
  // `target_rel`?  Hops consume offsets from DOCUMENT HEADERS, bypassing
  // the directory probe entirely -- and a SAME-KEY dark node passes both the
  // bounds check and the walks' cross-key guard.  Reachable with ONE wrap: a
  // head committed across a wrap keeps next pointing at the pre-wrap old
  // head, an intact node AHEAD of the cursor that the forward fill will
  // overwrite with no wrap event.  Same boundary and cursor source as the
  // probe leg.  0 (end of chain) is never admitted.
  //
  // Wrap retention (design section 4.5): a live link always points DOWNWARD
  // into the same pass -- documents of one pass lie in write order and
  // links never cross a pass (D5) -- so the target must lie strictly below
  // its source, in the source's own class region:
  //   current  source s: S <= t < s  -> current  (stamp P)
  //   retained source s: F <= t < s  -> retained (stamp P - 1)
  // Every upward hop is rejected.  The retained -> retained hop is what
  // keeps a retained chain (Brotli -> Gzip -> Original) walkable past its
  // head.  The returned class selects the stamp the target must carry.
  [[nodiscard]] AdmitClass admit_hop(uint64_t target_rel, uint64_t source_rel,
                                     AdmitClass source_cls,
                                     const StripeSnapshot &snap) const {
    if (target_rel == 0 || !in_data_area(target_rel) ||
        target_rel >= source_rel) {
      return AdmitClass::kReject;
    }
    if (source_cls == AdmitClass::kCurrent) {
      return target_rel < snap.cursor_rel ? AdmitClass::kCurrent
                                          : AdmitClass::kReject;
    }
    if (source_cls == AdmitClass::kRetained && retain &&
        target_rel >= snap.frontier_rel) {
      return AdmitClass::kRetained;
    }
    return AdmitClass::kReject;
  }

  // Probe the directory for `key`, handing the callback ONLY entries that
  // pass the position leg against `snap`, together with their class.  The
  // directory yields tag matches of both phases; the phase test lives in
  // admit_position so that it is made against the snapshot, never against a
  // separate load of the directory's own phase.
  //
  // `rejects` (optional, lock-free readers only) collects the entries the
  // position leg turned away, for Volume::probe_raced_publish.
  //
  // Returns false iff a writer held the key's bucket for the whole
  // SeqlockReadWait budget (directory.hpp): what the bucket holds is then
  // UNKNOWN, and a caller that found nothing must report Busy, never a miss
  // (issue #21).  True otherwise, including when the callback stopped.
  template <typename Callback>
  [[nodiscard]] bool probe_each(const CacheKey &key, const StripeSnapshot &snap,
                                Callback &&callback,
                                ProbeRejects *rejects = nullptr) const {
    auto admitted = [this, &snap, &callback,
                     rejects](const DirEntry &entry) -> bool {
      const AdmitClass cls =
          admit_position(entry.offset(), entry.phase(), snap);
      if (cls == AdmitClass::kReject) {
        if (rejects != nullptr) {
          rejects->note(entry.offset(), entry.phase());
        }
        return true;  // Inadmissible: skip, keep scanning the bucket.
      }
      return callback(entry, cls);
    };
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->probe_each_all_phases(key, admitted);
    }
    if (directory) {
      return directory->probe_each_all_phases(key, admitted);
    }
    return true;
  }

  // Helper to insert into directory.  verified_offset is the directory
  // offset of the entry the caller has verified (by full first_key
  // comparison) to hold this key, or Directory::kNoVerifiedEntry when no
  // entry does — a same-tag entry holding a DIFFERENT key must never be
  // updated in place (collision-destructive insert).  *collision_evicted
  // reports a full-bucket collider eviction so the caller can count it;
  // *bucket_full_evicted reports a full-bucket eviction of the entry nearest
  // the wrap cursor.
  bool insert(const CacheKey &key, uint64_t offset, uint64_t size,
              uint64_t verified_offset = Directory::kMatchAnyTag,
              bool *collision_evicted = nullptr,
              bool *bucket_full_evicted = nullptr,
              InsertAdmission *admission = nullptr,
              std::span<const uint64_t> clear_offsets = {},
              bool *busy = nullptr, const PublishView *view = nullptr,
              bool *stale = nullptr, uint16_t fill_serial = 0) {
    if (use_mmap_directory && mmap_directory) {
      // *busy: a capped cross-process lock wait gave up; nothing published.
      // *stale: the bucket no longer holds what `view` describes; nothing
      // published (see PublishView in directory.hpp).  The entry carries
      // `fill_serial`, the published document's own (DirEntry::fill_serial).
      return mmap_directory->insert(key, offset, size, verified_offset,
                                    collision_evicted, bucket_full_evicted,
                                    admission, clear_offsets, busy, view, stale,
                                    fill_serial);
    } else if (directory) {
      return directory->insert(key, offset, size, verified_offset,
                               collision_evicted, bucket_full_evicted,
                               admission, clear_offsets, view, stale,
                               fill_serial);
    }
    return false;
  }

  // Precise removal matching both tag and offset (collision-safe).
  // Directory mutations here are intentionally NOT view-flushed on Windows
  // (unlike the insert on the sync_on_write put path); durability is
  // deferred to the periodic sync_directory() pass.  A removal or chain
  // repoint lost to power failure is benign: the old entry still points at
  // valid, checksummed data.
  bool remove_entry_at(const CacheKey &key, uint64_t offset,
                       bool *busy = nullptr) {
    if (use_mmap_directory && mmap_directory) {
      // *busy: a capped bucket wait gave up; nothing removed.
      return mmap_directory->remove_at(key, offset, busy);
    } else if (directory) {
      return directory->remove_at(key, offset);
    }
    return false;
  }

  // Remove every entry of `key`'s bucket with its tag at any of `offsets`
  // (at most one bucket's worth), in ONE writer bracket: all or nothing.
  // Bit i of the result is set when offsets[i] was found and removed.
  // *busy: a capped bucket wait gave up; nothing removed.
  uint32_t remove_entries_at(const CacheKey &key,
                             std::span<const uint64_t> offsets, bool *busy) {
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->remove_all_at(key, offsets, busy);
    }
    uint32_t mask = 0;
    if (directory) {
      // In memory: one process, every mutator holds the stripe mutex, so
      // there is no wait to give up and the loop cannot be interrupted.
      for (size_t i = 0; i < offsets.size(); ++i) {
        if (directory->remove_at(key, offsets[i])) {
          mask |= 1U << i;
        }
      }
    }
    return mask;
  }

  // Seqlock version of the key's directory bucket (odd = a writer is inside
  // its insert bracket), from whichever directory backs this stripe: the
  // shared mmap directory in multi-process mode, else the in-memory one.  It
  // moves at every publish into the bucket, which makes it the read path's
  // publish guard for its RAM-cache put (process-local, in BOTH modes) and,
  // with the mmap directory, the cross-process invalidation signal RAM hits
  // are validated against.  0 only when neither directory is live.  The
  // cross-process validation must still gate on use_mmap_directory &&
  // mmap_directory (see ram_coherence_active), never on the returned value.
  [[nodiscard]] uint32_t bucket_version(const CacheKey &key) const {
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->bucket_version(key);
    }
    if (directory) {
      return directory->bucket_version(key);
    }
    return 0;
  }

  // Helper to get entry count
  [[nodiscard]] size_t entry_count() const {
    if (use_mmap_directory && mmap_directory) {
      return mmap_directory->count();
    } else if (directory) {
      return directory->count();
    }
    return 0;
  }
};

struct VolumeStats {
  uint64_t bytes_used = 0;
  uint64_t bytes_capacity = 0;  // configured volume size (incl. header)
  uint64_t entry_count = 0;
  // Stripe geometry (even-tiling guard).  stripe_count is how many
  // stripes the volume was tiled into; stripe_bytes is the sum of their sizes.
  // On the AUTO path (stripe_size == 0) stripe_bytes == bytes_capacity -
  // VolumeHeader::kSize -- the stripes even-tile the whole usable region with
  // no wasted tail.  With an EXPLICIT stripe_size the partial last stripe is
  // dropped, so stripe_bytes < usable and (usable - stripe_bytes) is the
  // wasted tail (a useful diagnostic).  Exposed so tests and ops can verify
  // the geometry.
  uint64_t stripe_count = 0;
  uint64_t stripe_bytes = 0;
  uint64_t reads = 0;
  uint64_t writes = 0;
  uint64_t evictions = 0;
  uint64_t directory_syncs = 0;          // Completed sync_directory() calls
  uint64_t directory_sync_failures = 0;  // Failed ones
  uint64_t fsyncs = 0;                   // Total raw fd fsyncs performed

  // Large-document readahead hints actually issued on the disk read path
  // (see VolumeConfig::readahead_min_bytes).  Counts only the hints that
  // got past the re-advise filter, so it measures hints issued, not large
  // reads served: a hot document contributes at most one hint per re-advise
  // interval however often it is read.  On Linux a hint whose range is
  // already fully resident stops at a mincore() check inside MappedFile and
  // is still counted.  PROCESS-LOCAL.
  uint64_t readahead_hints_issued = 0;

  // Wrap-cadence telemetry: how often the circular write buffer wraps back
  // to the start of a stripe's data area (steady-clock based). Sizing
  // instrument for the eviction-vs-reader race.
  //
  // Units: fields are deliberately nanoseconds (steady clock); older stats
  // in this codebase use _ms (wall clock) — do not "harmonize" them.
  //
  // Granularity: wraps happen per STRIPE, but these counters aggregate at
  // volume level. On a multi-stripe volume the intervals therefore measure
  // inter-wrap spacing across the whole volume, not any single write
  // buffer's wrap period — they understate per-stripe wrap periods (i.e.
  // bias the race-sizing metric toward "more urgent"). wrap_count is the
  // primary signal.
  //
  // Cross-process semantics (mmap-directory / multi-process mode):
  // wrap_count and last_wrap_age_ns come from shared per-stripe counters in
  // the mmap'd directory header, so they reflect wraps by ALL processes and
  // are visible to read-only/polling processes. The interval fields are
  // PER-PROCESS: they only cover wraps performed by this process (a process
  // that never wraps reads 0, and with multiple writer processes each one
  // understates global cadence). In deployments where a single process
  // performs (nearly) all writes and also serves stats, its intervals do
  // capture global cadence. Without mmap directories everything is
  // process-local.
  uint64_t wrap_count = 0;  // Total wraps since volume open
  // Interval fields are 0 (undefined) until this process observes its
  // second wrap. min <= last is NOT guaranteed when polled concurrently
  // with a wrap (last is stored before min is folded in).
  uint64_t last_wrap_interval_ns = 0;  // ns between the last two wraps
  uint64_t min_wrap_interval_ns = 0;   // Smallest observed wrap interval
  // ns since the most recent wrap, at the time stats() was called.
  // Only meaningful when wrap_count > 0.
  uint64_t last_wrap_age_ns = 0;

  // Lease-based region pinning.  All three are PROCESS-LOCAL
  // (the writer that defers/drops/forces is the one that counts), so in
  // multi-process mode each writer process reports its own view.
  uint64_t wraps_deferred_by_lease = 0;  // Wraps deferred by a live lease
  uint64_t writes_dropped_by_lease = 0;  // Fills dropped by a deferred wrap
  uint64_t wraps_forced_past_lease = 0;  // Wraps forced past the ceiling
                                         // (and, with wrap retention,
                                         // mandatory advances forced past
                                         // it)

  // Wrap retention (doc/design/wrap-retention.md), all PROCESS-LOCAL.  All
  // stay 0 in flush mode.
  //   frontier_advances: gated frontier moves that published (mandatory and
  //     early).
  //   advances_deferred_by_lease: MANDATORY advances deferred by a live
  //     borrow in the chunks they would expose; each dropped its fill (also
  //     counted in writes_dropped_by_lease).  The retention counterpart of
  //     wraps_deferred_by_lease, which counts only flush-mode wraps.
  //   early_advances_skipped: optional runway advances skipped because a
  //     chunk they would expose was borrowed (no fill is ever dropped).
  //   retained_hits: disk reads served from the retained previous pass --
  //     the direct measure of what retention buys.
  //   stamp_rejections: candidates whose pass stamp contradicted their
  //     class (stale survivors, or a lost timeline after power loss).
  uint64_t frontier_advances = 0;
  uint64_t advances_deferred_by_lease = 0;
  uint64_t early_advances_skipped = 0;
  uint64_t retained_hits = 0;
  uint64_t stamp_rejections = 0;

  // Alternate carry-forward (wrap retention only, PROCESS-LOCAL; see
  // Volume::carry_retained_chain).  An alternate write whose chain head is
  // RETAINED rewrites the key's other alternates as current-pass documents
  // in the same slot as the new head, instead of dropping them (D5: a chain
  // never spans two passes).  All stay 0 in flush mode.
  //   alternates_carried_forward: retained chain nodes rewritten into the
  //     current pass.
  //   alternate_carry_bytes: on-disk bytes of those nodes (8-byte padded):
  //     the write amplification the carry costs.
  //   alternates_carry_dropped: visible alternates of a retained chain the
  //     carry did NOT keep -- over the count or byte cap, or unreadable
  //     (exposed, torn) when copied.  The one way a retained alternate is
  //     still lost on a write.
  uint64_t alternates_carried_forward = 0;
  uint64_t alternate_carry_bytes = 0;
  uint64_t alternates_carry_dropped = 0;

  // Cross-process write-lock recovery telemetry (PROCESS-LOCAL).  In
  // multi-process mode the write lock (write-pos allocation) can be
  // recovered from a peer that died holding it.
  //
  // Write locks recovered from a peer PROVEN dead (its WriterLiveness slot
  // lock is gone) — routine crash recovery; expected after a peer SIGKILL/OOM.
  uint64_t write_lock_force_releases = 0;
  // Write locks taken over via the LAST-RESORT escalation from a holder we
  // could NOT prove dead (a holder without a liveness slot, such as an older
  // build or a process that found no free slot; a dead holder whose slot a
  // new process re-claimed at once; or a live holder wedged for seconds).
  // THE alertable counter: nonzero means a live-holder takeover happened —
  // corruption stays gated (the usurped holder aborts at its next
  // revalidate), but sustained nonzero growth here indicates a pathologically
  // oversubscribed or wedged deployment and deserves investigation.
  uint64_t write_lock_escalation_takeovers = 0;
  // Liveness escalations spent WAITING on a live-but-stalled holder instead
  // of usurping it (the behavior that would otherwise corrupt).
  uint64_t write_lock_live_holder_waits = 0;
  // Reservations abandoned because a force-release usurped us mid-critical-
  // section — no overlapping bytes are ever written; the fill self-heals.
  uint64_t write_lock_usurp_aborts = 0;

  // Live disk-hit borrows (open ReadHandles) across the volume's stripes at
  // the instant stats() ran.  A GAUGE, not a counter.  In
  // multi-process (mmap) mode the per-stripe slots are shared, so this
  // reflects borrows held by ALL processes; it saturates at 255 per stripe
  // (see borrow_slot in mmap_directory.hpp).  Nonzero at cache-full means
  // wrap-needing fills are currently being deferred on the holders' behalf
  // — the signal to look for a consumer holding handles open across its own
  // writes.
  uint64_t borrows_outstanding = 0;

  // Directory entries evicted because a DIFFERENT key colliding on
  // (bucket, 12-bit tag) had to land in a completely full bucket (the
  // collider is replaced rather than silently updated in place; see the
  // key-verified insert election in commit_write).  PROCESS-LOCAL: the
  // writer that evicts is the one that counts.
  uint64_t tag_collision_evictions = 0;

  // Directory entries evicted because a bucket was completely full of
  // current-phase entries with no tag collision to displace — the entry
  // nearest the wrap cursor is replaced so the write still lands.
  // Disjoint from tag_collision_evictions by construction.  PROCESS-LOCAL:
  // the writer that evicts is the one that counts.
  uint64_t bucket_full_evictions = 0;

  // The same two eviction counts for the WHOLE volume file: in
  // multi-process (mmap-directory) mode the sum of the stripes' shared
  // counters, which every writing process adds to, so they cover all
  // processes since the file was created; otherwise equal to the
  // process-local counts above.  The per-tier CacheStats report these.
  uint64_t volume_tag_collision_evictions = 0;
  uint64_t volume_bucket_full_evictions = 0;

  // --- Alternate-chain shadow bound (all PROCESS-LOCAL) ------------------
  //
  // Superseded same-id chain nodes spliced out by an alternate write, i.e.
  // the mechanism working.  Zero in steady state means either the key is
  // never re-recorded or the kill switch
  // (VolumeConfig::unlink_superseded_alternates) is off.
  uint64_t alternate_shadows_unlinked = 0;

  // Superseded nodes LEFT LINKED because the splice could not proceed: the
  // in-place repoint reported Busy, a wrap moved the epoch between the walk
  // and the store, or the tail beyond the walk was not visible.  The caller's
  // write always succeeds anyway (the mechanism is best-effort by contract),
  // so this is the leading indicator that the depth bound is degrading --
  // watch it against alternate_shadows_unlinked.  With the kill switch off,
  // neither counter moves.
  uint64_t alternate_splice_deferred = 0;

  // Chains reset at the traversal cap because every visible node was a
  // superseded copy of the id being written (the backstop that keeps a key
  // writable when splices are deferred, and what drains a chain inherited
  // from a pre-fix binary).  Nonzero in steady state is an alert: it means
  // depth reached the cap, which the splice alone should prevent.
  uint64_t alternate_chain_resets = 0;

  // High-water mark of the physical chain depth observed by an alternate
  // write BEFORE it prepended (the direct depth-bound regression signal).  A
  // GAUGE-like HWM, never reset; expect it to settle at the number of
  // distinct alternate ids the workload stores per key.
  uint64_t alternate_max_chain_depth = 0;

  // Wrap-frontier link refusals: an alternate write whose allocation wrapped
  // the stripe declined to link its new head to the pre-wrap chain and
  // started a fresh chain instead, orphaning the stale one.  This is
  // what a wrap-race event looks like post-migration; neither shadow counter
  // moves on a refusal (nothing was spliced, nothing was left linked), so
  // without this counter a refusal is indistinguishable from an ordinary
  // wrap.  Counted when the refusing write is published, not when the refusal
  // is decided.  In practice flush mode only: in retention mode the wrap leaves
  // the chain retained, and the write retries and carries it forward.
  uint64_t alternate_wrap_refusals = 0;

  // Rounds of an alternate write, or of a head removal, that found the
  // key's directory entries changed since the round resolved them, published
  // nothing, and resolved again.  Each one is a publish that would otherwise
  // have added a second head for the key.  Process-local.  Expected to be
  // zero without concurrent writers of one key in other processes.
  uint64_t alternate_publish_retries = 0;

  // Of those, the rounds that had already written their document when the
  // change was noticed (it landed between the write-lock release and the
  // directory insert).  Each one is a document's worth of dead space until
  // the stripe wraps; the other lost rounds cost a chain walk.
  uint64_t alternate_publish_rewrites = 0;

  // 1 iff the cross-process reset gate is NOT in effect for this volume, so an
  // incompatible open will reset even under a live peer.  A GAUGE, cleared on
  // every open().  One cause, on every platform: the filesystem lacks working
  // byte-range locks (POSIX: fcntl returned EINVAL/ENOTSUP on NFS/overlay;
  // Win32: LockFileEx returned ERROR_NOT_SUPPORTED/ERROR_INVALID_FUNCTION on an
  // exotic redirector such as WebDAV or a Dokan-alike).  Always worth acting
  // on -- deploy the cache on a filesystem with working advisory locks.
  // The gate is implemented on Windows too, so a set gauge is NOT expected
  // there and is NOT normal (it was, when the gate was POSIX-only).
  uint64_t reset_gate_degraded = 0;

  // 1 iff mapping the whole volume file failed at open() and this volume
  // runs on the per-operation mmap/munmap fallback (correct, but a syscall
  // pair on every read and write).  A GAUGE, cleared on every open().
  uint64_t whole_file_map_failed = 0;

  // 1 iff this process holds no write-lock liveness slot on this
  // multi-process volume (WriterLiveness: all 251 slots taken, byte-range
  // locking unsupported here, the volume file was replaced by name, or the
  // fork handlers could not be registered, out of memory).  Its
  // write-lock holds then carry no slot: if it dies holding the lock, peers
  // recover it only by the last-resort escalation (5 s) instead of within
  // about 50 ms.  A GAUGE.
  uint64_t write_lock_liveness_unregistered = 0;

  // Monotonic COUNTERS of resets that actually wiped data, split by the gate
  // state they ran under.  NOT cleared by close/reopen (unlike the gauge
  // above).  A freshly created inode counts as NEITHER: it had no peer to
  // endanger, so a routine `rm cyclone.dat` + reload is not an alarm.
  //
  // THE ALARM.  A reset ran while the gate was not in effect, so a live peer
  // MAY have been wiped.  Expected 0.
  uint64_t resets_under_degraded_gate = 0;
  // The healthy upgrade path: a reset ran with the exclusive lifetime lock
  // proven held, i.e. no peer had the volume open.
  uint64_t resets_gate_verified = 0;

  // --- Cross-process RAM coherence (all PROCESS-LOCAL) -------------
  //
  // Both stay 0 unless VolumeConfig::cross_process_ram_coherence is set AND
  // the volume is backed by the shared mmap directory.  Together they are how
  // a consumer tells the feature apart from a no-op and prices the
  // bucket-granularity false-invalidation rate on its own workload.
  //
  // RAM hits DISCARDED because the entry's stamp no longer matched the shared
  // directory bucket version — some process mutated that bucket since the
  // entry was admitted.  Note the arithmetic: the RAM cache counts the hit
  // BEFORE this volume rejects it, so
  //   true_served_ram_hits    = ram_cache_hits - ram_coherence_rejections
  //   false_invalidation_rate = ram_coherence_rejections / ram_cache_hits
  uint64_t ram_coherence_rejections = 0;
  // RAM inserts DECLINED because the bucket moved during the read that would
  // have populated the entry (or was sampled mid-mutation, i.e. an odd
  // version).  The entry would have failed validation on its very first hit,
  // so declining it is a pure saving — but a high value against reads is the
  // same crowding signal as the counter above.
  uint64_t ram_coherence_put_rejections = 0;

  // Directory probes that spent the whole SeqlockReadWait budget because a
  // writer held the key's bucket (odd seqlock version) (issue #21).  A
  // lock-free lookup (read, exists, list/read alternates) then returns
  // CacheError::Busy instead of an answer; a write / remove / hit-count
  // probe (Volume::writer_probe) force-releases the bucket and probes again,
  // counting each exhausted probe.  PROCESS-LOCAL.  Expected near 0: a
  // writer is odd for well under a microsecond of its own work, so each
  // count is a writer descheduled for longer than the budget, or (multi-
  // process) a bucket whose holder died mid-update, until the owning
  // process's next write to that bucket recovers it.
  uint64_t directory_read_timeouts = 0;

  // Readahead hints issued by advise_cold_read() (VolumeConfig::
  // cold_readahead_min_bytes and sequential_readahead_bytes), on reads that
  // ran the CRC pass.  cold_readahead_hints: a hint over one document below
  // readahead_min_bytes.  sequential_readahead_hints: a hint that extended
  // past the document because the read continued a sequential run of its
  // stripe.  Like readahead_hints_issued these count hints issued: on Linux
  // a range that is already fully resident stops at a mincore() check and
  // is still counted.  PROCESS-LOCAL.
  uint64_t cold_readahead_hints = 0;
  uint64_t sequential_readahead_hints = 0;
  // CRC-pending reads that skipped the per-document hint because the
  // document ends within 4 MiB behind its stripe's write cursor (written
  // recently, so almost certainly resident).  PROCESS-LOCAL.
  uint64_t recent_write_hint_skips = 0;
  // Write-behind (VolumeConfig::write_behind): large documents whose
  // write-back was started, and the total time writers spent in those
  // calls (how much the device held them back).  Both 0 when it is off or
  // the platform has no sync_file_range.  PROCESS-LOCAL.
  uint64_t write_behind_ranges = 0;
  uint64_t write_behind_us = 0;
};

class Volume;

// Per-thread-shard lifetime anchor for disk-hit read handles.
// A ReadHandle must keep the Volume (for release_borrow and the
// checked renews) and the MappedFile (its spans alias the mapping) alive
// or detectably dead.  Doing that with two weak_ptrs constructed per read
// meant four refcount RMWs per read (two on construction, two on handle
// destruction) on the ONE Volume and ONE MappedFile control block in the
// process — cache lines shared by every reading core, and found in profiling
// as a hard concurrent-read scaling ceiling.
//
// Instead the owning Cache builds one anchor per thread shard after each
// Volume opens (Volume::make_read_anchors) and installs the slot array
// with Volume::set_read_anchors; a disk-hit read copies ITS thread's
// shard's shared_ptr<VolumeReadAnchor> — one refcount RMW on a control
// block only that shard touches.  The anchor holds real strong references,
// so teardown keeps standard shared_ptr semantics with no drain or
// quarantine: Cache::stop()/~Cache stay non-blocking, and a handle that
// outlives them keeps the Volume object and the mapping alive until it
// closes (an upgrade over the weak scheme, where such a handle's spans
// dangled and only destruction/renew were safe).  Volumes not owned by a
// Cache (direct construction) have no anchors: each disk-hit handle then
// holds its own strong reference to the MappedFile, so its spans stay
// valid after the Volume closes or is destroyed as well, and a weak_ptr to
// the Volume for release and renew.
struct VolumeReadAnchor {
  std::shared_ptr<Volume> volume;
  std::shared_ptr<MappedFile> mapped_file;
  // Per-GENERATION teardown latch, set (under the cache's exclusive gate)
  // in Cache::stop() before the volume's stripes are freed.  Anchored
  // handle paths that dereference a raw Stripe* gate on THIS, not on
  // Volume::_teardown: the volume-level flag is reset by a later open(),
  // which would re-arm stale gen-1 handles after a stop()/start() cycle
  // and let their close/renew dereference the freed old stripes
  // (ASan-confirmed use-after-free during review).  Old-generation
  // anchors stay torn forever; start() builds fresh ones.
  //
  //
  // The latch alone is a generation guard, not a lock: a handle call that
  // loaded torn == false while stop() was freeing the stripes on another
  // thread used to reach a stripe being freed.  It is therefore loaded
  // only inside a Volume::HandleCall (see there), which close() waits for.
  std::atomic<bool> torn{false};
};

// Receipt for a registered live borrow: returned by
// Volume::acquire_borrow when a disk-hit read registers itself in the
// stripe's outstanding-borrow slot, surrendered to Volume::release_borrow
// on ReadHandle close/destruction.  `counted` is false when the slot was
// saturated (the borrow rides along unprotected-by-count but the pegged
// count keeps the stripe protected); `active` is false for RAM hits and
// when leases are disabled.
struct BorrowToken {
  uint8_t generation = 0;
  bool counted = false;
  bool active = false;
  // Which of the stripe's local borrow shards holds this borrow's count
  // (see Stripe::local_borrow_shards).  Unused for mmap stripes.
  uint8_t shard = 0;
  // Which frontier chunk's slot holds the count: the chunk of the document
  // actually served (for an alternate read, the selected node, not the head).
  uint8_t chunk = 0;
};

class Volume : public std::enable_shared_from_this<Volume> {
 public:
  explicit Volume(VolumeConfig config);
  Volume(VolumeConfig config, const MultiProcessConfig &mp_config);
  ~Volume();

  // ===================================================================
  // F6 (close the reservation-to-pwrite tear window): a reserved-but-
  // unfilled write slot.  allocate_write_slot() reserves the byte range but
  // does NOT advance the guard-visible write cursor and, in multi-process
  // mode, RETURNS WITH THE CROSS-PROCESS WRITE LOCK STILL HELD.  The caller
  // pwrites the reserved bytes, then calls commit_write_slot() which advances
  // the cursor (single-process: stripe->write_pos; multi-process:
  // shared_write_pos) and releases the lock -- so a lock-free reader never sees
  // the cursor cover reserved-but-torn bytes.  Holding the lock across the
  // pwrite is safe since the write-lock lifetime fix: a force-release proves
  // the holder dead (WriterLiveness) before recovering, so a live process
  // mid-pwrite is never usurped by routine recovery.  RESIDUAL, stated honestly
  // (W2-class, bounded, NOT closed): the multi-second last-resort escalation
  // CAN usurp a live holder stalled longer than the escalation deadline inside
  // its pwrite/fsync (the held window scales with doc_size — uncapped — plus,
  // under sync_on_write, the fsync, which now also runs under the lock).
  // The generation bump makes the usurped holder's commit_write_slot
  // revalidate fail, so its INSERT is skipped — but its already-in-flight
  // pwrite can still land over the span the usurper reserved at the same
  // un-advanced cursor and already published, replacing the usurper's bytes
  // UNDER a live directory entry.  A partial landing is a tear the CRC +
  // full-key gauntlet resolves to Corrupted/miss (pinned by the F6-F
  // escalation-usurp test in test_wrap_phase_aba.cpp).  A COMPLETE landing
  // of a document of the same key passes that gauntlet -- it is a valid,
  // older document -- and is refused by the fill serial instead: it carries
  // the usurped holder's serial, while the entry, and any chain link a
  // later alternate made to the usurper's document, carry the usurper's
  // (fill_serial below; test_usurped_fill.cpp).  Either way a miss, never the
  // older document served as current; only the escalation deadline bounds how
  // late the stalled pwrite can land.
  struct WriteSlot {
    uint64_t write_offset = 0;   // reserved start (absolute)
    uint64_t new_write_pos = 0;  // write_offset + doc_size (absolute)
    MmapDirectory::WriteLockToken write_token{};
    // Multi-process: write_token is held and must be released by
    // commit_write_slot.  Single-process: false (no cross-process lock).
    bool holds_write_lock = false;
    // True in the F6 fixed protocol: the guard-visible cursor advance is
    // DEFERRED to commit_write_slot (after the fill).  False only under the
    // pre-F6 demonstrator seam, where allocate_write_slot already advanced the
    // cursor + released the lock at reservation (reopening the tear window).
    bool deferred_publish = true;
    // The pass the reservation belongs to: the caller stamps it into the
    // document's write_serial (patch_pass_stamp) before the pwrite.
    uint64_t pass = 0;
    // The serial of this fill: the write-lock acquisition it holds (0 for a
    // single-process stripe, which has no such lock and no takeover).  The
    // caller stamps it into the document's fill_serial (patch_fill_serial)
    // and publishes it with the directory entry.  A holder whose lock was
    // taken over shares its reservation's offset with the next holder but
    // never its serial: every acquisition and every forced release moves
    // the lock's generation.  So the takeover residual on commit_write_slot
    // -- the late pwrite of a stalled holder landing over the next holder's
    // published document -- leaves bytes whose serial disagrees with the
    // entry and with every chain link made to that document
    // (Document::make_link), which no read serves.
    //
    // WHY 16 BITS ARE ENOUGH.  The generation is a 16-bit counter that
    // wraps, so the guarantee needs the stalled holder's g and the serial of
    // the document that replaced its bytes to differ mod 2^16.  While the
    // stalled holder holds the lock (it never released it: it is stalled),
    // the generation moves only when someone takes the lock from it: a
    // forced release plus the taker's acquisition, so the taker holds g+1
    // or g+2.  A live holder is taken over only by the last-resort
    // escalation, after more than 5 s.  The taker publishes and advances
    // the cursor past the offset, so the only later documents at that
    // offset are those of further takers of a holder that also stalled
    // there, each again more than 5 s later and at most 2 further on.  A
    // wrap back to g therefore needs over 30000 consecutive takeovers --
    // more than 40 hours -- while the first holder's pwrite is still in
    // flight.
    uint16_t fill_serial = 0;
    // Tail fill (issue #35; see kTailFillPage): when non-zero, the caller
    // writes zeros from the document's last byte up to this absolute offset
    // in the SAME write as the document.  At most one page past
    // new_write_pos, never past the data area or, with wrap retention, the
    // clean frontier; the cursor still advances only to new_write_pos.
    uint64_t fill_end = 0;
  };

  // Tail fill (issue #35; opt-in, VolumeConfig::fill_large_document_tail,
  // default off).  With it on, a document larger than kTailFillAboveBytes is
  // written together with zeros up to the next kTailFillPage boundary of the
  // FILE, so its fill never ends partway through a page.  Without it the
  // last page is shared with bytes of the previous pass; on a filesystem
  // that reads a partially overwritten, uncached block before the write can
  // proceed (ext4, XFS), that is a synchronous device read inside the
  // pwrite, the source of the one-thread insert p99.  The next document
  // then starts inside a page the kernel has just had written whole, which
  // is in the page cache.  Off by default: the read it removes also slowed
  // writers whenever the device was congested, and without it reads queue
  // longer (see CacheConfig::fill_large_document_tail for the trade-off).
  //
  // Only the fill grows.  Documents stay packed at 8-byte boundaries, the
  // cursor advances by the 8-byte-rounded document size as before, so the
  // on-disk format, the space used and the frontier arithmetic are
  // unchanged.  The zeros land ahead of the cursor, on bytes that are
  // already dead: behind the clean frontier with wrap retention (the fill is
  // clamped to it), anywhere ahead of the cursor in flush mode.  Up to
  // 64 KiB, the size up to which commit_write also folds the content into a
  // single buffer, an object is written exactly as before: up to a page of
  // zeros is a real share of its write, and small-object behaviour stays
  // what the PageSpeed workloads were measured on.
  static constexpr uint64_t kTailFillPage = 4096;
  static constexpr uint64_t kTailFillAboveBytes = uint64_t{64} * 1024;

  // Stamp `pass` (mod 2^32) into a built document's write_serial field --
  // outside the checksum, which covers only header data + content.  The
  // stamp is what makes "one pass old" exact for admission (design 4.4).
  static void patch_pass_stamp(std::span<std::byte> doc, uint64_t pass);
  // Stamp a fill serial (WriteSlot::fill_serial) into a built document's
  // fill_serial field.  Outside the checksum, like the pass stamp.
  static void patch_fill_serial(std::span<std::byte> doc, uint16_t serial);
  // Does `entry` publish the document whose header is `doc`?  True when the
  // document's fill serial is the entry's: the document is the one the
  // entry's write filled, not the late fill of a holder taken over at the
  // same offset.  Every read and election of a directory entry's document
  // checks it alongside the key.
  [[nodiscard]] static bool entry_binds(const DirEntry &entry,
                                        const Document &doc) noexcept {
    return doc.fill_serial == entry.fill_serial();
  }

  // TEST SEAM ONLY -- never set in production.  When true, allocate_write_slot
  // reverts to the pre-F6 behavior: it advances the guard-visible write cursor
  // (publishes shared_write_pos / advances stripe->write_pos) AT RESERVATION
  // and releases the write lock BEFORE the caller's pwrite, reopening the
  // reservation-to-pwrite tear window F6 closes.  Lets the F6 regression tests
  // exhibit the torn read and prove the fix removes it.  Mirrors
  // MmapDirectory::s_write_lock_presume_dead_for_test.
  static inline std::atomic<bool> s_advance_cursor_at_reservation_for_test{
      false};

  // TEST SEAM ONLY -- never installed in production.  Invoked at the
  // reservation->pwrite boundary of commit_write / commit_alternate_write:
  // AFTER allocate_write_slot reserved the byte range (and, in multi-process
  // mode, while the cross-process write lock is STILL HELD) and BEFORE the
  // pwrite fills it.  Lets an F6 test freeze a writer inside the tear window
  // and probe a concurrent reader (which must miss because the guard-visible
  // cursor has not advanced).  Default-empty: one predicted-not-taken branch on
  // the write path only, never the lock-free read path.  Installed before the
  // writer starts and cleared after it joins, so accesses are ordered.
  using WriteTearGateHook =
      std::function<void(uint64_t write_offset, uint64_t new_write_pos)>;
  static inline WriteTearGateHook s_write_tear_gate_for_test{};

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY (see the reader seams below): the release library
  // has no hook, no branch and no symbol here.  Invoked by
  // remove_alternate_sync when the alternate being removed is the key's head
  // and has a successor: AFTER the head and its chain were resolved and
  // BEFORE the successor is republished in the head's place.  Fires with the
  // stripe mutex held (which is per process) and no cross-process lock held,
  // so a test can let another process change the key inside exactly the
  // window the removal's conditional publish exists for.  Default-empty.
  using RemoveRepublishGateHook = std::function<void()>;
  static inline RemoveRepublishGateHook s_remove_republish_gate_for_test{};
#endif

  // TEST SEAM ONLY -- never installed in production.  Points inside the
  // writer's wrap-intent window at which a test can pause the writer (to
  // probe a concurrent reader) or kill the process (crash recovery).  Same
  // shape and cost as s_write_tear_gate_for_test: one predicted-not-taken
  // branch, on the write path only, never on the lock-free read path.
  // Every seam fires with the stripe mutex held and, in multi-process mode,
  // the cross-process write lock held -- except kAfterPublish,
  // kBeforeAlternatePublish and kBeforePlainPublish, which fire after
  // commit_write_slot has released that lock with the cursor.
  enum class WriterSeam : uint8_t {
    kAfterIntentSet,   // intent stored, gate loads not yet run
    kAfterGatePassed,  // gate said "proceed", nothing published yet
    kWrapAfterCursor,  // wrap only: cursor lowered to the data-area start,
                       // epoch not yet stored
    kAfterEpochStore,  // epoch stored, intent not yet cleared
    kAfterPublish,     // alternate commit only: the new head is in the
                       // directory (the publish) and the splice has run; the
                       // RAM-cache invalidation (remove-generation bump +
                       // eviction) has not.  A reader parked before its RAM
                       // put with the OLD bytes copied sees the window the
                       // put's bucket-version re-check exists for.
    kBeforeAlternatePublish,  // alternate commit only: the slot is committed
                              // (write lock released) and flushed, the
                              // directory insert (the publish) has not run;
                              // stripe mutex held.  Another process can wrap
                              // the stripe inside this window.
    kBeforePlainPublish,      // plain commit only: the document is written and
                              // the key's entries are elected, the directory
                              // insert (the publish) has not run.  Fires once
                              // per publish attempt.  Another process can
                              // publish the same key inside this window.
  };
  using WriterSeamHook = std::function<void(WriterSeam seam)>;
  static inline WriterSeamHook s_writer_seam_for_test{};

  // TEST SEAM ONLY -- never installed in production.  Fires once per
  // write-behind range (VolumeConfig::write_behind), on every platform, just
  // before the kernel call (which only Linux makes), with the absolute file
  // range.  Runs after the commit, with no stripe mutex and no write lock
  // held.  Same shape and cost as the seams above.
  using WriteBehindHook = std::function<void(uint64_t offset, uint64_t len)>;
  static inline WriteBehindHook s_write_behind_for_test{};

  // TEST SEAM ONLY -- never installed in production.  The two steps of an
  // alternate write's carry-forward (see carry_retained_chain) that neither
  // a writer seam (inside the allocation's advance) nor the tear gate
  // (reservation -> pwrite) covers, so a crash test can kill the writer at
  // EVERY step of the carry.  Same shape and cost as the hooks above; fires
  // with the stripe mutex held.
  enum class CarrySeam : uint8_t {
    kSourcesChosen,  // retained nodes chosen, none copied yet (fires only
                     // when there is something to copy)
    kSourcesCopied,  // retained nodes copied and validated; nothing reserved
    kFilled,         // chain + head durable and the cursor published; the
                     // directory insert (the publish) has not run
  };
  using CarrySeamHook = std::function<void(CarrySeam seam)>;
  static inline CarrySeamHook s_carry_seam_for_test{};

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY.  Pause points on the LOCK-FREE READ path, so they
  // exist only when the library is compiled with CYCLONE_TEST_SEAMS (the
  // cyclone-cache-testseams target the tests link).  The release library has
  // no hook, no branch and no symbol here: invariant 1's hot path is
  // untouched.
  enum class ReaderSeam : uint8_t {
    kBeforeBorrow,  // document mapped, key + stamp + CRC verified; no borrow
    kAfterBorrow,   // borrow counted + lease stamped; intent / G not loaded
    kSnapshotGen,   // Volume::snapshot: G loaded, cursor not yet loaded
                    // (fires on writer-side snapshots too; filter by thread)
    kSnapshotDone,  // Volume::snapshot: G and cursor loaded, no directory
                    // probed yet (writer-side snapshots too; filter by
                    // thread)
    kCrcVerify,     // about to run the CRC-32C pass over a document's
                    // payload: the CRC-validation cache missed for this
                    // incarnation (read_sync and read_alternate_sync)
    kRamCopy,       // read_alternate_sync: borrow revalidated, about to copy
                    // the selected document for the RAM tier
    kRamCopied,     // read_alternate_sync: the RAM-tier copy is taken into
                    // a private buffer, not yet revalidated or published
  };
  using ReaderSeamHook = std::function<void(ReaderSeam seam)>;
  static inline ReaderSeamHook s_reader_seam_for_test{};

  // Test clock for the lease protocol.  0 (the default) means the real
  // steady clock.  Any other value is what the library reads as "now", in
  // steady-clock nanoseconds, wherever the lease protocol asks the time:
  // the lease stamp, the wrap gate's lapse and ceiling checks, the
  // published force-wrap deadline and the wrap-age statistics.  A test sets
  // it to freeze time (a lease then holds however slowly the test runs)
  // and moves it forward to let a lease lapse or a ceiling pass without
  // sleeping.  See tests/support/lease_test_clock.hpp.  Per process: a
  // second process sharing the volume keeps the real clock, so tests that
  // compare lease stamps across processes must not use it.
  static inline std::atomic<uint64_t> s_steady_clock_ns_for_test{0};

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY.  When nonzero, fsync_fd() sleeps this many
  // microseconds before the real flush, so a test can make device flush
  // latency dominate the write path on any filesystem and measure where on
  // that path the flush runs.
  static inline std::atomic<uint32_t> s_fsync_pause_us_for_test{0};
  // When set, called on the flushing thread right before the real flush,
  // so a test can run other writes, even wrap the stripe, while a commit
  // sits in its durability flush.  A plain commit holds no volume lock
  // there; an alternate commit holds its stripe mutex (but not the write
  // lock), so the hook's writes must go through another Volume of the
  // file, as another process's would.
  static inline std::atomic<const std::function<void()> *>
      s_fsync_hook_for_test{nullptr};
  // While nonzero, fsync_fd() fails with this errno instead of flushing.
  static inline std::atomic<int> s_fsync_errno_for_test{0};
  // When set, asked before every write of a document's fill.  A negative
  // result makes the write fail with that errno; a result below `length`
  // makes it a short write of that many bytes (POSIX pwrite only).  Return
  // `length` for a normal write.  Called on the writing thread with the
  // stripe mutex and, in multi-process mode, the write lock held.
  using FillWriteHook = std::function<int64_t(uint64_t offset, size_t length)>;
  static inline std::atomic<const FillWriteHook *> s_fill_write_hook_for_test{
      nullptr};
  // Nonzero: open() takes this as the filesystem type of the volume file (a
  // statfs f_type magic, on every platform) instead of asking the kernel.
  static inline std::atomic<uint64_t> s_volume_fs_magic_for_test{0};
#endif

  // Pause points of the handle-call / close() handshake (see HandleCall in
  // the private section).  Same rules as the reader seams: test-seam
  // builds only.
  enum class TeardownSeam : uint8_t {
    kHandleCallAdmitted,  // a handle call passed the teardown checks and is
                          // about to dereference its Stripe* (fires on the
                          // calling thread, inside the HandleCall)
    kCloseWaiting,        // close() published teardown, found a handle call
                          // in flight and waits for it (fires once per
                          // close(), on the closing thread)
  };
  using TeardownSeamHook = std::function<void(TeardownSeam seam)>;
  static inline TeardownSeamHook s_teardown_seam_for_test{};

  // Park a writer inside its odd window on `key`'s directory bucket: take the
  // stripe mutex exclusively (the writer serialization every production
  // mutator holds) and publish "writer active" on the bucket, then hold both
  // until end_bucket_write_for_test(key) -- which must run on the SAME
  // thread.  Lock-free readers of that bucket then wait (issue #21).  The
  // returned token (the mmap directory's writer token; 0 in memory) goes
  // back to end_bucket_write_for_test.
  [[nodiscard]] uint32_t begin_bucket_write_for_test(const CacheKey &key) {
    Stripe *stripe = select_stripe(key);
    stripe->mutex.lock();
    if (stripe->use_mmap_directory && stripe->mmap_directory) {
      return stripe->mmap_directory->begin_bucket_write_for_test(key);
    }
    stripe->directory->begin_bucket_write_for_test(key);
    return 0;
  }
  void end_bucket_write_for_test(const CacheKey &key, uint32_t token) {
    Stripe *stripe = select_stripe(key);
    if (stripe->use_mmap_directory && stripe->mmap_directory) {
      stripe->mmap_directory->end_bucket_write_for_test(key, token);
    } else {
      stripe->directory->end_bucket_write_for_test(key);
    }
    stripe->mutex.unlock();
  }
  // Current seqlock version of `key`'s directory bucket (odd = a writer is
  // active).  For asserting that a bucket was left healthy.
  [[nodiscard]] uint32_t bucket_version_for_test(const CacheKey &key) {
    Stripe *stripe = select_stripe(key);
    if (stripe->use_mmap_directory && stripe->mmap_directory) {
      return stripe->mmap_directory->bucket_version(key);
    }
    return 0;
  }
  // Park a live holder inside `key`'s stripe's cross-process phase lock, as
  // an insert does: the stripe mutex, then the phase lock (mmap directory
  // only).  Held until end_phase_lock_for_test(key, token) on the SAME
  // thread; a writer in another Volume on the same file then waits on it
  // (issue #27).
  [[nodiscard]] MmapDirectory::PhaseLockToken begin_phase_lock_for_test(
      const CacheKey &key) {
    Stripe *stripe = select_stripe(key);
    stripe->mutex.lock();
    return stripe->mmap_directory->acquire_phase_lock_for_test();
  }
  void end_phase_lock_for_test(const CacheKey &key,
                               MmapDirectory::PhaseLockToken token) {
    Stripe *stripe = select_stripe(key);
    stripe->mmap_directory->release_phase_lock_for_test(token);
    stripe->mutex.unlock();
  }
  // `key`'s stripe's mmap directory (nullptr without one).
  [[nodiscard]] MmapDirectory *mmap_directory_for_test(const CacheKey &key) {
    Stripe *stripe = select_stripe(key);
    return stripe->use_mmap_directory && stripe->mmap_directory
               ? &*stripe->mmap_directory
               : nullptr;
  }
#endif

  Volume(const Volume &) = delete;
  Volume &operator=(const Volume &) = delete;

  std::expected<void, CacheError> open();
  void close();
  bool is_open() const { return _fd >= 0; }

  // Why the last open() failed, when the failure is one Cache::start()
  // retries: a reclaimer (or another short-lived holder) can cause each of
  // them for a moment.  kNone for every other failure, never retried; a
  // reset refused for a live peer (CacheError::ResetRefusedLivePeer) is one
  // of those.
  enum class OpenRetry : uint8_t {
    kNone,
    kLockConflict,      // the shared lifetime lock met an exclusive holder
    kInodeMismatch,     // the file at the path was replaced during the open
    kFileRemoved,       // the same, the opened file has no name left, and this
                        // opener may create another one: there is nothing to
                        // wait for.  One that only attaches gets
                        // kInodeMismatch, as its owner needs time for that
    kAmbiguousLock,     // the lock call failed with an error that does not
                        // prove the filesystem lacks locks (ENOLCK, ...)
    kSharingViolation,  // Windows: another handle allows no sharing
    kAccessDenied,      // Windows: access denied, which is also what an open
                        // of a file being deleted gets until it is gone.  A
                        // real permission error fails after the retries.
  };
  [[nodiscard]] OpenRetry last_open_retry() const { return _last_open_retry; }
  // When set, an open whose shared lifetime lock fails with an ambiguous
  // error goes ahead without the lock (as before that error was told apart)
  // instead of failing, and lock_degraded_open() reports it.  Cache::start()
  // sets it for the last attempt only.
  void set_unlocked_open_on_ambiguous_lock(bool enable) {
    _unlocked_open_on_ambiguous_lock = enable;
  }
  // The current open went ahead without the lifetime lock on an ambiguous
  // error (see above).  Cleared on every open().
  [[nodiscard]] bool lock_degraded_open() const { return _lock_degraded_open; }

  // How long an open waits at most for other processes that are opening the
  // same volume (the init lock).  They hold it while they check the volume,
  // which takes about a millisecond, or initialize it, which takes as long as
  // the disk needs for what initialization_bytes() counts.  The automatic
  // limit allows for that at a deliberately slow rate, plus a fixed part, up to
  // a maximum: a start has to end in a reasonable time, whatever the sizes say.
  // After it, open() fails with CacheError::Timeout.
  static constexpr std::chrono::seconds kInitWaitBase{30};
  static constexpr uint64_t kInitBytesPerSecond = 25'000'000;
  static constexpr std::chrono::minutes kLongestAutomaticOpenWait{5};
  [[nodiscard]] static std::chrono::milliseconds automatic_open_wait(
      uint64_t initialization_bytes);
  // What a process that initializes this volume has to write: every stripe's
  // directory and, where extending a file writes it out (Windows), the part
  // of the file that is not there yet.  Without a configured size it follows
  // from the header of the existing file, when that is one this volume would
  // attach to; otherwise 0.
  [[nodiscard]] uint64_t initialization_bytes() const;
  // Waits until `deadline` instead of a limit of each open()'s own.
  // Cache::start() gives all its volumes the same one.  `limit` is the time
  // it stands for, for the message.
  void set_open_wait(std::chrono::steady_clock::time_point deadline,
                     std::chrono::milliseconds limit) {
    _open_wait = OpenWait{deadline, limit};
  }

#ifdef CYCLONE_TEST_SEAMS
  // TEST-SEAM BUILDS ONLY.  While s_shared_lock_failures_for_test is
  // nonzero, each shared lifetime-lock acquire fails with errno
  // s_shared_lock_errno_for_test (POSIX) and decrements it.
  static inline std::atomic<int> s_shared_lock_failures_for_test{0};
  static inline std::atomic<int> s_shared_lock_errno_for_test{0};
  // The same for the init lock: each attempt that would take the byte-range
  // lock fails with s_init_lock_errno_for_test instead (POSIX).
  static inline std::atomic<int> s_init_lock_failures_for_test{0};
  static inline std::atomic<int> s_init_lock_errno_for_test{0};
  // Nonzero: every call that would take a byte-range lock on either byte,
  // shared or exclusive, fails with this errno (POSIX).
  static inline std::atomic<int> s_all_locks_errno_for_test{0};
  // Opens that hold a descriptor and are about to take the init lock.
  static inline std::atomic<int> s_opens_at_init_lock_for_test{0};
  // Called once (and cleared) by the next open that has its descriptor and
  // is about to take the init lock.
  static inline std::atomic<void (*)()> s_before_init_lock_hook_for_test{
      nullptr};
  // Called by reclaim_directory() for each file it has locked, before its
  // checks (false) and again just before the unlink (true).
  static inline std::atomic<void (*)(bool before_unlink, const char *name)>
      s_reclaim_hook_for_test{nullptr};
  // Called once (and cleared) by the next reclaim_directory() that has opened
  // its directory and has not looked at the live set yet.
  static inline std::atomic<void (*)()> s_reclaim_dir_hook_for_test{nullptr};
  // Nonzero: reclaim_directory() takes this as the directory's filesystem
  // type (a statfs f_type magic) instead of asking the kernel.
  static inline std::atomic<uint64_t> s_reclaim_fs_magic_for_test{0};
#endif
  // Sum of the stripe sizes of the open volume (0 when closed): the weight
  // Cache gives this volume in its size-weighted key routing.
  [[nodiscard]] uint64_t stripe_bytes() const noexcept {
    uint64_t total = 0;
    for (const auto &stripe : _stripes) {
      total += stripe->size;
    }
    return total;
  }

  // Live backing-file identity, from the open descriptor, or nullopt when the
  // volume is not open or the query fails.  The superseded-file GC builds its
  // keep-set from THIS normalized kernel identity, never from string paths --
  // an un-normalized path (symlink / ".." / relative alias) could miss a live
  // file and let GC delete it.
  [[nodiscard]] std::optional<FileIdentity> backing_identity() const;

  Task<std::expected<ReadHandle, CacheError>> open_read(const CacheKey &key);
  Task<std::expected<WriteHandle, CacheError>> open_write(
      const CacheKey &key, uint64_t content_length);
  Task<std::expected<void, CacheError>> remove(const CacheKey &key);
  Task<std::expected<bool, CacheError>> exists(const CacheKey &key);

  std::expected<ReadHandle, CacheError> read_sync(const CacheKey &key);
  std::expected<WriteHandle, CacheError> write_sync(const CacheKey &key,
                                                    uint64_t content_length);
  std::expected<void, CacheError> remove_sync(const CacheKey &key);
  std::expected<bool, CacheError> exists_sync(const CacheKey &key);

  // Alternate chain operations
  std::expected<std::vector<AlternateInfo>, CacheError> list_alternates_sync(
      const CacheKey &key);
  std::expected<WriteHandle, CacheError> write_alternate_sync(
      const CacheKey &key, AlternateId alternate_id, uint64_t content_length);

  // Attach an observer told about the handle's successful commit.  The
  // handle must come from write_sync() or write_alternate_sync() of a
  // Volume.  Stored in the handle itself, so attaching allocates nothing.
  static void set_commit_observer(WriteHandle &handle,
                                  std::weak_ptr<WriteCommitObserver> observer);

  // Read with alternate selection
  std::expected<ReadHandle, CacheError> read_alternate_sync(
      const CacheKey &key, const StorageAlternateSelector &selector,
      const AlternateSelectionContext &ctx);

  // Remove specific alternate from chain
  std::expected<void, CacheError> remove_alternate_sync(
      const CacheKey &key, AlternateId alternate_id);

  const VolumeConfig &config() const { return _config; }
  VolumeStats stats() const;

  uint64_t capacity() const { return _volume_size; }
  uint64_t bytes_used() const;

  void set_ram_cache(std::shared_ptr<RamCache> cache);

  // Evict a specific (key, alternate) entry from the RAM cache.
  // No-op if RAM cache is disabled or the entry is not present.
  // Best-effort: no remove_epoch bump pairs with this eviction, so an
  // in-flight read can re-put the entry after it (see the Cache
  // API's doc).
  void evict_from_ram_cache(const CacheKey &key, AlternateId id);

  // Hit tracking
  void set_hit_tracker(std::shared_ptr<HitTracker> tracker);
  HitTracker *hit_tracker() const { return _hit_tracker.get(); }

  // Update hit count for a specific alternate (called by flush callback)
  // Implements actual persistence of hit counts
  std::expected<void, CacheError> update_hit_count_sync(
      const CacheKey &key, AlternateId alternate_id, uint32_t hit_delta,
      int64_t last_access_ms);

  // Cross-process-safe in-place mutation of a live published document's fixed
  // header, shared by the two RMW sites (hit-count bump; middle/tail chain
  // repoint).  Runs `apply` (pure std::atomic_ref stores on the mapped
  // `header`, no syscalls) under the stripe write lock, fenced against a wrap
  // recycling the target's bytes since `snap_start` (which the caller MUST
  // take before it resolved the offset).  `blocking` selects
  // acquire_write_lock (control path) vs try_acquire_write_lock (hit path).
  // Returns Busy on contention or a raced wrap; the caller drops or retries.
  // `target_rel` is the target's offset relative to the stripe: under the
  // lock the store also re-runs admission on it (node_admissible_now).
  std::expected<void, CacheError> commit_header_rmw(
      Stripe *stripe, std::byte *header, uint64_t target_rel,
      const CacheKey &expected_key, AlternateId expected_alt,
      const StripeSnapshot &snap_start, bool blocking,
      const std::function<void()> &apply);

  // Repoint one chain link in place: store `new_next_offset` into the
  // next_alternate_offset field of the LIVE published document at
  // `pred_absolute_offset`, through commit_header_rmw (write lock + wrap-epoch
  // fence + key/id identity).  Maps read-write before the lock and unmaps
  // after, so no map/unmap syscall runs under the lock.  `snap_start` MUST be
  // the snapshot taken before the predecessor offset was resolved.  Returns
  // Busy when the fence or the identity check rejects the store; the caller
  // decides whether to retry (removal) or leave the chain as it was (write-path
  // splice).  Does NOT fsync -- the caller owns that.
  //
  // ORDERING INVARIANT (crash safety), binding on every caller: when a pass
  // repoints SEVERAL links, it must store FRONT-TO-BACK, i.e. in increasing
  // chain distance from the head.  After the i-th store the chain reads
  // keeper[0..i] followed by the original tail from keeper[i+1] -- a valid,
  // merely longer list.  Every intermediate state is well-formed and each
  // store is monotone, so a crash or a Busy at any point leaves a chain a
  // reader can walk.  Back-to-front stores can drop keepers.
  std::expected<void, CacheError> repoint_chain_link(
      Stripe *stripe, uint64_t pred_absolute_offset,
      AlternateId pred_alternate_id, const CacheKey &key,
      uint64_t new_next_offset, const StripeSnapshot &snap_start,
      bool blocking);

  // Flush volume file descriptor to disk (fsync on POSIX, _commit on Windows).
  // Called once per HitTracker flush cycle to ensure pwrite'd hit counts are
  // visible to other processes (needed for Docker virtiofs / NFS / non-unified
  // page caches).
  std::expected<void, CacheError> fsync_volume() const;

  // Counting wrapper around the raw fd fsync: bumps _fsyncs then performs
  // the platform fsync.  Centralizes fsync accounting so the per-write
  // fsync convoy is observable.
  int fsync_fd() const;
  // fsync_fd() for a caller that goes on only when the bytes are safe: false
  // on a failure, true also where the filesystem has no flush.
  bool flush_data() const;

  // Flush the persistent (mmap'd) directory pages to disk.  Called
  // periodically (every CacheConfig::directory_sync_interval) to bound the
  // power-loss window for published directory entries.  For volumes without
  // an mmap'd directory there are no regions to flush, but the POSIX path
  // still fsyncs the data fd (not a pure no-op) — unreachable via the
  // periodic syncer today, which only runs in persistent mode.  The
  // authoritative durability contract lives on the implementation in
  // volume.cpp.
  std::expected<void, CacheError> sync_directory() const;
  // Counts a failed sync_directory() and says so on stderr, now and then.
  void note_directory_sync_failure() const;

  // Called by WriteHandle to commit data (internal use)
  std::expected<void, CacheError> commit_write(
      Stripe *stripe, const CacheKey &key, std::span<const std::byte> header,
      std::span<const std::byte> content, uint64_t handle_generation);

  // Called by WriteHandle for alternates (internal use)
  // Lost publish rounds a write runs again before it reports Busy: an
  // alternate write (each lost round leaves a written document behind; see
  // commit_alternate_write) and a plain one (which re-elects and publishes
  // the same document; see commit_write_impl).
  static constexpr unsigned kMaxStalePublishRetries = 32;
  // The sleep before lost round `retries` (1-based) of a stale-publish
  // retry: none for the first, then a uniform draw below a ceiling that
  // doubles from 2 us to 256 us, so writers of one key stop meeting in
  // lockstep.  The caller holds no lock while it sleeps.
  static void stale_publish_backoff(unsigned retries);
  std::expected<void, CacheError> commit_alternate_write(
      Stripe *stripe, const CacheKey &key, AlternateId alternate_id,
      std::span<const std::byte> header, std::span<const std::byte> content,
      uint64_t handle_generation);

  // The stripe generation a write handle created now belongs to.  A write
  // handle records it when it is created and hands it back on every commit
  // (see the handle_generation parameter above, and _stripe_generation).
  [[nodiscard]] uint64_t stripe_generation() const noexcept {
    return _stripe_generation.load(std::memory_order_seq_cst);
  }
  // For the handle calls below: "no stripe generation to check" (a handle
  // whose anchor's latch carries it instead).  A read handle of a Volume
  // without a Cache has no anchor and passes the stripe_generation() it
  // was read in, like a write handle's commit.
  static constexpr uint64_t kAnyStripeGeneration = UINT64_MAX;

  // Re-stamp the read lease on a stripe (CAS-max now + T with the
  // write-avoidance guard).  Called by ReadHandle::renew_lease() for
  // client-paced transfers.  Returns false when leases are disabled
  // (T == 0), i.e. there is no protection to renew.
  //
  // `generation_torn`, here and on the three calls below: the anchor latch
  // of the handle's stripe generation (VolumeReadAnchor::torn), or null on
  // the legacy path.  It is checked inside the call's HandleCall, together
  // with _teardown; a call that finds either set touches no stripe.
  bool renew_read_lease(Stripe *stripe, const BorrowEpoch &epoch_start,
                        const BorrowToken &token,
                        const std::atomic<bool> *generation_torn = nullptr,
                        uint64_t handle_generation = kAnyStripeGeneration);
  // Lease amendment (2026-07-07): intent-checked lease renewal for the ALIASED
  // zero-copy serve path.  Stamps the lease FIRST, then Dekker-revalidates
  // (borrow_still_valid: wrap_intent loaded before epoch) so a normal wrap
  // racing at the lease-lapse boundary observes the fresh stamp and defers
  // rather than overwriting an in-flight aliased send.  The epoch-only
  // renew_read_lease() above is safe ONLY for the copy-then-verify path,
  // whose read is observable; an aliased writev's read is not.  See
  // LeaseRenewal for how the embedder must act on each result.
  LeaseRenewal renew_read_lease_strict(
      Stripe *stripe, const BorrowEpoch &epoch_start, const BorrowToken &token,
      const std::atomic<bool> *generation_torn = nullptr,
      uint64_t handle_generation = kAnyStripeGeneration);
  // Lease-protocol STEP-3: ns until a ceiling-forced wrap could overwrite a
  // borrow on this stripe (UINT64_MAX = none deferred / leases off).
  [[nodiscard]] uint64_t ns_until_forced_wrap(
      const Stripe *stripe, const std::atomic<bool> *generation_torn = nullptr,
      uint64_t handle_generation = kAnyStripeGeneration) const;

  // drop a live borrow from the stripe's outstanding-borrow
  // slot.  Called by the disk-hit ReadHandle on close/destruction (public
  // for the same reason renew_read_lease is: the handle impl lives outside
  // the class).  Generation-checked: a release that arrives after a
  // ceiling-forced wrap reset the slot is a no-op.  Inert tokens (RAM hit,
  // leases disabled, saturated-slot ride-alongs) are ignored.
  void release_borrow(Stripe *stripe, BorrowToken token,
                      const std::atomic<bool> *generation_torn = nullptr,
                      uint64_t handle_generation = kAnyStripeGeneration);

  // Read-handle anchors (see VolumeReadAnchor above).  The Cache
  // calls make_read_anchors() after open() succeeds (requires this Volume
  // to be shared_ptr-owned and _mapped_file to be set), OWNS the returned
  // vector for as long as reads can run, and installs its slots with
  // set_read_anchors().  set_read_anchors(nullptr, 0) detaches (done under
  // the cache's exclusive gate before close()); count must be a power of
  // two.  Volumes without installed anchors serve reads through the
  // per-handle path (a MappedFile pin plus a Volume weak_ptr).
  static constexpr size_t kReadAnchorShards = 64;
  [[nodiscard]] std::vector<std::shared_ptr<VolumeReadAnchor>>
  make_read_anchors();
  void set_read_anchors(const std::shared_ptr<VolumeReadAnchor> *slots,
                        size_t count);

 private:
  // As the caller gave it, for the volume's whole life.  const, so that no
  // open can turn a volume without a size into one with a size: only the
  // latter may create, extend or reset its file.
  const VolumeConfig _config;
  // The size of the volume: the configured one, or for a volume without one
  // what the current (or last) open read from the header of the file.  Every
  // open sets it again.
  size_t _volume_size = _config.size;
  MultiProcessConfig _mp_config;
  int _fd = -1;
  // This process's write-lock liveness slot on the volume file (issue #32);
  // attached by init_stripes in mmap-directory mode, detached by
  // close() after the stripes are gone.  Every stripe's MmapDirectory points
  // here.
  WriterLiveness _writer_liveness;
  std::atomic<bool> _writer_liveness_attached{false};
  // Set when the reset gate could not use advisory locking (unsupported fs) and
  // fell back to the historical ungated behaviour.  Surfaced via stats(); see
  // VolumeStats::reset_gate_degraded.  A GAUGE: cleared on every open().
  std::atomic<bool> _reset_gate_degraded{false};
  // See last_open_retry() / set_unlocked_open_on_ambiguous_lock() /
  // lock_degraded_open().  Written by open() only (Cache::start() holds the
  // gate exclusively).
  OpenRetry _last_open_retry = OpenRetry::kNone;
  bool _unlocked_open_on_ambiguous_lock = false;
  // The file that this open sequence created and left empty, because it could
  // not get the init lock (an ambiguous error, POSIX).  Each open() takes it,
  // and keeps it for the next one only if it ends in the same way.
  std::optional<CreatedFile> _created_empty;
  // See set_open_wait().
  struct OpenWait {
    std::chrono::steady_clock::time_point deadline;
    std::chrono::milliseconds limit;
  };
  std::optional<OpenWait> _open_wait;
  bool _lock_degraded_open = false;
  // See VolumeStats::whole_file_map_failed.  A GAUGE: cleared on every open().
  std::atomic<bool> _whole_file_map_failed{false};
  // The volume file is on a filesystem known to be copy-on-write.  Set by
  // open() before any write.
  bool _copy_on_write_fs = false;
  // Monotonic COUNTERS of resets that actually wiped data, split by the gate
  // state they ran under (see ResetProvenance in volume.cpp).  Unlike the gauge
  // above they are NEVER cleared on open() -- a reset that already happened
  // stays counted for the life of the process.  A freshly created inode counts
  // as NEITHER (no peer was possible).  Surfaced via stats().
  std::atomic<std::uint64_t> _resets_under_degraded_gate{0};
  std::atomic<std::uint64_t> _resets_gate_verified{0};
  // Set at the TOP of close(), BEFORE _stripes is destroyed, and cleared
  // on (re)open.  The handle-facing entry points that dereference a raw
  // Stripe* (release_borrow, the renew paths, ns_until_forced_wrap) bail
  // out when set: a ReadHandle may outlive Cache::stop() (a client-paced
  // drain, or a handle destroyed after stop() while the Volume object
  // itself is still alive), and its calls then touch no stripe.  A borrow
  // release skipped here is the documented leaked-count case:
  // process-local slots die with the process, shared (mmap) slots are
  // cleared by the next ceiling-forced wrap's reset.
  //
  // The flag orders nothing by itself.  A handle call on one thread and
  // close() on another are ordered by the HandleCall handshake below.
  std::atomic<bool> _teardown{false};

  // Counts the times the stripes were freed: close() moves it on, nothing
  // moves it back.  Identifies the stripe generation a write handle was
  // created in (see HandleCall::admitted(uint64_t)).
  std::atomic<uint64_t> _stripe_generation{1};

  // Handle calls in flight, and the handshake that keeps close() from
  // freeing a stripe under one of them.
  //
  // A ReadHandle is closed, renewed and polled outside the Cache's gate, on
  // whatever thread the embedder serves from, while another thread may
  // stop the cache (shutdown, reload).  A WriteHandle is committed there
  // too.  Each such call dereferences the handle's raw Stripe*.  Checking a
  // teardown flag first is not enough: the call could load "not torn down",
  // close() could then publish teardown and free the stripes, and the call
  // would go on into freed memory (seen under ThreadSanitizer as Volume::close
  // against release_borrow).
  //
  // So a call counts itself in BEFORE it loads the flags, and close()
  // publishes _teardown BEFORE it loads the counts -- all seq_cst, the same
  // Dekker handshake as the wrap gate (invariant 3).  Either the call sees
  // teardown and touches no stripe, or close() sees the call and waits
  // until it has left.
  //
  // How long close() can wait is the length of one call.  A read-handle
  // call takes no lock, runs no application code and does a handful of
  // atomic operations.  A write commit is longer: it takes its stripe's
  // mutex, may wait for a cross-process lock (by time, capped, see
  // LockHolderWait) and writes the document to the file; close() waits
  // for it to finish, exactly as it would for a commit that was already
  // running when stop() was called.  Neither kind of call takes the cache
  // gate or anything else Cache::stop() holds while it waits here, and
  // neither may ever do so: that would be a deadlock.
  //
  // The counts are per-thread shards (kShardPad apart) so that the two
  // RMWs a read handle's close adds stay on a line only its own thread
  // writes; close() sums nothing, it waits for each shard to read zero.
  //
  // fork(): a count held by an application thread at the instant another
  // thread forks is copied into a child that does not have that thread,
  // and nothing there will ever take it back.  So every count carries the
  // fork epoch it was made in (high half of the word; fork_epoch() moves in
  // every child): a call that finds a count from another epoch starts its
  // shard afresh, and close() waits only for counts of its own epoch.  A
  // child therefore never waits for a thread of its parent -- whether it
  // closes the inherited volume, reopens it, or opened it itself -- and
  // still waits for its own calls.  (The forking thread itself is never
  // inside a call: a handle call runs no application code.)
  struct alignas(kShardPad) HandleCallShard {
    // (fork epoch << 32) | calls in flight
    std::atomic<uint64_t> in_flight{0};
  };
  static constexpr size_t kHandleCallShards = 64;
  static constexpr uint64_t kHandleCallCountMask = 0xFFFFFFFFULL;
  mutable std::array<HandleCallShard, kHandleCallShards> _handle_calls{};

  // One handle call.  Construct it FIRST, then ask admitted(); dereference
  // the Stripe* only if it returned true, and only while this object lives.
  class HandleCall {
   public:
    explicit HandleCall(const Volume &volume) noexcept
        : _volume(volume),
          _in_flight(volume._handle_calls[thread_shard_index(kHandleCallShards)]
                         .in_flight) {
      const uint64_t epoch = uint64_t{fork_epoch()} << 32;
      uint64_t seen = _in_flight.load(std::memory_order_relaxed);
      for (;;) {
        // A count of another epoch belongs to threads of another process.
        const uint64_t next =
            (seen & ~kHandleCallCountMask) == epoch ? seen + 1 : (epoch | 1);
        if (_in_flight.compare_exchange_weak(seen, next,
                                             std::memory_order_seq_cst,
                                             std::memory_order_seq_cst)) {
          break;
        }
      }
    }
    ~HandleCall() { _in_flight.fetch_sub(1, std::memory_order_seq_cst); }
    HandleCall(const HandleCall &) = delete;
    HandleCall &operator=(const HandleCall &) = delete;

    // False when the handle's stripe generation (`generation_torn`, may be
    // null) or the volume was torn down: the stripes are, or are about to
    // be, freed.  The generation latch is loaded first and inside the
    // call, so a handle that survived a stop()/start() cycle never passes
    // on the strength of the re-armed _teardown.
    [[nodiscard]] bool admitted(
        const std::atomic<bool> *generation_torn) const noexcept {
      if (generation_torn != nullptr &&
          generation_torn->load(std::memory_order_seq_cst)) {
        return false;
      }
      if (_volume._teardown.load(std::memory_order_seq_cst)) {
        return false;
      }
#ifdef CYCLONE_TEST_SEAMS
      teardown_seam(TeardownSeam::kHandleCallAdmitted);
#endif
      return true;
    }

    // Both: the anchor's latch (may be null) and, unless it is
    // kAnyStripeGeneration, the stripe generation (an anchor-less read
    // handle's, recorded when it was read).
    [[nodiscard]] bool admitted(const std::atomic<bool> *generation_torn,
                                uint64_t handle_generation) const noexcept {
      if (handle_generation != kAnyStripeGeneration) {
        if (generation_torn != nullptr &&
            generation_torn->load(std::memory_order_seq_cst)) {
          return false;
        }
        return admitted(handle_generation);
      }
      return admitted(generation_torn);
    }

    // The same for a write handle's commit.  A write handle has no anchor;
    // its generation is the value of _stripe_generation when it was
    // created.  close() moves that counter on (after publishing teardown,
    // before it looks for calls in flight) and it never moves back, so a
    // handle from before a close() is refused for good -- also after the
    // volume was opened again, when _teardown reads false once more and
    // the handle's Stripe* points at freed memory.
    [[nodiscard]] bool admitted(uint64_t handle_generation) const noexcept {
      if (_volume._teardown.load(std::memory_order_seq_cst)) {
        return false;
      }
      if (_volume._stripe_generation.load(std::memory_order_seq_cst) !=
          handle_generation) {
        return false;
      }
#ifdef CYCLONE_TEST_SEAMS
      teardown_seam(TeardownSeam::kHandleCallAdmitted);
#endif
      return true;
    }

   private:
    const Volume &_volume;
    std::atomic<uint64_t> &_in_flight;
  };
  // close(): returns once no admitted handle call is in flight.  Call it
  // after _teardown was published and before anything a call may touch is
  // freed.
  void wait_for_handle_calls() noexcept;
#ifdef _WIN32
  std::mutex _fd_mutex;  // Serializes _lseeki64+_write/_read (not atomic like
                         // pwrite/pread)
#endif

  std::vector<std::unique_ptr<Stripe>> _stripes;
  std::shared_ptr<MappedFile>
      _mapped_file;  // shared_ptr for ReadHandle lifetime safety
  std::shared_ptr<RamCache> _ram_cache;
  std::shared_ptr<HitTracker> _hit_tracker;

  // view into the Cache-owned anchor slot array (see
  // VolumeReadAnchor).  nullptr when unowned/detached; the pointees stay
  // valid whenever a read can be in flight (installed and detached under
  // the cache's exclusive gate).
  const std::shared_ptr<VolumeReadAnchor> *_read_anchor_slots = nullptr;
  size_t _read_anchor_count = 0;
  [[nodiscard]] std::shared_ptr<VolumeReadAnchor> read_anchor() const {
    if (_read_anchor_slots == nullptr) {
      return nullptr;
    }
    return _read_anchor_slots[thread_shard_index(_read_anchor_count)];
  }

  // Sharded read counter (perf: read-path scaling).  ++_reads on
  // EVERY cache read hammered one global atomic's cache line across all
  // cores — a stripe-count-independent scaling ceiling (measured: read
  // throughput stopped scaling past ~4 threads, and 512MB/4-stripe read
  // identically to 128MB/1-stripe, ruling out the stripe lock).  Split the
  // increment across padded, per-thread shards; stats() sums them.  Pure
  // statistics — no reader ever loads an individual shard, so relaxed
  // ordering suffices.
  struct alignas(kShardPad) ReadCounterShard {
    std::atomic<uint64_t> value{0};
  };
  static constexpr size_t kReadCounterShards = 64;
  mutable std::array<ReadCounterShard, kReadCounterShards> _reads_sharded{};
  void bump_reads() const {
    _reads_sharded[thread_shard_index(kReadCounterShards)].value.fetch_add(
        1, std::memory_order_relaxed);
  }
  uint64_t reads_total() const {
    uint64_t sum = 0;
    for (const auto &shard : _reads_sharded) {
      sum += shard.value.load(std::memory_order_relaxed);
    }
    return sum;
  }
  mutable std::atomic<uint64_t> _writes{0};
  mutable std::atomic<uint64_t> _evictions{0};
  // Completed sync_directory() calls — observable evidence (via stats())
  // that the periodic directory sync actually ran; used by the power-loss
  // regression test.
  mutable std::atomic<uint64_t> _directory_syncs{0};
  mutable std::atomic<uint64_t> _directory_sync_failures{0};
  mutable std::atomic<uint64_t> _sync_failure_logged_ns{0};  // 0 = never

  // Total raw fd fsyncs performed by this volume (init + per-write when
  // sync_on_write is set + removal + periodic directory sync).  Instrument
  // for the per-write-fsync convoy.
  mutable std::atomic<uint64_t> _fsyncs{0};

  // Readahead hints actually issued by this volume (see VolumeStats).  Only
  // bumped when the re-advise filter lets a hint through, so it is off the
  // warm read path; it is the observable that makes the filter testable.
  mutable std::atomic<uint64_t> _readahead_hints{0};

  // Wrap-cadence telemetry (see VolumeStats for semantics). Each wrap event
  // is already serialized per stripe (stripe->mutex + cross-process
  // write_lock), so atomics only cover concurrent wraps on different
  // stripes and lock-free reads from stats(). Times are steady-clock ns;
  // 0 = "never wrapped". _wrap_count only counts wraps on non-mmap stripes
  // — mmap stripes count in the shared directory header instead (see
  // MmapDirectory::record_shared_wrap); stats() sums both. The time and
  // interval fields are process-local (intervals cover only wraps performed
  // by this process).
  std::atomic<uint64_t> _wrap_count{0};
  std::atomic<uint64_t> _last_wrap_time_ns{0};
  std::atomic<uint64_t> _last_wrap_interval_ns{0};
  std::atomic<uint64_t> _min_wrap_interval_ns{0};

  // Read-lease counters (process-local; see VolumeStats).
  std::atomic<uint64_t> _wraps_deferred_by_lease{0};
  std::atomic<uint64_t> _writes_dropped_by_lease{0};
  std::atomic<uint64_t> _wraps_forced_past_lease{0};

  // Wrap retention (process-local; see VolumeStats).
  std::atomic<uint64_t> _frontier_advances{0};
  std::atomic<uint64_t> _advances_deferred_by_lease{0};
  std::atomic<uint64_t> _early_advances_skipped{0};
  mutable std::atomic<uint64_t> _retained_hits{0};
  mutable std::atomic<uint64_t> _stamp_rejections{0};
  std::atomic<uint64_t> _alternates_carried_forward{0};
  std::atomic<uint64_t> _alternate_carry_bytes{0};
  std::atomic<uint64_t> _alternates_carry_dropped{0};

  // Full-bucket tag-collision evictions (process-local; see VolumeStats).
  std::atomic<uint64_t> _tag_collision_evictions{0};

  // Full-bucket nearest-to-clobber evictions (process-local; see VolumeStats).
  std::atomic<uint64_t> _bucket_full_evictions{0};

  // Count one such probe and return the Busy it is reported as.
  auto directory_busy() {
    _directory_read_timeouts.fetch_add(1, std::memory_order_relaxed);
    return make_unexpected(CacheError::Busy);
  }
  // Directory probe for a path that holds stripe->mutex (the write, remove
  // and hit-count paths).  A writer must never act on a PARTIAL probe: a
  // partial election could publish a second same-key entry, a partial
  // remove could leave one behind.
  //
  // The mutex is per process, so it does not exclude a peer: during a
  // graceful-reload / overlapped-recycle overlap two processes can own the
  // same stripe, and the cross-process write lock is released before the
  // directory insert.  So a bucket that stayed odd for the whole wait budget
  // belongs to a peer that is stuck -- dead mid-update, or alive but
  // descheduled.  Either way, go through the bucket the way an insert would
  // (touch_bucket runs acquire_writer, which waits the holder out and
  // recovers the bucket only from one that kept it for kBucketWriterBudget;
  // a usurped holder's token-checked release then becomes a no-op), then
  // `reset` the callback's accumulated state and probe once more.  Returns
  // whether a probe completed; false means the caller must report Busy.
  // Each exhausted probe is counted in directory_read_timeouts.
  template <typename Reset, typename Callback>
  [[nodiscard]] bool writer_probe(Stripe *stripe, const CacheKey &key,
                                  const StripeSnapshot &snap, Reset &&reset,
                                  Callback &&callback) {
    if (stripe->probe_each(key, snap, callback)) {
      return true;
    }
    _directory_read_timeouts.fetch_add(1, std::memory_order_relaxed);
    if (!(stripe->use_mmap_directory && stripe->mmap_directory)) {
      return false;  // Unreachable: in-memory mutators all hold the mutex
    }
    // Capped: behind live holders that keep changing, give up as Busy.
    if (!stripe->mmap_directory->touch_bucket(key)) {
      _directory_read_timeouts.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    reset();
    if (stripe->probe_each(key, snap, callback)) {
      return true;
    }
    _directory_read_timeouts.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Alternate-chain shadow bound (process-local; see VolumeStats).
  std::atomic<uint64_t> _alternate_shadows_unlinked{0};
  std::atomic<uint64_t> _alternate_splice_deferred{0};
  std::atomic<uint64_t> _alternate_chain_resets{0};
  std::atomic<uint64_t> _alternate_max_chain_depth{0};
  std::atomic<uint64_t> _alternate_publish_retries{0};
  std::atomic<uint64_t> _alternate_publish_rewrites{0};
  std::atomic<uint64_t> _alternate_wrap_refusals{0};

  // Cross-process write-lock recovery telemetry (process-local; see
  // VolumeStats and MmapDirectory::acquire_write_lock).
  std::atomic<uint64_t> _write_lock_force_releases{0};
  std::atomic<uint64_t> _write_lock_escalation_takeovers{0};
  std::atomic<uint64_t> _write_lock_live_holder_waits{0};
  std::atomic<uint64_t> _write_lock_usurp_aborts{0};

  // Cross-process RAM coherence (process-local, see VolumeStats).
  std::atomic<uint64_t> _ram_coherence_rejections{0};
  std::atomic<uint64_t> _ram_coherence_put_rejections{0};

  // Does the read path validate RAM hits on this stripe against the
  // shared directory's bucket version?  The knob alone is NOT enough — the
  // signal has to exist.  Without the mmap directory Stripe::bucket_version()
  // returns 0 for everything, so validating would compare 0 against 0 forever;
  // gating here instead keeps single-process mode genuinely INERT under the
  // toggle rather than rejecting every hit.  One plain bool load off a config
  // held by value plus two already-hot loads; perfectly predicted.
  [[nodiscard]] bool ram_coherence_active(const Stripe *stripe) const {
    return _config.cross_process_ram_coherence && stripe != nullptr &&
           stripe->use_mmap_directory && stripe->mmap_directory.has_value();
  }

  // Lease parameters derived from VolumeConfig at construction
  // (steady-clock ns).  _lease_t_ns == 0 disables the protocol entirely.
  uint64_t _lease_t_ns = 0;
  uint64_t _lease_ceiling_ns = 0;

  // Record one write-buffer wrap on the given stripe (called from the
  // commit paths, under the stripe's locks, at the point where write_pos
  // resets to the start of the data area).
  void record_wrap(Stripe *stripe) noexcept;

  // --- Lease protocol helpers -------------------------------------------
  // Reader side: stamp the stripe lease (CAS-max now + T, seq_cst, with
  // the write-avoidance guard).  Must run after the entry is located and
  // BEFORE the borrow escapes; the caller then revalidates
  // (borrow_still_valid).
  void stamp_read_lease(Stripe *stripe) const;

  // Reader side: register a live borrow in the stripe's
  // outstanding-borrow slot (seq_cst CAS; count+1 unless saturated).  Must
  // run — like the lease stamp — after the entry is located and BEFORE the
  // borrow escapes; the caller then revalidates via borrow_still_valid()
  // and must release_borrow() on a failed revalidation.  Returns an inert
  // token when leases are disabled.
  // `chunk` is the frontier chunk of the document being served
  // (Stripe::chunk_of): the borrow counts only against that chunk's slot.
  [[nodiscard]] BorrowToken acquire_borrow(Stripe *stripe,
                                           uint32_t chunk) const;

  // The stripe snapshot every admission of one probe or walk is decided
  // against: G FIRST (seq_cst), then the write cursor W (acquire)
  // (doc/design/wrap-retention.md section 5.4).  The order matters: a wrap
  // between the two loads can only LOWER the cursor the snapshot carries,
  // which rejects more, never admits more.  Readers CLAMP what they load
  // (f > N reads as N) and never write it back: the open path and the read
  // path never repair retention state.
  [[nodiscard]] StripeSnapshot snapshot(const Stripe *stripe) const;
  // PUBLISH-AFTER-SNAPSHOT recheck for the lock-free readers.  A reader
  // samples its snapshot BEFORE it probes, so a writer can commit in between:
  // it allocates at/after the sampled cursor, advances the cursor and then
  // updates the key's directory entry IN PLACE.  The probe then sees only
  // the new entry, which the position leg rejects as "at/ahead of the
  // cursor", and a key that was present throughout reads as a miss.  True
  // iff a FRESH snapshot admits one of the entries the probe rejected, i.e.
  // the stripe moved under the probe and a new attempt (with its own fresh
  // snapshot) would see a different answer.  Called only on the miss path.
  [[nodiscard]] bool probe_raced_publish(const Stripe *stripe,
                                         const ProbeRejects &rejects) const;
  // A publish race is progress, not a fault: the retry it triggers does not
  // spend the torn-read budget (max_read_retries, possibly 0).  Each race
  // buys one extra attempt, up to kMaxPublishRaceRetries per read, so a
  // reader under a continuous same-key write stream still terminates.
  static constexpr uint32_t kMaxPublishRaceRetries = 8;
  static void extend_for_publish_race(uint32_t &max_attempts,
                                      uint32_t &retries) noexcept {
    if (retries < kMaxPublishRaceRetries) {
      ++retries;
      ++max_attempts;
    }
  }

  // The epoch a borrow of the document at `relative_offset`, admitted as a
  // document of pass `pass`, must still satisfy when it revalidates and on
  // every renew.
  [[nodiscard]] static BorrowEpoch borrow_epoch(const Stripe *stripe,
                                                uint64_t pass,
                                                uint64_t relative_offset) {
    return {stripe->exposure_threshold(pass, relative_offset)};
  }

  // Writer-side fence: has the stripe wrapped since `snap_start`?  Compares
  // the pass P only, never the frontier (S6): an advance elsewhere in the
  // stripe does not invalidate an offset resolved before it.  Callers that
  // store into a resolved node also re-run admission under the lock, which
  // is what catches an advance over that node.
  [[nodiscard]] bool wrapped_since(const Stripe *stripe,
                                   const StripeSnapshot &snap_start) const {
    return stripe->pass_of(stripe->exposure_gen()) != snap_start.pass;
  }

  // Reader-side borrow revalidation, run after acquire_borrow and
  // stamp_read_lease(): the borrow is valid only if no writer holds the
  // wrap-intent flag (loaded seq_cst FIRST — the intent-before-G order is
  // part of the Dekker proof at allocate_write_slot) AND a fresh G has not
  // passed the borrow's exposure threshold.  On false the caller releases,
  // unmaps and retries/misses.
  [[nodiscard]] bool borrow_still_valid(const Stripe *stripe,
                                        const BorrowEpoch &epoch_start) const;
  // Same, plus the count check: the borrow's slot must still carry the
  // generation its acquire saw.  A ceiling-forced step resets EVERY chunk's
  // slot (S4) but exposes only the chunks it crosses, so a borrow elsewhere
  // keeps a valid G verdict while its count is gone -- and the next normal
  // advance over its chunk would pass the gate.  A generation mismatch
  // therefore means "no longer protected", whatever G says (review R2).
  [[nodiscard]] bool borrow_still_valid(const Stripe *stripe,
                                        const BorrowEpoch &epoch_start,
                                        const BorrowToken &token) const;
  [[nodiscard]] bool borrow_still_counted(const Stripe *stripe,
                                          const BorrowToken &token) const;

  // Writer-side wrap-intent flag (shared header offset 33 in mmap mode,
  // Stripe::local_wrap_intent otherwise), seq_cst.
  void set_wrap_intent(Stripe *stripe, bool active);
  [[nodiscard]] bool wrap_intent_set(const Stripe *stripe) const;
  // Mark the intent window as a COMMITTED wrap to pass `new_pass`
  // (MmapDirectory::kIntentWrapEven / kIntentWrapOdd), stored before the
  // cursor drops to S.  Crash recovery completes such a wrap instead of
  // only clearing the flag (repair_wrap_state, review R1).
  void mark_wrap_committed(Stripe *stripe, uint64_t new_pass);
  // End a continuous-deferral episode: clear the deferral clock and the
  // published force deadline.  Called whenever a write gets its slot
  // (review R3): the episode bounds CONTINUOUS starvation, so any write
  // that proceeds ends it, including one that fits the tail or the runway
  // without the deferred step.
  void end_deferral_episode(Stripe *stripe);

  // Writer side: the borrow gate over frontier chunks [chunk_lo, chunk_hi),
  // run with the intent flag already set and BEFORE any side effect.
  // Returns true when those chunks may be exposed: no outstanding borrow
  // counted in them (a residual lease timestamp without a live ReadHandle
  // no longer blocks), or no/expired/staleness-clamped lease.  With
  // `episode` (a wrap in flush mode, a MANDATORY advance in retention mode)
  // a blocked gate also runs the anti-starvation episode: it starts the
  // deferral clock and publishes the force deadline, and past the ceiling
  // it forces (increments wraps_forced_past_lease and resets EVERY chunk
  // slot so leaked counts cost at most one ceiling episode).  Without
  // `episode` (the optional early advance) it is a pure check with no side
  // effects at all.  Returns false when the caller must back off (zero side
  // effects; the caller drops the fill or skips the early advance).
  // seq_cst gate loads (Dekker pairing with the reader's count-CAS +
  // stamp).
  bool lease_gate(Stripe *stripe, uint32_t chunk_lo, uint32_t chunk_hi,
                  bool episode);

  // One shared allocate-with-lease-check helper used by BOTH commit paths
  // (commit_write and commit_alternate_write) so a third write path cannot
  // fork the wrap behavior.  Handles the cross-process write lock, shared
  // write_pos sync, capacity checks, the lease gate, eviction/wrap
  // and offset reservation.  Returns the reserved absolute write offset.
  //
  // F6: reserves the byte range but returns WITHOUT advancing the guard-
  // visible write cursor and (multi-process) WITH THE WRITE LOCK STILL HELD;
  // the caller pwrites, then calls commit_write_slot().  See WriteSlot.
  //
  // `wrap_from` (wrap_on_full_disk only): a reservation still held.  Wrap
  // early instead of using it: the same wrap under the same locks, but the
  // gate only ever defers, never forces.  On failure the lock stays with that
  // reservation; on success the slot returned replaces it.
  std::expected<WriteSlot, CacheError> allocate_write_slot(
      Stripe *stripe, size_t doc_size, const WriteSlot *wrap_from = nullptr);

  // The fill of `slot` failed with `fill_error`, and the stripe's locks are
  // still held.  If the reason is a full disk (or quota) that lasts, and the
  // stripe has enough blocks behind its cursor, wrap it early so that caching
  // goes on in those.  True: it wrapped.  Either way the caller gives the slot
  // back with commit_write_slot(fill_ok = false).
  bool wrap_on_full_disk(Stripe *stripe, const WriteSlot &slot, size_t doc_size,
                         int fill_error);
  // How long a disk must have been full before that costs cached documents.
  static constexpr uint64_t kDiskFullGraceNs = 5'000'000'000;

  // F6: run by BOTH commit paths AFTER the pwrite (and the optional
  // sync_on_write fsync).  On fill_ok it advances the guard-visible write
  // cursor to cover the now-durable fill and releases the cross-process write
  // lock; on !fill_ok it advances NOTHING (invariant: the guard/shared cursor
  // never exceeds the durably-written frontier) and still releases the lock --
  // the reserved span becomes a harmless gap reclaimed at the next wrap.
  // Returns Busy (does NOT release) if a last-resort escalation usurped the
  // lock mid-pwrite, so the caller skips its directory insert.
  std::expected<void, CacheError> commit_write_slot(Stripe *stripe,
                                                    const WriteSlot &slot,
                                                    bool fill_ok);

  // CRC validation cache: skip the CRC-32C pass on later reads of a document
  // INCARNATION this process has already verified.  Per process, per volume,
  // never shared and never persisted.
  //
  // IDENTITY.  A slot holds a 64-bit token of the incarnation, computed by
  // checksum_token() from the header the reader is about to trust: the
  // absolute file offset, the pass stamp (write_serial), the full 32-bit
  // stored CRC, len and header_len, the first 8 bytes of first_key, and
  // the CRC-32C of the canonical fixed header (every field the document
  // checksum covers, see Document::checksum_header_seed), folded through a
  // keyed 128-bit-multiply mixer (wyhash's "mum" step) under a per-Volume
  // random salt.  A lookup hits only if the stored token equals the recomputed
  // one, so a different document at the same offset -- rewritten after a wrap,
  // torn by a usurped writer's late pwrite, or read back unsynced after a crash
  // -- matches a cached verdict only on a 64-bit token collision (~2^-64), not,
  // as with the former {offset, top 16 bits of the CRC} key, whenever its CRC
  // matched in 16 bits (2^-16).  See doc/design/verified-state.md, section 3.3.
  //
  // WHAT IT DOES NOT COVER.  The token binds the HEADER fields; it cannot
  // see a payload changed under an intact header (a torn tail).  That is
  // the job of the other gauntlet legs -- admission, the positional guard,
  // the borrow/lease Dekker revalidation -- which run whether or not this
  // cache hits.  It is not the overwrite guard; never lean on it as one.
  // As a bound on what a payload change the other legs cannot see (media
  // damage, a write behind the cache's back) can cost, a cached verdict is
  // not trusted forever: about one in kChecksumRevalidateInterval reads a
  // thread would serve from a cached verdict runs the CRC pass anyway (a
  // random draw per read), and a pass that fails drops the verdict, so the
  // damaged incarnation is found and then never served again.
  //
  // Direct-mapped by offset (Fibonacci hashing: the multiply spreads
  // documents of similar size whose offsets differ by a constant stride),
  // so a rewritten offset replaces its own slot.  Lock-free: one relaxed
  // 64-bit load on the warm path, one relaxed store after a CRC pass that
  // succeeded.  A collision, a lost update or a torn pairing costs one
  // redundant CRC pass and nothing else: a slot only ever holds a whole
  // token, and 0 means empty.
  //
  // 64K slots (512 KB per volume), sized for large-cardinality working
  // sets: with the previous 2048 slots, any working set much beyond ~2k
  // documents collision-evicted validations continuously and effectively
  // re-verified CRC32 on EVERY read (profiled as the top hot-path cost on a
  // 20k-entry corpus).
  static constexpr size_t kChecksumCacheSize = 65536;

 public:
  // About one in this many reads served from a cached CRC verdict re-runs
  // the CRC pass (a per-read draw; see WHAT IT DOES NOT COVER above).  The cost
  // is one CRC pass amortised over this many warm reads.  Public for tests.
  static constexpr uint32_t kChecksumRevalidateInterval = 256;
#ifdef CYCLONE_TEST_SEAMS
  // Reseed the calling thread's re-check draw so a test sees a fixed
  // sequence of draws.
  static void seed_checksum_revalidation_for_test(uint64_t seed) noexcept {
    t_checksum_revalidate_state = seed != 0 ? seed : 1;
  }
  // While set, no warm read draws a re-check: for tests that count the CRC
  // passes the read path runs.
  static inline std::atomic<bool> s_checksum_revalidation_off_for_test{false};
#endif

 private:
  static constexpr unsigned kChecksumCacheShift = 64 - 16;  // log2(65536)
  // Heap-backed (not an inline member): at 65536 slots this array is 512 KB.
  // As an inline member it pushed sizeof(Volume) past 520 KB, which overflows
  // a 1 MB thread stack (Windows default) the moment a Volume is stack-
  // allocated (e.g. a test's `Volume v(...)`, or any non-heap construction).
  // Volume is always make_shared'd in production; one pointer indirection on
  // the read hot path is negligible next to the CRC it saves.
  std::unique_ptr<std::array<std::atomic<uint64_t>, kChecksumCacheSize>>
      _checksum_cache = std::make_unique<
          std::array<std::atomic<uint64_t>, kChecksumCacheSize>>();

  // Per-Volume random key of checksum_token(), drawn at construction and
  // fixed for the Volume's lifetime (read without synchronisation).  It
  // makes tokens unpredictable across processes and runs; it is not a MAC.
  static std::array<uint64_t, 4> make_checksum_salt(const void *self) noexcept;
  const std::array<uint64_t, 4> _checksum_salt = make_checksum_salt(this);

  static size_t checksum_cache_index(uint64_t offset) {
    return static_cast<size_t>((offset * uint64_t{0x9E3779B97F4A7C15}) >>
                               kChecksumCacheShift);
  }

 public:
  // The token of the document incarnation whose header is `doc`, read at
  // absolute file offset `offset`.  Public for the unit test that pins the
  // field sensitivity; the read path is its only other caller.
  [[nodiscard]] uint64_t checksum_token(uint64_t offset,
                                        const Document &doc) const noexcept {
    // 64 x 64 -> 128 multiply folded to 64 bits (lo ^ hi).  Each input word
    // is XORed with a salt word first, so no input value can force a zero
    // factor except by guessing the salt.
    const auto fold = [](uint64_t x, uint64_t y) noexcept {
      return (x * y) ^ FastDivU64::mulhi(x, y);
    };
    uint64_t key_prefix = 0;
    std::memcpy(&key_prefix, doc.first_key.data(), sizeof(key_prefix));
    const uint64_t crc_stamp =
        (static_cast<uint64_t>(doc.checksum) << 32U) | doc.write_serial;
    const uint64_t lengths =
        (static_cast<uint64_t>(doc.len) << 32U) | doc.header_len;
    // Every other field the checksum covers (flags, the full keys, the
    // version, ...), folded in through the canonical header's CRC-32C, so
    // a cached verdict never vouches for a header that has changed in a
    // covered field.
    const uint64_t covered = static_cast<uint64_t>(doc.checksum_header_seed())
                             << 32U;
    // Two independent multiplies (they issue in parallel), then a third
    // that mixes them; the constants are wyhash's default secrets.
    const uint64_t a =
        fold(offset ^ _checksum_salt[0], key_prefix ^ _checksum_salt[1]);
    const uint64_t b =
        fold(crc_stamp ^ _checksum_salt[2], lengths ^ _checksum_salt[3]);
    return fold(a ^ covered ^ uint64_t{0xa0761d6478bd642f},
                b ^ uint64_t{0xe7037ed1a0b428db});
  }

 private:
  bool is_checksum_validated(uint64_t offset, uint64_t token) const {
    return token != 0 && (*_checksum_cache)[checksum_cache_index(offset)].load(
                             std::memory_order_relaxed) == token;
  }
  void mark_checksum_validated(uint64_t offset, uint64_t token) {
    (*_checksum_cache)[checksum_cache_index(offset)].store(
        token, std::memory_order_relaxed);
  }
  // Drop every cached verdict.  Called whenever the stripes and directory
  // are torn down or rebuilt (open, close, reset): a verdict describes an
  // incarnation this Volume read through its current mapping, and must not
  // vouch for whatever the same offsets hold after a reopen or a reset.
  void clear_checksum_cache() noexcept {
    for (auto &slot : *_checksum_cache) {
      slot.store(0, std::memory_order_relaxed);
    }
  }
  // A CRC pass over this incarnation failed: drop its cached verdict (if the
  // slot still holds it), so the damaged bytes are not vouched for again.
  void forget_checksum_validated(uint64_t offset, uint64_t token) {
    uint64_t expected = token;
    (*_checksum_cache)[checksum_cache_index(offset)].compare_exchange_strong(
        expected, 0, std::memory_order_relaxed);
  }
  // True for about one in kChecksumRevalidateInterval warm (cached-verdict)
  // reads: an independent draw per read from a thread-local xorshift64, so
  // the warm path stays free of shared writes, and no access pattern (cold
  // reads in between, a reader cycling over a set whose size divides the
  // interval) can keep a given document from being drawn.
  static bool checksum_revalidation_due() noexcept {
#ifdef CYCLONE_TEST_SEAMS
    if (s_checksum_revalidation_off_for_test.load(std::memory_order_relaxed)) {
      return false;
    }
#endif
    uint64_t x = t_checksum_revalidate_state;
    x ^= x << 13U;
    x ^= x >> 7U;
    x ^= x << 17U;
    t_checksum_revalidate_state = x;
    static_assert(
        (kChecksumRevalidateInterval & (kChecksumRevalidateInterval - 1)) == 0,
        "the draw masks by the interval");
    return (x >> 32U) % kChecksumRevalidateInterval == 0;
  }
  // Seeded per thread (splitmix64 over a process-wide counter, the state's
  // own address and the clock); never 0, the xorshift fixed point.
  static uint64_t checksum_revalidation_seed() noexcept;
  static inline thread_local uint64_t t_checksum_revalidate_state =
      checksum_revalidation_seed();

  // Large-document readahead (see VolumeConfig::readahead_min_bytes).
  // Called on the disk read path once a document's byte range is known but
  // before anything touches its content, so the kernel can fetch the range
  // with a few large asynchronous I/Os instead of one serial fault per page
  // (the volume mapping is MADV_RANDOM, which otherwise suppresses
  // readahead entirely).
  //
  // CONCURRENCY: this is a pure hint over an address range.  Apart from the
  // lossy dedupe filter below it takes no lock, reads and writes no shared
  // cache state, and never dereferences the region, so it is safe to call
  // outside the borrow/lease window and participates in none of the reader
  // protocols.  All errors are ignored.
  void maybe_advise_readahead(uint64_t doc_offset,
                              std::span<std::byte> region) noexcept;

  // Cold-read readahead below readahead_min_bytes, and the sequential
  // window past the document (VolumeConfig::cold_readahead_min_bytes,
  // sequential_readahead_bytes).  Called ONLY on a read that is about to run
  // the CRC pass -- the read that makes Cyclone's first touch of this
  // incarnation's content -- after maybe_advise_readahead().  That gate is
  // what keeps it off the warm path: a re-read whose checksum is already
  // validated never calls it, so it needs no re-advise filter.
  //
  // CONCURRENCY: a pure hint, like maybe_advise_readahead.  Its only state is
  // a thread_local detector (no shared cache line) and two relaxed counters
  // at the tail of Volume, bumped when a hint is issued; the CRC-pending path
  // it sits on already stores to the shared checksum-validation cache.
  // `cursor_rel` is the write cursor of the read's stripe snapshot.
  void advise_cold_read(const Stripe *stripe, uint64_t cursor_rel,
                        uint64_t doc_offset, std::span<std::byte> doc) noexcept;

  // One readahead hint over `region`, the mapping of the file range that
  // starts at `file_offset`, with the platform split of
  // maybe_advise_readahead (Darwin: the file range; Linux, Windows: the
  // mapping).  No filter, errors ignored.  Used at open for an existing
  // mmap directory region.
  void advise_range(uint64_t file_offset, std::span<std::byte> region) noexcept;

  // Re-advise filter for the readahead hint.  The hint only pays for itself
  // when the range is NOT already resident: once it is, the madvise() still
  // walks every page, and on a warm 2 MiB view-mode read that walk cost
  // more than the read itself (261 k -> 68 k gets/s measured).  So a
  // document placement is advised at most once every
  // kReadaheadReadviseSeconds.
  //
  // Why DECAYED and not once-ever: a KV tier is normally larger than RAM,
  // so "advised once, evicted from the page cache, read cold again" is the
  // common case, not the exception -- a permanent filter would silently
  // drop the readahead exactly where it is worth most.  The interval only
  // has to be long enough that a hot key cannot pay for a madvise() per
  // read: at 275 k gets/s on one key, 2 s caps it at one hint per ~550 k
  // reads.
  //
  // Direct-mapped, lossy and lock-free BY DESIGN, exactly like
  // _checksum_cache: a collision, a torn pairing or a lost update costs one
  // redundant or one skipped hint and nothing else, so it needs no
  // synchronisation and is never consulted for correctness.  The warm path
  // is a single relaxed load; the store only happens when a hint is
  // actually issued.  8192 slots = 64 KB per volume.
  //
  // Allocated ONLY when the hint is enabled (readahead_min_bytes != 0), and
  // then once, here, at construction -- before the Volume can be published
  // to any reader.  _config is fixed for the Volume's lifetime, so the
  // pointer never changes after construction and concurrent readers load it
  // without synchronisation.  When the hint is off the pointer stays null
  // and is never dereferenced: maybe_advise_readahead() returns on the
  // zero threshold before it would reach the filter.  (Declared after
  // _config, so the initializer below sees the final configuration.)
  static constexpr size_t kReadaheadCacheSize = 8192;
  static constexpr unsigned kReadaheadCacheShift = 64 - 13;  // log2(8192)
  static constexpr uint32_t kReadaheadReadviseSeconds = 2;
  using ReadaheadCache = std::array<std::atomic<uint64_t>, kReadaheadCacheSize>;
  static std::unique_ptr<ReadaheadCache> make_readahead_cache(
      size_t min_bytes) {
    return min_bytes != 0 ? std::make_unique<ReadaheadCache>() : nullptr;
  }
  const std::unique_ptr<ReadaheadCache> _readahead_cache =
      make_readahead_cache(_config.readahead_min_bytes);

  static size_t readahead_cache_index(uint64_t offset) {
    return static_cast<size_t>((offset * uint64_t{0x9E3779B97F4A7C15}) >>
                               kReadaheadCacheShift);
  }

  // Slot layout: high 40 bits identify the document placement, low 24 bits
  // carry the steady-clock second at which it was last advised.
  static constexpr unsigned kReadaheadTickBits = 24;
  static constexpr uint32_t kReadaheadTickMask = (1u << kReadaheadTickBits) - 1;

  // Placement identity: offset AND length, so a reused offset now holding a
  // differently sized document re-advises.  Forced nonzero so a populated
  // slot never reads as the empty (zero) slot.
  static uint64_t readahead_discriminator(uint64_t offset, size_t length) {
    uint64_t mixed =
        (offset * uint64_t{0x9E3779B97F4A7C15}) ^
        (static_cast<uint64_t>(length) * uint64_t{0xD6E8FEB86659FD93});
    return ((mixed >> 24) | 1u) & 0xFFFFFFFFFFull;
  }

  // Seconds off the steady clock, truncated to kReadaheadTickBits.  The
  // epoch is irrelevant: only modular differences are compared, so the
  // ~194-day wrap costs at most one redundant or skipped hint.
  static uint32_t readahead_tick() noexcept;

  Stripe *select_stripe(const CacheKey &key);
  // Body of open() that runs under the exclusive cross-process init
  // lock; see volume.cpp.
  std::expected<void, CacheError> open_locked(
      bool created_new, const std::optional<CreatedFile> &created_before);
  // Clear all data and write a fresh header.  open_locked() only, before
  // any stripe or handle exists: it has none of close()'s teardown
  // handshake, so on an open volume it would rewrite what live handles use.
  // `had_content`: the file may hold an older volume's directories.
  std::expected<void, CacheError> reset(bool had_content);
  // `exclusive` = this opener proved it has no live peer (it holds the
  // exclusive lifetime lock, or created the inode): only then may it touch
  // the shared reader-exclusion state (see repair_wrap_state).
  std::expected<void, CacheError> init_stripes(bool exclusive);
  // Set stripe.chunks / chunk_size from the stripe's data area and this
  // volume's mode (flush: N = 1, Q = A).  Requires data_offset.
  void configure_frontier(Stripe &stripe) const;
  // Count a commit's directory evictions: the process-local counters, and
  // the stripe's shared counters when it has an mmap directory.
  void count_evictions(Stripe *stripe, bool collision_evicted,
                       bool bucket_full_evicted);
  // True iff some stripe's on-disk mmap directory carries our magic but a
  // different MmapDirectory::kVersion (pread through _fd; no mapping).
  [[nodiscard]] bool has_foreign_directory_version() const;

  // Whether this opener only attaches: it never creates, extends or resets.
  [[nodiscard]] bool attaches() const {
    return _config.size == 0 || _config.attach_only;
  }
  // For an opener that attaches: whether this volume has the process mode, the
  // eviction mode and exactly the layout that `header`, a compatible one,
  // records.  Pure arithmetic; prints the reason of a refusal.
  [[nodiscard]] std::expected<void, CacheError> check_attach(
      const VolumeHeader &header) const;

  // Crash recovery for a writer that died INSIDE the wrap-intent window: its
  // wrap_intent flag stays set (every read of the stripe misses until the
  // next wrap) and the phase may have drifted from the pass count.  Clears
  // the intent and re-derives phase = pass & 1.  Called ONLY when no writer
  // can be inside the window: after a write-lock acquisition that
  // force-released a holder PROVEN dead (never after an escalated takeover
  // of a holder that may still be alive), or on an exclusive open.
  void repair_wrap_state(Stripe *stripe);
  // Run repair_wrap_state iff `token` recovered the lock from a proven-dead
  // holder and escalated over no possibly-live one.
  void repair_after_forced_release(Stripe *stripe,
                                   const MmapDirectory::WriteLockToken &token);
  // Fire the writer seam (test only; a no-op in production).
  static void writer_seam(WriterSeam seam) {
    if (s_writer_seam_for_test) {
      s_writer_seam_for_test(seam);
    }
  }

  // The insert-time admission view of one stripe (see InsertAdmission in
  // directory.hpp): refresh() re-snapshots G and W inside the directory's
  // seqlock bracket; classify() is the position leg against that snapshot.
  class StripeAdmission final : public InsertAdmission {
   public:
    StripeAdmission(const Volume &volume, const Stripe &stripe)
        : _volume(volume), _stripe(stripe) {}
    void refresh() override { _snap = _volume.snapshot(&_stripe); }
    [[nodiscard]] AdmitClass classify(uint64_t relative_offset,
                                      bool phase) const override {
      return _stripe.admit_position(relative_offset, phase, _snap);
    }

   private:
    const Volume &_volume;
    const Stripe &_stripe;
    StripeSnapshot _snap;
  };

  // Is the chain node at `relative_offset`, whose header is `doc`, still
  // admissible NOW (fresh snapshot)?  For the in-place header stores, which
  // re-run admission on their target under the lock (S6): a class implied
  // by the node's stamp (P current, P - 1 retained) plus that class's
  // position leg.  This is what catches an advance over the target between
  // its resolution and the store -- advances run under the same locks.
  [[nodiscard]] bool node_admissible_now(const Stripe *stripe,
                                         uint64_t relative_offset,
                                         const Document &doc) const;

  // --- Wrap retention (doc/design/wrap-retention.md section 4.3) ----------
  //
  // Post-mapping admission legs that need no payload: in retention mode the
  // document's pass stamp must be the pass its class implies (P current,
  // P - 1 retained), and it must not already be exposed under the snapshot
  // (snap.gen <= threshold).  Returns the borrow epoch on success.  In flush
  // mode only the exposure leg applies (it never fails for a current-class
  // entry), so admission stays today's predicate.
  [[nodiscard]] std::optional<BorrowEpoch> admit_document(
      const Stripe *stripe, const StripeSnapshot &snap, AdmitClass cls,
      uint64_t relative_offset, const Document &doc) const;
  // The stamp leg alone, for chain nodes and writer-side re-checks.
  [[nodiscard]] bool stamp_admits(const Stripe *stripe,
                                  const StripeSnapshot &snap, AdmitClass cls,
                                  const Document &doc) const;

  // ---- Alternate carry-forward (wrap retention, design section 4.5) ----
  //
  // A retained chain may not be linked from a current-pass head (D5), so an
  // alternate write whose head is retained rewrites the key's other
  // alternates as current-pass documents in the SAME slot as its new head,
  // and publishes them with the head's one directory insert.  Nothing is
  // linked across a pass, and nothing is published before all of it is
  // durable (see commit_alternate_write for the crash-safety argument).

  // One retained chain node as the alternate write's walk saw it.
  struct CarrySource {
    uint64_t rel = 0;  // stripe-relative offset
    uint32_t len = 0;  // Document::len from the walked header
    uint8_t id = 0;    // alternate id
    // The fill serial the walk bound the node by (its head entry's or the
    // link it was reached through; Document::fill_serial).  The copy is
    // carried only if it still carries it: bytes that landed at the offset
    // since the walk are another fill's, and re-stamping them with the new
    // slot's serial would make them the key's.
    uint16_t serial = 0;
  };
  // The carried documents, ready to be written directly below the new head:
  // OLDEST first (the lowest offset, so every link points downward), each
  // one 8-byte aligned inside `bytes`.  Their next_alternate_offset and
  // pass stamp are patched once the slot is known.
  struct CarryPlan {
    std::vector<std::byte> bytes;
    std::vector<size_t> starts;  // start of each document in `bytes`
    uint64_t dropped = 0;        // visible alternates not carried
  };
  // Choose, copy and validate the nodes to carry.  `chain` is the walk, head
  // first, every node in the retained class of `snap`.  Keeps the first
  // (newest) copy of every id other than `write_id`, at most
  // kMaxAlternatesPerKey - 1 of them and at most carry_byte_budget() bytes:
  // the Original first, then newest first.  Each kept node is copied out of
  // the mapping, re-validated on the copy (magic, version, length, key, id,
  // stamp, fill serial, CRC) and, after all copies, re-checked for exposure
  // against a fresh G; a node that fails any leg is dropped (counted).  Runs
  // under the stripe mutex.
  [[nodiscard]] CarryPlan carry_retained_chain(
      const Stripe *stripe, const CacheKey &key, const StripeSnapshot &snap,
      std::span<const CarrySource> chain, uint8_t write_id,
      uint64_t new_doc_size) const;
  // The byte cap on one carry: min(A / 8, max_object_size) and never more
  // than what fits in the data area beside the new document.
  [[nodiscard]] uint64_t carry_byte_budget(const Stripe *stripe,
                                           uint64_t new_doc_size) const;
  // One attempt of commit_alternate_write.  With `allow_restart`, a
  // retention-mode write whose allocation WRAPPED while it planned a link
  // to a live current chain gives its (unfilled) slot back and sets
  // `*restart` instead of refusing the link: after the wrap that chain is
  // retained, and the second attempt carries it forward.
  //
  // Both commit sites report the file range their pwrite filled through
  // `written` (left empty for a document of kTailFillAboveBytes or less, or
  // when nothing was written), for the write-behind the public wrappers
  // start once the stripe mutex is released.
  struct WrittenRange {
    uint64_t offset = 0;
    uint64_t length = 0;
  };
  // *stale_publish: this attempt found the key's directory entries changed
  // since it resolved the chain -- before writing (the reserved slot was
  // given back) or at the publish (the written document is dead space) --
  // published nothing and returned Busy; the caller runs it again.
  std::expected<void, CacheError> commit_alternate_write_once(
      Stripe *stripe, const CacheKey &key, AlternateId alternate_id,
      std::span<const std::byte> header, std::span<const std::byte> content,
      bool allow_restart, bool *restart, bool *stale_publish,
      WrittenRange *written);
  std::expected<void, CacheError> commit_write_impl(
      Stripe *stripe, const CacheKey &key, std::span<const std::byte> header,
      std::span<const std::byte> content, WrittenRange *written, bool *restart);
  // *restart (null on the second attempt): the disk was full, the stripe has
  // wrapped and nothing was written; the caller runs the commit again.
  // Write-behind (VolumeConfig::write_behind, issue #43): start the kernel's
  // write-back of `range` without waiting for it.  Called with no lock held.
  void start_write_behind(const WrittenRange &range);
  // Fire the carry seam (test only; a no-op in production).
  static void carry_seam(CarrySeam seam) {
    if (s_carry_seam_for_test) {
      s_carry_seam_for_test(seam);
    }
  }

  // Retention-mode allocation prologue, run by allocate_write_slot under
  // the stripe mutex and (multi-process) the write lock: the UNGATED wrap
  // when the document does not fit before the end, then the MANDATORY
  // advance that exposes exactly the chunks this document needs, then the
  // optional EARLY advance that keeps a Q/2 runway.  Returns the pass the
  // reservation belongs to, or nullopt when the mandatory advance was
  // deferred by a live borrow (the caller drops the fill).  `early_wrap`:
  // wrap although the document would fit, and never force a borrow.
  std::optional<uint64_t> retention_prepare(
      Stripe *stripe, size_t doc_size, bool has_write_lock,
      const MmapDirectory::WriteLockToken &write_token, bool early_wrap);
  // One gated frontier move from index `from` to `to` in pass `pass`:
  // intent -> gate over chunks [from, to) -> G store -> intent clear.
  // `episode` = the mandatory advance (deferral clock, deadline, ceiling
  // force); without it a pure check.  False = deferred, zero side effects.
  bool advance_frontier(Stripe *stripe, uint64_t pass, uint64_t from,
                        uint64_t to, bool episode);
  // ceil((abs_offset - S) / Q), clamped to N: the frontier index that makes
  // [S, abs_offset) clean.
  [[nodiscard]] static uint64_t chunk_index_ceil(const Stripe *stripe,
                                                 uint64_t abs_offset);
  // The chunk count this volume's mode persists in the VolumeHeader
  // (0 = flush; else N of the base stripe).
  [[nodiscard]] uint16_t expected_retain_chunks() const;

#ifdef CYCLONE_TEST_SEAMS
  static void reader_seam(ReaderSeam seam) {
    if (s_reader_seam_for_test) {
      s_reader_seam_for_test(seam);
    }
  }
  static void teardown_seam(TeardownSeam seam) {
    if (s_teardown_seam_for_test) {
      s_teardown_seam_for_test(seam);
    }
  }
#endif
  // Lease-protocol STEP-3: publish the per-stripe force-wrap deadline (ns; 0 =
  // none) to shared (mmap) or process-local storage.
  void publish_wrap_deferred_deadline(Stripe *stripe, uint64_t deadline_ns);

  // Multi-process: check if a stripe is owned by this process
  bool is_stripe_owned(size_t stripe_index) const {
    if (!_mp_config.enabled) {
      return true;  // All stripes owned when multi-process disabled
    }
    return (stripe_index % _mp_config.total_processes) ==
           _mp_config.process_index;
  }

  // Volume header operations
  std::expected<VolumeHeader, CacheError> read_header() const;
  std::expected<void, CacheError> write_header(
      const VolumeHeader &header) const;

  // The wrap's phase publish: store phase = new_pass & 1 in the directory
  // (seq_cst; under phase_lock for the mmap directory) and count the
  // eviction.  The phase is DERIVED from the pass, never toggled, so a
  // crash cannot leave the two disagreeing for longer than one repair.
  void publish_wrap_phase(Stripe *stripe, uint64_t new_pass);

  // Publish the exposure generation (seq_cst).
  static void store_exposure_gen(Stripe *stripe, uint64_t gen);

  // Directory probes that spent the whole seqlock wait budget (process-local;
  // see VolumeStats).  Touched only on that already-slow path.  Declared
  // LAST so adding it shifts no hot member's offset or cache-line layout.
  std::atomic<uint64_t> _directory_read_timeouts{0};

  // Cold-read and sequential readahead hints issued (see VolumeStats and
  // advise_cold_read).  Bumped only on a CRC-pending read that issued a
  // hint; declared last for the same reason as the counter above.
  std::atomic<uint64_t> _cold_readahead_hints{0};
  std::atomic<uint64_t> _sequential_readahead_hints{0};
  std::atomic<uint64_t> _recent_write_hint_skips{0};

  // Write-behind telemetry (see VolumeStats); bumped by writers only, after
  // their commit.
  std::atomic<uint64_t> _write_behind_ranges{0};
  std::atomic<uint64_t> _write_behind_ns{0};
};

// Volume is always heap-allocated (make_shared).  Keep it small enough that a
// stray stack allocation cannot blow a 1 MB thread stack (the Windows default):
// the 512 KB CRC-validation cache is heap-backed for exactly this reason (see
// _checksum_cache).  Heap-back any large new member instead of adding it
// inline.
static_assert(sizeof(Volume) < size_t{64} * 1024,
              "sizeof(Volume) must stay well under a 1 MB stack");

#ifndef _WIN32
// Opt-in startup GC of SUPERSEDED structural-fingerprint cache files (disk
// hygiene ONLY; full design-rationale + invariants I1..I5 at the definition in
// volume.cpp).  For each live volume's directory it deletes fingerprinted files
// that no live peer holds, proving each safe first: name-shape match +
// base-stem match against a live volume + inode NOT in the live keep-set + age
// floor, then O_RDWR open + a non-blocking EXCLUSIVE lifetime-lock probe
// (Acquired proves no live peer) + inode revalidation + a valid VolumeHeader
// magic, all BEFORE the unlink.  It NEVER deletes a live/locked file, a legacy
// un-fingerprinted cyclone.dat, or a foreign look-alike, and NEVER fails
// start(); every failure path is a non-fatal skip (fail-closed).  Called from
// Cache::start() iff CacheConfig::gc_superseded_on_start.  POSIX-only.
// `age_floor` (default 60s) is a RACE-REDUCER, not a safety property; it is
// injectable for tests.
void gc_superseded_volumes(
    const std::vector<Volume *> &live_volumes,
    std::chrono::seconds age_floor = std::chrono::seconds(60));
#endif

}  // namespace cyclone
