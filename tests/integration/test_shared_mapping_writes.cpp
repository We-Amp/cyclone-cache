// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Small stores into the shared volume mapping, and what they cost.
//
// Every process maps the whole volume file MAP_SHARED and stores into it in
// place: directory entries, and the hit count and last-access time in a
// document's fixed header.  Those stores are a few bytes each.  Two things
// used to turn them into heavy write I/O:
//
//   1. The mapping was advised MADV_HUGEPAGE.  On a filesystem with large
//      page-cache folios (xfs, ext4 on recent kernels) faults then bring in
//      2 MiB folios, and dirty tracking is per folio, so one 8-byte store
//      dirtied 2 MiB that the next sync or writeback wrote in full.
//   2. Every hit-count flush cycle ended with an fsync of every volume.
//      That fsync is now opt-in (CacheConfig::fsync_after_hit_flush).
//
// Cases:
//   - the mapping carries MADV_RANDOM and not MADV_HUGEPAGE (Linux, every
//     run: read back from /proc/self/smaps VmFlags);
//   - hit_flush_fsyncs moves only when fsync_after_hit_flush is on;
//   - a peer process sees a hit count stored by another process with the
//     fsync off (the shared mapping is coherent on every platform);
//   - [.write-amplification] one 8-byte hit-count store into a freshly
//     faulted header dirties at most 64 KiB (Linux).  Hidden by default: it
//     only means something on a filesystem whose mapped faults can produce
//     2 MiB folios, which it probes for and SKIPs loudly without.  Run it as
//     a release gate with TMPDIR on such a filesystem (xfs, or ext4 on Linux
//     6.16 or later):
//       TMPDIR=/mnt/xfs ./cyclone-tests "[write-amplification]"

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cyclone/cache.hpp"
#include "cyclone/config.hpp"
#include "cyclone/key.hpp"
#include "support/spawned_peer.hpp"
#include "support/temp_cache.hpp"

#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <sstream>
#endif

using namespace cyclone;

namespace {

constexpr size_t kVolumeBytes = static_cast<size_t>(64) * 1024 * 1024;
constexpr std::chrono::milliseconds kDeadline{30000};

CacheConfig mp_config() {
  CacheConfig c;
  c.set_multi_process(0, 1);
  c.set_ram_cache_size(0);  // every read is a disk hit, so it records a hit
  c.hit_flush_interval = std::chrono::milliseconds(20);
  return c;
}

void write_doc(Cache &cache, const CacheKey &key, size_t bytes) {
  const std::vector<std::byte> data(bytes, std::byte{0x5A});
  auto wh = cache.write_sync(key, data.size());
  REQUIRE(wh.has_value());
  REQUIRE(wh->write_sync(data).has_value());
  REQUIRE(wh->close_sync().has_value());
}

void read_doc(Cache &cache, const CacheKey &key) {
  auto rh = cache.read_sync(key);
  REQUIRE(rh.has_value());
}

// Wait until the hit tracker has persisted at least `n` deltas.
bool wait_for_flushes(Cache &cache, uint64_t n) {
  const auto until = std::chrono::steady_clock::now() + kDeadline;
  while (cache.stats().hit_flush_successes < n) {
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

#if defined(__linux__)

struct SmapsMapping {
  uint64_t size_kb = 0;
  uint64_t file_pmd_mapped_kb = 0;
  std::vector<std::string> vm_flags;
  [[nodiscard]] bool has_flag(const std::string &flag) const {
    return std::find(vm_flags.begin(), vm_flags.end(), flag) != vm_flags.end();
  }
};

// Every /proc/self/smaps entry that maps the file with inode `ino`.
std::vector<SmapsMapping> smaps_for_inode(ino_t ino) {
  std::vector<SmapsMapping> out;
  std::ifstream in("/proc/self/smaps");
  std::string line;
  bool in_match = false;
  while (std::getline(in, line)) {
    // A mapping header: "start-end perms offset dev inode [path]".  Field
    // lines start with a capitalised "Name:".
    const auto first_space = line.find(' ');
    const bool header =
        first_space != std::string::npos && line.find('-') < first_space &&
        line.substr(0, first_space).find(':') == std::string::npos;
    if (header) {
      std::istringstream hs(line);
      std::string range, perms, offset, dev;
      uint64_t inode = 0;
      hs >> range >> perms >> offset >> dev >> inode;
      in_match = inode == static_cast<uint64_t>(ino);
      if (in_match) {
        out.emplace_back();
      }
      continue;
    }
    if (!in_match) {
      continue;
    }
    std::istringstream fs(line);
    std::string name;
    fs >> name;
    if (name == "Size:") {
      fs >> out.back().size_kb;
    } else if (name == "FilePmdMapped:") {
      fs >> out.back().file_pmd_mapped_kb;
    } else if (name == "VmFlags:") {
      std::string flag;
      while (fs >> flag) {
        out.back().vm_flags.push_back(flag);
      }
    }
  }
  return out;
}

ino_t inode_of(const std::string &path) {
  struct stat st{};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  return st.st_ino;
}

// Bytes this process has dirtied in the page cache (write_bytes in
// /proc/self/io is charged when a page becomes dirty, to the task that
// dirtied it, whoever writes it back).  nullopt without task I/O accounting.
std::optional<uint64_t> process_write_bytes() {
  std::ifstream in("/proc/self/io");
  std::string name;
  uint64_t value = 0;
  while (in >> name >> value) {
    if (name == "write_bytes:") {
      return value;
    }
  }
  return std::nullopt;
}

// Write `path` out and drop its page cache, so the next fault decides the
// folio size afresh.  Only call it while nothing maps the file.
void drop_page_cache(const std::string &path) {
  const int fd = ::open(path.c_str(), O_RDWR);
  REQUIRE(fd >= 0);
  REQUIRE(::fsync(fd) == 0);
  (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
  ::close(fd);
}

void fsync_file(const std::string &path) {
  const int fd = ::open(path.c_str(), O_RDWR);
  REQUIRE(fd >= 0);
  REQUIRE(::fsync(fd) == 0);
  ::close(fd);
}

// Probe whether this filesystem backs a MADV_HUGEPAGE file fault with a large
// folio: map a cold file the way the volume used to be mapped (MADV_RANDOM +
// MADV_HUGEPAGE), read-fault one page, store 8 bytes into it, and count the
// bytes that dirtied.  4 KiB means small folios; 2 MiB means the old advice
// would amplify.  nullopt when it cannot be measured.
struct FolioProbe {
  uint64_t dirtied_bytes = 0;
  uint64_t file_pmd_mapped_kb = 0;
};
std::optional<FolioProbe> probe_hinted_store(const std::string &dir) {
  constexpr size_t kBytes = static_cast<size_t>(8) * 1024 * 1024;
  const std::string path = dir + "/folio-probe";
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return std::nullopt;
  }
  const std::vector<char> chunk(static_cast<size_t>(1) << 20, 'x');
  for (size_t off = 0; off < kBytes; off += chunk.size()) {
    if (::pwrite(fd, chunk.data(), chunk.size(), static_cast<off_t>(off)) !=
        static_cast<ssize_t>(chunk.size())) {
      ::close(fd);
      ::unlink(path.c_str());
      return std::nullopt;
    }
  }
  (void)::fsync(fd);
  (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);

  std::optional<FolioProbe> result;
  void *addr =
      ::mmap(nullptr, kBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (addr != MAP_FAILED) {
    auto *base = static_cast<volatile char *>(addr);
    (void)::madvise(addr, kBytes, MADV_RANDOM);
#ifdef MADV_HUGEPAGE
    (void)::madvise(addr, kBytes, MADV_HUGEPAGE);
#endif
    constexpr size_t kOffset = (static_cast<size_t>(4) << 20) + 3 * 4096 + 64;
    (void)base[kOffset];  // read fault: the folio size is decided here
    const auto before = process_write_bytes();
    base[kOffset] = 'y';  // write fault on the resident folio: dirties it
    const auto after = process_write_bytes();
    if (before && after) {
      FolioProbe probe;
      probe.dirtied_bytes = *after - *before;
      for (const auto &m : smaps_for_inode(inode_of(path))) {
        probe.file_pmd_mapped_kb += m.file_pmd_mapped_kb;
      }
      result = probe;
    }
    ::munmap(addr, kBytes);
  }
  ::close(fd);
  ::unlink(path.c_str());
  return result;
}

#endif  // __linux__

}  // namespace

#if defined(__linux__)
TEST_CASE("volume mapping is advised random access and never huge pages",
          "[mapped_file][write-amplification-advice]") {
  TempCacheDir tmp;
  auto cache = Cache::create(mp_config());
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(tmp.path(), kVolumeBytes).has_value());
  REQUIRE((*cache)->start().has_value());

  auto files = (*cache)->volume_files();
  REQUIRE(files.size() == 1);
  const auto mappings = smaps_for_inode(inode_of(files[0].file_path));
  REQUIRE_FALSE(mappings.empty());

  // The whole-file mapping: the largest one of this file.
  const auto whole = std::max_element(
      mappings.begin(), mappings.end(),
      [](const auto &a, const auto &b) { return a.size_kb < b.size_kb; });
  INFO("whole-file mapping size " << whole->size_kb << " KiB");
  CHECK(whole->size_kb * 1024 >= kVolumeBytes / 2);
  CHECK(whole->has_flag("sh"));
  CHECK(whole->has_flag("rr"));  // MADV_RANDOM
  for (const auto &m : mappings) {
    CHECK_FALSE(m.has_flag("hg"));  // MADV_HUGEPAGE
  }
  (*cache)->stop();
}
#endif

TEST_CASE("hit flush fsync is off by default and opt-in",
          "[hit_tracker][hit_flush_fsync]") {
  for (const bool enabled : {false, true}) {
    DYNAMIC_SECTION("fsync_after_hit_flush=" << enabled) {
      TempCacheDir tmp;
      CacheConfig config = mp_config();
      REQUIRE_FALSE(config.fsync_after_hit_flush);  // the default
      config.set_fsync_after_hit_flush(enabled);
      auto cache = Cache::create(config);
      REQUIRE(cache.has_value());
      REQUIRE((*cache)->add_volume(tmp.path(), kVolumeBytes).has_value());
      REQUIRE((*cache)->start().has_value());

      const CacheKey key("fsync-knob");
      write_doc(**cache, key, 4096);
      for (int i = 0; i < 3; ++i) {
        read_doc(**cache, key);
      }
      REQUIRE(wait_for_flushes(**cache, 1));
      if (enabled) {
        // The batch-done callback runs right after the cycle that counted
        // the success; give it the same deadline.
        const auto until = std::chrono::steady_clock::now() + kDeadline;
        while ((*cache)->stats().hit_flush_fsyncs == 0 &&
               std::chrono::steady_clock::now() < until) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK((*cache)->stats().hit_flush_fsyncs > 0);
      } else {
        // Let further cycles run: none of them may fsync.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK((*cache)->stats().hit_flush_fsyncs == 0);
      }
      (*cache)->stop();
    }
  }
}

TEST_CASE("a peer process sees hit counts without the hit flush fsync",
          "[hit_tracker][hit_flush_fsync][multiprocess][spawn]") {
  TempCacheDir tmp;  // FIRST: destroyed after the peer is gone
  SpawnedPeer peer;
  const std::string exe = CYCLONE_TEST_PEER_EXE;
  REQUIRE(std::filesystem::exists(exe));
  const std::string path = tmp.path();
  const std::string key_text = "peer-visible-hits";
  constexpr int kHits = 5;

  auto cache = Cache::create(mp_config());  // fsync_after_hit_flush off
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, kVolumeBytes).has_value());
  REQUIRE((*cache)->start().has_value());
  const CacheKey key(key_text);
  write_doc(**cache, key, 4096);

  // The peer maps the volume BEFORE the hits land, then watches the count.
  REQUIRE(peer.spawn(exe, {"hitwatch", path, std::to_string(kVolumeBytes),
                           key_text, std::to_string(kHits), "20000"}));
  auto ready = peer.wait_ready(kDeadline);
  REQUIRE(ready.has_value());
  REQUIRE(*ready == "READY");

  for (int i = 0; i < kHits; ++i) {
    read_doc(**cache, key);
  }
  REQUIRE(wait_for_flushes(**cache, 1));

  auto seen = peer.wait_ready(kDeadline);
  REQUIRE(seen.has_value());
  INFO("peer said: " << *seen);
  CHECK(seen->rfind("SEEN ", 0) == 0);
  CHECK((*cache)->stats().hit_flush_fsyncs == 0);

  peer.request_exit();
  auto rc = peer.wait_exit(kDeadline);
  REQUIRE(rc.has_value());
  CHECK(*rc == 0);
  (*cache)->stop();
}

#if defined(__linux__)
TEST_CASE("one hit-count store dirties a page, not a huge folio",
          "[.write-amplification][release-gate][linux]") {
  TempCacheDir tmp;
  const std::string dir = std::filesystem::path(tmp.path()).parent_path();

  const auto probe = probe_hinted_store(dir);
  if (!probe) {
    SKIP(
        "cannot measure dirtied bytes here (no /proc/self/io task I/O "
        "accounting, or the probe file could not be written in "
        << dir << ")");
  }
  WARN("folio probe in " << dir << ": an 8-byte store under MADV_HUGEPAGE "
                         << "dirtied " << probe->dirtied_bytes
                         << " bytes; FilePmdMapped "
                         << probe->file_pmd_mapped_kb << " KiB");
  if (probe->dirtied_bytes < (static_cast<uint64_t>(1) << 20)) {
    SKIP("the filesystem under "
         << dir << " does not back MADV_HUGEPAGE "
         << "file faults with large folios (probe store dirtied "
         << probe->dirtied_bytes << " bytes), so it cannot show this "
         << "regression; rerun with TMPDIR on xfs, or ext4 on Linux 6.16+");
  }

  const CacheKey key("hit-count-store");
  std::string file;
  {
    auto cache = Cache::create(mp_config());
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(tmp.path(), kVolumeBytes).has_value());
    REQUIRE((*cache)->start().has_value());
    // Filler first, so the target document's 2 MiB block holds nothing the
    // directory pages or the volume header could have faulted in already.
    for (int i = 0; i < 12; ++i) {
      write_doc(**cache, CacheKey("filler-" + std::to_string(i)),
                static_cast<size_t>(512) * 1024);
    }
    write_doc(**cache, key, 4096);
    auto files = (*cache)->volume_files();
    REQUIRE(files.size() == 1);
    file = files[0].file_path;
    (*cache)->stop();
  }
  drop_page_cache(file);

  auto cache = Cache::create(mp_config());
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(tmp.path(), kVolumeBytes).has_value());
  REQUIRE((*cache)->start().has_value());
  fsync_file(file);  // whatever the open dirtied is clean again

  const auto before = process_write_bytes();
  REQUIRE(before.has_value());
  read_doc(**cache, key);  // faults the header in; records one hit
  REQUIRE(wait_for_flushes(**cache, 1));  // the 8-byte header store
  fsync_file(file);
  const auto after = process_write_bytes();
  REQUIRE(after.has_value());

  const uint64_t dirtied = *after - *before;
  INFO("one read + one hit-count store dirtied " << dirtied << " bytes");
  CHECK(dirtied <= static_cast<uint64_t>(64) * 1024);
  (*cache)->stop();
}
#endif
