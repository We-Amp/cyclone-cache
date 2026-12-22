// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#pragma once

// Removing old cache files: files of another cache file format, the legacy
// un-fingerprinted file, and (on request) files of the current format that no
// live cache uses any more.  CacheConfig::reclaim_policy runs the first two
// kinds at Cache::start(); reclaim_cache_files() below runs all three for one
// directory.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace cyclone {

class Cache;

// Why a file was removed.
enum class ReclaimClass : std::uint8_t {
  // "<base>-<M>-<16 hex><ext>" with M other than the current cache file
  // format, older or newer.
  kSupersededFormat = 0,
  // Exactly a volume's configured (un-fingerprinted) path, or that path plus
  // ".small"; also removed when empty.
  kLegacy = 1,
  // "<base>-<M>-<16 hex><ext>" of the current format that no cache of the
  // live set uses (another size, geometry or directory mode).
  kOrphan = 2,
};

struct ReclaimedFile {
  std::string path;
  uint64_t bytes = 0;  // the file's size
  ReclaimClass cls = ReclaimClass::kSupersededFormat;
};

// The caches whose files must stay.  Every cache in it must be started: with
// one that is not, its files are not known and nothing is removed.  Nor is
// anything with a cache that has a volume with VolumeConfig::attach_only: the
// files there are another process's to remove.
struct LiveSet {
  std::vector<const Cache *> caches;
  // True: no cache outside `caches` uses the directory (in this process or
  // another one).  Only then are orphans removed without an age floor.
  bool complete = false;
};

struct ReclaimOptions {
  // Also remove orphans (ReclaimClass::kOrphan).  Off by default.  Ignored
  // while a cache of the live set has a volume open without its lifetime lock
  // (CacheStats::lock_degraded_opens): other caches there may be open the same
  // way, where no lock shows them.
  bool include_orphans = false;
  // With an incomplete live set, an orphan is removed only when it has not
  // been written for this long.  0 waives the age check; a live set without
  // any cache must do that to have orphans removed at all.  On Windows a
  // file's write time does not follow writes through a mapping, so with a
  // nonzero floor no orphan is removed there.
  std::chrono::seconds incomplete_floor{std::chrono::hours(24)};
  // Base names to treat as live in addition to those of the live set's
  // volumes in `dir`, for a directory no live cache uses.  Each is the file
  // name a volume there was configured with: "cache" covers
  // "cache-<M>-<16 hex>" and the legacy "cache", "cyclone.dat" covers
  // "cyclone-<M>-<16 hex>.dat" and the legacy "cyclone.dat".  With no live
  // volume in `dir` there is nothing to check the directory against: make
  // sure that `dir` is the one you mean.
  std::vector<std::string> extra_base_stems;
};

// Give `dir` the way the volumes are configured (the same path to their
// directory, not another link to it): it is compared with theirs as written.
//
// Removes old cache files from `dir`: a file whose name has the base name of
// a live set volume in `dir` (or one of extra_base_stems) and is of another
// format, the legacy file at a volume's configured path, and with
// include_orphans, files of the current format the live set does not use.
// Nothing else in the directory is touched.
//
// Each file is removed only after all of these hold, checked in this order;
// any failure skips the file:
//   - the directory is on a filesystem known to be local: ext2/3/4, XFS,
//     Btrfs, ZFS, F2FS, bcachefs, tmpfs, ramfs or overlayfs on Linux; APFS,
//     HFS+, UFS, ZFS or tmpfs on macOS and BSD; a fixed, removable or RAM
//     drive on Windows.  On any other one, nothing is removed;
//   - it is the live set's directory: when live set volumes are configured in
//     `dir`, the file of at least one of them is in it, and only volumes whose
//     file is lend their base name.  Without any there is nothing to compare,
//     and only extra_base_stems gives base names;
//   - it is not a file of a live set volume;
//   - it is a plain file with one link and an allowed owner (see below), as
//     far as can be told before it is locked;
//   - no process has it open: POSIX takes the volume's init lock and its
//     lifetime lock exclusively, without waiting; Windows opens it with no
//     sharing;
//   - it still is a plain file with one link (never a symbolic link or reparse
//     point), owned by the owner of the volume whose base name it has
//     (VolumeConfig::owner, else this process's user), or by root with a
//     valid volume header when this process is root (Windows: this process's
//     user, or Administrators or SYSTEM with a valid volume header when
//     elevated);
//   - it is old enough (orphans with an incomplete live set only);
//   - it still is the file at that name, and it starts with a valid volume
//     header (a legacy file may also be empty).
// One call checks at most 1024 files.  Of more, it checks a random choice and
// prints one line on stderr; call it again for the others.
// The file is unlinked while the locks are held.  Returns the files removed,
// for one log line each, and adds their bytes to the reclaimed_bytes of the
// first cache of the live set.  Never throws.
std::vector<ReclaimedFile> reclaim_cache_files(const std::string &dir,
                                               const LiveSet &live,
                                               const ReclaimOptions &options);

}  // namespace cyclone
