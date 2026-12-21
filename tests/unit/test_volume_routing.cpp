// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Size-weighted default-volume routing (select_volume in cache.cpp): the
// volume comes from CacheKey::route_hash(), the stripe inside it from
// segment_hash(), so every volume reaches every one of its stripes, and each
// volume takes a share of keys equal to its share of the space.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "core/volume.hpp"  // route_default_volume, FastDivU64
#include "cyclone/cache.hpp"
#include "cyclone/key.hpp"
#include "support/temp_cache.hpp"

#ifdef _WIN32
#include <process.h>
#define VR_GETPID _getpid
#else
#include <unistd.h>
#define VR_GETPID getpid
#endif

using namespace cyclone;

namespace {

constexpr size_t kMiB = static_cast<size_t>(1024 * 1024);

CacheKey nth_key(size_t i) { return CacheKey("key-" + std::to_string(i)); }

// Running sums of `sizes`, as Cache::start() builds them.
std::vector<uint64_t> cumulative(const std::vector<uint64_t> &sizes) {
  std::vector<uint64_t> cum;
  uint64_t total = 0;
  for (const uint64_t s : sizes) {
    total += s;
    cum.push_back(total);
  }
  return cum;
}

size_t route(const CacheKey &key, const std::vector<uint64_t> &cum) {
  return cum.size() <= 1 ? 0 : route_default_volume(key.route_hash(), cum);
}

}  // namespace

TEST_CASE("Volume routing: every volume reaches every one of its stripes",
          "[routing]") {
  constexpr size_t kKeys = 100000;
  for (const size_t volumes : {1, 2, 3, 4, 5, 6, 7, 8, 16}) {
    for (const size_t stripes : {1, 8, 9, 15, 16}) {
      const std::vector<uint64_t> cum =
          cumulative(std::vector<uint64_t>(volumes, stripes * 32 * kMiB));
      std::vector<std::vector<bool>> seen(volumes,
                                          std::vector<bool>(stripes, false));
      for (size_t i = 0; i < kKeys; ++i) {
        const CacheKey key = nth_key(i);
        const size_t v = route(key, cum);
        REQUIRE(v < volumes);
        seen[v][key.segment_hash() % stripes] = true;
      }
      for (size_t v = 0; v < volumes; ++v) {
        for (size_t s = 0; s < stripes; ++s) {
          INFO("volumes=" << volumes << " stripes=" << stripes << " v=" << v
                          << " s=" << s);
          CHECK(seen[v][s]);
        }
      }
    }
  }
}

TEST_CASE("Volume routing: key shares follow volume sizes", "[routing]") {
  constexpr size_t kKeys = 100000;
  for (const uint64_t ratio : {uint64_t{1}, uint64_t{3}, uint64_t{10}}) {
    const std::vector<uint64_t> cum =
        cumulative({100 * kMiB, ratio * 100 * kMiB});
    size_t first = 0;
    for (size_t i = 0; i < kKeys; ++i) {
      if (route(nth_key(i), cum) == 0) {
        ++first;
      }
    }
    const double share = static_cast<double>(first) / kKeys;
    const double expected = 1.0 / static_cast<double>(1 + ratio);
    INFO("ratio 1:" << ratio << " share=" << share);
    CHECK(share > expected - 0.02);
    CHECK(share < expected + 0.02);
  }
}

TEST_CASE("Volume routing: a degenerate digest still reaches every stripe",
          "[routing]") {
  // A counter in digest bytes 0..7, zeros elsewhere (from_digest input).
  const std::vector<uint64_t> cum = cumulative({512 * kMiB, 512 * kMiB});
  std::vector<std::vector<bool>> seen(2, std::vector<bool>(16, false));
  for (uint64_t i = 0; i < 20000; ++i) {
    std::array<std::byte, CacheKey::kDigestSize> digest{};
    for (size_t b = 0; b < 8; ++b) {
      digest[b] = static_cast<std::byte>((i >> (8 * b)) & 0xFFU);
    }
    const CacheKey key = CacheKey::from_digest(digest);
    seen[route(key, cum)][key.segment_hash() % 16] = true;
  }
  for (size_t v = 0; v < 2; ++v) {
    for (size_t s = 0; s < 16; ++s) {
      INFO("v=" << v << " s=" << s);
      CHECK(seen[v][s]);
    }
  }
}

TEST_CASE("Volume routing: golden key placement", "[routing]") {
  // Pins the routing every process sharing a volume set must agree on.  A
  // change here strands every multi-volume cache's contents: do it only with
  // a format bump.  The values were cross-checked against an independent
  // model of the formula (SHA-256, XOR of the four little-endian words,
  // splitmix64 finalizer, high product with the total).
  //
  // One volume: the stripe is segment_hash() % stripes, unchanged.  Two
  // volumes of equal size: the volume index.
  const struct {
    const char *key;
    uint32_t stripe_of_16;
    size_t volume_of_2;
  } kGolden[] = {
      {"key-0", 5, 1},  {"key-1", 14, 0},      {"key-2", 12, 1},
      {"key-3", 9, 1},  {"key-4", 5, 1},       {"key-5", 4, 1},
      {"key-6", 3, 1},  {"key-7", 8, 1},       {"key-8", 14, 0},
      {"key-9", 10, 1}, {"/index.html", 1, 0}, {"a", 10, 0},
  };
  const std::vector<uint64_t> two = cumulative({512 * kMiB, 512 * kMiB});
  for (const auto &g : kGolden) {
    const CacheKey key(g.key);
    INFO(g.key << " stripe=" << key.segment_hash() % 16
               << " volume=" << route(key, two));
    CHECK(key.segment_hash() % 16 == g.stripe_of_16);
    CHECK(route(key, two) == g.volume_of_2);
  }
}

TEST_CASE("Volume routing: the portable 64x64 high product is exact",
          "[routing]") {
  std::mt19937_64 rng(42);
  for (int i = 0; i < 10000; ++i) {
    const uint64_t a = rng();
    const uint64_t b = rng();
    REQUIRE(FastDivU64::mulhi(a, b) == FastDivU64::mulhi_portable(a, b));
  }
  CHECK(FastDivU64::mulhi(~uint64_t{0}, ~uint64_t{0}) == ~uint64_t{0} - 1);
  CHECK(FastDivU64::mulhi(~uint64_t{0}, 3) == 2);
}

TEST_CASE("Volume routing: several volumes retain as much as one",
          "[routing][integration]") {
  // Both eviction modes, whatever the default is.  With retention, write
  // exactly the configured space.  In flush mode a wrap empties the stripe, so
  // at that load each stripe keeps nearly all of its keys or nearly none,
  // depending on a few keys more or less, and the total says nothing about
  // routing.  At 0.8 times the space no stripe wraps when the keys are spread
  // evenly, and stripes do as soon as a part of them is left unused.
  const bool wrap_retention = GENERATE(true, false);
  const size_t load_percent = wrap_retention ? 100 : 80;
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
                       ("cyclone_routing_" + std::to_string(VR_GETPID()));
  constexpr size_t kTotal = 256 * kMiB;
  constexpr size_t kObject = 64 * 1024;
  const std::vector<std::byte> payload(kObject, std::byte{0x5A});

  const auto retained = [&](size_t volumes) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    CacheConfig cfg;
    cfg.ram_cache_size = 0;
    cfg.wrap_retention = wrap_retention;
    auto cache = Cache::create(cfg).value();
    for (size_t v = 0; v < volumes; ++v) {
      REQUIRE(
          cache
              ->add_volume((dir / ("v" + std::to_string(v) + ".dat")).string(),
                           kTotal / volumes)
              .has_value());
    }
    REQUIRE(cache->start().has_value());
    const size_t objects = kTotal / kObject * load_percent / 100;
    for (size_t i = 0; i < objects; ++i) {
      auto w = cache->write_sync(nth_key(i), payload.size());
      REQUIRE(w.has_value());
      REQUIRE(w->write_sync(payload).has_value());
      REQUIRE(w->close_sync().has_value());
    }
    size_t hits = 0;
    for (size_t i = 0; i < objects; ++i) {
      if (cache->read_sync(nth_key(i)).has_value()) {
        ++hits;
      }
    }
    cache->stop();
    cache.reset();
    fs::remove_all(dir, ec);
    return hits;
  };

  const size_t one = retained(1);
  REQUIRE(one > 0);
  for (const size_t volumes : {size_t{2}, size_t{4}}) {
    const size_t many = retained(volumes);
    INFO("wrap retention " << wrap_retention << ": one volume kept " << one
                           << ", " << volumes << " volumes kept " << many);
    CHECK(many * 10 >= one * 9);
  }
}

TEST_CASE("Volume routing: a single volume takes every key", "[routing]") {
  TempCacheDir dir;
  CacheConfig config;
  config.ram_cache_size = 0;
  auto cache = Cache::create(config).value();
  REQUIRE(cache->add_volume(dir.path(), 64 * kMiB).has_value());
  REQUIRE(cache->volume_files().size() == 1);
  REQUIRE(cache->start().has_value());
  const std::vector<std::byte> payload(64, std::byte{0x5A});
  constexpr size_t kKeys = 1000;
  for (size_t i = 0; i < kKeys; ++i) {
    auto w = cache->write_sync(nth_key(i), payload.size());
    REQUIRE(w.has_value());
    REQUIRE(w->write_sync(payload).has_value());
    REQUIRE(w->close_sync().has_value());
  }
  for (size_t i = 0; i < kKeys; ++i) {
    CHECK(cache->read_sync(nth_key(i)).has_value());
  }
  CHECK(cache->stats().default_tier.entries == kKeys);
}
