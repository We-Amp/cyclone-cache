// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// A volume file is sparse: the filesystem finds the blocks for a document
// when it is written.  When the disk (or a quota) is full, a write past the
// blocks the stripe already has fails.  The stripe must then go on within
// the blocks it has instead of failing every write until space is freed.
//
// The fill-write hook plays the full disk, so the cases run on any
// filesystem and platform: a write past `limit` fails with ENOSPC.

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/volume.hpp"
#include "cyclone/alternate.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/key.hpp"
#include "support/lease_test_clock.hpp"
#include "support/temp_cache.hpp"

using namespace cyclone;
using std::chrono::seconds;

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;
// One stripe; with wrap retention, 1 MiB frontier chunks.
constexpr size_t kVolumeBytes = 16 * kMiB;
constexpr size_t kContentBytes = size_t{64} * 1024 - 132;
constexpr uint64_t kSlotBytes = uint64_t{64} * 1024;
// Longer than any grace period the volume gives a full disk.
constexpr seconds kLater{60};

// A disk that has blocks for the file up to `limit`.
class FakeDisk {
 public:
  explicit FakeDisk(uint64_t limit) : _limit(limit) {
    Volume::s_fill_write_hook_for_test.store(&_hook);
  }
  ~FakeDisk() { Volume::s_fill_write_hook_for_test.store(nullptr); }
  FakeDisk(const FakeDisk &) = delete;
  FakeDisk &operator=(const FakeDisk &) = delete;

  void set_limit(uint64_t limit) { _limit.store(limit); }

 private:
  std::atomic<uint64_t> _limit;
  const Volume::FillWriteHook _hook = [this](uint64_t offset,
                                             size_t length) -> int64_t {
    if (offset + length > _limit.load()) {
      return -ENOSPC;
    }
    return static_cast<int64_t>(length);
  };
};

std::vector<std::byte> content_of(const std::string &name,
                                  size_t size = kContentBytes) {
  const size_t seed = std::hash<std::string>{}(name);
  std::vector<std::byte> bytes(size);
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<std::byte>((seed + i * 7) & 0xFF);
  }
  return bytes;
}

bool same(std::span<const std::byte> a, std::span<const std::byte> b) {
  return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

struct Mode {
  bool multi_process;
  bool retain;
};

constexpr uint64_t kExt4 = 0xEF53;

// The filesystem type is given, so that the cases do not depend on where the
// temporary directory is.
std::shared_ptr<Volume> open_volume(const std::string &path, Mode mode,
                                    uint64_t fs_magic = kExt4) {
  VolumeConfig config;
  config.path = path;
  config.size = kVolumeBytes;
  config.verify_checksum_on_read = true;
  config.wrap_retention = mode.retain;
  config.read_lease_duration = std::chrono::hours(10);
  config.lease_wrap_ceiling = seconds(10);
  MultiProcessConfig multi_process;
  multi_process.set_enabled(mode.multi_process)
      .set_process_index(0)
      .set_total_processes(1);
  auto volume = std::make_shared<Volume>(config, multi_process);
  Volume::s_volume_fs_magic_for_test.store(fs_magic);
  const auto opened = volume->open();
  Volume::s_volume_fs_magic_for_test.store(0);
  REQUIRE(opened.has_value());
  REQUIRE(volume->stats().stripe_count == 1);
  return volume;
}

CacheError finish(std::expected<WriteHandle, CacheError> handle,
                  std::span<const std::byte> content) {
  if (!handle) {
    return handle.error();
  }
  if (auto written = handle->write_sync(content); !written) {
    return written.error();
  }
  auto closed = handle->close_sync();
  return closed ? CacheError::Success : closed.error();
}

CacheError put(Volume &volume, const std::string &name) {
  const auto content = content_of(name);
  return finish(volume.write_sync(CacheKey(name), content.size()), content);
}

CacheError put_alternate(Volume &volume, const std::string &name,
                         AlternateId id) {
  const auto content =
      content_of(name + std::to_string(static_cast<int>(id)), 2000);
  return finish(volume.write_alternate_sync(CacheKey(name), id, content.size()),
                content);
}

bool serves(Volume &volume, const std::string &name) {
  auto handle = volume.read_sync(CacheKey(name));
  return handle.has_value() && same(handle->content(), content_of(name));
}

// Where the first document goes, before anything is written.
uint64_t data_start(const Volume &volume) {
  return VolumeHeader::kSize + volume.bytes_used();
}

// Writes documents until the disk is full.  Returns how many fitted.
int fill_disk(Volume &volume, const std::string &prefix) {
  for (int i = 0; i < 1000; ++i) {
    const CacheError result = put(volume, prefix + std::to_string(i));
    if (result != CacheError::Success) {
      REQUIRE(result == CacheError::IoError);
      return i;
    }
  }
  FAIL("the disk never filled up");
  return 0;
}

}  // namespace

TEST_CASE("A full disk does not end caching: the stripe reuses its blocks",
          "[volume][disk_full]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  FakeDisk disk(data_start(*volume) + 6 * kMiB);

  const int fitted = fill_disk(*volume, "first-");
  REQUIRE(fitted == static_cast<int>(6 * kMiB / kSlotBytes));
  REQUIRE(volume->stats().wrap_count == 0);

  clock.advance(kLater);
  REQUIRE(put(*volume, "after") == CacheError::Success);
  CHECK(serves(*volume, "after"));
  CHECK(volume->stats().wrap_count == 1);
  // With retention the documents ahead of the new pass still serve.
  CHECK(serves(*volume, "first-" + std::to_string(fitted - 1)) == mode.retain);

  // From here on the stripe runs like a smaller one: no write fails, however
  // little time a pass takes, and each pass is one wrap.
  for (int i = 0; i < 3 * fitted; ++i) {
    const std::string name = "steady-" + std::to_string(i);
    REQUIRE(put(*volume, name) == CacheError::Success);
    REQUIRE(serves(*volume, name));
  }
  CHECK(volume->stats().wrap_count == 4);

  // Space again: the stripe grows past where it was stuck, without a wrap.
  disk.set_limit(kVolumeBytes);
  const uint64_t wraps = volume->stats().wrap_count;
  for (int i = 0; i < fitted + 8; ++i) {
    REQUIRE(put(*volume, "grown-" + std::to_string(i)) == CacheError::Success);
  }
  CHECK(volume->stats().wrap_count == wraps);
  CHECK(volume->bytes_used() > data_start(*volume) - volume->bytes_used());
}

TEST_CASE("A disk that is full for a moment costs no cached document",
          "[volume][disk_full]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_moment");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  const uint64_t start = data_start(*volume);
  FakeDisk disk(start + 6 * kMiB);

  const int fitted = fill_disk(*volume, "first-");
  for (int i = 0; i < 20; ++i) {
    REQUIRE(put(*volume, "refused") == CacheError::IoError);
  }
  disk.set_limit(start + 8 * kMiB);
  REQUIRE(put(*volume, "after") == CacheError::Success);

  // A second such moment, much later, starts from nothing again.
  clock.advance(kLater);
  const int more = fill_disk(*volume, "second-");
  REQUIRE(put(*volume, "refused") == CacheError::IoError);
  CHECK(volume->stats().wrap_count == 0);
  for (int i = 0; i < fitted; ++i) {
    CHECK(serves(*volume, "first-" + std::to_string(i)));
  }
  for (int i = 0; i < more; ++i) {
    CHECK(serves(*volume, "second-" + std::to_string(i)));
  }
}

TEST_CASE("A full disk is a new one after a smaller document fitted",
          "[volume][disk_full]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_smaller");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  const uint64_t full = data_start(*volume) + 6 * kMiB;
  FakeDisk disk(full);
  fill_disk(*volume, "first-");

  // It ends before the refused document would have ended.
  disk.set_limit(full + kSlotBytes / 2);
  REQUIRE(put_alternate(*volume, "small", AlternateId::Original) ==
          CacheError::Success);
  clock.advance(kLater);
  CHECK(put(*volume, "refused") == CacheError::IoError);
  CHECK(volume->stats().wrap_count == 0);
  CHECK(serves(*volume, "first-0"));

  // This time nothing fits, so it is the same shortage.
  clock.advance(kLater);
  CHECK(put(*volume, "after") == CacheError::Success);
  CHECK(volume->stats().wrap_count == 1);
}

TEST_CASE("A stripe that reuses its blocks does not wait out a full disk again",
          "[volume][disk_full][lease]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_again");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  const uint64_t full = data_start(*volume) + 6 * kMiB;
  FakeDisk disk(full);
  fill_disk(*volume, "first-");
  clock.advance(kLater);
  REQUIRE(put(*volume, "after") == CacheError::Success);
  REQUIRE(volume->stats().wrap_count == 1);

  // At the end of the next pass an open handle holds the wrap back.  A
  // document that is small enough still finds a place there.
  auto held = volume->read_sync(CacheKey("after"));
  REQUIRE(held.has_value());
  fill_disk(*volume, "second-");
  REQUIRE(volume->stats().wrap_count == 1);
  disk.set_limit(full + kSlotBytes / 2);
  REQUIRE(put_alternate(*volume, "small", AlternateId::Original) ==
          CacheError::Success);
  held = make_unexpected(CacheError::Closed);  // closes the handle

  // No time has passed, and none is needed: the disk is still full.
  CHECK(put(*volume, "next") == CacheError::Success);
  CHECK(volume->stats().wrap_count == 2);
}

TEST_CASE("A full copy-on-write filesystem costs no cached document",
          "[volume][disk_full]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  // Btrfs, ZFS, bcachefs.
  const uint64_t magic = GENERATE(0x9123683EULL, 0x2FC12FC1ULL, 0xCA451A4EULL);
  CAPTURE(mode.multi_process, mode.retain, magic);
  TempCacheDir dir("diskfull_cow");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode, magic);
  FakeDisk disk(data_start(*volume) + 6 * kMiB);
  const int fitted = fill_disk(*volume, "first-");
  disk.set_limit(0);  // no write finds a block, wherever it goes

  for (int i = 0; i < 3; ++i) {
    clock.advance(kLater);
    REQUIRE(put(*volume, "refused") == CacheError::IoError);
  }
  CHECK(volume->stats().wrap_count == 0);
  int served = 0;
  for (int i = 0; i < fitted; ++i) {
    served += serves(*volume, "first-" + std::to_string(i)) ? 1 : 0;
  }
  CHECK(served == fitted);

  disk.set_limit(kVolumeBytes);
  CHECK(put(*volume, "after") == CacheError::Success);
}

TEST_CASE("Which filesystems are copy-on-write", "[volume][disk_full][unit]") {
  for (const uint64_t magic : {0x9123683EULL, 0x2FC12FC1ULL, 0xCA451A4EULL}) {
    CHECK(fs_magic_is_copy_on_write(magic));
  }
  // ext4, XFS, tmpfs, overlayfs (its upper layer decides, and is not known).
  for (const uint64_t magic :
       {0xEF53ULL, 0x58465342ULL, 0x01021994ULL, 0x794C7630ULL, 0x0ULL}) {
    CHECK_FALSE(fs_magic_is_copy_on_write(magic));
  }
  CHECK(fs_name_is_copy_on_write("zfs"));
  CHECK_FALSE(fs_name_is_copy_on_write("apfs"));
  CHECK_FALSE(fs_name_is_copy_on_write("hfs"));
}

TEST_CASE("A full disk does not make a stripe cycle through a few blocks",
          "[volume][disk_full]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_few");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  FakeDisk disk(data_start(*volume) + 3 * kSlotBytes);

  REQUIRE(fill_disk(*volume, "first-") == 3);
  for (int i = 0; i < 5; ++i) {
    clock.advance(kLater);
    REQUIRE(put(*volume, "refused") == CacheError::IoError);
  }
  CHECK(volume->stats().wrap_count == 0);
  CHECK(serves(*volume, "first-0"));
}

TEST_CASE("A full disk never takes the bytes of an open read handle",
          "[volume][disk_full][lease]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_borrow");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  FakeDisk disk(data_start(*volume) + 6 * kMiB);
  fill_disk(*volume, "first-");

  auto held = volume->read_sync(CacheKey("first-0"));
  REQUIRE(held.has_value());
  const auto want = content_of("first-0");
  // Far past the ceiling after which a normal wrap stops waiting: this one
  // is optional, so it never does.
  for (int i = 0; i < 10; ++i) {
    clock.advance(kLater);
    REQUIRE(put(*volume, "refused") == CacheError::IoError);
    REQUIRE(same(held->content(), want));
  }
  CHECK(volume->stats().wrap_count == 0);
  CHECK(volume->stats().wraps_forced_past_lease == 0);
  // The disk refused those writes, not the handle.
  CHECK(volume->stats().writes_dropped_by_lease == 0);
  CHECK(volume->stats().wraps_deferred_by_lease == 0);
  CHECK(serves(*volume, "first-1"));

  held = make_unexpected(CacheError::Closed);  // closes the handle
  CHECK(put(*volume, "after") == CacheError::Success);
  CHECK(serves(*volume, "after"));
}

TEST_CASE("A full disk does not end caching of alternates",
          "[volume][disk_full][alternate]") {
  const Mode mode{GENERATE(false, true), GENERATE(false, true)};
  CAPTURE(mode.multi_process, mode.retain);
  TempCacheDir dir("diskfull_alternate");
  LeaseTestClock clock;
  auto volume = open_volume(dir.path(), mode);
  // Room for one small alternate behind the last plain document.
  FakeDisk disk(data_start(*volume) + 6 * kMiB);
  for (int i = 0; i < 95; ++i) {
    REQUIRE(put(*volume, "first-" + std::to_string(i)) == CacheError::Success);
  }
  REQUIRE(put_alternate(*volume, "page", AlternateId::Original) ==
          CacheError::Success);
  disk.set_limit(VolumeHeader::kSize + volume->bytes_used());
  REQUIRE(put_alternate(*volume, "page", AlternateId::Gzip) ==
          CacheError::IoError);

  clock.advance(kLater);
  REQUIRE(put_alternate(*volume, "page", AlternateId::Gzip) ==
          CacheError::Success);
  CHECK(volume->stats().wrap_count == 1);
  auto alternates = volume->list_alternates_sync(CacheKey("page"));
  REQUIRE(alternates.has_value());
  // Retention carries the older alternate into the new pass, as at any wrap.
  CHECK(alternates->size() == (mode.retain ? 2 : 1));
}

TEST_CASE("Two processes that hit the full disk together share one ring",
          "[volume][disk_full][multiprocess]") {
  const Mode mode{true, GENERATE(false, true)};
  CAPTURE(mode.retain);
  TempCacheDir dir("diskfull_two");
  LeaseTestClock clock;
  // Two volumes on one file have what two processes have: a stripe mutex and
  // a cursor of their own, and the directory and the write lock in common.
  auto a = open_volume(dir.path(), mode);
  FakeDisk disk(data_start(*a) + 6 * kMiB);
  auto b = open_volume(dir.path(), mode);
  const int fitted = fill_disk(*a, "first-");
  REQUIRE(put(*b, "refused") == CacheError::IoError);
  clock.advance(kLater);

  constexpr int kEach = 300;
  std::atomic<int> failed{0};
  std::atomic<int> wrong{0};
  const auto work = [&](Volume &volume, const std::string &who) {
    const auto deadline = std::chrono::steady_clock::now() + seconds(30);
    for (int i = 0; i < kEach; ++i) {
      const std::string name = who + std::to_string(i);
      // The other thread's read handle can be open at the moment of a wrap,
      // which then rightly does not happen; it is closed at once.
      CacheError result = put(volume, name);
      while (result != CacheError::Success &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        result = put(volume, name);
      }
      if (result != CacheError::Success) {
        failed.fetch_add(1);
        continue;
      }
      // Present, or already overwritten by the ring; never other bytes.
      auto handle = volume.read_sync(CacheKey(name));
      if (handle && !same(handle->content(), content_of(name))) {
        wrong.fetch_add(1);
      }
    }
  };
  std::thread other([&] { work(*b, "b-"); });
  work(*a, "a-");
  other.join();

  CHECK(wrong.load() == 0);
  // A wrap of one is a wrap for both: one per pass, never one each.
  CHECK(a->stats().wrap_count <= static_cast<uint64_t>(2 * kEach / fitted) + 1);
  CHECK(failed.load() == 0);
  CHECK(put(*a, "last") == CacheError::Success);
  CHECK(serves(*a, "last"));
  CHECK(serves(*b, "last"));
}

#ifndef _WIN32
TEST_CASE("A fill continues after a short or interrupted write",
          "[volume][disk_full]") {
  TempCacheDir dir("shortwrite");
  auto volume = open_volume(dir.path(), Mode{true, true});
  int calls = 0;
  const Volume::FillWriteHook hook = [&](uint64_t, size_t length) -> int64_t {
    ++calls;
    if (calls == 1) {
      return -EINTR;
    }
    return calls == 2 ? 100 : static_cast<int64_t>(length);
  };
  struct Clear {
    ~Clear() { Volume::s_fill_write_hook_for_test.store(nullptr); }
  } clear;
  Volume::s_fill_write_hook_for_test.store(&hook);

  SECTION("plain") {
    REQUIRE(put(*volume, "doc") == CacheError::Success);
    CHECK(serves(*volume, "doc"));
  }
  SECTION("alternate") {
    REQUIRE(put_alternate(*volume, "doc", AlternateId::Gzip) ==
            CacheError::Success);
    auto handle = volume->read_sync(CacheKey("doc"));
    REQUIRE(handle.has_value());
    CHECK(same(
        handle->content(),
        content_of("doc" + std::to_string(static_cast<int>(AlternateId::Gzip)),
                   2000)));
  }
  CHECK(calls == 3);
}
#endif
