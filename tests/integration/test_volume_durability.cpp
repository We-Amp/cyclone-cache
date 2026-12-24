// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// What a volume does when a flush to the disk fails, and the order of the
// flushes when it is initialized again.  POSIX only: on Windows these flushes
// do not go through fsync_fd(), where the test hooks are.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#ifndef _WIN32

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/mmap_directory.hpp"
#include "core/volume.hpp"
#include "cyclone/alternate.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/key.hpp"
#include "support/temp_cache.hpp"

using namespace cyclone;

namespace {

constexpr size_t kVolumeBytes = size_t{4} << 20;

struct SeamReset {
  SeamReset() = default;
  SeamReset(const SeamReset &) = delete;
  SeamReset &operator=(const SeamReset &) = delete;
  ~SeamReset() {
    Volume::s_fsync_errno_for_test.store(0);
    Volume::s_fsync_hook_for_test.store(nullptr);
  }
};

std::shared_ptr<Volume> make_volume(const std::string &path, bool sync,
                                    bool retain = true) {
  VolumeConfig config;
  config.path = path;
  config.size = kVolumeBytes;
  config.verify_checksum_on_read = true;
  config.sync_on_write = sync;
  config.wrap_retention = retain;
  MultiProcessConfig multi_process;
  multi_process.set_enabled(true).set_process_index(0).set_total_processes(1);
  return std::make_shared<Volume>(config, multi_process);
}

CacheError finish(std::expected<WriteHandle, CacheError> handle,
                  std::string_view text) {
  if (!handle) {
    return handle.error();
  }
  const auto content = std::as_bytes(std::span(text.data(), text.size()));
  if (auto written = handle->write_sync(content); !written) {
    return written.error();
  }
  auto closed = handle->close_sync();
  return closed ? CacheError::Success : closed.error();
}

std::string text_of(Volume &volume, const CacheKey &key) {
  auto handle = volume.read_sync(key);
  if (!handle) {
    return "(none)";
  }
  const auto content = handle->content();
  return {reinterpret_cast<const char *>(content.data()), content.size()};
}

}  // namespace

TEST_CASE("sync_on_write: a write whose flush fails is not published",
          "[volume][durability]") {
  const SeamReset reset;
  TempCacheDir dir("flushfail");
  auto volume = make_volume(dir.path(), /*sync=*/true);
  REQUIRE(volume->open().has_value());
  const CacheKey key("doc");

  SECTION("plain") {
    REQUIRE(finish(volume->write_sync(key, 3), "old") == CacheError::Success);
    Volume::s_fsync_errno_for_test.store(EIO);
    CHECK(finish(volume->write_sync(key, 3), "new") == CacheError::IoError);
    CHECK(text_of(*volume, key) == "old");
    Volume::s_fsync_errno_for_test.store(0);
    CHECK(finish(volume->write_sync(key, 3), "new") == CacheError::Success);
    CHECK(text_of(*volume, key) == "new");
  }
  SECTION("alternate") {
    REQUIRE(finish(volume->write_alternate_sync(key, AlternateId::Gzip, 3),
                   "old") == CacheError::Success);
    Volume::s_fsync_errno_for_test.store(EIO);
    CHECK(finish(volume->write_alternate_sync(key, AlternateId::Brotli, 3),
                 "new") == CacheError::IoError);
    CHECK(text_of(*volume, key) == "old");
    auto alternates = volume->list_alternates_sync(key);
    REQUIRE(alternates.has_value());
    CHECK(alternates->size() == 1);
  }
}

TEST_CASE("sync_on_write: a filesystem without a flush still stores writes",
          "[volume][durability]") {
  const SeamReset reset;
  const int error = GENERATE(EINVAL, ENOTSUP, EOPNOTSUPP, ENOSYS);
  CAPTURE(error);
  TempCacheDir dir("noflush");
  auto volume = make_volume(dir.path(), /*sync=*/true);
  REQUIRE(volume->open().has_value());
  Volume::s_fsync_errno_for_test.store(error);

  CHECK(finish(volume->write_sync(CacheKey("doc"), 3), "new") ==
        CacheError::Success);
  CHECK(text_of(*volume, CacheKey("doc")) == "new");
  CHECK(finish(volume->write_alternate_sync(CacheKey("page"), AlternateId::Gzip,
                                            3),
               "new") == CacheError::Success);
  CHECK(text_of(*volume, CacheKey("page")) == "new");
}

TEST_CASE("A periodic sync that fails is counted", "[volume][durability]") {
  const SeamReset reset;
  TempCacheDir dir("syncfail");
  CacheConfig config;
  config.set_ram_cache_size(0);
  config.set_multi_process(0, 1);
  config.directory_sync_interval = std::chrono::milliseconds(5);
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(dir.path(), kVolumeBytes).has_value());
  REQUIRE((*cache)->start().has_value());
  REQUIRE((*cache)->stats().directory_sync_failures == 0);

  const auto reaches = [&](auto count) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
      if (count((*cache)->stats())) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
  };
  Volume::s_fsync_errno_for_test.store(EIO);
  CHECK(reaches(
      [](const CacheStats &s) { return s.directory_sync_failures >= 2; }));
  Volume::s_fsync_errno_for_test.store(0);
  const uint64_t synced = (*cache)->stats().directory_syncs;
  CHECK(
      reaches([&](const CacheStats &s) { return s.directory_syncs > synced; }));
}

TEST_CASE("A volume is initialized again only over directories on disk",
          "[volume][durability][reset]") {
  const SeamReset reset;
  TempCacheDir dir("resetorder");
  {
    // A new file has nothing old to come back: one flush, at the end.
    auto volume = make_volume(dir.path(), false, /*retain=*/false);
    REQUIRE(volume->open().has_value());
    CHECK(volume->stats().fsyncs == 1);
    REQUIRE(finish(volume->write_sync(CacheKey("old"), 3), "old") ==
            CacheError::Success);
    volume->close();
  }

  // What the file holds at each flush of the reset below.
  struct Seen {
    std::optional<uint16_t> chunks;  // of the volume header
    bool directory_zeroed = false;
  };
  std::vector<Seen> seen;
  const std::function<void()> look = [&] {
    std::array<std::byte, VolumeHeader::kSize + 64> bytes{};
    const int fd = ::open(dir.path().c_str(), O_RDONLY | O_CLOEXEC);
    const ssize_t got = ::pread(fd, bytes.data(), bytes.size(), 0);
    ::close(fd);
    Seen now;
    if (got == static_cast<ssize_t>(bytes.size())) {
      const auto header = VolumeHeader::deserialize(bytes.data());
      if (header.is_valid()) {
        now.chunks = header.retain_chunks;
      }
      now.directory_zeroed =
          std::all_of(bytes.begin() + VolumeHeader::kSize, bytes.end(),
                      [](std::byte b) { return b == std::byte{0}; });
    }
    seen.push_back(now);
  };
  Volume::s_fsync_hook_for_test.store(&look);

  // The other eviction mode: same file, initialized again.
  auto volume = make_volume(dir.path(), false, /*retain=*/true);
  SECTION("the directories are flushed before the new header is written") {
    REQUIRE(volume->open().has_value());
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].directory_zeroed);
    CHECK(seen[0].chunks == 0);
    CHECK(seen[1].chunks != 0);
    CHECK(text_of(*volume, CacheKey("old")) == "(none)");
  }
  SECTION("a flush that fails fails the open, and the next one starts over") {
    // EBADF: what a failed flush can look like on Windows.
    Volume::s_fsync_errno_for_test.store(GENERATE(EIO, ENOSPC, EBADF));
    auto opened = volume->open();
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error() == CacheError::IoError);
    Volume::s_fsync_errno_for_test.store(0);
    REQUIRE(volume->open().has_value());
    CHECK(text_of(*volume, CacheKey("old")) == "(none)");
  }
  SECTION("a filesystem without fsync still opens") {
    Volume::s_fsync_errno_for_test.store(EINVAL);
    CHECK(volume->open().has_value());
  }
}

#endif  // !_WIN32
