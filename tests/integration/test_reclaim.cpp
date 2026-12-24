// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Removing old cache files: CacheConfig::reclaim_policy, reclaim_cache_files()
// and the C API over them, and the open retries in Cache::start() that keep a
// removal from failing another process's start.
//
// This code deletes files, so every check it makes before a removal has a case
// here that fails when that check is taken out.  The cases that need root
// SKIP otherwise; the rule they exercise also has a table test that does not.

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/mmap_directory.hpp"
#include "core/volume.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/cyclone_c.h"
#include "cyclone/reclaim.hpp"
#include "io/win_path.hpp"
#include "support/temp_cache.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h.
#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace cyclone;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMB = size_t{1024} * 1024;
constexpr size_t kLiveSize = 40 * kMB;
constexpr size_t kOtherSize = 512 * kMB;  // another stripe count
constexpr uint64_t kFileBytes = 4096;

std::string live_name(const std::string& base, size_t size = kLiveSize) {
  return fingerprint_cache_path(base, size, 0, /*mmap_directory=*/false);
}

// The name `base` has under format `major`.
std::string format_name(const std::string& base, unsigned major) {
  const std::string name = live_name(base);
  const std::string current =
      "-" + std::to_string(VolumeHeader::kFormatVersionMajor) + "-";
  const size_t at = name.rfind(current);
  REQUIRE(at != std::string::npos);
  return name.substr(0, at) + "-" + std::to_string(major) + "-" +
         name.substr(at + current.size());
}

std::string older_name(const std::string& base) {
  return format_name(base, VolumeHeader::kFormatVersionMajor - 1U);
}

// A volume file as far as reclaim looks: a valid header, kFileBytes long.
void write_volume_file(const std::string& path,
                       uint16_t major = VolumeHeader::kFormatVersionMajor - 1) {
  VolumeHeader header;
  header.format_version_major = major;
  std::vector<std::byte> bytes(kFileBytes);
  header.serialize(bytes.data());
  std::ofstream out(utf8_to_path(path), std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  out.close();
  REQUIRE(out.good());
}

void write_text_file(const std::string& path, const std::string& text) {
  std::ofstream out(utf8_to_path(path), std::ios::binary | std::ios::trunc);
  out << text;
  out.close();
  REQUIRE(out.good());
}

// Makes this process's user the owner.  A file that an elevated process
// creates can belong to Administrators instead, and reclaim keeps such a file
// when it has no valid header.
void own_by_current_user([[maybe_unused]] const std::string& path) {
#ifdef _WIN32
  HANDLE token = nullptr;
  REQUIRE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0);
  alignas(TOKEN_USER) std::array<std::byte, 256> user{};
  DWORD len = 0;
  const BOOL known = GetTokenInformation(token, TokenUser, user.data(),
                                         static_cast<DWORD>(user.size()), &len);
  CloseHandle(token);
  REQUIRE(known != 0);
  std::wstring name = utf8_to_path(path).wstring();
  const DWORD error = SetNamedSecurityInfoW(
      name.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
      reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, nullptr, nullptr,
      nullptr);
  REQUIRE(error == ERROR_SUCCESS);
#endif
}

void backdate(const std::string& path, std::chrono::seconds age) {
  fs::last_write_time(utf8_to_path(path),
                      fs::file_time_type::clock::now() - age);
}

bool exists(const std::string& path) {
  return fs::exists(fs::symlink_status(utf8_to_path(path)));
}

std::unique_ptr<Cache> make_cache(
    const std::string& path, ReclaimPolicy policy = ReclaimPolicy::kOff,
    size_t size = kLiveSize,
    std::chrono::milliseconds open_wait = std::chrono::milliseconds{0}) {
  CacheConfig config;
  config.set_open_wait_limit(open_wait);
  config.set_ram_cache_size(0);
  config.set_reclaim_policy(policy);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, size).has_value());
  return std::move(*cache);
}

std::unique_ptr<Cache> started_cache(const std::string& path,
                                     ReclaimPolicy policy = ReclaimPolicy::kOff,
                                     size_t size = kLiveSize) {
  auto cache = make_cache(path, policy, size);
  REQUIRE(cache->start().has_value());
  return cache;
}

LiveSet live_set(std::vector<const Cache*> caches, bool complete) {
  LiveSet live;
  live.caches = std::move(caches);
  live.complete = complete;
  return live;
}

ReclaimOptions with_orphans(std::chrono::seconds floor = 24h) {
  ReclaimOptions options;
  options.include_orphans = true;
  options.incomplete_floor = floor;
  return options;
}

}  // namespace

// --- Which files -----------------------------------------------------------

TEST_CASE("fingerprint_major reads the format from a file name",
          "[reclaim][unit]") {
  const std::string hash = "-0123456789abcdef";
  CHECK(fingerprint_major("cyclone-9" + hash) == 9U);
  CHECK(fingerprint_major("cyclone.dat-11" + hash) == 11U);
  CHECK(fingerprint_major("a-7-9" + hash) == 9U);
  CHECK(fingerprint_major("c-4294967295" + hash) == 4294967295U);
  CHECK_FALSE(fingerprint_major("c-4294967296" + hash).has_value());
  CHECK_FALSE(fingerprint_major("c-99999999999999999999999" + hash));
  CHECK_FALSE(fingerprint_major("c-010" + hash).has_value());
  CHECK_FALSE(fingerprint_major("cyclone").has_value());
  CHECK_FALSE(fingerprint_major("cyclone-9-0123").has_value());
}

TEST_CASE("start() with kSuperseded removes other formats and legacy files",
          "[reclaim]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string older = older_name(base);
  const std::string newer =
      format_name(base, VolumeHeader::kFormatVersionMajor + 1U);
  const std::string orphan = live_name(base, kOtherSize);
  write_volume_file(older);
  write_volume_file(newer);
  write_volume_file(base);
  write_text_file(base + ".small", "");  // an empty legacy file counts
  own_by_current_user(base + ".small");
  write_volume_file(orphan);
  backdate(orphan, 48h);

  auto cache = started_cache(base, ReclaimPolicy::kSuperseded);
  CHECK_FALSE(exists(older));
  CHECK_FALSE(exists(newer));
  CHECK_FALSE(exists(base));
  CHECK_FALSE(exists(base + ".small"));
  // Never a file of the current format: another cache may be about to open it.
  CHECK(exists(orphan));
  CHECK(exists(live_name(base)));
  CHECK(cache->stats().reclaimed_bytes == 3 * kFileBytes);
  cache->reset_stats();
  CHECK(cache->stats().reclaimed_bytes == 0);
}

TEST_CASE("Old cache files stay by default", "[reclaim]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  write_volume_file(older_name(base));
  write_volume_file(base);
  REQUIRE(CacheConfig{}.reclaim_policy == ReclaimPolicy::kOff);
  auto cache = started_cache(base);
  CHECK(exists(older_name(base)));
  CHECK(exists(base));
  CHECK(cache->stats().reclaimed_bytes == 0);
}

TEST_CASE("The small tier's old files are removed with its cache",
          "[reclaim]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_reclaim_policy(ReclaimPolicy::kSuperseded);
  config.small_tier_percent = 10;
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(base, 1024 * kMB).has_value());
  const std::string old_small = older_name(base + ".small");
  write_volume_file(old_small);
  write_volume_file(base + ".small");
  // Not a name either volume ever had.
  write_volume_file(base + ".small.small");
  REQUIRE((*cache)->start().has_value());
  REQUIRE((*cache)->small_tier_active());
  CHECK_FALSE(exists(old_small));
  CHECK_FALSE(exists(base + ".small"));
  CHECK(exists(base + ".small.small"));
  for (const auto& file : (*cache)->volume_files()) {
    CHECK(exists(file.file_path));
  }
}

TEST_CASE("Files that are not old cache files are kept", "[reclaim]") {
  TempCacheDir dir;
  TempCacheDir elsewhere;
  const std::string base = dir.path();
  const std::vector<std::string> kept = {
      // Another base name, another extension, a name built on ours.
      older_name(dir.path("other.dat")),
      older_name(dir.path("cyclone.bak")),
      older_name(dir.path("cyclone")),
      dir.path("cyclone.dat.bak"),
      dir.path("cache.flush"),
      older_name(base) + ".small",
      // Our name in a directory the cache does not use.
      older_name(elsewhere.path()),
      elsewhere.path(),
  };
  for (const std::string& path : kept) {
    write_volume_file(path);
  }
  // Our names, without a volume in them.
  const std::string foreign = older_name(base);
  write_text_file(foreign, std::string(kFileBytes, 'x'));
  write_text_file(base, "some other program's file");
  // An empty file is accepted under the legacy name only.
  const std::string empty =
      format_name(base, VolumeHeader::kFormatVersionMajor + 1U);
  write_text_file(empty, "");

  auto cache = started_cache(base, ReclaimPolicy::kSuperseded);
  const auto removed = reclaim_cache_files(
      dir.dir().string(), live_set({cache.get()}, true), with_orphans());
  CHECK(removed.empty());
  for (const std::string& path : kept) {
    INFO(path);
    CHECK(exists(path));
  }
  CHECK(exists(foreign));
  CHECK(exists(base));
  CHECK(exists(empty));
}

TEST_CASE("A cache in another directory does not lend its base name",
          "[reclaim]") {
  TempCacheDir dir;
  TempCacheDir elsewhere;
  auto cache = started_cache(elsewhere.path());
  const std::string old_file = older_name(dir.path());
  write_volume_file(old_file);
  CHECK(reclaim_cache_files(dir.dir().string(), live_set({cache.get()}, true),
                            with_orphans())
            .empty());
  CHECK(exists(old_file));
}

// --- Orphans ---------------------------------------------------------------

TEST_CASE("Orphans go only on request, with a complete live set",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string orphan = live_name(base, kOtherSize);
  auto cache = started_cache(base);
  write_volume_file(orphan, VolumeHeader::kFormatVersionMajor);
  const std::string where = dir.dir().string();

  CHECK(reclaim_cache_files(where, live_set({cache.get()}, true),
                            ReclaimOptions{})
            .empty());
  CHECK(exists(orphan));

  const auto removed =
      reclaim_cache_files(where, live_set({cache.get()}, true), with_orphans());
  REQUIRE(removed.size() == 1);
  CHECK(fs::path(removed[0].path).filename() == fs::path(orphan).filename());
  CHECK(removed[0].bytes == kFileBytes);
  CHECK(removed[0].cls == ReclaimClass::kOrphan);
  CHECK_FALSE(exists(orphan));
  CHECK(exists(live_name(base)));
  CHECK(cache->stats().reclaimed_bytes == kFileBytes);
}

TEST_CASE("An incomplete live set applies the age floor to orphans",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string orphan = live_name(base, kOtherSize);
  const std::string superseded = older_name(base);
  auto cache = started_cache(base);
  write_volume_file(orphan);
  write_volume_file(superseded);
  const std::string where = dir.dir().string();
  const LiveSet live = live_set({cache.get()}, false);

  // Fresh: kept.  The floor is not for the other classes.
  const auto first = reclaim_cache_files(where, live, with_orphans());
  REQUIRE(first.size() == 1);
  CHECK(first[0].cls == ReclaimClass::kSupersededFormat);
  CHECK(exists(orphan));

  backdate(orphan, 23h);
  CHECK(reclaim_cache_files(where, live, with_orphans()).empty());
  // A floor too large for the clock's own unit must not wrap around.
  CHECK(reclaim_cache_files(where, live,
                            with_orphans(std::chrono::seconds::max()))
            .empty());
  CHECK(exists(orphan));

  backdate(orphan, 25h);
#ifdef _WIN32
  CHECK(reclaim_cache_files(where, live, with_orphans()).empty());
  CHECK(exists(orphan));
#else
  CHECK(reclaim_cache_files(where, live, with_orphans()).size() == 1);
  CHECK_FALSE(exists(orphan));
#endif
}

TEST_CASE("A directory without a live cache needs base names and floor 0",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path("cache");
  const std::string superseded = older_name(base);
  const std::string orphan = live_name(base);
  const std::string where = dir.dir().string();
  const auto fill = [&] {
    write_volume_file(superseded);
    write_volume_file(orphan);
    write_volume_file(base);
  };
  fill();
  CHECK(reclaim_cache_files(where, LiveSet{}, with_orphans(0s)).empty());

  ReclaimOptions options = with_orphans();
  options.extra_base_stems = {"cache"};
  CHECK(reclaim_cache_files(where, live_set({}, true), options).size() == 2);
  CHECK(exists(orphan));

  fill();
  options.incomplete_floor = 0s;
  CHECK(reclaim_cache_files(where, LiveSet{}, options).size() == 3);
  CHECK(fs::is_empty(dir.dir()));
}

TEST_CASE("Two caches of different sizes in one directory keep their files",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  // The second one's file exists already, unheld, when the first one starts.
  started_cache(base, ReclaimPolicy::kOff, kOtherSize)->stop();
  auto first = started_cache(base, ReclaimPolicy::kSuperseded);
  REQUIRE(exists(live_name(base, kOtherSize)));
  auto second = started_cache(base, ReclaimPolicy::kSuperseded, kOtherSize);
  const std::string orphan = live_name(base, 1024 * kMB);
  write_volume_file(orphan);
  const auto removed = reclaim_cache_files(
      dir.dir().string(), live_set({first.get(), second.get()}, true),
      with_orphans());
  REQUIRE(removed.size() == 1);
  CHECK_FALSE(exists(orphan));
  CHECK(exists(live_name(base)));
  CHECK(exists(live_name(base, kOtherSize)));
}

// The small tier's file name depends on its stripe count only, so caches of
// different total sizes in one directory normally share it while their main
// files differ.
TEST_CASE("A small-tier file shared by two sizes is kept",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const auto start_with_small_tier = [&base](size_t size, uint32_t percent) {
    CacheConfig config;
    config.set_ram_cache_size(0);
    config.small_tier_percent = percent;
    auto cache = Cache::create(config);
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(base, size).has_value());
    REQUIRE((*cache)->start().has_value());
    REQUIRE((*cache)->small_tier_active());
    return std::move(*cache);
  };
  const auto file_of = [](const Cache& cache, Tier tier) {
    for (const auto& file : cache.volume_files()) {
      if (file.tier == tier) {
        return file.file_path;
      }
    }
    return std::string();
  };

  // Two sizes with one small-tier stripe each, and below one with two.  They
  // are close to the smallest that have a small tier, because creating a
  // volume writes the whole file on Windows.
  auto a = start_with_small_tier(257 * kMB, 10);
  auto b = start_with_small_tier(289 * kMB, 10);
  const std::string shared = file_of(*a, Tier::kSmall);
  const std::string main_a = file_of(*a, Tier::kDefault);
  const std::string main_b = file_of(*b, Tier::kDefault);
  REQUIRE(shared == file_of(*b, Tier::kSmall));
  REQUIRE(main_a != main_b);

  // Live for both.
  CHECK(reclaim_cache_files(dir.dir().string(),
                            live_set({a.get(), b.get()}, true), with_orphans())
            .empty());

  // Still live for the one that is left; only the other's main file goes.
  a->stop();
  a.reset();
  const auto removed = reclaim_cache_files(
      dir.dir().string(), live_set({b.get()}, true), with_orphans());
  REQUIRE(removed.size() == 1);
  CHECK(removed[0].cls == ReclaimClass::kOrphan);
  CHECK_FALSE(exists(main_a));
  CHECK(exists(main_b));
  CHECK(exists(shared));

  // A live set that does not map the shared file and claims, wrongly, to be
  // complete: the file is an orphan by name, and only the cache that has it
  // open protects it.
  auto c = start_with_small_tier(385 * kMB, 50);
  REQUIRE(file_of(*c, Tier::kSmall) != shared);
  const LiveSet only_c = live_set({c.get()}, true);
  CHECK(
      reclaim_cache_files(dir.dir().string(), only_c, with_orphans()).empty());
  CHECK(exists(shared));
  CHECK(exists(main_b));
  b->stop();
  b.reset();
  CHECK(
      reclaim_cache_files(dir.dir().string(), only_c, with_orphans()).size() ==
      2);
  CHECK_FALSE(exists(shared));
}

TEST_CASE("A live set with an unknown member removes nothing",
          "[reclaim][orphan]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  auto cache = started_cache(base);
  // Not started: its file is not known, and here it is the "orphan".
  started_cache(base, ReclaimPolicy::kOff, kOtherSize)->stop();
  auto stopped = make_cache(base, ReclaimPolicy::kOff, kOtherSize);
  write_volume_file(older_name(base));
  const std::string where = dir.dir().string();
  CHECK(reclaim_cache_files(where, live_set({cache.get(), stopped.get()}, true),
                            with_orphans())
            .empty());
  CHECK(reclaim_cache_files(where, live_set({cache.get(), nullptr}, true),
                            with_orphans())
            .empty());
  CHECK(exists(live_name(base, kOtherSize)));
  CHECK(exists(older_name(base)));
}

// --- The deprecated switch -------------------------------------------------

TEST_CASE("gc_superseded_on_start and reclaim_policy exclude each other",
          "[reclaim][gc]") {
  TempCacheDir dir;
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_gc_superseded_on_start(true);
  config.set_reclaim_policy(ReclaimPolicy::kSuperseded);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(dir.path(), kLiveSize).has_value());
  const auto started = (*cache)->start();
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::InvalidConfiguration);
  CHECK_FALSE(exists(live_name(dir.path())));
}

TEST_CASE("gc_superseded_on_start keeps its own rules", "[reclaim][gc]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string fresh = older_name(base);
  const std::string aged =
      format_name(base, VolumeHeader::kFormatVersionMajor + 1U);
  const std::string aged_orphan = live_name(base, kOtherSize);
  for (const auto& path : {base, fresh, aged, aged_orphan}) {
    write_volume_file(path);
  }
  for (const auto& path : {base, aged, aged_orphan}) {
    backdate(path, 120s);
  }
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_gc_superseded_on_start(true);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(base, kLiveSize).has_value());
  REQUIRE((*cache)->start().has_value());
  CHECK(exists(base));   // never the legacy file
  CHECK(exists(fresh));  // its 60 s floor
#ifdef _WIN32
  CHECK(exists(aged));
  CHECK(exists(aged_orphan));
#else
  CHECK_FALSE(exists(aged));
  CHECK_FALSE(exists(aged_orphan));
#endif
  CHECK((*cache)->stats().reclaimed_bytes == 0);
}

// --- The checks before a removal -------------------------------------------

TEST_CASE("A file another cache has open is kept", "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  auto cache = started_cache(base);
  // Not in the live set, so only its hold on the file protects it.
  auto peer = started_cache(base, ReclaimPolicy::kOff, kOtherSize);
  const auto reclaim = [&] {
    return reclaim_cache_files(dir.dir().string(),
                               live_set({cache.get()}, true), with_orphans());
  };
  CHECK(reclaim().empty());
  CHECK(exists(live_name(base, kOtherSize)));
  peer->stop();
  CHECK(reclaim().size() == 1);
  CHECK_FALSE(exists(live_name(base, kOtherSize)));
}

TEST_CASE("Only known local filesystems are accepted",
          "[reclaim][guard][unit]") {
  // ext4, xfs, btrfs, zfs, f2fs, bcachefs, tmpfs, ramfs, overlayfs.
  for (const uint64_t magic :
       {0xEF53ULL, 0x58465342ULL, 0x9123683EULL, 0x2FC12FC1ULL, 0xF2F52010ULL,
        0xCA451A4EULL, 0x01021994ULL, 0x858458F6ULL, 0x794C7630ULL}) {
    INFO(magic);
    CHECK(reclaim_fs_magic_is_local(magic));
  }
  // nfs, smb, cifs, smb2, 9p, fuse, ceph, afs (two), gfs2, ocfs2, lustre,
  // gpfs, beegfs; and one that nobody has.
  for (const uint64_t magic :
       {0x6969ULL, 0x517BULL, 0xFF534D42ULL, 0xFE534D42ULL, 0x01021997ULL,
        0x65735546ULL, 0x00C36400ULL, 0x5346414FULL, 0x6B414653ULL,
        0x01161970ULL, 0x7461636FULL, 0x0BD00BD0ULL, 0x47504653ULL,
        0x19830326ULL, 0x12345678ULL, 0x0ULL}) {
    INFO(magic);
    CHECK_FALSE(reclaim_fs_magic_is_local(magic));
  }
  for (const char* name : {"apfs", "hfs", "ufs", "zfs", "tmpfs"}) {
    CHECK(reclaim_fs_name_is_local(name));
  }
  for (const char* name : {"nfs", "smbfs", "afpfs", "webdav", "macfuse", "acfs",
                           "something", ""}) {
    CHECK_FALSE(reclaim_fs_name_is_local(name));
  }
}

TEST_CASE("The owner rule", "[reclaim][guard][unit]") {
  constexpr uint32_t kRoot = 0;
  constexpr uint32_t kUser = 1000;
  constexpr uint32_t kOther = 1001;
  // Its own files, whether or not the caller is root or the header valid.
  CHECK(reclaim_owner_allows({kUser}, kUser, kUser, false));
  CHECK(reclaim_owner_allows({kUser}, kUser, kRoot, false));
  CHECK(reclaim_owner_allows({kRoot}, kRoot, kRoot, false));
  // Root's leftovers: only by root, only a real volume.
  CHECK(reclaim_owner_allows({kUser}, kRoot, kRoot, true));
  CHECK_FALSE(reclaim_owner_allows({kUser}, kRoot, kRoot, false));
  CHECK_FALSE(reclaim_owner_allows({kUser}, kRoot, kUser, true));
  // Nobody else's.
  CHECK_FALSE(reclaim_owner_allows({kUser}, kOther, kUser, true));
  CHECK_FALSE(reclaim_owner_allows({kUser}, kOther, kRoot, true));
}

#ifndef _WIN32

namespace {

// Volume's two lock bytes (kInitLockByte, kLifetimeLockByte in volume.cpp).
constexpr off_t kInitByte = 0x7FFFFFFFFFFFFFFE;
constexpr off_t kLifetimeByte = 0x7FFFFFFFFFFFFFFD;

// A lock on one of them, held as another process would hold it: open file
// description locks conflict between descriptors.
class HeldLock {
 public:
  HeldLock(const std::string& path, off_t byte, short type)
      : _fd(::open(path.c_str(), O_RDWR | O_CLOEXEC)) {
    struct flock fl{};
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = byte;
    fl.l_len = 1;
    _held = _fd >= 0 && ::fcntl(_fd, F_OFD_SETLK, &fl) == 0;
  }
  HeldLock(const HeldLock&) = delete;
  HeldLock& operator=(const HeldLock&) = delete;
  ~HeldLock() { release(); }
  void release() {
    if (_fd >= 0) {
      ::close(_fd);
    }
    _fd = -1;
  }
  [[nodiscard]] bool held() const { return _held; }

 private:
  int _fd;
  bool _held = false;
};

struct SeamReset {
  SeamReset() = default;
  SeamReset(const SeamReset&) = delete;
  SeamReset& operator=(const SeamReset&) = delete;
  ~SeamReset() {
    Volume::s_reclaim_hook_for_test.store(nullptr);
    Volume::s_reclaim_fs_magic_for_test.store(0);
    Volume::s_shared_lock_failures_for_test.store(0);
    Volume::s_init_lock_failures_for_test.store(0);
    Volume::s_all_locks_errno_for_test.store(0);
    Volume::s_reclaim_dir_hook_for_test.store(nullptr);
  }
};

FileIdentity identity_of(const std::string& path) {
  struct stat st{};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  return {st.st_dev, st.st_ino};
}

// A volume configured as `base` that has the file at `path` open, without a
// cache and so without its locks.
ReclaimLiveVolume live_volume(const std::string& base,
                              const std::string& path) {
  ReclaimLiveVolume live;
  live.configured_path = base;
  live.file_path = path;
  live.identity = identity_of(path);
  return live;
}

std::string g_hook_dir;
std::atomic<int> g_hook_calls{0};
std::atomic<bool> g_locks_held{false};

// One superseded file next to a live cache, and what a pass does to it.
struct OneOldFile {
  TempCacheDir dir;
  std::string base = dir.path();
  std::string old_file = older_name(base);
  std::unique_ptr<Cache> cache = started_cache(base);

  size_t reclaim() const {
    return reclaim_cache_files(dir.dir().string(),
                               live_set({cache.get()}, true), ReclaimOptions{})
        .size();
  }
};

}  // namespace

TEST_CASE("Reclaim skips a filesystem not known to be local",
          "[reclaim][guard]") {
  const SeamReset reset;
  OneOldFile t;
  write_volume_file(t.old_file);
  Volume::s_reclaim_fs_magic_for_test.store(0x6969);  // NFS
  CHECK(t.reclaim() == 0);
  Volume::s_reclaim_fs_magic_for_test.store(0x65735546);  // FUSE
  CHECK(t.reclaim() == 0);
  Volume::s_reclaim_fs_magic_for_test.store(0x12345678);  // unknown
  CHECK(t.reclaim() == 0);
  CHECK(exists(t.old_file));
  Volume::s_reclaim_fs_magic_for_test.store(0xEF53);  // ext4
  CHECK(t.reclaim() == 1);
}

TEST_CASE("A file of the live set is kept by identity alone",
          "[reclaim][guard]") {
  // No process holds this file, so its locks do not protect it; and it is
  // reached under another name than the live set knows it by.
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  write_volume_file(file, VolumeHeader::kFormatVersionMajor);
  // Shows that this is the live set's directory, and lends the base name.
  const std::string in_use = live_name(base, kOtherSize);
  write_volume_file(in_use, VolumeHeader::kFormatVersionMajor);
  const ReclaimLiveVolume here = live_volume(base, in_use);
  ReclaimLiveVolume live;
  live.configured_path = base;
  live.file_path = dir.path("elsewhere.dat");
  live.identity = identity_of(file);
  CHECK(
      reclaim_directory(dir.dir().string(), {here, live}, true, with_orphans())
          .empty());
  CHECK(exists(file));
  live.identity.second += 1;
  CHECK(
      reclaim_directory(dir.dir().string(), {here, live}, true, with_orphans())
          .size() == 1);
  CHECK_FALSE(exists(file));
  CHECK(exists(in_use));
}

TEST_CASE("Nothing is removed from a directory that is not the live cache's",
          "[reclaim][guard]") {
  // The directory at the cache's path is not the one its volume is in.
  TempCacheDir dir;
  const fs::path used = dir.dir() / "cache";
  const fs::path moved = dir.dir() / "moved";
  REQUIRE(fs::create_directory(used));
  const std::string base = (used / "cyclone.dat").string();
  auto cache = started_cache(base);
  fs::rename(used, moved);
  REQUIRE(fs::create_directory(used));
  write_volume_file(older_name(base));
  const auto reclaim = [&](const fs::path& where) {
    ReclaimOptions options = with_orphans(0s);
    options.extra_base_stems = {"cyclone.dat"};
    return reclaim_cache_files(where.string(), live_set({cache.get()}, true),
                               options)
        .size();
  };
  CHECK(reclaim(used) == 0);
  SECTION("nor when it has a file of the volume's name") {
    write_volume_file(live_name(base), VolumeHeader::kFormatVersionMajor);
    CHECK(reclaim(used) == 0);
    CHECK(exists(live_name(base)));
  }
  CHECK(exists(older_name(base)));
  // With its own directory back, it works again.
  fs::rename(used, dir.dir() / "aside");
  fs::rename(moved, used);
  write_volume_file(older_name(base));
  CHECK(reclaim(used) == 1);
  CHECK(exists(live_name(base)));
}

TEST_CASE("The live cache's directory is known by its path as well",
          "[reclaim][guard]") {
  // The path names another directory when the pass opens it and the cache's
  // own again right after.  The cache is still expected there, so its volume
  // has to be found, whatever extra base names the caller gives.
  const SeamReset reset;
  TempCacheDir dir;
  static fs::path root;
  root = dir.dir();
  REQUIRE(fs::create_directory(root / "cache"));
  const std::string base = (root / "cache" / "cyclone.dat").string();
  auto cache = started_cache(base);
  fs::rename(root / "cache", root / "own");
  REQUIRE(fs::create_directory(root / "cache"));
  write_volume_file(older_name(base));
  Volume::s_reclaim_dir_hook_for_test.store(+[] {
    fs::rename(root / "cache", root / "other");
    fs::rename(root / "own", root / "cache");
  });
  ReclaimOptions options = with_orphans(0s);
  options.extra_base_stems = {"cyclone.dat"};
  // Written another way than the volume's path.
  const std::string where =
      GENERATE(std::string("cache"), std::string("cache/"),
               std::string("./cache/../cache"));
  CAPTURE(where);
  CHECK(reclaim_cache_files((root / where).string(),
                            live_set({cache.get()}, true), options)
            .empty());
  CHECK(Volume::s_reclaim_dir_hook_for_test.load() == nullptr);
  CHECK(exists(older_name((root / "other" / "cyclone.dat").string())));
  // A live cache elsewhere does not stand in the way of extra base names.
  CHECK(reclaim_cache_files((root / "other").string(),
                            live_set({cache.get()}, true), options)
            .size() == 1);
}

TEST_CASE("A volume whose file is gone from the directory lends no names",
          "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string one = dir.path("one.dat");
  const std::string two = dir.path("two.dat");
  auto first = started_cache(one);
  auto second = started_cache(two);
  REQUIRE(::unlink(live_name(two).c_str()) == 0);
  write_volume_file(older_name(one));
  write_volume_file(older_name(two));
  CHECK(reclaim_cache_files(dir.dir().string(),
                            live_set({first.get(), second.get()}, true),
                            ReclaimOptions{})
            .size() == 1);
  CHECK_FALSE(exists(older_name(one)));
  CHECK(exists(older_name(two)));
}

TEST_CASE("One pass checks a limited number of files, and passes add up",
          "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  auto cache = started_cache(base);
  // More files that stay than one pass checks, and a few that may go.
  constexpr size_t kStay = kMaxReclaimCandidates * 2;
  constexpr size_t kGo = 8;
  const auto name = [&](size_t i) {
    return format_name(base, VolumeHeader::kFormatVersionMajor + 1U +
                                 static_cast<uint32_t>(i));
  };
  for (size_t i = 0; i < kStay; ++i) {
    write_text_file(name(i), "x");
  }
  for (size_t i = 0; i < kGo; ++i) {
    write_volume_file(name(kStay + i));
  }
  const SeamReset reset;
  g_hook_calls = 0;
  Volume::s_reclaim_hook_for_test.store(+[](bool before_unlink, const char*) {
    if (!before_unlink) {
      g_hook_calls.fetch_add(1);
    }
  });
  size_t removed = 0;
  int passes = 0;
  // About one in two is checked per pass: 200 passes that all miss one of
  // the eight have a probability below 1e-30.
  for (; removed < kGo && passes < 200; ++passes) {
    const int before = g_hook_calls;
    removed +=
        reclaim_cache_files(dir.dir().string(), live_set({cache.get()}, true),
                            ReclaimOptions{})
            .size();
    CHECK(g_hook_calls - before == static_cast<int>(kMaxReclaimCandidates));
  }
  CHECK(removed == kGo);
}

TEST_CASE("A file that is being opened is kept (init lock)",
          "[reclaim][guard]") {
  OneOldFile t;
  write_volume_file(t.old_file);
  {
    // The window in which a peer has published the header and does not hold
    // the lifetime lock yet.
    const HeldLock opening(t.old_file, kInitByte, F_WRLCK);
    REQUIRE(opening.held());
    CHECK(t.reclaim() == 0);
  }
  CHECK(t.reclaim() == 1);
}

TEST_CASE("A file that is open is kept (lifetime lock)", "[reclaim][guard]") {
  OneOldFile t;
  write_volume_file(t.old_file);
  {
    const HeldLock open_volume(t.old_file, kLifetimeByte, F_RDLCK);
    REQUIRE(open_volume.held());
    CHECK(t.reclaim() == 0);
  }
  CHECK(t.reclaim() == 1);
}

TEST_CASE("A cache without its lifetime lock removes no orphans",
          "[reclaim][guard][orphan]") {
  const SeamReset reset;
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string orphan = live_name(base, kOtherSize);
  auto cache = make_cache(base);
  Volume::s_shared_lock_errno_for_test.store(ENOLCK);
  Volume::s_shared_lock_failures_for_test.store(1000);
  REQUIRE(cache->start().has_value());
  Volume::s_shared_lock_failures_for_test.store(0);
  REQUIRE(cache->stats().lock_degraded_opens == 1);
  cache->reset_stats();  // the rule is about the open volume, not the counter
  write_volume_file(orphan, VolumeHeader::kFormatVersionMajor);
  write_volume_file(older_name(base));
  const auto reclaim = [&] {
    return reclaim_cache_files(dir.dir().string(),
                               live_set({cache.get()}, true), with_orphans(0s))
        .size();
  };
  CHECK(reclaim() == 1);
  CHECK_FALSE(exists(older_name(base)));
  CHECK(exists(orphan));
  cache->stop();
  REQUIRE(cache->start().has_value());  // with its lock again
  CHECK(reclaim() == 1);
  CHECK_FALSE(exists(orphan));
}

TEST_CASE("Links and special files are kept", "[reclaim][guard]") {
  OneOldFile t;
  const std::string target = t.dir.path("precious");
  write_volume_file(target);
  SECTION("symbolic link") {
    REQUIRE(::symlink(target.c_str(), t.old_file.c_str()) == 0);
  }
  SECTION("hard link") {
    REQUIRE(::link(target.c_str(), t.old_file.c_str()) == 0);
  }
  SECTION("fifo") { REQUIRE(::mkfifo(t.old_file.c_str(), 0600) == 0); }
  SECTION("directory") { REQUIRE(::mkdir(t.old_file.c_str(), 0700) == 0); }
  // Kept without so much as a lock: called once a file is open and locked.
  const SeamReset reset;
  g_hook_calls = 0;
  Volume::s_reclaim_hook_for_test.store(
      +[](bool, const char*) { g_hook_calls.fetch_add(1); });
  CHECK(t.reclaim() == 0);
  CHECK(g_hook_calls == 0);
  CHECK(exists(t.old_file));
  CHECK(exists(target));
}

TEST_CASE("A file of another user than the volume's owner is kept",
          "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string old_file = older_name(base);
  write_volume_file(old_file);
  struct stat st{};
  REQUIRE(::stat(old_file.c_str(), &st) == 0);
  write_volume_file(live_name(base), VolumeHeader::kFormatVersionMajor);
  ReclaimLiveVolume live = live_volume(base, live_name(base));
  live.owner_uid = st.st_uid + 1;
  if (::geteuid() != 0) {
    const SeamReset reset;
    g_hook_calls = 0;  // called once a file is open and locked
    Volume::s_reclaim_hook_for_test.store(
        +[](bool, const char*) { g_hook_calls.fetch_add(1); });
    CHECK(reclaim_directory(dir.dir().string(), {live}, true, ReclaimOptions{})
              .empty());
    CHECK(g_hook_calls == 0);
    CHECK(exists(old_file));
  }
  live.owner_uid = st.st_uid;
  CHECK(reclaim_directory(dir.dir().string(), {live}, true, ReclaimOptions{})
            .size() == 1);
}

TEST_CASE("A root process removes root's leftovers of a worker's cache",
          "[reclaim][guard][root]") {
  if (::geteuid() != 0) {
    SKIP("needs root");
  }
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string root_volume = older_name(base);
  const std::string root_empty = base;  // no header: not known to be ours
  const std::string worker_empty = base + ".small";
  const std::string stranger =
      format_name(base, VolumeHeader::kFormatVersionMajor + 1U);
  write_volume_file(root_volume);
  write_text_file(root_empty, "");
  write_text_file(worker_empty, "");
  write_volume_file(stranger);
  REQUIRE(::chown(worker_empty.c_str(), 1, 1) == 0);
  REQUIRE(::chown(stranger.c_str(), 2, 2) == 0);

  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_reclaim_policy(ReclaimPolicy::kSuperseded);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  VolumeConfig volume;
  volume.path = base;
  volume.size = kLiveSize;
  volume.owner = VolumeConfig::Owner{1, 1};
  REQUIRE((*cache)->add_volume(volume).has_value());
  REQUIRE((*cache)->start().has_value());
  CHECK_FALSE(exists(root_volume));
  CHECK_FALSE(exists(worker_empty));
  CHECK(exists(root_empty));
  CHECK(exists(stranger));
}

TEST_CASE("A worker keeps root's files", "[reclaim][guard][root]") {
  if (::geteuid() != 0) {
    SKIP("needs root");
  }
  TempCacheDir dir;
  const std::string old_file = older_name(dir.path());
  write_volume_file(old_file);
  // Writable by all: only the owner check is in the way.
  REQUIRE(::chmod(old_file.c_str(), 0666) == 0);
  REQUIRE(::chmod(dir.dir().c_str(), 0777) == 0);
  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    if (::setuid(1) != 0) {
      ::_exit(2);
    }
    ReclaimOptions options;
    options.extra_base_stems = {"cyclone.dat"};
    const auto removed =
        reclaim_cache_files(dir.dir().string(), LiveSet{}, options);
    ::_exit(removed.empty() ? 0 : 1);
  }
  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
  CHECK(exists(old_file));
}

TEST_CASE("A file put at the name after the lock is not removed",
          "[reclaim][guard]") {
  const SeamReset reset;
  OneOldFile t;
  write_volume_file(t.old_file);
  g_hook_dir = t.dir.dir().string();
  g_hook_calls = 0;
  write_volume_file(t.dir.path("replacement"));
  // Move the locked file aside rather than over it, so that its link count
  // stays 1 and only the name tells the two apart.
  Volume::s_reclaim_hook_for_test.store(
      +[](bool before_unlink, const char* name) {
        if (!before_unlink) {
          g_hook_calls.fetch_add(1);
          const fs::path in = g_hook_dir;
          std::error_code ec;
          fs::rename(in / name, in / "aside", ec);
          fs::rename(in / "replacement", in / name, ec);
        }
      });
  CHECK(t.reclaim() == 0);
  CHECK(g_hook_calls == 1);
  CHECK_FALSE(exists(t.dir.path("replacement")));
  CHECK(exists(t.dir.path("aside")));
  CHECK(exists(t.old_file));
}

TEST_CASE("The target of a planted link is never opened or locked",
          "[reclaim][guard]") {
  // The link would be kept in any case, by the checks after the locks.  But a
  // volume elsewhere must not be locked even for a moment: its next opener
  // would meet the lock.
  const SeamReset reset;
  OneOldFile t;
  TempCacheDir elsewhere;
  const std::string target = elsewhere.path("volume.dat");
  write_volume_file(target);
  g_hook_calls = 0;
  // Called once a candidate is open and both its locks are held.
  Volume::s_reclaim_hook_for_test.store(+[](bool before_unlink, const char*) {
    if (!before_unlink) {
      g_hook_calls.fetch_add(1);
    }
  });
  REQUIRE(::symlink(target.c_str(), t.old_file.c_str()) == 0);
  CHECK(t.reclaim() == 0);
  CHECK(g_hook_calls == 0);
  CHECK(exists(target));
  // The same volume file under that name, not through a link, does get there.
  REQUIRE(::unlink(t.old_file.c_str()) == 0);
  REQUIRE(::rename(target.c_str(), t.old_file.c_str()) == 0);
  CHECK(t.reclaim() == 1);
  CHECK(g_hook_calls == 1);
}

TEST_CASE("Both locks are held at the unlink", "[reclaim][guard]") {
  const SeamReset reset;
  OneOldFile t;
  write_volume_file(t.old_file);
  g_hook_dir = t.dir.dir().string();
  g_locks_held = false;
  Volume::s_reclaim_hook_for_test.store(
      +[](bool before_unlink, const char* name) {
        if (before_unlink) {
          const std::string path = (fs::path(g_hook_dir) / name).string();
          const HeldLock init(path, kInitByte, F_WRLCK);
          const HeldLock lifetime(path, kLifetimeByte, F_RDLCK);
          g_locks_held = !init.held() && !lifetime.held();
        }
      });
  CHECK(t.reclaim() == 1);
  CHECK(g_locks_held);
}

TEST_CASE("Skipping a file leaves no lock behind", "[reclaim][guard]") {
  OneOldFile t;
  write_text_file(t.old_file, "not a volume");
  CHECK(t.reclaim() == 0);
  const HeldLock init(t.old_file, kInitByte, F_WRLCK);
  const HeldLock lifetime(t.old_file, kLifetimeByte, F_WRLCK);
  CHECK(init.held());
  CHECK(lifetime.held());
}

// --- Open retries ----------------------------------------------------------

namespace {
int opens_so_far() { return Volume::s_opens_at_init_lock_for_test.load(); }

bool wait_for_opens(int count) {
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (opens_so_far() < count) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}
}  // namespace

TEST_CASE("start() retries while another process probes the file",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  started_cache(base)->stop();
  HeldLock probe(live_name(base), kLifetimeByte, F_WRLCK);
  REQUIRE(probe.held());
  const int before = opens_so_far();

  SECTION("and succeeds once it is done") {
    auto cache = make_cache(base);
    std::atomic<bool> ok{false};
    std::thread starter([&] { ok = cache->start().has_value(); });
    const bool retried = wait_for_opens(before + 2);
    probe.release();
    starter.join();
    CHECK(retried);
    CHECK(ok);
    CHECK(cache->stats().lock_degraded_opens == 0);
  }
  SECTION("and gives up after five retries") {
    auto cache = make_cache(base);
    const auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::IoError);
    CHECK(opens_so_far() - before == 6);
  }
}

TEST_CASE("start() retries when the file is removed during its open",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  started_cache(base)->stop();
  // The place of a reclaimer: it holds the init lock, start() waits for it
  // with the file open, and the file goes.
  auto lock = std::make_unique<HeldLock>(file, kInitByte, F_WRLCK);
  REQUIRE(lock->held());
  const int before = opens_so_far();

  const auto start_and_unlink = [&](Cache& cache) {
    std::expected<void, CacheError> started;
    std::thread starter([&] { started = cache.start(); });
    const bool waiting = wait_for_opens(before + 1);
    const bool unlinked = ::unlink(file.c_str()) == 0;
    lock.reset();
    starter.join();
    CHECK(waiting);
    CHECK(unlinked);
    CHECK(opens_so_far() - before >= 1);
    return started;
  };

  SECTION("a sized open creates it again") {
    auto cache = make_cache(base);
    CHECK(start_and_unlink(*cache).has_value());
    CHECK(opens_so_far() - before == 2);
    CHECK(exists(file));
  }
  SECTION("an unsized open still does not create it") {
    auto cache = make_cache(base, ReclaimPolicy::kOff, /*size=*/0);
    const auto started = start_and_unlink(*cache);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::InvalidArgument);
    CHECK_FALSE(exists(file));
  }
}

namespace {

// Calls `step` with 0, 1, 2, ... in every open, when it has the file open and
// does not hold the init lock yet: the place where a remover gets in.
class DuringEachOpen {
 public:
  explicit DuringEachOpen(std::function<void(int)> step) {
    s_step = std::move(step);
    s_count = 0;
    Volume::s_before_init_lock_hook_for_test.store(&call);
  }
  ~DuringEachOpen() { Volume::s_before_init_lock_hook_for_test.store(nullptr); }
  DuringEachOpen(const DuringEachOpen&) = delete;
  DuringEachOpen& operator=(const DuringEachOpen&) = delete;

 private:
  static void call() {
    Volume::s_before_init_lock_hook_for_test.store(&call);  // it runs once
    s_step(s_count++);
  }
  static inline std::function<void(int)> s_step;
  static inline int s_count = 0;
};

// The lowest free descriptor: higher afterwards when one was left open.
int next_descriptor() {
  const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ::close(fd);
  return fd;
}

}  // namespace

TEST_CASE("start() outlasts a file that is removed again and again",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  started_cache(base)->stop();
  auto cache = make_cache(base);
  int not_removed = 0;
  const auto remove = [&](const std::string& path) {
    not_removed += ::unlink(path.c_str()) == 0 ? 0 : 1;
  };
  const int before = opens_so_far();
  const int descriptor = next_descriptor();

  SECTION("more often than there are retries") {
    const DuringEachOpen hook([&](int i) {
      if (i < 20) {
        remove(file);
      }
    });
    CHECK(cache->start().has_value());
    CHECK(opens_so_far() - before == 21);
    CHECK(exists(file));
  }
  SECTION("but not without end") {
    const DuringEachOpen hook([&](int) { remove(file); });
    const auto began = std::chrono::steady_clock::now();
    const auto started = cache->start();
    CHECK(std::chrono::steady_clock::now() - began < 25s);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::IoError);
    CHECK(opens_so_far() - before == 1 + 100 + 5);
    CHECK(next_descriptor() == descriptor);
    CHECK_FALSE(exists(file));
  }
  SECTION("nor past the time limit of the start") {
    cache = make_cache(base, ReclaimPolicy::kOff, kLiveSize, 1ms);
    const DuringEachOpen hook([&](int i) {
      if (i == 0) {
        std::this_thread::sleep_for(5ms);
      }
      remove(file);
    });
    const auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::IoError);
    CHECK(opens_so_far() - before == 6);
  }
  SECTION("with one maximum for all volumes of a start") {
    const std::string second = dir.path("second.dat");
    REQUIRE(cache->add_volume(second, kLiveSize).has_value());
    const DuringEachOpen hook([&](int i) {
      if (i != 60) {  // the open of the first volume that succeeds
        remove(i < 60 ? file : live_name(second));
      }
    });
    REQUIRE_FALSE(cache->start().has_value());
    CHECK(opens_so_far() - before == 61 + 1 + 40 + 5);
    CHECK(next_descriptor() == descriptor);
  }
  CHECK(not_removed == 0);
}

TEST_CASE("start() pauses and counts when the file still has a name",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  started_cache(base)->stop();
  auto cache = make_cache(base);
  const std::string moved = dir.path("moved");
  int not_moved = 0;
  const int before = opens_so_far();
  const DuringEachOpen hook([&](int) {
    not_moved += ::rename(file.c_str(), moved.c_str()) == 0 ? 0 : 1;
  });
  const auto began = std::chrono::steady_clock::now();
  const auto started = cache->start();
  CHECK(std::chrono::steady_clock::now() - began >= 100ms);
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::IoError);
  CHECK(opens_so_far() - before == 6);
  CHECK(not_moved == 0);
}

TEST_CASE("start() never retries a reset refused for a live peer",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  write_volume_file(file);  // another format under the current name
  const HeldLock peer(file, kLifetimeByte, F_RDLCK);
  REQUIRE(peer.held());
  auto cache = make_cache(base);
  const int before = opens_so_far();
  const auto started = cache->start();
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::ResetRefusedLivePeer);
  CHECK(opens_so_far() - before == 1);
}

TEST_CASE("start() waits a limited time for another opener",
          "[reclaim][retry]") {
  TempCacheDir dir;
  started_cache(dir.path())->stop();
  const auto with_limit = [&](std::chrono::milliseconds limit) {
    return make_cache(dir.path(), ReclaimPolicy::kOff, kLiveSize, limit);
  };
  const int before = opens_so_far();

  SECTION("a lasting one fails the start, once, without going ahead") {
    auto cache = with_limit(150ms);
    const HeldLock opening(live_name(dir.path()), kInitByte, F_WRLCK);
    REQUIRE(opening.held());
    const auto began = std::chrono::steady_clock::now();
    const auto refused = cache->start();
    CHECK(std::chrono::steady_clock::now() - began >= 150ms);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == CacheError::Timeout);
    CHECK(opens_so_far() - before == 1);  // not one of the retried failures
  }
  SECTION("after a refused start, the next one succeeds") {
    auto cache = with_limit(20ms);
    {
      const HeldLock opening(live_name(dir.path()), kInitByte, F_WRLCK);
      REQUIRE(opening.held());
      REQUIRE_FALSE(cache->start().has_value());
    }
    CHECK(cache->start().has_value());
  }
  SECTION("a passing one is waited for") {
    // Without a limit, and with one the clock cannot add up.
    auto cache = with_limit(GENERATE(0ms, std::chrono::milliseconds::max()));
    std::atomic<bool> ok{false};
    std::thread starter;
    {
      const HeldLock opening(live_name(dir.path()), kInitByte, F_WRLCK);
      REQUIRE(opening.held());
      starter = std::thread([&] { ok = cache->start().has_value(); });
      std::this_thread::sleep_for(50ms);
      CHECK_FALSE(ok);
    }
    starter.join();
    CHECK(ok);
    CHECK(opens_so_far() - before == 1);
  }
  SECTION("the retries share the limit") {
    // Every attempt waits 100 ms and then fails for a reason that is retried.
    auto cache = with_limit(250ms);
    const std::string file = live_name(dir.path());
    const HeldLock probing(file, kLifetimeByte, F_WRLCK);
    REQUIRE(probing.held());
    std::atomic<bool> done{false};
    std::atomic<bool> holding{false};
    std::thread openers([&] {
      while (!done) {
        {
          const HeldLock opening(file, kInitByte, F_WRLCK);
          if (opening.held()) {
            holding = true;
            std::this_thread::sleep_for(100ms);
          }
        }
        std::this_thread::sleep_for(10ms);  // lets the attempt through
      }
    });
    while (!holding) {
      std::this_thread::sleep_for(1ms);
    }
    const auto refused = cache->start();
    done = true;
    openers.join();
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error() == CacheError::Timeout);
    CHECK(opens_so_far() - before < 6);
  }
}

TEST_CASE("All volumes of a start share one limit", "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string first = dir.path("first.dat");
  const std::string second = dir.path("second.dat");
  started_cache(first)->stop();
  started_cache(second)->stop();
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_open_wait_limit(2000ms);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(first, kLiveSize).has_value());
  REQUIRE((*cache)->add_volume(second, kLiveSize).has_value());

  // The first volume takes most of the limit, the second one all of it.
  HeldLock passing(live_name(first), kInitByte, F_WRLCK);
  const HeldLock lasting(live_name(second), kInitByte, F_WRLCK);
  REQUIRE(passing.held());
  REQUIRE(lasting.held());
  std::expected<void, CacheError> started;
  const auto began = std::chrono::steady_clock::now();
  std::thread starter([&] { started = (*cache)->start(); });
  std::this_thread::sleep_for(1500ms);
  passing.release();
  starter.join();
  const auto took = std::chrono::steady_clock::now() - began;
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::Timeout);
  CHECK(took >= 2000ms);
  CHECK(took < 3400ms);  // with a limit for each it is at least 3500 ms
}

TEST_CASE("The automatic limit follows what initialization writes",
          "[reclaim][retry][unit]") {
  using std::chrono::milliseconds;
  CHECK(Volume::automatic_open_wait(0) == 30s);
  CHECK(Volume::automatic_open_wait(25'000'000) == 31s);
  CHECK(Volume::automatic_open_wait(uint64_t{25'000'000} * 269) == 299s);
  // Never more than five minutes, whatever the sizes say.
  CHECK(Volume::automatic_open_wait(uint64_t{25'000'000} * 271) == 300s);
  CHECK(Volume::automatic_open_wait(std::numeric_limits<uint64_t>::max()) ==
        300s);

  constexpr size_t kGiB = size_t{1024} * kMB;
  MultiProcessConfig shared;
  shared.set_enabled(true).set_process_index(0).set_total_processes(1);
  TempCacheDir dir;
  const auto bytes = [&](const std::string& path, size_t size,
                         size_t stripe_size) {
    VolumeConfig config;
    config.path = path;
    config.size = size;
    config.stripe_size = stripe_size;
    return Volume(config, shared).initialization_bytes();
  };
  const std::string path = dir.path("volume.dat");
  // 16 and 80 stripes with the smallest directory (16,384 buckets).
  const uint64_t smallest = MmapDirectory::required_size(16384);
  CHECK(bytes(path, kGiB, 0) == 16 * smallest);
  CHECK(bytes(path, 10 * kGiB + kMB, 128 * kMB) == 80 * smallest);

  // Without a size: from the header of the volume there, if it matches.
  CHECK(bytes(path, 0, 0) == 0);
  write_text_file(path, std::string(4096, 'x'));
  CHECK(bytes(path, 0, 0) == 0);
  REQUIRE(::unlink(path.c_str()) == 0);
  {
    VolumeConfig config;
    config.path = path;
    config.size = 2100 * kMB;
    config.stripe_size = 128 * kMB;
    REQUIRE(Volume(config, shared).open().has_value());
  }
  CHECK(bytes(path, 0, 128 * kMB) == 16 * smallest);
  CHECK(bytes(path, 0, 0) == 0);  // refused by the open: another layout
  fs::resize_file(path, 64 * kMB);
  CHECK(bytes(path, 0, 128 * kMB) == 0);  // shorter than its header says
}

TEST_CASE("start() on a lifetime lock call that fails", "[reclaim][retry]") {
  const SeamReset reset;
  TempCacheDir dir;
  auto cache = make_cache(dir.path());
  const int before = opens_so_far();
  const auto fail = [](int error, int times) {
    Volume::s_shared_lock_errno_for_test.store(error);
    Volume::s_shared_lock_failures_for_test.store(times);
  };

  SECTION("a passing ENOLCK is retried, never opened without the lock") {
    fail(ENOLCK, 5);
    REQUIRE(cache->start().has_value());
    CHECK(opens_so_far() - before == 6);
    CHECK(cache->stats().lock_degraded_opens == 0);
    const HeldLock probe(live_name(dir.path()), kLifetimeByte, F_WRLCK);
    CHECK_FALSE(probe.held());  // the cache holds its shared lock
  }
  SECTION("a lasting one opens without the lock on the last attempt") {
    const int error = GENERATE_COPY(ENOLCK, EPERM, ENOSYS);
    fail(error, 1000);
    REQUIRE(cache->start().has_value());
    CHECK(opens_so_far() - before == 6);
    CHECK(cache->stats().lock_degraded_opens == 1);
    CHECK(cache->stats().volumes_with_degraded_reset_gate == 1);
    auto writer = cache->write_sync(CacheKey("k"), 1);
    CHECK(writer.has_value());
  }
  SECTION("an open without the lock drops its exclusive probe") {
    // A multi-process open first probes for peers with an exclusive lock.
    // Kept, it would make every later opener fail.
    CacheConfig config;
    config.set_ram_cache_size(0);
    config.set_multi_process(0, 1);
    auto shared = Cache::create(config);
    REQUIRE(shared.has_value());
    REQUIRE((*shared)->add_volume(dir.path("mp.dat"), kLiveSize).has_value());
    fail(ENOLCK, 1000);
    REQUIRE((*shared)->start().has_value());
    REQUIRE((*shared)->stats().lock_degraded_opens == 1);
    const HeldLock peer((*shared)->volume_files().at(0).file_path,
                        kLifetimeByte, F_RDLCK);
    CHECK(peer.held());
  }
  SECTION("proof that there are no locks opens at once, uncounted") {
    fail(ENOTSUP, 1);
    REQUIRE(cache->start().has_value());
    CHECK(opens_so_far() - before == 1);
    CHECK(cache->stats().lock_degraded_opens == 0);
    CHECK(cache->stats().volumes_with_degraded_reset_gate == 1);
  }
}

TEST_CASE("An unclear error on the init lock is not an open without it",
          "[reclaim][lock]") {
  const SeamReset reset;
  TempCacheDir dir("initlock");
  auto cache = make_cache(dir.path());
  const auto fail = [](int error, int times) {
    Volume::s_init_lock_errno_for_test.store(error);
    Volume::s_init_lock_failures_for_test.store(times);
  };

  SECTION("a passing ENOLCK does not get past the opener that holds it") {
    // The opener has to wait for the holder, not to take another kind of lock.
    {
      std::ofstream(utf8_to_path(live_name(dir.path()))) << "";
    }
    HeldLock opener(live_name(dir.path()), kInitByte, F_WRLCK);
    REQUIRE(opener.held());
    VolumeConfig config;
    config.path = live_name(dir.path());
    config.size = kLiveSize;
    Volume volume(config);
    volume.set_open_wait(std::chrono::steady_clock::now(),
                         std::chrono::milliseconds(0));
    fail(ENOLCK, 1);
    CHECK_FALSE(volume.open().has_value());
    CHECK(volume.last_open_retry() == Volume::OpenRetry::kAmbiguousLock);
    CHECK(fs::file_size(utf8_to_path(live_name(dir.path()))) == 0);
    opener.release();
    CHECK(volume.open().has_value());
  }
  SECTION("a passing ENOLCK is retried") {
    fail(ENOLCK, 5);
    REQUIRE(cache->start().has_value());
    CHECK(cache->stats().lock_degraded_opens == 0);
  }
  SECTION("a lasting one takes the other lock on the last attempt") {
    fail(GENERATE_COPY(ENOLCK, EPERM, ENOSYS), 1000);
#ifdef __APPLE__
    // Only the init lock fails here, and on macOS flock() excludes the lifetime
    // lock, even on the same descriptor.  So the start fails while it lasts.
    CHECK_FALSE(cache->start().has_value());
    fail(0, 0);
    CHECK(cache->start().has_value());
#else
    REQUIRE(cache->start().has_value());
    CHECK(cache->stats().lock_degraded_opens == 1);
#endif
  }
  SECTION("proof that there are no such locks opens at once, uncounted") {
    fail(ENOTSUP, 1);
    REQUIRE(cache->start().has_value());
    CHECK(cache->stats().lock_degraded_opens == 0);
  }
}

TEST_CASE("A volume can be created where every lock call fails unclearly",
          "[reclaim][lock]") {
  const SeamReset reset;
  TempCacheDir dir("nolocks");
  const std::string file = live_name(dir.path());
  const auto size = [&] { return fs::file_size(utf8_to_path(file)); };
  const auto leave = [&](const std::string& content) {
    std::ofstream(utf8_to_path(file), std::ios::binary) << content;
  };
  const int error = GENERATE(ENOLCK, EPERM, ENOSYS);
  CAPTURE(error);

  SECTION("a new one, and again on the next start") {
    Volume::s_all_locks_errno_for_test.store(error);
    {
      auto cache = make_cache(dir.path());
      REQUIRE(cache->start().has_value());
      CHECK(cache->stats().lock_degraded_opens == 1);
      CHECK(cache->write_sync(CacheKey("k"), 1).has_value());
    }
    auto again = make_cache(dir.path());
    REQUIRE(again->start().has_value());
    CHECK(again->stats().lock_degraded_opens == 1);
    CHECK(again->stats().resets_under_degraded_gate == 0);
  }
  SECTION("not over an empty file that somebody else left behind") {
    leave("");
    const FileIdentity identity = identity_of(file);
    const auto modified = fs::last_write_time(utf8_to_path(file));
    Volume::s_all_locks_errno_for_test.store(error);
    auto cache = make_cache(dir.path());
    const auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::ResetRefusedLivePeer);
    CHECK(size() == 0);
    CHECK(identity_of(file) == identity);
    const bool untouched = fs::last_write_time(utf8_to_path(file)) == modified;
    CHECK(untouched);
  }
  SECTION("not over a process that holds the file") {
    leave("");
    const HeldLock peer(file, kLifetimeByte, F_RDLCK);
    REQUIRE(peer.held());
    Volume::s_init_lock_errno_for_test.store(error);
    Volume::s_init_lock_failures_for_test.store(1000);
    auto cache = make_cache(dir.path());
    const auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::ResetRefusedLivePeer);
    CHECK(size() == 0);
  }
  SECTION("not over a file with content") {
    leave("x");
    Volume::s_all_locks_errno_for_test.store(error);
    auto cache = make_cache(dir.path());
    const auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::ResetRefusedLivePeer);
    CHECK(size() == 1);
  }
  SECTION("not over another empty file than the one it created") {
    Volume::s_all_locks_errno_for_test.store(error);
    VolumeConfig config;
    config.path = file;
    config.size = kLiveSize;
    Volume volume(config);
    REQUIRE_FALSE(volume.open().has_value());
    REQUIRE(volume.last_open_retry() == Volume::OpenRetry::kAmbiguousLock);
    // Renamed, not removed: its inode number stays taken.
    fs::rename(utf8_to_path(file), utf8_to_path(file + ".old"));
    leave("");
    volume.set_unlocked_open_on_ambiguous_lock(true);
    const auto opened = volume.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == CacheError::ResetRefusedLivePeer);
    CHECK(size() == 0);
  }
  SECTION("not because of a file created before a successful open") {
    VolumeConfig config;
    config.path = file;
    config.size = kLiveSize;
    Volume volume(config);
    Volume::s_all_locks_errno_for_test.store(error);
    REQUIRE_FALSE(volume.open().has_value());
    REQUIRE(volume.last_open_retry() == Volume::OpenRetry::kAmbiguousLock);
    Volume::s_all_locks_errno_for_test.store(0);
    REQUIRE(volume.open().has_value());
    volume.close();
    // The same inode, empty again: what a reused inode number looks like.
    fs::resize_file(utf8_to_path(file), 0);
    Volume::s_all_locks_errno_for_test.store(error);
    volume.set_unlocked_open_on_ambiguous_lock(true);
    const auto opened = volume.open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == CacheError::ResetRefusedLivePeer);
    CHECK(size() == 0);
  }
}

TEST_CASE("Another empty file with the same inode number is refused",
          "[reclaim][lock]") {
  const SeamReset reset;
  TempCacheDir dir("reusedinode");
  const std::string file = live_name(dir.path());
  const auto changed = [&] {
    struct stat st{};
    REQUIRE(::stat(file.c_str(), &st) == 0);
#ifdef __APPLE__
    const struct timespec& time = st.st_ctimespec;
#else
    const struct timespec& time = st.st_ctim;
#endif
    return std::pair<int64_t, int64_t>(time.tv_sec, time.tv_nsec);
  };
  // Attempts between the new file and the last one.
  const int attempts = GENERATE(0, 1);
  CAPTURE(attempts);

  Volume::s_all_locks_errno_for_test.store(ENOLCK);
  VolumeConfig config;
  config.path = file;
  config.size = kLiveSize;
  Volume volume(config);
  REQUIRE_FALSE(volume.open().has_value());
  REQUIRE(volume.last_open_retry() == Volume::OpenRetry::kAmbiguousLock);
  const FileIdentity identity = identity_of(file);
  const auto created = changed();

  bool reused = false;
  for (int i = 0; i < 50 && !reused; ++i) {
    // At once, before another process can get the number.
    fs::remove(utf8_to_path(file));
    {
      std::ofstream(utf8_to_path(file)) << "";
    }
    if (identity_of(file) == identity) {
      // Longer than a tick of the clock that file times come from.
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      REQUIRE(::chmod(file.c_str(), 0600) == 0);
      reused = changed() != created;
    }
  }
  if (!reused) {
    SKIP("no new file got the same inode number and another change time");
  }
  const auto recreated = changed();

  for (int i = 0; i < attempts; ++i) {
    REQUIRE_FALSE(volume.open().has_value());
    REQUIRE(volume.last_open_retry() == Volume::OpenRetry::kAmbiguousLock);
  }
  volume.set_unlocked_open_on_ambiguous_lock(true);
  const auto opened = volume.open();
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error() == CacheError::ResetRefusedLivePeer);
  CHECK(fs::file_size(utf8_to_path(file)) == 0);
  CHECK(identity_of(file) == identity);
  const bool untouched = changed() == recreated;
  CHECK(untouched);
}

// --- Several processes -----------------------------------------------------

namespace {

// Runs `body` in `count` forked children and returns the sum of what they
// report; every child must report.
template <typename Body>
uint64_t sum_over_processes(int count, Body body) {
  int fds[2];
  REQUIRE(::pipe(fds) == 0);
  std::vector<pid_t> children;
  for (int i = 0; i < count; ++i) {
    const pid_t pid = ::fork();
    if (pid == 0) {
      const uint64_t value = body(i);
      const bool sent =
          ::write(fds[1], &value, sizeof(value)) == ssize_t{sizeof(value)};
      ::_exit(sent ? 0 : 1);
    }
    REQUIRE(pid > 0);
    children.push_back(pid);
  }
  ::close(fds[1]);
  for (const pid_t pid : children) {
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK((WIFEXITED(status) && WEXITSTATUS(status) == 0));
  }
  uint64_t sum = 0;
  uint64_t value = 0;
  int reports = 0;
  while (::read(fds[0], &value, sizeof(value)) == ssize_t{sizeof(value)}) {
    REQUIRE(value != UINT64_MAX);  // a start() failed
    sum += value;
    ++reports;
  }
  ::close(fds[0]);
  CHECK(reports == count);
  return sum;
}

// start() without Catch2, for a child.
std::unique_ptr<Cache> child_cache(const std::string& path, size_t size,
                                   ReclaimPolicy policy) {
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_reclaim_policy(policy);
  auto cache = Cache::create(config);
  if (!cache || !(*cache)->add_volume(path, size) || !(*cache)->start()) {
    return nullptr;
  }
  return std::move(*cache);
}

}  // namespace

TEST_CASE("Processes starting together remove each old file once",
          "[reclaim][race]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  constexpr unsigned kOldFiles = 24;
  for (unsigned i = 0; i < kOldFiles; ++i) {
    write_volume_file(
        format_name(base, VolumeHeader::kFormatVersionMajor + 1 + i));
  }
  write_volume_file(base);
  const uint64_t bytes = sum_over_processes(8, [&](int) -> uint64_t {
    auto cache = child_cache(base, kLiveSize, ReclaimPolicy::kSuperseded);
    return cache ? cache->stats().reclaimed_bytes : UINT64_MAX;
  });
  CHECK(bytes == (kOldFiles + 1) * kFileBytes);
  size_t left = 0;
  for ([[maybe_unused]] const auto& entry : fs::directory_iterator(dir.dir())) {
    ++left;
  }
  CHECK(left == 1);
}

TEST_CASE("start() survives another process removing its unheld file",
          "[reclaim][race]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  // That a start really retries is pinned by the [retry] cases; here the
  // timing decides, and a run may pass without one.
  //
  // Even children open and close a cache whose file the odd ones, which do
  // not know about it, remove as an orphan whenever they find it unheld.
  // Neither side runs a fixed number of rounds against the other's speed: the
  // removers go on until both openers are done, and the openers until a file
  // was removed while they ran.
  struct Shared {
    std::atomic<uint64_t> removed{0};
    std::atomic<int> openers_done{0};
  };
  void* const memory = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  REQUIRE(memory != MAP_FAILED);
  auto* const shared = new (memory) Shared;
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  const auto in_time = [&] {
    return std::chrono::steady_clock::now() < deadline;
  };
  // What the openers saw removed before they stopped.
  const uint64_t removed = sum_over_processes(4, [&](int i) -> uint64_t {
    if (i % 2 == 0) {
      uint64_t seen = 0;
      for (int round = 0; (round < 60 || seen == 0) && in_time(); ++round) {
        {
          auto cache = child_cache(base, kLiveSize, ReclaimPolicy::kOff);
          if (!cache || !exists(live_name(base))) {
            seen = UINT64_MAX;
            break;
          }
        }
        std::this_thread::sleep_for(200us);  // unheld, unless by the other
        seen = shared->removed.load();
      }
      shared->openers_done.fetch_add(1);
      return seen;
    }
    ReclaimOptions options = with_orphans(0s);
    options.extra_base_stems = {"cyclone.dat"};
    while (shared->openers_done.load() < 2 && in_time()) {
      shared->removed.fetch_add(
          reclaim_cache_files(dir.dir().string(), LiveSet{}, options).size());
      std::this_thread::sleep_for(100us);
    }
    return 0;
  });
  ::munmap(memory, sizeof(Shared));
  CHECK(removed > 0);
}

#else  // _WIN32

namespace {

FileIdentity identity_of(const std::string& path) {
  HANDLE file =
      create_file_utf8(path, FILE_READ_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  REQUIRE(file != INVALID_HANDLE_VALUE);
  BY_HANDLE_FILE_INFORMATION info{};
  const BOOL known = GetFileInformationByHandle(file, &info);
  CloseHandle(file);
  REQUIRE(known != 0);
  return {info.dwVolumeSerialNumber,
          (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow};
}

HANDLE open_alone(const std::string& path) {
  return create_file_utf8(path, GENERIC_READ, /*share=*/0, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL);
}

}  // namespace

TEST_CASE("Windows: start() retries past a reclaimer's exclusive handle",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  started_cache(base)->stop();
  HANDLE alone = open_alone(live_name(base));
  REQUIRE(alone != INVALID_HANDLE_VALUE);
  auto cache = make_cache(base);
  // Held throughout: fails, after the retries.
  const auto began = std::chrono::steady_clock::now();
  CHECK_FALSE(cache->start().has_value());
  CHECK(std::chrono::steady_clock::now() - began >= 90ms);
  std::atomic<bool> ok{false};
  std::thread starter([&] { ok = cache->start().has_value(); });
  std::this_thread::sleep_for(30ms);
  CloseHandle(alone);
  starter.join();
  CHECK(ok);
}

TEST_CASE("Windows: start() retries past a file that is being deleted",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  started_cache(base)->stop();
  HANDLE last =
      create_file_utf8(live_name(base), GENERIC_READ | DELETE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  REQUIRE(last != INVALID_HANDLE_VALUE);
  // The classic disposition: the name stays, and refuses every open, until
  // the last handle closes.
  FILE_DISPOSITION_INFO info{};
  info.DeleteFile = TRUE;
  REQUIRE(SetFileInformationByHandle(last, FileDispositionInfo, &info,
                                     sizeof(info)) != 0);
  auto cache = make_cache(base);
  const auto began = std::chrono::steady_clock::now();
  const auto refused = cache->start();
  CHECK(std::chrono::steady_clock::now() - began >= 90ms);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == CacheError::IoError);
  std::atomic<bool> ok{false};
  std::thread starter([&] { ok = cache->start().has_value(); });
  std::this_thread::sleep_for(30ms);
  CloseHandle(last);
  starter.join();
  CHECK(ok);
}

TEST_CASE("Windows: a file that may not be written still fails as IoError",
          "[reclaim][retry]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  started_cache(base)->stop();
  const fs::path file = utf8_to_path(live_name(base));
  REQUIRE(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY) != 0);
  auto cache = make_cache(base);
  const auto refused = cache->start();
  REQUIRE(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL) != 0);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == CacheError::IoError);
}

TEST_CASE("Windows: a live file is kept whatever the case of its name",
          "[reclaim][guard]") {
  // Nobody has the file open, so only the comparison of names keeps it.
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  write_volume_file(file, VolumeHeader::kFormatVersionMajor);
  std::string name = path_to_utf8(utf8_to_path(file).filename());
  std::transform(name.begin(), name.end(), name.begin(), [](char c) {
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
  });
  // Shows that this is the live set's directory, and lends the base name.
  const auto here = started_cache(base, ReclaimPolicy::kOff, kOtherSize);
  ReclaimLiveVolume in_use;
  in_use.configured_path = base;
  in_use.file_path = here->volume_files().at(0).file_path;
  in_use.identity = identity_of(in_use.file_path);
  ReclaimLiveVolume live;
  live.configured_path = base;
  live.file_path = dir.path(name);
  CHECK(reclaim_directory(dir.dir().string(), {in_use, live}, true,
                          with_orphans())
            .empty());
  CHECK(exists(file));
  live.file_path = dir.path("elsewhere.dat");
  CHECK(reclaim_directory(dir.dir().string(), {in_use, live}, true,
                          with_orphans())
            .size() == 1);
}

TEST_CASE("Windows: nothing is removed where the live file is another one",
          "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string file = live_name(base);
  write_volume_file(file, VolumeHeader::kFormatVersionMajor);
  write_volume_file(older_name(base));
  ReclaimLiveVolume live;
  live.configured_path = base;
  live.file_path = file;
  live.identity = identity_of(file);
  live.identity.second += 1;
  CHECK(reclaim_directory(dir.dir().string(), {live}, true, ReclaimOptions{})
            .empty());
  CHECK(exists(older_name(base)));
  live.identity.second -= 1;
  CHECK(reclaim_directory(dir.dir().string(), {live}, true, ReclaimOptions{})
            .size() == 1);
}

TEST_CASE("Windows: a file with a view still mapped is kept",
          "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string old_file = older_name(base);
  write_volume_file(old_file);
  HANDLE file =
      create_file_utf8(old_file, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  REQUIRE(file != INVALID_HANDLE_VALUE);
  HANDLE mapping =
      CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
  REQUIRE(mapping != nullptr);
  void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  REQUIRE(view != nullptr);
  CloseHandle(mapping);
  CloseHandle(file);
  auto cache = started_cache(base, ReclaimPolicy::kSuperseded);
  CHECK(exists(old_file));
  UnmapViewOfFile(view);
  CHECK(reclaim_cache_files(dir.dir().string(), live_set({cache.get()}, true),
                            ReclaimOptions{})
            .size() == 1);
}

TEST_CASE("Windows: links are kept", "[reclaim][guard]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string old_file = older_name(base);
  const std::string target = dir.path("precious");
  write_volume_file(target);
  std::error_code ec;
  SECTION("symbolic link") {
    fs::create_symlink(target, old_file, ec);
    if (ec) {
      SKIP("may not create symbolic links");
    }
  }
  SECTION("hard link") {
    fs::create_hard_link(target, old_file, ec);
    REQUIRE_FALSE(ec);
  }
  auto cache = started_cache(base, ReclaimPolicy::kSuperseded);
  CHECK(exists(old_file));
  CHECK(exists(target));
}

#endif  // _WIN32

// --- C API -----------------------------------------------------------------

namespace {

struct CCache {
  CycloneCacheHandle* handle = nullptr;
  explicit CCache(const std::string& path) {
    CycloneCacheConfig config;
    std::memset(&config, 0, sizeof(config));
    config.cache_path = path.c_str();
    config.cache_size_bytes = kLiveSize;
    REQUIRE(cyclone_cache_create(&config, &handle) == CYCLONE_OK);
  }
  CCache(const CCache&) = delete;
  CCache& operator=(const CCache&) = delete;
  ~CCache() { cyclone_cache_destroy(handle); }
  [[nodiscard]] CycloneCacheStats stats() const {
    CycloneCacheStats out;
    REQUIRE(cyclone_cache_stats(handle, &out) == CYCLONE_OK);
    return out;
  }
};

struct CRemoved {
  std::vector<std::pair<std::string, CycloneReclaimClass>> files;
  uint64_t bytes = 0;
};

void c_on_removed(void* user_data, const char* path, uint64_t bytes,
                  CycloneReclaimClass cls) {
  auto* out = static_cast<CRemoved*>(user_data);
  out->files.emplace_back(path, cls);
  out->bytes += bytes;
}

}  // namespace

TEST_CASE("C API: the reclaim policy is off until it is set",
          "[reclaim][c_api]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  write_volume_file(older_name(base));
  write_volume_file(base);
  // A zeroed config, and there is no config field for a stale layout to hit.
  const CCache cache(base);
  CHECK(exists(older_name(base)));
  CHECK(exists(base));

  CHECK(cyclone_cache_set_reclaim_policy(nullptr, CYCLONE_RECLAIM_SUPERSEDED) ==
        CYCLONE_INVALID_ARGUMENT);
  CHECK(cyclone_cache_set_reclaim_policy(cache.handle, 2) ==
        CYCLONE_INVALID_ARGUMENT);
  CHECK(cyclone_cache_set_reclaim_policy(cache.handle, CYCLONE_RECLAIM_OFF) ==
        CYCLONE_OK);
  CHECK(exists(older_name(base)));

  const std::string orphan = live_name(base, kOtherSize);
  write_volume_file(orphan);
  CHECK(cyclone_cache_set_reclaim_policy(
            cache.handle, CYCLONE_RECLAIM_SUPERSEDED) == CYCLONE_OK);
  CHECK_FALSE(exists(older_name(base)));
  CHECK_FALSE(exists(base));
  CHECK(exists(orphan));
  CHECK(cache.stats().reclaimed_bytes == 2 * kFileBytes);
  CHECK(cache.stats().lock_degraded_opens == 0);
}

TEST_CASE("C API: cyclone_reclaim_cache_files", "[reclaim][c_api]") {
  TempCacheDir dir;
  const std::string base = dir.path();
  const std::string where = dir.dir().string();
  const std::string orphan = live_name(base, kOtherSize);
  const CCache cache(base);
  CycloneCacheHandle* const caches[] = {cache.handle};
  CycloneCacheHandle* const with_null[] = {cache.handle, nullptr};
  write_volume_file(older_name(base));
  write_volume_file(orphan);
  const auto reclaim = [&](int complete, int orphans, uint64_t floor,
                           CRemoved& removed) {
    return cyclone_reclaim_cache_files(where.c_str(), caches, 1, complete,
                                       orphans, floor, c_on_removed, &removed);
  };

  CHECK(cyclone_reclaim_cache_files(nullptr, caches, 1, 1, 1, 0, nullptr,
                                    nullptr) == CYCLONE_INVALID_ARGUMENT);
  CHECK(cyclone_reclaim_cache_files(where.c_str(), nullptr, 1, 1, 1, 0, nullptr,
                                    nullptr) == CYCLONE_INVALID_ARGUMENT);
  CHECK(cyclone_reclaim_cache_files(where.c_str(), with_null, 2, 1, 1, 0,
                                    nullptr,
                                    nullptr) == CYCLONE_INVALID_ARGUMENT);
  CHECK(cyclone_reclaim_cache_files(where.c_str(), nullptr, 0, 1, 1, 0, nullptr,
                                    nullptr) == CYCLONE_OK);
  CHECK(exists(older_name(base)));

  CRemoved removed;
  CHECK(reclaim(1, 0, 0, removed) == CYCLONE_OK);
  REQUIRE(removed.files.size() == 1);
  CHECK(removed.files[0].second == CYCLONE_RECLAIM_CLASS_SUPERSEDED_FORMAT);
  CHECK(reclaim(0, 1, UINT64_MAX, removed) == CYCLONE_OK);
  CHECK(exists(orphan));
  CHECK(reclaim(1, 1, 86400, removed) == CYCLONE_OK);
  REQUIRE(removed.files.size() == 2);
  CHECK(removed.files[1].second == CYCLONE_RECLAIM_CLASS_ORPHAN);
  CHECK_FALSE(exists(orphan));
  CHECK(removed.bytes == 2 * kFileBytes);
  CHECK(cache.stats().reclaimed_bytes == 2 * kFileBytes);
}
