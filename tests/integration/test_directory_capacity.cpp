// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Directory capacity scaled with the stripe (volume format 10): each stripe's
// directory has directory_buckets_for(base stripe size, tier) buckets of four
// entries, so a volume runs out of space before it runs out of entries for
// the mean entry size its tier targets (512 bytes on the small-object tier,
// 4 KiB on default volumes).  Also the per-tier statistics that show it.

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/volume.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/key.hpp"

#ifdef _WIN32
#include <process.h>
#define DC_GETPID _getpid
#else
#include <unistd.h>
#define DC_GETPID getpid
#endif

using namespace cyclone;

namespace {

constexpr size_t kMiB = static_cast<size_t>(1024 * 1024);

// The smallest round size with both tiers: a small tier of one 128 MiB stripe
// and a default volume of at least that size.  Creating a volume writes the
// whole file on Windows, so the tests do not use a larger one.
constexpr size_t kTwoTierSize = 257 * kMiB;

class TempDir {
 public:
  TempDir() {
    static std::atomic<int> counter{0};
    _dir = std::filesystem::temp_directory_path() /
           ("cyclone_dircap_" + std::to_string(DC_GETPID()) + "_" +
            std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
    std::filesystem::create_directories(_dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }
  TempDir(const TempDir &) = delete;
  TempDir &operator=(const TempDir &) = delete;
  [[nodiscard]] std::string path(const std::string &name) const {
    return (_dir / name).string();
  }

 private:
  std::filesystem::path _dir;
};

CacheConfig mp_config(uint32_t small_percent) {
  CacheConfig config;
  config.ram_cache_size = 0;
  config.set_multi_process(0, 1);
  config.set_enable_checksum(true);
  config.set_small_tier_percent(small_percent);
  return config;
}

// On-disk bytes of one document: the fixed header plus the content, rounded
// up to the 8-byte document alignment.
constexpr size_t on_disk_bytes(size_t content) {
  return (Document::kHeaderSize + content + 7) & ~size_t{7};
}

}  // namespace

TEST_CASE("Directory capacity: buckets follow the stripe and the tier",
          "[dircap]") {
  // Small tier, T = 512 B: a 128 MiB stripe gets 65,536 buckets, four times
  // the old fixed directory.
  CHECK(directory_buckets_for(kMinStripeSize, Tier::kSmall) == 65536);
  // Default volumes, T = 4 KiB: stripes below 256 MiB keep the floor ...
  CHECK(directory_buckets_for(64 * kMiB, Tier::kDefault) == 16384);
  CHECK(directory_buckets_for(256 * kMiB, Tier::kDefault) == 16384);
  // ... and a 10 GiB / 16-stripe volume's 640 MiB stripe gets 40,960.
  CHECK(directory_buckets_for(640 * kMiB, Tier::kDefault) == 40960);
  // Small stripes never drop below the floor; huge ones stop at 2^22.
  CHECK(directory_buckets_for(1 * kMiB, Tier::kSmall) == kMinDirectoryBuckets);
  if constexpr (sizeof(size_t) > 4) {
    CHECK(directory_buckets_for(static_cast<size_t>(uint64_t{1} << 40U),
                                Tier::kDefault) == kMaxDirectoryBuckets);
  }
  // A partial bucket's worth rounds up.
  CHECK(directory_buckets_for(256 * kMiB + 1, Tier::kDefault) == 16385);
}

TEST_CASE("Directory capacity: the small tier fills with small entries",
          "[dircap][smalltier][multiprocess]") {
  // Write 0.8x the small tier's data area in on-disk bytes (header
  // included), read everything back.  With the old fixed directory the
  // small tier kept 31% of 512-byte entries and 60% of 1 KiB ones.
  for (const size_t object : {size_t{512}, size_t{1024}, size_t{4096}}) {
    INFO("object size " << object);
    TempDir dir;
    auto cache = Cache::create(mp_config(10)).value();
    REQUIRE(
        cache->add_volume(dir.path("cyclone.dat"), kTwoTierSize).has_value());
    REQUIRE(cache->small_tier_active());
    REQUIRE(cache->start().has_value());

    // One 128 MiB small stripe: its data area is the stripe minus the
    // page-rounded directory.
    const size_t buckets = directory_buckets_for(kMinStripeSize, Tier::kSmall);
    const size_t dir_span =
        (MmapDirectory::required_size(buckets) + 4095) / 4096 * 4096;
    const size_t data_area = kMinStripeSize - dir_span;
    const size_t count = data_area / on_disk_bytes(object) * 8 / 10;

    const std::vector<std::byte> payload(object, std::byte{0x33});
    for (size_t i = 0; i < count; ++i) {
      auto w = cache->write_sync(CacheKey("small-" + std::to_string(i)),
                                 payload.size(), Tier::kSmall);
      REQUIRE(w.has_value());
      REQUIRE(w->write_sync(payload).has_value());
      REQUIRE(w->close_sync().has_value());
    }
    size_t hits = 0;
    for (size_t i = 0; i < count; ++i) {
      if (cache->read_sync(CacheKey("small-" + std::to_string(i)), Tier::kSmall)
              .has_value()) {
        ++hits;
      }
    }
    INFO("written " << count << ", read back " << hits);
    CHECK(hits * 10 >= count * 9);

    const CacheStats stats = cache->stats();
    CHECK(stats.small_tier.entries == hits);
    CHECK(stats.default_tier.entries == 0);
    CHECK(stats.small_tier.entries + stats.default_tier.entries ==
          stats.current_entries);
    cache->stop();
  }
}

TEST_CASE("Directory capacity: per-tier eviction counts survive the process",
          "[dircap][smalltier][multiprocess]") {
  // Overfill a small stripe's directory so buckets overflow, then open the
  // files again with a fresh Cache (as another process would): its own
  // process-local counters start at 0, the per-tier counters come from the
  // shared directory and still show every eviction.
  TempDir dir;
  const std::string path = dir.path("cyclone.dat");
  uint64_t evicted = 0;
  {
    auto cache = Cache::create(mp_config(10)).value();
    REQUIRE(cache->add_volume(path, kTwoTierSize).has_value());
    REQUIRE(cache->start().has_value());
    const std::vector<std::byte> payload(64, std::byte{0x44});
    // 1.5 entries per directory slot: many buckets overflow, the data area
    // (128 MiB) is nowhere near full.
    const size_t count =
        directory_buckets_for(kMinStripeSize, Tier::kSmall) * 4 * 3 / 2;
    for (size_t i = 0; i < count; ++i) {
      auto w = cache->write_sync(CacheKey("full-" + std::to_string(i)),
                                 payload.size(), Tier::kSmall);
      REQUIRE(w.has_value());
      REQUIRE(w->write_sync(payload).has_value());
      REQUIRE(w->close_sync().has_value());
    }
    const CacheStats stats = cache->stats();
    evicted = stats.small_tier.bucket_full_evictions +
              stats.small_tier.tag_collision_evictions;
    REQUIRE(evicted > 0);
    CHECK(stats.small_tier.bucket_full_evictions ==
          stats.bucket_full_evictions);
    CHECK(stats.small_tier.tag_collision_evictions ==
          stats.tag_collision_evictions);
    CHECK(stats.default_tier.bucket_full_evictions == 0);
    cache->stop();
  }
  {
    auto cache = Cache::create(mp_config(10)).value();
    REQUIRE(cache->add_volume(path, kTwoTierSize).has_value());
    REQUIRE(cache->start().has_value());
    const CacheStats stats = cache->stats();
    CHECK(stats.bucket_full_evictions == 0);  // process-local
    CHECK(stats.tag_collision_evictions == 0);
    CHECK(stats.small_tier.bucket_full_evictions +
              stats.small_tier.tag_collision_evictions ==
          evicted);
    cache->stop();
  }
}

TEST_CASE("Directory capacity: a header of another bucket count resets",
          "[dircap][multiprocess]") {
  TempDir dir;
  const std::string path = dir.path("cyclone.dat");
  std::string file;
  {
    auto cache = Cache::create(mp_config(0)).value();
    REQUIRE(cache->add_volume(path, 64 * kMiB).has_value());
    file = cache->volume_files().at(0).file_path;
    REQUIRE(cache->start().has_value());
    auto w = cache->write_sync(CacheKey("kept?"), 4);
    REQUIRE(w.has_value());
    const std::vector<std::byte> four(4, std::byte{1});
    REQUIRE(w->write_sync(four).has_value());
    REQUIRE(w->close_sync().has_value());
    REQUIRE(cache->read_sync(CacheKey("kept?")).has_value());
    cache->stop();
  }
  // VolumeHeader::directory_buckets: u32 at offset 24 (after magic, the two
  // version halves, creation_time and volume_size).
  static_assert(offsetof(VolumeHeader, directory_buckets) == 24);
  {
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(f.good());
    f.seekp(24);
    const uint32_t other = 2 * kMinDirectoryBuckets;
    f.write(reinterpret_cast<const char *>(&other), sizeof(other));
    REQUIRE(f.good());
  }
  {
    VolumeConfig vc;
    vc.path = path;
    vc.size = 64 * kMiB;
    vc.auto_reset_on_incompatible = false;
    auto cache = Cache::create(mp_config(0)).value();
    REQUIRE(cache->add_volume(vc).has_value());
    auto started = cache->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::IncompatibleVersion);
  }
  {
    auto cache = Cache::create(mp_config(0)).value();
    REQUIRE(cache->add_volume(path, 64 * kMiB).has_value());
    REQUIRE(cache->start().has_value());
    CHECK(cache->stats().resets_gate_verified == 1);
    CHECK_FALSE(cache->read_sync(CacheKey("kept?")).has_value());
    cache->stop();
  }
}
