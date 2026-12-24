// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.
//
// libFuzzer target: the public C API entry points that consume external bytes.
//
// Attack surface: cyclone_cache_write / read / read_data / exists / delete /
// stats and their _tier variants -- the boundary an embedder (nginx, IIS, ...)
// drives with attacker-influenced keys and payloads.  Two live caches are
// created ONCE in a temp directory, one without and one with a small tier; each
// fuzz input is decoded into a SEQUENCE of operations against them (the high
// bit of an operation picks the cache), so the fuzzer can find
// write-then-read / delete-then-read ordering bugs
// as well as raw input-handling faults.  The whole read/write stack --
// CacheKey construction, document serialization, directory insert/probe,
// document deserialization on read-back -- runs under ASan/UBSan.
//
// Invariants:
//   - no crash / no UB for any input;
//   - a handle returned by cyclone_cache_read must expose a self-consistent
//     (data, data_len) pair whose bytes are all addressable;
//   - ROUND-TRIP ORACLE: executions are single-threaded and the cache is
//     private to this process, so a shadow map of (tier, key) -> last
//     successfully written value is sound (eviction and wrap loss can turn a
//     hit into a MISS, never into a WRONG hit).  Any read hit whose bytes
//     differ from the shadow value is a served-garbage fault -> trap.  The
//     tiers are separate keyspaces, so this also catches a write or a read
//     that ends up in the wrong one (a delete there only causes a miss).
//
// The persistent caches are torn down via atexit so LSan's end-of-process leak
// check sees no reachable-by-design allocations and stays enabled for real
// leaks.

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>

#include "cyclone/cyclone_c.h"

namespace {

// Minimal, dependency-free byte-stream reader over the fuzz input.
class Reader {
 public:
  Reader(const uint8_t *data, size_t size) : _data(data), _size(size) {}

  bool empty() const { return _pos >= _size; }

  uint8_t u8() {
    if (_pos >= _size) {
      return 0;
    }
    return _data[_pos++];
  }

  // Consume up to `max` bytes, length prefixed by one byte.
  std::string bytes(size_t max) {
    size_t want = u8() % (max + 1);
    size_t avail = _size - _pos;
    size_t n = want < avail ? want : avail;
    std::string out(reinterpret_cast<const char *>(_data + _pos), n);
    _pos += n;
    return out;
  }

 private:
  const uint8_t *_data;
  size_t _size;
  size_t _pos = 0;
};

// One live cache with its shadow oracle.
struct Instance {
  CycloneCacheHandle *cache = nullptr;
  bool small_tier = false;

  // (tier, key) -> last value whose write returned CYCLONE_OK.  Erased on
  // successful delete.  Keys absent from the map are not checked (a hit for
  // one can only come from a prior exec whose map entry persisted -- the map is
  // static too, so absence means we never confirmed a commit).
  std::map<std::pair<CycloneTier, std::string>, std::string> shadow;

  // Without a small tier its operations fall back to the default keyspace.
  std::pair<CycloneTier, std::string> slot(CycloneTier tier,
                                           const std::string &key) const {
    return {small_tier ? tier : CYCLONE_TIER_DEFAULT, key};
  }
};

Instance g_plain;
Instance g_tiered;

void destroy_caches() {
  for (Instance *instance : {&g_plain, &g_tiered}) {
    if (instance->cache != nullptr) {
      cyclone_cache_destroy(instance->cache);
      instance->cache = nullptr;
    }
  }
}

CycloneCacheHandle *create_cache(const std::string &name, uint64_t size,
                                 uint32_t small_tier_percent) {
  // pid-unique: parallel fuzz jobs must not share a cache file.
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      ("cyclone_fuzz_capi_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::string path = (dir / name).string();
  std::remove(path.c_str());

  CycloneCacheConfig cfg{};
  cfg.cache_path = path.c_str();
  cfg.cache_size_bytes = size;
  cfg.ram_cache_size_bytes = uint64_t{4} * 1024 * 1024;
  cfg.enable_checksum = 1;
  cfg.num_segments = 4;
  cfg.small_tier_percent = small_tier_percent;

  CycloneCacheHandle *cache = nullptr;
  const CycloneError err = cyclone_cache_create(&cfg, &cache);
  if (err != CYCLONE_OK) {
    // Returning would make every input a no-op and the run a false pass.
    std::fprintf(stderr, "fuzz_c_api: cannot create %s: error %d\n",
                 path.c_str(), static_cast<int>(err));
    std::abort();
  }
  return cache;
}

void ensure_caches() {
  static const bool ready = [] {
    std::atexit(destroy_caches);
    g_plain.cache = create_cache("cache.dat", uint64_t{16} * 1024 * 1024, 0);
    // The smallest size that holds a stripe of each tier; the file is sparse.
    g_tiered.cache =
        create_cache("tiered.dat", uint64_t{260} * 1024 * 1024, 50);
    if (cyclone_cache_small_tier_active(g_plain.cache) != 0 ||
        cyclone_cache_small_tier_active(g_tiered.cache) == 0) {
      // Without the tier the run would silently test less than it claims.
      std::fprintf(stderr, "fuzz_c_api: unexpected small tier state\n");
      std::abort();
    }
    g_tiered.small_tier = true;
    return true;
  }();
  (void)ready;
}

void write(Instance &instance, CycloneTier tier, const std::string &key,
           const std::string &val) {
  const CycloneError err =
      tier == CYCLONE_TIER_DEFAULT
          ? cyclone_cache_write(instance.cache, key.data(), key.size(),
                                val.data(), val.size())
          : cyclone_cache_write_tier(instance.cache, key.data(), key.size(),
                                     val.data(), val.size(), tier);
  if (err == CYCLONE_OK && !key.empty()) {
    instance.shadow[instance.slot(tier, key)] = val;
  }
}

// read + read_data, checked against the shadow oracle
void read(Instance &instance, CycloneTier tier, const std::string &key) {
  CycloneReadHandle *rh = nullptr;
  const CycloneError err =
      tier == CYCLONE_TIER_DEFAULT
          ? cyclone_cache_read(instance.cache, key.data(), key.size(), &rh)
          : cyclone_cache_read_tier(instance.cache, key.data(), key.size(),
                                    tier, &rh);
  if (err != CYCLONE_OK || rh == nullptr) {
    return;
  }
  const char *out = nullptr;
  size_t out_len = 0;
  if (cyclone_cache_read_data(rh, &out, &out_len) == CYCLONE_OK &&
      out != nullptr) {
    volatile char sink = 0;
    for (size_t i = 0; i < out_len; ++i) {
      sink = out[i];  // ASan: every returned byte must be addressable
    }
    (void)sink;
    auto it = instance.shadow.find(instance.slot(tier, key));
    if (it != instance.shadow.end() &&
        (out_len != it->second.size() ||
         std::memcmp(out, it->second.data(), out_len) != 0)) {
      __builtin_trap();  // hit served bytes != last committed write
    }
  }
  cyclone_cache_read_close(rh);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  ensure_caches();

  Reader r(data, size);

  // Drive a bounded sequence of operations from this single input.
  for (int step = 0; step < 16 && !r.empty(); ++step) {
    const uint8_t selector = r.u8();
    Instance &instance = (selector & 0x80) != 0 ? g_tiered : g_plain;
    CycloneCacheHandle *cache = instance.cache;
    const uint8_t op = (selector & 0x7F) % 9;
    std::string key = r.bytes(64);

    switch (op) {
      case 0:
        write(instance, CYCLONE_TIER_DEFAULT, key, r.bytes(4096));
        break;
      case 1:
        read(instance, CYCLONE_TIER_DEFAULT, key);
        break;
      case 2:  // exists
        (void)cyclone_cache_exists(cache, key.data(), key.size());
        break;
      case 3:  // delete
        if (cyclone_cache_delete(cache, key.data(), key.size()) == CYCLONE_OK) {
          instance.shadow.erase(instance.slot(CYCLONE_TIER_DEFAULT, key));
        }
        break;
      case 4:  // tier-routed write
        write(instance, CYCLONE_TIER_SMALL, key, r.bytes(1024));
        break;
      case 5: {  // stats
        CycloneCacheStats stats{};
        (void)cyclone_cache_stats(cache, &stats);
        break;
      }
      case 6:  // tier-routed read
        read(instance, CYCLONE_TIER_SMALL, key);
        break;
      case 7:  // tier-routed exists
        (void)cyclone_cache_exists_tier(cache, key.data(), key.size(),
                                        CYCLONE_TIER_SMALL);
        break;
      case 8:  // tier-routed delete
        if (cyclone_cache_delete_tier(cache, key.data(), key.size(),
                                      CYCLONE_TIER_SMALL) == CYCLONE_OK) {
          instance.shadow.erase(instance.slot(CYCLONE_TIER_SMALL, key));
        }
        break;
      default:
        break;
    }
  }

  return 0;
}
