// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Starting a cache under unusual conditions: threads that cannot be started,
// a caller with its own signal handling, a volume another process has open,
// what a killed process left behind, and extreme intervals.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#include "core/mmap_directory.hpp"
#include "core/thread_start.hpp"
#include "core/volume.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/config.hpp"
#include "cyclone/key.hpp"
#include "optimization/optimization_engine.hpp"
#include "support/spawned_peer.hpp"
#include "support/temp_cache.hpp"

#ifdef _WIN32
#include <io.h>
#else
#include <pthread.h>
#include <unistd.h>

#include <csignal>
#endif
#ifdef __linux__
#include <dirent.h>
#endif

using namespace cyclone;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

namespace {

constexpr size_t kVolumeSize = size_t{4} << 20;
constexpr Ms kPeerDeadline{60000};

std::vector<std::byte> body(size_t size = 1024) {
  return std::vector<std::byte>(size, std::byte{0x5A});
}

template <typename Store>
bool put(Store &store, const std::string &key) {
  const auto data = body();
  auto handle = store.write_sync(CacheKey(key), data.size());
  return handle.has_value() && handle->write_sync(data).has_value() &&
         handle->close_sync().has_value();
}

MultiProcessConfig multi_process() {
  MultiProcessConfig mp;
  mp.set_enabled(true).set_process_index(0).set_total_processes(1);
  return mp;
}

// A cache with every kind of background thread: the hit flusher, the
// directory syncer, two optimization workers and their monitor.
constexpr int kLibraryThreads = 5;
CacheConfig all_threads() {
  CacheConfig config;
  config.set_multi_process(0, 1);
  config.optimization_config.enabled = true;
  config.optimization_config.min_threads = 2;
  config.optimization_config.max_threads = 2;
  return config;
}

// What the process writes to stderr during the lifetime of this object.
class CapturedStderr {
 public:
  explicit CapturedStderr(std::string path) : _path(std::move(path)) {
    std::fflush(stderr);
    _file = std::fopen(_path.c_str(), "w");
    REQUIRE(_file != nullptr);
#ifdef _WIN32
    _saved = _dup(2);
    _dup2(_fileno(_file), 2);
#else
    _saved = ::dup(2);
    ::dup2(::fileno(_file), 2);
#endif
  }
  ~CapturedStderr() { restore(); }
  CapturedStderr(const CapturedStderr &) = delete;
  CapturedStderr &operator=(const CapturedStderr &) = delete;

  std::string text() {
    restore();
    std::ifstream in(_path);
    return {std::istreambuf_iterator<char>(in), {}};
  }

 private:
  void restore() {
    if (_file == nullptr) {
      return;
    }
    std::fflush(stderr);
#ifdef _WIN32
    _dup2(_saved, 2);
    _close(_saved);
#else
    ::dup2(_saved, 2);
    ::close(_saved);
#endif
    std::fclose(_file);
    _file = nullptr;
  }

  std::string _path;
  std::FILE *_file = nullptr;
  int _saved = -1;
};

size_t count_of(const std::string &text, const std::string &what) {
  size_t n = 0;
  for (size_t at = text.find(what); at != std::string::npos;
       at = text.find(what, at + what.size())) {
    ++n;
  }
  return n;
}

}  // namespace

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------

TEST_CASE("A cache cannot be moved", "[lifecycle]") {
  // The optimization engine and the background threads hold its address.
  STATIC_REQUIRE_FALSE(std::is_move_constructible_v<Cache>);
  STATIC_REQUIRE_FALSE(std::is_move_assignable_v<Cache>);
}

TEST_CASE("start() reports a thread that cannot be started and can be retried",
          "[lifecycle][threads]") {
  for (int nth = 0; nth < kLibraryThreads; ++nth) {
    for (const bool retry : {false, true}) {
      CAPTURE(nth, retry);
      TempCacheDir tmp("thread_start");
      auto created = Cache::create(all_threads());
      REQUIRE(created.has_value());
      Cache &cache = **created;
      REQUIRE(cache.add_volume(tmp.path(), kVolumeSize).has_value());

      g_fail_thread_start_for_test.store(nth);
      std::expected<void, CacheError> started;
      CHECK_NOTHROW(started = cache.start());
      REQUIRE(g_fail_thread_start_for_test.exchange(-1) == -1);  // it fired
      REQUIRE_FALSE(started.has_value());
      CHECK(started.error() == CacheError::InternalError);
      CHECK_FALSE(cache.is_running());
      CHECK_FALSE(cache.read_sync(CacheKey("k")).has_value());

      if (retry) {
        REQUIRE(cache.start().has_value());
        CHECK(put(cache, "k"));
        CHECK(cache.read_sync(CacheKey("k")).has_value());
        CHECK(cache.optimization_engine()->is_running());
        cache.stop();
      }
      // Otherwise the destructor runs on the cache that did not start.
    }
  }
}

#ifndef _WIN32
TEST_CASE("Starting a cache leaves the caller's signal mask alone",
          "[lifecycle][threads][signals]") {
  sigset_t block;
  sigset_t original;
  sigemptyset(&block);
  sigaddset(&block, SIGUSR2);
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &block, &original) == 0);

  const auto mask_is_the_callers = [] {
    sigset_t now;
    ::pthread_sigmask(SIG_SETMASK, nullptr, &now);
    return sigismember(&now, SIGUSR2) == 1 && sigismember(&now, SIGTERM) == 0 &&
           sigismember(&now, SIGHUP) == 0 && sigismember(&now, SIGCHLD) == 0;
  };
  // -1: every thread starts.
  for (int nth = -1; nth < kLibraryThreads; ++nth) {
    CAPTURE(nth);
    TempCacheDir tmp("sigmask");
    auto created = Cache::create(all_threads());
    REQUIRE(created.has_value());
    REQUIRE((*created)->add_volume(tmp.path(), kVolumeSize).has_value());
    g_fail_thread_start_for_test.store(nth);
    CHECK((*created)->start().has_value() == (nth < 0));
    g_fail_thread_start_for_test.store(-1);
    CHECK(mask_is_the_callers());
  }
  ::pthread_sigmask(SIG_SETMASK, &original, nullptr);
}
#endif

#ifdef __linux__
namespace {

std::set<std::string> thread_ids() {
  std::set<std::string> ids;
  if (DIR *dir = ::opendir("/proc/self/task")) {
    while (const dirent *entry = ::readdir(dir)) {
      if (entry->d_name[0] != '.') {
        ids.insert(entry->d_name);
      }
    }
    ::closedir(dir);
  }
  return ids;
}

// The signals thread `id` blocks, bit n - 1 for signal n.
uint64_t blocked_signals(const std::string &id) {
  std::ifstream status("/proc/self/task/" + id + "/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.starts_with("SigBlk:")) {
      return std::stoull(line.substr(7), nullptr, 16);
    }
  }
  return 0;
}

}  // namespace

TEST_CASE("Library threads take none of the process's signals",
          "[lifecycle][threads][signals]") {
  // A server that blocks its signals after opening the cache, and then waits
  // for them, must not lose one to a library thread.
  TempCacheDir tmp("sigblk");
  auto created = Cache::create(all_threads());
  REQUIRE(created.has_value());
  REQUIRE((*created)->add_volume(tmp.path(), kVolumeSize).has_value());
  const auto before = thread_ids();
  REQUIRE((*created)->start().has_value());

  int library_threads = 0;
  for (const auto &id : thread_ids()) {
    if (before.contains(id)) {
      continue;
    }
    ++library_threads;
    // The C library, or a sanitizer's, blocks every signal in a thread that
    // is still starting: wait until this one has its own mask.
    uint64_t blocked = blocked_signals(id);
    const auto deadline = Clock::now() + Ms{10000};
    while (((blocked >> (SIGSEGV - 1)) & 1U) != 0 && Clock::now() < deadline) {
      std::this_thread::sleep_for(Ms{1});
      blocked = blocked_signals(id);
    }
    const auto blocks = [blocked](int sig) {
      return ((blocked >> (sig - 1)) & 1U) != 0;
    };
    for (const int sig : {SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGCHLD, SIGUSR1,
                          SIGUSR2, SIGALRM, SIGIO, SIGWINCH}) {
      CAPTURE(sig);
      CHECK(blocks(sig));
    }
    // A crash handler still gets the faults of these threads.
    for (const int sig :
         {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGSYS}) {
      CAPTURE(sig);
      CHECK_FALSE(blocks(sig));
    }
  }
  CHECK(library_threads == kLibraryThreads);
  (*created)->stop();
}
#endif  // __linux__

TEST_CASE("The longest directory sync interval means hardly ever, not always",
          "[lifecycle][threads][config]") {
  TempCacheDir tmp("sync_interval");
  CacheConfig config;
  config.set_multi_process(0, 1);
  config.enable_hit_tracking = false;
  config.set_directory_sync_interval(Ms::max());
  auto created = Cache::create(config);
  REQUIRE(created.has_value());
  REQUIRE((*created)->add_volume(tmp.path(), kVolumeSize).has_value());

  REQUIRE((*created)->start().has_value());
  std::this_thread::sleep_for(Ms{300});
  CHECK((*created)->stats().directory_syncs == 0);
  (*created)->stop();
}

// ---------------------------------------------------------------------------
// Another process has the volume open
// ---------------------------------------------------------------------------

TEST_CASE("A second opener without multi-process mode is told, not refused",
          "[lifecycle][volume][overlap]") {
  const std::string warning = "already has volume";
  TempCacheDir tmp("overlap");
  VolumeConfig config;
  config.path = tmp.path();
  config.size = kVolumeSize;

  const auto open_said = [&](Volume &volume) {
    CapturedStderr captured(tmp.path("stderr.txt"));
    const bool opened = volume.open().has_value();
    const std::string text = captured.text();
    CHECK(opened);
    return count_of(text, warning);
  };

  Volume first(config, MultiProcessConfig{});
  CHECK(open_said(first) == 0);  // creates the file
  {
    Volume second(config, MultiProcessConfig{});
    CHECK(open_said(second) == 1);
    Volume third(config, MultiProcessConfig{});
    CHECK(open_said(third) == 1);
    CHECK(put(third, "k"));
  }
  first.close();
  CHECK(open_said(first) == 0);  // alone again, on an existing file
  first.close();

  // Processes that share a volume in multi-process mode are what it is for.
  VolumeConfig shared = config;
  shared.path = tmp.path("shared.dat");
  Volume one(shared, multi_process());
  CHECK(open_said(one) == 0);
  Volume two(shared, multi_process());
  CHECK(open_said(two) == 0);
}

// ---------------------------------------------------------------------------
// What a killed process left behind
// ---------------------------------------------------------------------------

namespace {

// The write lock of the volume's first stripe: {lock byte, generation}.
std::pair<uint8_t, uint16_t> write_lock_of(const std::string &file) {
  std::ifstream in(file, std::ios::binary);
  MmapDirectory::Header header{};
  in.seekg(static_cast<std::streamoff>(VolumeHeader::kSize));
  in.read(reinterpret_cast<char *>(&header), sizeof(header));
  REQUIRE(in.good());
  return {header.write_lock, header.write_lock_gen};
}

}  // namespace

TEST_CASE("The first write after a crash does not wait for the dead writer",
          "[lifecycle][crash][writelock][multiprocess]") {
  VolumeConfig config;
  config.size = kVolumeSize;
  std::optional<TempCacheDir> tmp;
  uint8_t held = 0;
  uint16_t generation = 0;
  int dead_slot = 0;
  // This process claims slot 0 below.  A dead writer that had that slot
  // would look alive, so take one that had another (1 in 251 has not).
  for (int attempt = 0; attempt < 4 && dead_slot == 0; ++attempt) {
    tmp.emplace("dead_writer");
    config.path = tmp->path();
    SpawnedPeer peer;
    REQUIRE(peer.spawn(CYCLONE_TEST_PEER_EXE,
                       {"fill", config.path, std::to_string(kVolumeSize)}));
    REQUIRE(peer.wait_ready(kPeerDeadline) == "READY");
    peer.kill();  // inside the fill, holding the write lock
    std::tie(held, generation) = write_lock_of(config.path);
    REQUIRE(held != 0);
    dead_slot = MmapDirectory::write_lock_slot_for_test(held, generation);
  }
  if (dead_slot == WriterLiveness::kNoSlot) {
    SKIP("no byte-range locks here: nothing can prove the writer dead");
  }
  REQUIRE(dead_slot != 0);

  Volume volume(config, multi_process());
  WriterLiveness::s_slots_for_test.store(1);
  const bool opened = volume.open().has_value();
  WriterLiveness::s_slots_for_test.store(0);
  REQUIRE(opened);
  // Released by a recovery, not by starting the volume over.
  CHECK(write_lock_of(config.path).first == 0);
  CHECK(write_lock_of(config.path).second > generation);

  REQUIRE(put(volume, "after"));
  CHECK(volume.stats().write_lock_force_releases == 0);
  CHECK(volume.stats().write_lock_escalation_takeovers == 0);
  volume.close();
}

TEST_CASE("A live writer keeps its lock when another process opens the volume",
          "[lifecycle][crash][writelock][multiprocess]") {
  TempCacheDir tmp("live_writer");
  SpawnedPeer peer;
  REQUIRE(peer.spawn(CYCLONE_TEST_PEER_EXE,
                     {"fill", tmp.path(), std::to_string(kVolumeSize)}));
  REQUIRE(peer.wait_ready(kPeerDeadline) == "READY");

  VolumeConfig config;
  config.path = tmp.path();
  config.size = kVolumeSize;
  const auto before = write_lock_of(config.path);
  REQUIRE(before.first != 0);
  Volume volume(config, multi_process());
  REQUIRE(volume.open().has_value());
  CHECK(write_lock_of(config.path) == before);
  volume.close();
}

// ---------------------------------------------------------------------------
// Which file an open without a size takes
// ---------------------------------------------------------------------------

TEST_CASE("After a resize and back, an unsized open finds the file in use",
          "[lifecycle][volume][unsized]") {
  TempCacheDir tmp("resize_back");
  const auto serve = [&](size_t size, const std::string &key) {
    auto created = Cache::create(CacheConfig{}.set_multi_process(0, 1));
    REQUIRE(created.has_value());
    REQUIRE((*created)->add_volume(tmp.path(), size).has_value());
    REQUIRE((*created)->start().has_value());
    REQUIRE(put(**created, key));
    const std::string file = (*created)->volume_files().at(0).file_path;
    (*created)->stop();
    std::this_thread::sleep_for(Ms{50});  // past the clock's granularity
    return file;
  };
  const std::string a = serve(kVolumeSize, "one");
  const std::string b = serve(2 * kVolumeSize, "two");
  REQUIRE(a != b);
  REQUIRE(serve(kVolumeSize, "three") == a);
  CHECK(resolve_unsized_cache_path(tmp.path()) == a);
}

#ifdef _WIN32
TEST_CASE("A volume path that is not UTF-8 is refused, not thrown",
          "[lifecycle][config][windows]") {
  auto created = Cache::create(CacheConfig{});
  REQUIRE(created.has_value());
  std::expected<void, CacheError> added;
  CHECK_NOTHROW(
      added = (*created)->add_volume("C:\\caf\xE9\\cyclone.dat", kVolumeSize));
  REQUIRE_FALSE(added.has_value());
  CHECK(added.error() == CacheError::InvalidConfiguration);
}
#endif
