// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.
//
// Concurrent read scaling microbenchmark.
// Populates a fully RAM-resident cache, then measures aggregate random-read
// throughput as thread count rises.  The working set is page-cache-resident
// via the persistent mmap (note: Cache::read_sync never populates the CLFUS
// RAM tier — only the alternate read path puts — so even with the RAM tier
// on, every read exercises the miss side of CLFUS plus the volume path).
// The "alternate" mode reads through Cache::read_alternate_sync instead, which
// does fill the RAM tier: with the working set inside it the table shows the
// RAM hit path, and the hit rate column says how much of it.  Use 1 entry for
// a single hot key, many for a spread; "ramoff" gives the comparison.
//
// Usage: concurrent_read_bench [entries] [content bytes] [seconds per point]
//        [threads, 0 = sweep] [volume MB] [ramon|ramoff]
//        [retain|flush|default] [plain|alternate]
// No I/O in the hot path, so flat or collapsing throughput => read-path
// contention, not storage.  Compare the per-binary scaling%% column across
// builds — and quote 1T alongside: single-thread wins (e.g. the CRC
// validation-cache sizing) and multi-thread scaling wins are separate
// effects.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "cyclone/alternate.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/key.hpp"

using namespace cyclone;

namespace {
std::string make_temp_volume(size_t size_mb) {
  std::string path =
      (std::filesystem::temp_directory_path() / "cyclone_concur_bench.dat")
          .string();
  std::remove(path.c_str());
  FILE *f = std::fopen(path.c_str(), "wb");
  if (f) {
    std::fseek(f, static_cast<long>(size_mb * 1024 * 1024 - 1), SEEK_SET);
    std::fputc(0, f);
    std::fclose(f);
  }
  return path;
}
}  // namespace

int main(int argc, char *argv[]) {
  size_t num_entries = 20000;
  size_t content_size = 512;
  double seconds_per_point = 3.0;
  size_t cache_size_mb = 512;
  if (argc > 1) num_entries = std::stoul(argv[1]);
  if (argc > 2) content_size = std::stoul(argv[2]);
  if (argc > 3) seconds_per_point = std::stod(argv[3]);
  int fixed_threads = (argc > 4) ? std::stoi(argv[4]) : 0;
  if (argc > 5) cache_size_mb = std::stoul(argv[5]);
  bool ram_off = (argc > 6) && std::string(argv[6]) == "ramoff";
  // Optional 7th argument: "retain" / "flush" picks the eviction mode
  // (default: the library default).
  const std::string mode_arg = argc > 7 ? std::string(argv[7]) : "";
  const bool alternate = argc > 8 && std::string(argv[8]) == "alternate";

  std::cout << "Concurrent read scaling benchmark\n"
            << "  entries=" << num_entries << " content=" << content_size
            << "B (working set ~"
            << (num_entries * content_size) / (size_t{1024} * 1024)
            << " MB, RAM-resident), seconds/point=" << seconds_per_point
            << "\n  reads through "
            << (alternate ? "read_alternate_sync" : "read_sync") << "\n\n";

  std::cout << "  volume=" << cache_size_mb << " MB (stripe floor 128MB => ~"
            << (cache_size_mb / 128 > 0 ? cache_size_mb / 128 : 1)
            << " stripes)\n\n";
  std::string cache_path = make_temp_volume(cache_size_mb);
  CacheConfig config;  // default: 256 MB CLFUS RAM cache, num_segments=4
  if (mode_arg == "retain" || mode_arg == "flush") {
    config.wrap_retention = mode_arg == "retain";
  }
  std::cout << "  wrap retention " << (config.wrap_retention ? "ON" : "OFF")
            << "\n";
  if (ram_off) {
    config.ram_cache_size = 0;
    std::cout << "  RAM cache DISABLED (volume-only path, matches mps)\n";
  }
  auto cache_result = Cache::create(config);
  if (!cache_result.has_value()) {
    std::cerr << "create failed\n";
    return 1;
  }
  auto &cache = *cache_result;
  VolumeConfig vol_config;
  vol_config.path = cache_path;
  vol_config.size = cache_size_mb * 1024 * 1024;
  if (!cache->add_volume(vol_config).has_value()) {
    std::cerr << "add_volume failed\n";
    return 1;
  }
  if (!cache->start().has_value()) {
    std::cerr << "start failed\n";
    return 1;
  }

  std::vector<std::byte> content(content_size, std::byte{0xAB});
  for (size_t i = 0; i < num_entries; ++i) {
    CacheKey key("bench-key-" + std::to_string(i));
    auto wh = cache->write_sync(key, content.size());
    if (wh.has_value()) {
      wh->write_sync(std::span<const std::byte>(content));
      wh->close_sync();
    }
  }
  const DefaultStorageSelector selector;
  const AlternateSelectionContext ctx;
  auto read_one = [&](const CacheKey &key) {
    auto rh = alternate ? cache->read_alternate_sync(key, selector, ctx)
                        : cache->read_sync(key);
    if (rh.has_value()) {
      [[maybe_unused]] auto c = rh->content();
      return true;
    }
    return false;
  };
  // Two passes: the RAM tier may admit an object only once it was seen before.
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < num_entries; ++i) {
      (void)read_one(CacheKey("bench-key-" + std::to_string(i)));
    }
  }

  // Precompute the keys: building a CacheKey from a std::string
  // concatenation inside the hot loop allocates per read, and that
  // allocator traffic flattens every configuration equally (it hid the
  // real scaling signal entirely on macOS's xzone allocator).  The hot
  // loop below must stay zero-allocation.
  std::vector<CacheKey> keys;
  keys.reserve(num_entries);
  for (size_t i = 0; i < num_entries; ++i) {
    keys.emplace_back("bench-key-" + std::to_string(i));
  }

  struct Point {
    double reads_per_sec = 0.0;
    double ram_hit_percent = 0.0;
  };
  auto run_point = [&](int nthreads) -> Point {
    const CacheStats before = cache->stats();
    std::atomic<bool> go{false}, stop{false};
    std::vector<uint64_t> counts(nthreads, 0);
    std::vector<std::thread> threads;
    threads.reserve(nthreads);
    for (int t = 0; t < nthreads; ++t) {
      threads.emplace_back([&, t]() {
        std::mt19937 rng(1000 + t);
        std::uniform_int_distribution<size_t> dist(0, num_entries - 1);
        while (!go.load(std::memory_order_acquire)) {
        }
        uint64_t local = 0;
        while (!stop.load(std::memory_order_relaxed)) {
          if (read_one(keys[dist(rng)])) {
            ++local;
          }
        }
        counts[t] = local;
      });
    }
    auto start = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    std::this_thread::sleep_for(
        std::chrono::duration<double>(seconds_per_point));
    stop.store(true, std::memory_order_relaxed);
    for (auto &th : threads) th.join();
    double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    uint64_t total = 0;
    for (auto c : counts) total += c;
    const CacheStats after = cache->stats();
    const uint64_t ram_hits = after.ram_cache_hits - before.ram_cache_hits;
    Point point;
    point.reads_per_sec = static_cast<double>(total) / secs;
    if (total != 0) {
      point.ram_hit_percent =
          100.0 * static_cast<double>(ram_hits) / static_cast<double>(total);
    }
    return point;
  };

  if (fixed_threads > 0) {
    const Point point = run_point(fixed_threads);
    std::printf("fixed %d threads: %.0f reads/sec, %.1f%% RAM hits\n",
                fixed_threads, point.reads_per_sec, point.ram_hit_percent);
    return 0;
  }
  std::printf("%8s %16s %12s %10s %10s\n", "threads", "reads/sec", "vs 1T",
              "scaling%", "RAM hit%");
  double base = 0.0;
  for (int nt : {1, 2, 4, 8, 16, 32, 64}) {
    if (nt > 2 * (int)std::thread::hardware_concurrency()) break;
    const Point point = run_point(nt);
    const double rps = point.reads_per_sec;
    if (nt == 1) base = rps;
    double speedup = rps / base;
    std::printf("%8d %16.0f %11.2fx %9.0f%% %9.1f%%\n", nt, rps, speedup,
                100.0 * speedup / nt, point.ram_hit_percent);
  }
  std::cout << "\n(scaling% ~100 = linear scaling; collapsing scaling% = lock "
               "contention)\n";
  return 0;
}
