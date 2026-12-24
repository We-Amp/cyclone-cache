// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// VolumeConfig::attach_only: an open with a size that takes exactly the file
// of that size and layout, and never creates, extends or resets one.  After a
// refusal the whole directory has to be what it was.

#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/crc32c.hpp"
#include "core/volume.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/reclaim.hpp"
#include "support/temp_cache.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace cyclone;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMiB = size_t{1024} * 1024;
constexpr size_t kSize = 10 * kMiB;
constexpr size_t kOtherSize = 12 * kMiB;

CacheConfig config_for(bool multi_process = true) {
  CacheConfig config;
  if (multi_process) {
    config.set_multi_process(0, 1);
  }
  config.set_ram_cache_size(0);
  return config;
}

std::unique_ptr<Cache> make_cache(const std::string& path, size_t size,
                                  bool attach_only,
                                  const CacheConfig& config = config_for(),
                                  bool auto_reset = true,
                                  size_t stripe_size = 0) {
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  VolumeConfig volume;
  volume.path = path;
  volume.size = size;
  volume.attach_only = attach_only;
  volume.auto_reset_on_incompatible = auto_reset;
  volume.stripe_size = stripe_size;
  REQUIRE((*cache)->add_volume(volume).has_value());
  return std::move(*cache);
}

void put(Cache& cache, const std::string& name) {
  const std::vector<std::byte> data(256, std::byte{0x5A});
  auto handle = cache.write_sync(CacheKey(name), data.size());
  REQUIRE(handle.has_value());
  REQUIRE(handle->write_sync(data).has_value());
  REQUIRE(handle->close_sync().has_value());
}

bool has(Cache& cache, const std::string& name) {
  return cache.read_sync(CacheKey(name)).has_value();
}

// A volume with the entry `key`, that nobody has open.  Returns its file.
std::string create_volume(const std::string& path, size_t size,
                          const std::string& key,
                          const CacheConfig& config = config_for(),
                          size_t stripe_size = 0) {
  auto owner = make_cache(path, size, /*attach_only=*/false, config,
                          /*auto_reset=*/true, stripe_size);
  REQUIRE(owner->start().has_value());
  put(*owner, key);
  owner->stop();
  return owner->volume_files()[0].file_path;
}

// Every name below `dir` with the length and the checksum of its content.
std::map<std::string, std::pair<uint64_t, uint32_t>> snapshot(
    const fs::path& dir) {
  std::map<std::string, std::pair<uint64_t, uint32_t>> files;
  std::vector<char> buffer(kMiB);
  for (const auto& entry : fs::recursive_directory_iterator(dir)) {
    auto& [length, crc] = files[entry.path().string()];
    if (!entry.is_regular_file()) {
      continue;
    }
    std::ifstream in(entry.path(), std::ios::binary);
    while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())),
           in.gcount() > 0) {
      const auto got = static_cast<size_t>(in.gcount());
      length += got;
      crc = crc32c_update(
          crc, std::as_bytes(std::span<const char>(buffer).first(got)));
    }
    REQUIRE(in.eof());
    REQUIRE(length == entry.file_size());
  }
  return files;
}

// Twice: a refused start must not turn the next one into a creating one.
void check_refused(Cache& cache, const fs::path& dir, CacheError error) {
  const auto before = snapshot(dir);
  for (int attempt = 0; attempt < 2; ++attempt) {
    CAPTURE(attempt);
    const auto started = cache.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == error);
    CHECK((snapshot(dir) == before));
  }
}

void overwrite(const std::string& file, uint64_t offset,
               const std::string& bytes) {
  std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
  f.seekp(static_cast<std::streamoff>(offset));
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  REQUIRE(f.good());
}

}  // namespace

TEST_CASE("attach only: no volume of this size is NotFound",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  std::string path = tmp.path();
  SECTION("empty directory") {}
  SECTION("no directory") { path = tmp.path("absent/cyclone.dat"); }
  SECTION("a volume of another size") {
    create_volume(path, kOtherSize, "other");
  }
  SECTION("a volume of the other process mode") {
    create_volume(path, kSize, "other", config_for(false));
  }
  SECTION("an empty file, as its creator makes first") {
    const std::ofstream made(
        make_cache(path, kSize, true)->volume_files()[0].file_path);
    REQUIRE(made.good());
  }
  auto cache = make_cache(path, kSize, /*attach_only=*/true);
  check_refused(*cache, tmp.dir(), CacheError::NotFound);
}

TEST_CASE("attach only: takes the file of its size, not the newest",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  const std::string file = create_volume(path, kSize, "ten");
  const std::string other = create_volume(path, kOtherSize, "twelve");
  REQUIRE(file != other);
  const bool first_is_newer = GENERATE(true, false);
  CAPTURE(first_is_newer);
  fs::last_write_time(first_is_newer ? other : file,
                      fs::file_time_type::clock::now() - std::chrono::hours(1));

  auto ten = make_cache(path, kSize, true);
  auto twelve = make_cache(path, kOtherSize, true);
  REQUIRE(ten->start().has_value());
  REQUIRE(twelve->start().has_value());
  CHECK(has(*ten, "ten"));
  CHECK_FALSE(has(*ten, "twelve"));
  CHECK(has(*twelve, "twelve"));
  CHECK_FALSE(has(*twelve, "ten"));
}

TEST_CASE("attach only: the same cache attaches once the owner is there",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  auto cache = make_cache(path, kSize, true);
  check_refused(*cache, tmp.dir(), CacheError::NotFound);

  auto owner = make_cache(path, kSize, false);
  REQUIRE(owner->start().has_value());
  put(*owner, "key");
  REQUIRE(cache->start().has_value());
  CHECK(has(*cache, "key"));
  put(*cache, "back");
  CHECK(has(*owner, "back"));
  cache->stop();
  owner->stop();

  // Started before, and the file is gone: still nothing is created.
  const std::string file = owner->volume_files()[0].file_path;
  fs::remove(file);
  check_refused(*cache, tmp.dir(), CacheError::NotFound);
  // Started before, and the file is damaged: still nothing is reset.
  create_volume(path, kSize, "key");
  overwrite(file, 0, std::string(VolumeHeader::kSize, '\0'));
  check_refused(*cache, tmp.dir(), CacheError::Corrupted);
}

TEST_CASE("attach only: a volume it cannot use is left as it is",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  const bool auto_reset = GENERATE(true, false);  // the answer is the same
  CAPTURE(auto_reset);
  CacheConfig owner_config = config_for();
  CacheConfig config = config_for();
  std::string open_path = path;
  size_t size = kSize;
  CacheError error = CacheError::Corrupted;
  std::function<void(const std::string&)> damage = [](const std::string&) {};

  SECTION("damaged header") {
    damage = [](const std::string& file) { overwrite(file, 0, "XXXX"); };
  }
  SECTION("truncated file") {
    damage = [](const std::string& file) {
      fs::resize_file(file, kSize - 4096);
    };
  }
  SECTION("shorter than a header") {
    damage = [](const std::string& file) { fs::resize_file(file, 10); };
  }
  SECTION("damaged directory of the second stripe") {
    size = 50 * kMiB;
    damage = [&](const std::string& file) {
      // Two stripes, page-aligned; the first one starts after the header.
      const uint64_t stripe = (size - VolumeHeader::kSize) / 2 / 4096 * 4096;
      overwrite(file, VolumeHeader::kSize + stripe, "XXXX");
    };
  }
  SECTION("another format number") {
    error = CacheError::IncompatibleVersion;
    damage = [](const std::string& file) {
      overwrite(file, offsetof(VolumeHeader, format_version_major),
                std::string("\x01\x00", 2));
    };
  }
  SECTION("another eviction mode") {
    error = CacheError::InvalidConfiguration;
    config.wrap_retention = !owner_config.wrap_retention;
  }
  SECTION("another process mode, given by its full name") {
    error = CacheError::InvalidConfiguration;
    owner_config = config_for(false);
    open_path.clear();
  }
  SECTION("another size, given by its full name") {
    error = CacheError::InvalidConfiguration;
    size = kOtherSize;
    open_path.clear();
  }
  const std::string file = create_volume(path, size, "key", owner_config);
  damage(file);
  auto cache =
      make_cache(open_path.empty() ? file : open_path,
                 open_path.empty() ? kSize : size, true, config, auto_reset);
  REQUIRE(cache->volume_files()[0].file_path == file);
  check_refused(*cache, tmp.dir(), error);
}

TEST_CASE("attach only: a header cannot claim a size its layout is not of",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const bool explicit_stripes = GENERATE(false, true);
  CAPTURE(explicit_stripes);
  const size_t stripe_size = explicit_stripes ? 128 * kMiB : 0;
  // More stripes than the volume has, in a file long enough for them.  The
  // explicit ones stay equally large (two become three), so that nothing but
  // their number and the size differs.
  const size_t size = (explicit_stripes ? 257 : 10) * kMiB;
  const uint64_t claimed = (explicit_stripes ? 385 : 50) * kMiB;
  const std::string file =
      create_volume(tmp.path(), size, "key", config_for(), stripe_size);
  auto cache = make_cache(tmp.path(), size, true, config_for(),
                          /*auto_reset=*/true, stripe_size);
  REQUIRE(cache->start().has_value());
  CHECK(has(*cache, "key"));
  cache->stop();

  fs::resize_file(file, claimed);
  std::string bytes;
  for (size_t i = 0; i < sizeof(claimed); ++i) {
    bytes.push_back(static_cast<char>((claimed >> (8 * i)) & 0xFF));
  }
  overwrite(file, offsetof(VolumeHeader, volume_size), bytes);
  check_refused(*cache, tmp.dir(), CacheError::InvalidConfiguration);
}

namespace {
std::function<void()> g_before_init_lock;
}  // namespace

TEST_CASE("attach only: a file removed during the open is not made again",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string file = create_volume(tmp.path(), kSize, "key");
  auto cache = make_cache(tmp.path(), kSize, true);
  bool removed = false;
  g_before_init_lock = [&] { removed = fs::remove(file); };
  Volume::s_before_init_lock_hook_for_test.store(+[] { g_before_init_lock(); });
  const auto started = cache->start();
  Volume::s_before_init_lock_hook_for_test.store(nullptr);
  g_before_init_lock = nullptr;
  REQUIRE(removed);
  REQUIRE_FALSE(started.has_value());
#ifndef _WIN32  // where the name can stay reserved until the last handle closes
  CHECK(started.error() == CacheError::NotFound);
#endif
  CHECK(snapshot(tmp.dir()).empty());
}

#ifndef _WIN32
namespace {

// Calls `step` in every open, when it has the file open and does not hold the
// init lock yet.
class DuringEachOpen {
 public:
  explicit DuringEachOpen(std::function<void()> step) {
    g_before_init_lock = std::move(step);
    Volume::s_before_init_lock_hook_for_test.store(&call);
  }
  ~DuringEachOpen() { Volume::s_before_init_lock_hook_for_test.store(nullptr); }
  DuringEachOpen(const DuringEachOpen&) = delete;
  DuringEachOpen& operator=(const DuringEachOpen&) = delete;

 private:
  static void call() {
    Volume::s_before_init_lock_hook_for_test.store(&call);  // it runs once
    g_before_init_lock();
  }
};

bool is_file(int fd, const struct stat& file) {
  struct stat st{};
  return ::fstat(fd, &st) == 0 && st.st_dev == file.st_dev &&
         st.st_ino == file.st_ino;
}

}  // namespace

TEST_CASE("An opener that only attaches pauses when the file was removed",
          "[attach][multiprocess][open][retry]") {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  const bool attach_only = GENERATE(true, false);
  CAPTURE(attach_only);
  TempCacheDir tmp;
  const std::string file = create_volume(tmp.path(), kSize, "key");
  const std::string spare = tmp.path("spare");
  auto cache = make_cache(tmp.path(), attach_only ? kSize : 0, attach_only);
  // An earlier start, which found the size in the file, changes nothing.
  REQUIRE(cache->start().has_value());
  cache->stop();

  SECTION("and counts it as a retry") {
    // Another file is there at once, but it is removed during the next open.
    const int before = Volume::s_opens_at_init_lock_for_test.load();
    const auto began = Clock::now();
    {
      const DuringEachOpen hook([&] {
        fs::copy_file(file, spare);
        fs::rename(spare, file);
      });
      const auto started = cache->start();
      REQUIRE_FALSE(started.has_value());
      CHECK(started.error() == CacheError::IoError);
    }
    CHECK(Clock::now() - began >= 100ms);
    CHECK(Volume::s_opens_at_init_lock_for_test.load() - before == 6);
    REQUIRE(cache->start().has_value());
    CHECK(has(*cache, "key"));
  }
  SECTION("and finds the file its owner made meanwhile") {
    // The file comes back once the first attempt has failed and closed its
    // descriptor.  Only when that takes longer than the pause can the start
    // still miss it, so that is tried again.
    bool found = false;
    for (int tries = 0; tries < 50 && !found; ++tries) {
      fs::copy_file(file, spare);
      struct stat removed{};
      REQUIRE(::stat(file.c_str(), &removed) == 0);
      std::atomic<int> opened{-1};
      std::atomic<bool> done{false};
      std::thread owner([&] {
        while (!done && (opened < 0 || is_file(opened, removed))) {
          std::this_thread::sleep_for(100us);
        }
        ::rename(spare.c_str(), file.c_str());
      });
      Clock::time_point removed_at;
      std::expected<void, CacheError> started;
      {
        const DuringEachOpen hook([&] {
          if (opened >= 0) {
            return;
          }
          removed_at = Clock::now();
          ::unlink(file.c_str());
          for (int fd = 0; fd < 1024 && opened < 0; ++fd) {
            if (is_file(fd, removed)) {
              opened = fd;
            }
          }
        });
        started = cache->start();
      }
      const auto took = Clock::now() - removed_at;
      done = true;
      owner.join();
      REQUIRE(opened >= 0);
      REQUIRE(took >= 20ms);
      found = started.has_value();
    }
    REQUIRE(found);
    CHECK(has(*cache, "key"));
  }
}

TEST_CASE("attach only: waits a limited time for another opener",
          "[attach][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string file = create_volume(tmp.path(), kSize, "key");
  CacheConfig config = config_for();
  config.set_open_wait_limit(std::chrono::milliseconds(50));
  auto cache = make_cache(tmp.path(), kSize, true, config);

  // The volume's init lock byte, held as another process would hold it.
  const int fd = ::open(file.c_str(), O_RDWR | O_CLOEXEC);
  REQUIRE(fd >= 0);
  struct flock lock{};
  lock.l_type = F_WRLCK;
  lock.l_whence = SEEK_SET;
  lock.l_start = 0x7FFFFFFFFFFFFFFE;
  lock.l_len = 1;
  REQUIRE(::fcntl(fd, F_OFD_SETLK, &lock) == 0);
  check_refused(*cache, tmp.dir(), CacheError::Timeout);
  ::close(fd);
  REQUIRE(cache->start().has_value());
  CHECK(has(*cache, "key"));
}
#endif

TEST_CASE("attach only: both files of a small tier must be there",
          "[attach][multiprocess][open][smalltier]") {
  TempCacheDir tmp;
  constexpr size_t kTotal = 257 * kMiB;  // about the smallest with two tiers
  CacheConfig config = config_for();
  config.set_small_tier_percent(10);
  auto cache = make_cache(tmp.path(), kTotal, true, config);
  REQUIRE(cache->small_tier_active());
  check_refused(*cache, tmp.dir(), CacheError::NotFound);

  create_volume(tmp.path(), kTotal, "key", config);
  REQUIRE(cache->start().has_value());
  CHECK(has(*cache, "key"));
  cache->stop();

  const auto files = cache->volume_files();
  REQUIRE(files.size() == 2);
  REQUIRE(files[1].tier == Tier::kSmall);
  fs::remove(files[1].file_path);
  // The first volume was open for a moment, which its directories count; its
  // file is not the same to the byte, but nothing is made, sized or emptied.
  const auto length = fs::file_size(files[0].file_path);
  const auto started = cache->start();
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::NotFound);
  CHECK(snapshot(tmp.dir()).size() == 1);
  CHECK(fs::file_size(files[0].file_path) == length);
  create_volume(tmp.path(), kTotal, "again", config);
  REQUIRE(cache->start().has_value());
  CHECK(has(*cache, "key"));
}

TEST_CASE("attach only: needs a size and multi-process mode",
          "[attach][open]") {
  TempCacheDir tmp;
  const bool multi_process = GENERATE(true, false);
  CAPTURE(multi_process);
  create_volume(tmp.path(), kSize, "key", config_for(multi_process));
  auto cache = Cache::create(config_for(multi_process));
  REQUIRE(cache.has_value());
  VolumeConfig volume;
  volume.path = tmp.path();
  volume.size = multi_process ? 0 : kSize;
  volume.attach_only = true;
  const auto added = (*cache)->add_volume(volume);
  REQUIRE_FALSE(added.has_value());
  CHECK(added.error() == CacheError::InvalidConfiguration);
  CHECK((*cache)->volume_count() == 0);
}

TEST_CASE("attach only: does not remove the owner's other files",
          "[attach][multiprocess][reclaim]") {
  TempCacheDir tmp;
  create_volume(tmp.path(), kSize, "key");
  const std::string other = create_volume(tmp.path(), kOtherSize, "other");

  SECTION("a policy is refused") {
    CacheConfig config = config_for();
    SECTION("reclaim_policy") {
      config.set_reclaim_policy(ReclaimPolicy::kSuperseded);
    }
    SECTION("gc_superseded_on_start") {
      config.set_gc_superseded_on_start(true);
    }
    auto cache = make_cache(tmp.path(), kSize, true, config);
    check_refused(*cache, tmp.dir(), CacheError::InvalidConfiguration);
  }
  SECTION("reclaim_cache_files() removes nothing") {
    const bool attach_only = GENERATE(true, false);
    auto cache = make_cache(tmp.path(), kSize, attach_only);
    REQUIRE(cache->start().has_value());
    ReclaimOptions options;
    options.include_orphans = true;
    const auto removed =
        reclaim_cache_files(tmp.dir().string(), {{cache.get()}, true}, options);
    CHECK(removed.empty() == attach_only);
    CHECK(fs::exists(other) == attach_only);
  }
}
