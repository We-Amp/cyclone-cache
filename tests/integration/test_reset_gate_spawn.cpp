// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// Spawn-based multi-process tests for the cross-process reset gate
// (src/core/volume.cpp: "the reset gate: NEVER reset under a live peer").
//
// Peers are SPAWNED as a separate cyclone-test-peer image and handshaken
// over anonymous stdin/stdout pipes (tests/support/spawned_peer.hpp), so
// these cases run on Windows -- where the gate is LockFileEx byte-range
// locks and every process is an independent lock owner (the IIS overlapped-
// recycle shape) -- and stay sanitizer-clean on POSIX (posix_spawn, no
// fork).  The fork-based corpus in test_stabilization.cpp is NOT superseded:
// fork shares ONE open file description (the nginx/Apache family-lock
// semantics), which a spawned process structurally cannot reproduce.
//
// TEARDOWN RULE (every test here): the TempCacheDir is declared FIRST
// (destroyed LAST) and every SpawnedPeer AFTER it (destroyed FIRST), so a
// peer is dead -- its mapping and handles closed -- before the directory is
// removed.  Windows will not delete a file with a live mapped section, and
// TempCacheDir's destructor swallows deletion errors (temp_cache.hpp), so
// the wrong order is a silently leaked temp dir on a persistent runner, not
// a red test.
//
// Every blocking peer interaction takes an explicit deadline and fails the
// test on expiry.  No CI lane runs ctest, so the deadlines here are the ONLY
// timeout that exists: a blocking LockFileEx/fcntl bug must surface as a red
// test in seconds, not a hung 45-minute job.

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/volume.hpp"
#include "cyclone/cache.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/key.hpp"
#include "support/spawned_peer.hpp"
#include "support/temp_cache.hpp"

#ifdef _WIN32
#include <winioctl.h>  // FSCTL_SET_SPARSE; windows.h is in spawned_peer.hpp
#endif

using namespace cyclone;

namespace {

constexpr std::chrono::milliseconds kDeadline{30000};
constexpr size_t kVolSize = static_cast<size_t>(10) * 1024 * 1024;
constexpr uint16_t kBadMajor = 0xFF;

// Lets the file grow without using disk space.  POSIX files always can.
void make_sparse([[maybe_unused]] const std::string& path) {
#ifdef _WIN32
  const HANDLE file = CreateFileW(
      std::filesystem::path(path).c_str(), GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(file != INVALID_HANDLE_VALUE);
  DWORD returned = 0;
  const BOOL sparse = DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0,
                                      nullptr, 0, &returned, nullptr);
  CloseHandle(file);
  REQUIRE(sparse);
#endif
}

// REQUIRE, never SKIP: a missing helper exe must be a red test, not silently
// reduced coverage that still looks green.
std::string peer_exe() {
  const std::string exe = CYCLONE_TEST_PEER_EXE;
  REQUIRE(std::filesystem::exists(exe));
  return exe;
}

CacheConfig mp_config() {
  CacheConfig c;
  c.set_multi_process(0, 1);
  c.set_ram_cache_size(0);
  return c;
}

// Create a cache at `path`, write `n` entries, and return the volume's actual
// on-disk (structural-fingerprint) file path via volume_files() -- the
// documented way for anything that touches the file itself.  The Cache is
// destroyed on return: no mapping and no lifetime lock survive this call.
std::string create_populated_volume(const std::string& path, int n) {
  auto cache = Cache::create(mp_config());
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, kVolSize).has_value());
  REQUIRE((*cache)->start().has_value());
  const std::vector<std::byte> data(256, std::byte{0x5A});
  for (int i = 0; i < n; ++i) {
    CacheKey k("gate-key-" + std::to_string(i));
    auto wh = (*cache)->write_sync(k, data.size());
    REQUIRE(wh.has_value());
    REQUIRE(wh->write_sync(data).has_value());
    REQUIRE(wh->close_sync().has_value());
  }
  auto files = (*cache)->volume_files();
  REQUIRE(files.size() == 1);
  (*cache)->stop();
  return files[0].file_path;
}

// Stamp / read format_version_major on a volume FILE.  VolumeHeader layout:
// magic(4) + format_version_major(2).  An fd-level write is safe ONLY while
// no process has the file mapped -- WriteFile on a range that is also
// memory-mapped is not coherent with the views on one documented Windows
// runner class (see the regression block in tests/unit/test_alternate.cpp)
// -- so every caller here stamps strictly between closes, mirroring
// test_stabilization.cpp's "refused open writes nothing" structure, never
// its stamp-under-a-live-mapped-parent one.
void stamp_major(const std::string& file, uint16_t major) {
  std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(f.is_open());
  f.seekp(4);
  f.write(reinterpret_cast<const char*>(&major), sizeof(major));
  REQUIRE(f.good());
  f.close();
}

uint16_t read_major(const std::string& file) {
  std::ifstream f(file, std::ios::in | std::ios::binary);
  REQUIRE(f.is_open());
  f.seekg(4);
  uint16_t major = 0;
  f.read(reinterpret_cast<char*>(&major), sizeof(major));
  REQUIRE(f.good());
  return major;
}

}  // namespace

// =============================================================================
// W1: two PROCESSES, same version, one volume -- both must open
// =============================================================================
// The IIS overlapped-recycle shape: an old w3wp still serving while the new
// one starts.  If the shared lifetime acquire blocks (LOCKFILE_FAIL_IMMEDIATELY
// missing), peer B never reports READY and the deadline reddens the test.
//
// Declared BEFORE W0 on purpose (Catch2 runs declaration order): a lifetime
// acquire regressed to exclusive+blocking hangs W0's second start() with no
// deadline possible (same process, no spawn), so this deadline-guarded case
// must run first and put the red diagnosis in the log before W0 can wedge
// the job.
TEST_CASE("reset gate: two spawned processes hold one volume concurrently",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;  // FIRST -- teardown rule
  SpawnedPeer a;     // peers AFTER the dir: destroyed (killed) first
  SpawnedPeer b;
  const std::string path = tmp.path();
  const std::string exe = peer_exe();
  const std::string size_arg = std::to_string(kVolSize);

  REQUIRE(a.spawn(exe, {"open", path, size_arg}));
  auto ra = a.wait_ready(kDeadline);
  REQUIRE(ra.has_value());
  INFO("peer A status: " << *ra);
  REQUIRE(*ra == "READY");

  REQUIRE(b.spawn(exe, {"open", path, size_arg}));
  auto rb = b.wait_ready(kDeadline);
  REQUIRE(rb.has_value());
  INFO(
      "peer B status (an ERR here = the second opener was refused or the "
      "lock is exclusive; a timeout = the acquire blocks)");
  REQUIRE(*rb == "READY");

  a.request_exit();
  auto ea = a.wait_exit(kDeadline);
  REQUIRE(ea.has_value());
  CHECK(*ea == 0);

  b.request_exit();
  auto eb = b.wait_exit(kDeadline);
  REQUIRE(eb.has_value());
  CHECK(*eb == 0);
}

// =============================================================================
// W0: two same-process opens of one volume must BOTH succeed
// =============================================================================
// The cheapest catch of the priority-one regression: a lifetime lock taken
// EXCLUSIVE instead of SHARED.  Win32 byte-range locks conflict between
// handles of the SAME process too (matching the OFD semantics the substrate
// is built on), so no spawn is needed: a wrongly-exclusive lock fails the
// second start() here, on every platform.  (The blocking variant of the bug
// has no in-process deadline; W1 above catches it first, by design.)
TEST_CASE("reset gate: same-process opens stack their shared lifetime locks",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;  // FIRST -- teardown rule in the header comment
  const std::string path = tmp.path();

  auto a = Cache::create(mp_config());
  REQUIRE(a.has_value());
  REQUIRE((*a)->add_volume(path, kVolSize).has_value());
  REQUIRE((*a)->start().has_value());

  auto b = Cache::create(mp_config());
  REQUIRE(b.has_value());
  REQUIRE((*b)->add_volume(path, kVolSize).has_value());
  auto started = (*b)->start();
  INFO(
      "the second same-version open must COEXIST: shared lifetime locks "
      "stack; failure here means the lock is wrongly exclusive");
  REQUIRE(started.has_value());

  (*b)->stop();
  (*a)->stop();
}

// =============================================================================
// W2: an incompatible open under a live peer is REFUSED -- exact error code
// =============================================================================
// Ordering is load-bearing and deliberately mirrors test_stabilization.cpp's
// "a refused open under a live peer writes nothing to disk" test: the
// incompatible major is stamped while NO process has the volume open or
// mapped, and the live peer is a "hold"-mode cyclone-test-peer that takes
// exactly the shared lifetime byte-range lock an open volume holds --
// WITHOUT mapping the file.  A fully API-opened peer is structurally
// impossible in this test: it would have to open either BEFORE the stamp
// (making the stamp an fd write under a live mapping -- the documented
// fd-write-vs-mapped-view incoherence on one Windows runner class) or AFTER
// it (whereupon, alone on the volume, it would perform the reset itself and
// erase the incompatibility).  The raw shared lock preserves both of the
// reference test's guarantees: stamp only with no mapping anywhere, and
// probe the gate against a real cross-process lock holder.  W1 covers the
// fully mapped live-peer shape on the compatible path.
TEST_CASE("reset gate: incompatible open is refused under a live peer",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;    // FIRST -- teardown rule
  SpawnedPeer holder;  // AFTER the dir
  const std::string path = tmp.path();
  const std::string exe = peer_exe();

  const std::string file = create_populated_volume(path, 50);
  stamp_major(file, kBadMajor);  // nothing open, nothing mapped
  REQUIRE(read_major(file) == kBadMajor);

  REQUIRE(holder.spawn(exe, {"hold", file}));
  auto rh = holder.wait_ready(kDeadline);
  REQUIRE(rh.has_value());
  INFO("holder status: " << *rh);
  REQUIRE(*rh == "READY");

  {
    auto cache = Cache::create(mp_config());
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(path, kVolSize).has_value());
    auto started = (*cache)->start();
    REQUIRE_FALSE(started.has_value());
    // The EXACT code matters: IncompatibleVersion would misdiagnose a
    // live-peer refusal as a format problem, and the operator cure differs
    // (drain the peer vs. touch the format).  The error string is the only
    // observability channel a refusal has.
    REQUIRE(started.error() == CacheError::ResetRefusedLivePeer);
  }

  // The refused open wrote NOTHING: the reset is still owed to the next
  // opener that probes clean.
  CHECK(read_major(file) == kBadMajor);

  // The peer is unperturbed by the refused open: it still answers the
  // handshake and exits cleanly.
  holder.request_exit();
  auto ec = holder.wait_exit(kDeadline);
  REQUIRE(ec.has_value());
  CHECK(*ec == 0);
}

// =============================================================================
// W3: with NO live peer the reset runs, and counts as gate-verified
// =============================================================================
// End-to-end counter plumbing on a lock-supporting filesystem: the exclusive
// probe succeeds, the owed reset actually wipes, and the provenance lands in
// resets_gate_verified -- never in the degraded-gate alarm.
TEST_CASE("reset gate: reset with no peer runs and counts gate-verified",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();

  const std::string file = create_populated_volume(path, 50);
  stamp_major(file, kBadMajor);  // nothing open, nothing mapped

  auto cache = Cache::create(mp_config());
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, kVolSize).has_value());
  REQUIRE((*cache)->start().has_value());

  auto stats = (*cache)->stats();
  CHECK(stats.resets_gate_verified == 1);
  CHECK(stats.resets_under_degraded_gate == 0);
  CHECK(stats.volumes_with_degraded_reset_gate == 0);
  CHECK(stats.current_entries == 0);  // the reset really wiped
  // The header was restamped to the current format by the reset.
  CHECK(read_major(file) != kBadMajor);

  (*cache)->stop();
}

// =============================================================================
// W4 (F1): rm with no holder -> fresh inode, no refusal, NEITHER counter
// =============================================================================
// A routine `rm cyclone.dat` + reload must never brick the new master (the
// pre-F1 "no header => refuse" path) and must never raise the degraded-gate
// alarm: FreshInode provenance counts as neither verified nor degraded -- an
// inode we just created had no peer to endanger.
TEST_CASE("reset gate: fresh inode after rm opens clean and counts neither",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();

  const std::string file = create_populated_volume(path, 10);
  REQUIRE(std::filesystem::remove(file));  // nothing has it open

  auto cache = Cache::create(mp_config());
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, kVolSize).has_value());
  REQUIRE((*cache)->start().has_value());  // created_new: no refusal

  auto stats = (*cache)->stats();
  CHECK(stats.resets_gate_verified == 0);
  CHECK(stats.resets_under_degraded_gate == 0);
  CHECK(stats.volumes_with_degraded_reset_gate == 0);

  (*cache)->stop();
}

// =============================================================================
// W4b (POSIX only): rm UNDER a live peer -> new inode, F1 applies
// =============================================================================
// POSIX-ONLY, and correctly so -- do NOT "fix" this gap with a Windows
// variant: cyclone's _open never requests FILE_SHARE_DELETE, so on Windows
// the rm ITSELF fails while a live peer holds the volume; the fresh-inode-
// under-live-peer scenario is structurally unreachable there.  (W4 covers
// the reachable Windows shape: rm with no holder.)
#ifndef _WIN32
TEST_CASE(
    "reset gate: rm under a live peer opens a fresh inode without "
    "refusal (F1)",
    "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;  // FIRST -- teardown rule
  SpawnedPeer peer;  // AFTER the dir
  const std::string path = tmp.path();
  const std::string exe = peer_exe();

  const std::string file = create_populated_volume(path, 10);

  REQUIRE(peer.spawn(exe, {"open", path, std::to_string(kVolSize)}));
  auto rp = peer.wait_ready(kDeadline);
  REQUIRE(rp.has_value());
  REQUIRE(*rp == "READY");

  // Delete the file out from under the live peer; the peer keeps serving
  // from its now-unlinked inode (and keeps its lock on it).
  REQUIRE(std::filesystem::remove(file));

  // The parent's reopen O_CREATs a FRESH inode: F1 skips the peer probe (the
  // peer's lock lives on the OLD inode and protects nothing here), so the
  // open must succeed and neither provenance counter may move.
  {
    auto cache = Cache::create(mp_config());
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(path, kVolSize).has_value());
    REQUIRE((*cache)->start().has_value());
    auto stats = (*cache)->stats();
    CHECK(stats.resets_gate_verified == 0);
    CHECK(stats.resets_under_degraded_gate == 0);
    CHECK(stats.volumes_with_degraded_reset_gate == 0);
    (*cache)->stop();
  }

  // The peer on the old inode stayed healthy throughout.
  peer.request_exit();
  auto ec = peer.wait_exit(kDeadline);
  REQUIRE(ec.has_value());
  CHECK(*ec == 0);
}
#endif  // !_WIN32

// =============================================================================
// W6: the degraded gauge must not smear across volumes
// =============================================================================
// Forcing a single degraded volume portably is not feasible, so this pins the
// healthy-side invariant: on a normal (lock-supporting) filesystem a
// multi-volume cache reports ZERO degraded volumes, and a verified reset on
// each volume counts per volume without touching the gauge.
TEST_CASE("reset gate: degraded gauge stays zero across multiple volumes",
          "[reset-gate-spawn][multiprocess]") {
  TempCacheDir tmp;
  const std::string path_a = tmp.path("vol-a.dat");
  const std::string path_b = tmp.path("vol-b.dat");

  std::string file_a;
  std::string file_b;
  {
    auto cache = Cache::create(mp_config());
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(path_a, kVolSize).has_value());
    REQUIRE((*cache)->add_volume(path_b, kVolSize).has_value());
    REQUIRE((*cache)->start().has_value());

    auto stats = (*cache)->stats();
    CHECK(stats.volumes_with_degraded_reset_gate == 0);
    CHECK(stats.resets_under_degraded_gate == 0);

    auto files = (*cache)->volume_files();
    REQUIRE(files.size() == 2);
    file_a = files[0].file_path;
    file_b = files[1].file_path;
    (*cache)->stop();
  }

  // Stamp BOTH volumes incompatible (nothing open or mapped) and reopen: each
  // volume's verified reset counts exactly once -- the counters sum across
  // volumes -- and the gauge still reports zero degraded.
  stamp_major(file_a, kBadMajor);
  stamp_major(file_b, kBadMajor);
  {
    auto cache = Cache::create(mp_config());
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(path_a, kVolSize).has_value());
    REQUIRE((*cache)->add_volume(path_b, kVolSize).has_value());
    REQUIRE((*cache)->start().has_value());

    auto stats = (*cache)->stats();
    CHECK(stats.resets_gate_verified == 2);
    CHECK(stats.resets_under_degraded_gate == 0);
    CHECK(stats.volumes_with_degraded_reset_gate == 0);
    (*cache)->stop();
  }
}

// =============================================================================
// Two openers of a file that does not exist yet
// =============================================================================
// Creating the file and taking the init lock are two steps.  An opener that
// arrives between them finds the empty file, can take the lock first and
// initialize the volume; the creator must then treat the file like any other
// existing volume, not as its own empty one.  The hook runs the second opener
// at exactly that point, on this thread, so the order is fixed.

namespace {

std::function<void()> g_before_init_lock;

// Run `fn` when the next open is about to take the init lock.
class BeforeInitLock {
 public:
  explicit BeforeInitLock(std::function<void()> fn) {
    g_before_init_lock = std::move(fn);
    Volume::s_before_init_lock_hook_for_test.store(
        +[] { g_before_init_lock(); });
  }
  ~BeforeInitLock() {
    Volume::s_before_init_lock_hook_for_test.store(nullptr);
    g_before_init_lock = nullptr;
  }
  BeforeInitLock(const BeforeInitLock&) = delete;
  BeforeInitLock& operator=(const BeforeInitLock&) = delete;
};

std::unique_ptr<Cache> make_cache(const CacheConfig& config,
                                  const std::string& path, size_t size) {
  auto cache = Cache::create(config);
  REQUIRE(cache.has_value());
  REQUIRE((*cache)->add_volume(path, size).has_value());
  return std::move(*cache);
}

void put(Cache& cache, const std::string& name) {
  const std::vector<std::byte> data(256, std::byte{0x5A});
  auto wh = cache.write_sync(CacheKey(name), data.size());
  REQUIRE(wh.has_value());
  REQUIRE(wh->write_sync(data).has_value());
  REQUIRE(wh->close_sync().has_value());
}

bool has(Cache& cache, const std::string& name) {
  return cache.read_sync(CacheKey(name)).has_value();
}

}  // namespace

TEST_CASE(
    "reset gate: a creator that is second to the init lock keeps the "
    "volume the first opener initialized",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  auto creator = make_cache(mp_config(), path, kVolSize);
  auto other = make_cache(mp_config(), path, kVolSize);
  bool ran = false;

  SECTION("the first opener is still running") {
    const BeforeInitLock hook([&] {
      ran = true;
      REQUIRE(other->start().has_value());
      put(*other, "first");
    });
    REQUIRE(creator->start().has_value());
    REQUIRE(ran);
    CHECK(has(*other, "first"));
    CHECK(has(*creator, "first"));
    // One shared volume, in both directions.
    put(*creator, "second");
    CHECK(has(*other, "second"));
  }
  SECTION("the first opener has stopped again") {
    const BeforeInitLock hook([&] {
      ran = true;
      REQUIRE(other->start().has_value());
      put(*other, "first");
      other->stop();
    });
    REQUIRE(creator->start().has_value());
    REQUIRE(ran);
    CHECK(has(*creator, "first"));
  }
  CHECK(creator->stats().resets_gate_verified == 0);
  CHECK(creator->stats().resets_under_degraded_gate == 0);
}

TEST_CASE(
    "reset gate: a creator initializes a file another opener left "
    "half initialized",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const bool multi_process = GENERATE(true, false);
  CAPTURE(multi_process);
  CacheConfig config;
  if (multi_process) {
    config = mp_config();
  }
  auto creator = make_cache(config, tmp.path(), kVolSize);
  const std::string file = creator->volume_files()[0].file_path;
  bool ran = false;
  // What a process that dies between sizing the file and publishing the
  // header leaves behind.
  const BeforeInitLock hook([&] {
    ran = true;
    std::filesystem::resize_file(file, kVolSize);
  });
  REQUIRE(creator->start().has_value());
  REQUIRE(ran);
  // Reset like any other invalid volume: through the live-peer gate.
  CHECK(creator->stats().resets_gate_verified == 1);
  put(*creator, "key");
  CHECK(has(*creator, "key"));
  CHECK(read_major(file) == VolumeHeader::kFormatVersionMajor);
}

// =============================================================================
// An unsized opener whose settings are not the file's
// =============================================================================
// An unsized opener takes the newest file of the format, whatever settings it
// was created with.  It neither chose the file nor sized it, so on a mismatch
// it is refused and the volume stays as it is, with or without a live peer.

namespace {

CacheConfig config_for(bool multi_process) {
  CacheConfig c;
  if (multi_process) {
    c.set_multi_process(0, 1);
  }
  c.set_ram_cache_size(0);
  return c;
}

std::string file_bytes(const std::string& file) {
  std::string bytes(std::filesystem::file_size(file), '\0');
  std::ifstream f(file, std::ios::in | std::ios::binary);
  f.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  REQUIRE(f.good());
  return bytes;
}

void check_refused(Cache& cache,
                   CacheError error = CacheError::InvalidConfiguration) {
  // Twice: a refused open must not turn the next one into a sized one.
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto started = cache.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == error);
  }
}

void set_format(const std::string& file, uint16_t major) {
  std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
  f.seekp(offsetof(VolumeHeader, format_version_major));
  f.write(reinterpret_cast<const char*>(&major), sizeof(major));
  REQUIRE(f.good());
}

}  // namespace

TEST_CASE(
    "reset gate: an unsized opener with other settings than the volume's "
    "is refused and changes nothing",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  CacheConfig owner_config = config_for(true);
  CacheConfig other_config = config_for(true);
  VolumeConfig other_volume;
  other_volume.path = path;
  // Resets switched off or not: the answer is the same.
  other_volume.auto_reset_on_incompatible = GENERATE(true, false);
  CAPTURE(other_volume.auto_reset_on_incompatible);
  size_t size = kVolSize;

  SECTION("multi-process volume, single-process opener") {
    other_config = config_for(false);
  }
  SECTION("single-process volume, multi-process opener") {
    owner_config = config_for(false);
  }
  SECTION("wrap retention on, opener has it off") {
    size = size_t{64} * 1024 * 1024;
    owner_config.wrap_retention = true;
    other_config.wrap_retention = false;
  }
  SECTION("wrap retention off, opener has it on") {
    owner_config.wrap_retention = false;
    other_config.wrap_retention = true;
  }
  SECTION("another stripe layout") {
    size = size_t{64} * 1024 * 1024;  // two stripes
    other_volume.stripe_size = size_t{128} * 1024 * 1024;
  }

  auto owner = make_cache(owner_config, path, size);
  REQUIRE(owner->start().has_value());
  put(*owner, "key");
  const std::string file = owner->volume_files()[0].file_path;

  auto created = Cache::create(other_config);
  REQUIRE(created.has_value());
  Cache& other = **created;
  REQUIRE(other.add_volume(other_volume).has_value());
  REQUIRE(other.volume_files()[0].file_path == file);

  // Beside the owner.
  check_refused(other);
  CHECK(has(*owner, "key"));
  put(*owner, "after");
  CHECK(has(*owner, "after"));

  // With nobody holding the file.
  owner->stop();
  const std::string before = file_bytes(file);
  check_refused(other);
  CHECK((file_bytes(file) == before));
}

TEST_CASE(
    "reset gate: an owner that restarts keeps its entries when a misconfigured "
    "unsized opener starts in between",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  constexpr int kKeys = 1000;
  const auto key = [](int i) { return "key-" + std::to_string(i); };
  {
    auto daemon = make_cache(config_for(true), path, kVolSize);
    REQUIRE(daemon->start().has_value());
    for (int i = 0; i < kKeys; ++i) {
      put(*daemon, key(i));
    }
    daemon->stop();
  }

  auto peer = make_cache(config_for(false), path, 0);
  check_refused(*peer);

  auto daemon = make_cache(config_for(true), path, kVolSize);
  REQUIRE(daemon->start().has_value());
  CHECK(daemon->stats().resets_gate_verified == 0);
  int found = 0;
  for (int i = 0; i < kKeys; ++i) {
    found += has(*daemon, key(i)) ? 1 : 0;
  }
  CHECK(found == kKeys);
}

TEST_CASE(
    "reset gate: an unsized opener with another stripe size is refused even "
    "when the stripe count is the same",
    "[reset-gate-spawn][multiprocess][open]") {
  const bool multi_process = GENERATE(true, false);
  CAPTURE(multi_process);
  TempCacheDir tmp;
  const std::string path = tmp.path();
  constexpr int kKeys = 4000;
  const auto key = [](int i) { return "key-" + std::to_string(i); };
  // 16 stripes of 128 MiB; automatic stripes would be 16 larger ones.
  VolumeConfig volume;
  volume.path = path;
  volume.size = size_t{2100} * 1024 * 1024;
  volume.stripe_size = size_t{128} * 1024 * 1024;
  auto created = Cache::create(config_for(multi_process));
  REQUIRE(created.has_value());
  Cache& owner = **created;
  REQUIRE(owner.add_volume(volume).has_value());
  REQUIRE(owner.start().has_value());
  REQUIRE(owner.stats().stripe_count == 16);
  for (int i = 0; i < kKeys; ++i) {
    put(owner, key(i));
  }

  auto other = make_cache(config_for(multi_process), path, 0);
  check_refused(*other);
  int found = 0;
  for (int i = 0; i < kKeys; ++i) {
    found += has(owner, key(i)) ? 1 : 0;
  }
  CHECK(found == kKeys);

  // With the owner's stripe size it attaches.
  volume.size = 0;
  auto peer = Cache::create(config_for(multi_process));
  REQUIRE(peer.has_value());
  REQUIRE((*peer)->add_volume(volume).has_value());
  REQUIRE((*peer)->start().has_value());
  CHECK((*peer)->stats().stripe_bytes == owner.stats().stripe_bytes);
  if (multi_process) {
    CHECK(has(**peer, key(1)));
  }
}

TEST_CASE("reset gate: an unsized opener has the owner's layout or is refused",
          "[reset-gate-spawn][multiprocess][open]") {
  // Every pair of an owner's size and stripe size and an opener's stripe
  // size.  The expected answer comes from the layouts themselves.
  constexpr size_t kMiB = size_t{1024} * 1024;
  const bool multi_process = GENERATE(true, false);
#ifdef _WIN32
  // Creating a volume writes the whole file here, so this test keeps to one
  // small size (explicit stripes are at least 128 MiB).  The two cases before
  // and after it use 2100 MiB volumes, and the layout arithmetic does not
  // depend on the platform.
  const size_t size = size_t{130} * kMiB;
#else
  const size_t size = GENERATE(size_t{64}, size_t{130}, size_t{300},
                               size_t{2049}, size_t{2100}, size_t{2305}) *
                      kMiB;
#endif
  const std::vector<size_t> stripe_sizes = {
      0, 128 * kMiB, 129 * kMiB, 128 * kMiB + 4096, 144 * kMiB, 256 * kMiB};
  // Stripe count, stripe size and what is added to the last stripe.
  const auto layout = [&](size_t stripe_size) {
    const size_t usable = size - VolumeHeader::kSize;
    if (stripe_size == 0) {
      const size_t count = std::clamp<size_t>(
          (usable + 16 * kMiB) / (32 * kMiB), size_t{1}, size_t{16});
      const size_t each = usable / count / 4096 * 4096;
      return std::array<size_t, 3>{count, each, usable - (each * count)};
    }
    if (usable < stripe_size) {
      return std::array<size_t, 3>{1, usable, 0};
    }
    return std::array<size_t, 3>{usable / stripe_size, stripe_size, 0};
  };
  int attached = 0;
  int refused = 0;
  // One file for all owners: each gets the previous one's under its own name
  // and without a header, so it initializes the volume as in a new file.
  TempCacheDir tmp;
  std::string file;
  for (const size_t owners : stripe_sizes) {
    CAPTURE(multi_process, size, owners);
    VolumeConfig volume;
    volume.path = tmp.path();
    volume.size = size;
    volume.stripe_size = owners;
    auto owner = Cache::create(config_for(multi_process));
    REQUIRE(owner.has_value());
    REQUIRE((*owner)->add_volume(volume).has_value());
    const std::string own_file = (*owner)->volume_files()[0].file_path;
    if (!file.empty()) {
      std::filesystem::rename(file, own_file);
      std::fstream f(own_file, std::ios::in | std::ios::out | std::ios::binary);
      const std::string blank(VolumeHeader::kSize, '\0');
      f.write(blank.data(), static_cast<std::streamsize>(blank.size()));
      REQUIRE(f.good());
    }
    REQUIRE((*owner)->start().has_value());
    REQUIRE((*owner)->stats().resets_gate_verified == (file.empty() ? 0 : 1));
    REQUIRE((*owner)->stats().current_entries == 0);
    file = own_file;
    put(**owner, "key");
    for (const size_t openers : stripe_sizes) {
      CAPTURE(openers);
      volume.size = 0;
      volume.stripe_size = openers;
      auto opener = Cache::create(config_for(multi_process));
      REQUIRE(opener.has_value());
      REQUIRE((*opener)->add_volume(volume).has_value());
      const auto started = (*opener)->start();
      CHECK(started.has_value() == (layout(owners) == layout(openers)));
      if (started.has_value()) {
        ++attached;
        CHECK((*opener)->stats().stripe_bytes ==
              (*owner)->stats().stripe_bytes);
      } else {
        ++refused;
        CHECK(started.error() == CacheError::InvalidConfiguration);
      }
      CHECK(has(**owner, "key"));
    }
  }
  CHECK(attached >= static_cast<int>(stripe_sizes.size()));
  if (size > 300 * kMiB) {
    CHECK(refused > 0);
  }
}

TEST_CASE(
    "reset gate: a header that claims another size is refused before anything "
    "is sized from it",
    "[reset-gate-spawn][multiprocess][open]") {
  const bool multi_process = GENERATE(true, false);
  const size_t stripe_size = GENERATE(size_t{0}, size_t{128} * 1024 * 1024);
  CAPTURE(multi_process, stripe_size);
  constexpr uint64_t kClaimed = uint64_t{1} << 40;
  TempCacheDir tmp;
  VolumeConfig volume;
  volume.path = tmp.path();
  volume.size = size_t{300} * 1024 * 1024;
  volume.stripe_size = stripe_size;
  std::string file;
  {
    auto owner = Cache::create(config_for(multi_process));
    REQUIRE(owner.has_value());
    REQUIRE((*owner)->add_volume(volume).has_value());
    REQUIRE((*owner)->start().has_value());
    file = (*owner)->volume_files()[0].file_path;
  }
  make_sparse(file);
  std::filesystem::resize_file(file, kClaimed);
  {
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(offsetof(VolumeHeader, volume_size));
    f.write(reinterpret_cast<const char*>(&kClaimed), sizeof(kClaimed));
    REQUIRE(f.good());
  }
  volume.path = file;
  volume.size = 0;
  Volume opener(volume, config_for(multi_process).multi_process_config);
  CHECK(opener.initialization_bytes() == 0);
  const auto opened = opener.open();
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error() == CacheError::InvalidConfiguration);
  CHECK(opener.capacity() == 0);
  CHECK(std::filesystem::file_size(file) == kClaimed);
}

TEST_CASE(
    "reset gate: an unsized opener leaves a volume of another format as it is",
    "[reset-gate-spawn][multiprocess][open]") {
  constexpr uint16_t kMajor = VolumeHeader::kFormatVersionMajor;
  const bool multi_process = GENERATE(true, false);
  const uint16_t major =
      GENERATE(uint16_t{1}, uint16_t{kMajor - 1}, uint16_t{kMajor + 1});
  const bool renamed = GENERATE(false, true);
  const bool held = GENERATE(false, true);
  CAPTURE(multi_process, major, renamed, held);
  TempCacheDir tmp;
  auto owner = make_cache(config_for(multi_process), tmp.path(), kVolSize);
  REQUIRE(owner->start().has_value());
  put(*owner, "key");
  std::string file = owner->volume_files()[0].file_path;
  owner->stop();
  if (renamed) {
    const std::string name = tmp.path("renamed.dat");
    std::filesystem::rename(file, name);
    file = name;
  }
  std::unique_ptr<Cache> holder;
  if (held) {
    holder = make_cache(config_for(multi_process), file, 0);
    REQUIRE(holder->start().has_value());
    put(*holder, "key");
  }
  set_format(file, major);
  const std::string before = held ? std::string() : file_bytes(file);

  VolumeConfig volume;
  volume.path = file;
  volume.auto_reset_on_incompatible = renamed;  // the answer is the same
  auto created = Cache::create(config_for(multi_process));
  REQUIRE(created.has_value());
  Cache& other = **created;
  REQUIRE(other.add_volume(volume).has_value());
  check_refused(other, CacheError::IncompatibleVersion);
  if (held) {
    CHECK(has(*holder, "key"));
    return;
  }
  CHECK((file_bytes(file) == before));
  // The format is looked at first: another one may keep its size elsewhere.
  {
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(offsetof(VolumeHeader, volume_size));
    f.write(std::string(8, '\0').data(), 8);
    REQUIRE(f.good());
  }
  check_refused(other, CacheError::IncompatibleVersion);
  if (!renamed) {
    // The owner still resets it, and then the same opener attaches.
    REQUIRE(owner->start().has_value());
    put(*owner, "new");
    owner->stop();
    REQUIRE(other.start().has_value());
  }
}

TEST_CASE("reset gate: an unsized volume is unsized at every start",
          "[reset-gate-spawn][multiprocess][open]") {
  constexpr size_t kMiB = size_t{1024} * 1024;
  constexpr uint16_t kMajor = VolumeHeader::kFormatVersionMajor;
  const bool multi_process = GENERATE(true, false);
  CAPTURE(multi_process);
  TempCacheDir tmp;
  auto owner = make_cache(config_for(multi_process), tmp.path(), kVolSize);
  REQUIRE(owner->start().has_value());
  put(*owner, "old");
  const std::string file = owner->volume_files()[0].file_path;
  owner->stop();
  auto other = make_cache(config_for(multi_process), tmp.path(), 0);
  REQUIRE(other->volume_files()[0].file_path == file);
  REQUIRE(other->start().has_value());
  CHECK(other->total_capacity() == kVolSize);
  other->stop();

  SECTION("another format") {
    set_format(file, kMajor - 1);
    const std::string before = file_bytes(file);
    check_refused(*other, CacheError::IncompatibleVersion);
    CHECK((file_bytes(file) == before));
    set_format(file, kMajor);
    CHECK(other->start().has_value());
  }
  SECTION("no file") {
    std::filesystem::remove(file);
    check_refused(*other, CacheError::InvalidArgument);
    CHECK_FALSE(std::filesystem::exists(file));
    CHECK(other->total_capacity() == 0);
  }
  SECTION("a shorter file") {
    std::filesystem::resize_file(file, kVolSize / 2);
    const std::string before = file_bytes(file);
    check_refused(*other, CacheError::Corrupted);
    CHECK((file_bytes(file) == before));
  }
  SECTION("created again with another size or layout") {
    std::filesystem::remove(file);
    VolumeConfig volume;
    volume.path = file;
    const bool same_stripes = GENERATE(true, false);
    CAPTURE(same_stripes);
    volume.size = (same_stripes ? 64 : 130) * kMiB;
    volume.stripe_size = same_stripes ? 0 : 128 * kMiB;
    auto created = Cache::create(config_for(multi_process));
    REQUIRE(created.has_value());
    Cache& again = **created;
    REQUIRE(again.add_volume(volume).has_value());
    REQUIRE(again.volume_files()[0].file_path == file);
    REQUIRE(again.start().has_value());
    put(again, "new");
    const auto stripes = again.stats();
    if (!same_stripes) {
      check_refused(*other);
    } else if (multi_process) {
      // Beside its owner.
      REQUIRE(other->start().has_value());
      CHECK(has(*other, "new"));
      CHECK_FALSE(has(*other, "old"));
      put(*other, "other");
      CHECK(has(again, "other"));
    } else {
      again.stop();
      REQUIRE(other->start().has_value());
    }
    if (same_stripes) {
      CHECK(other->total_capacity() == volume.size);
      CHECK(other->stats().stripe_count == stripes.stripe_count);
      CHECK(other->stats().stripe_bytes == stripes.stripe_bytes);
    }
    if (again.is_running()) {
      CHECK(has(again, "new"));
    }
    CHECK(std::filesystem::file_size(file) == volume.size);
  }
}

TEST_CASE(
    "reset gate: an unsized volume stays unsized when another volume fails "
    "the start",
    "[reset-gate-spawn][multiprocess][open]") {
  const bool multi_process = GENERATE(true, false);
  CAPTURE(multi_process);
  TempCacheDir tmp;
  std::array<std::string, 2> files;
  for (size_t i = 0; i < files.size(); ++i) {
    auto owner =
        make_cache(config_for(multi_process),
                   tmp.path("volume" + std::to_string(i) + ".dat"), kVolSize);
    REQUIRE(owner->start().has_value());
    files[i] = owner->volume_files()[0].file_path;
  }
  auto created = Cache::create(config_for(multi_process));
  REQUIRE(created.has_value());
  Cache& other = **created;
  REQUIRE(other.add_volume(files[0], 0).has_value());
  REQUIRE(other.add_volume(files[1], 0).has_value());
  const std::string away = tmp.path("away.dat");
  std::filesystem::rename(files[1], away);
  check_refused(other, CacheError::InvalidArgument);

  SECTION("another format") {
    set_format(files[0], uint16_t{VolumeHeader::kFormatVersionMajor - 1});
    const std::string before = file_bytes(files[0]);
    check_refused(other, CacheError::IncompatibleVersion);
    CHECK((file_bytes(files[0]) == before));
  }
  SECTION("no file") {
    std::filesystem::remove(files[0]);
    check_refused(other, CacheError::InvalidArgument);
    CHECK_FALSE(std::filesystem::exists(files[0]));
  }
  SECTION("the other volume is back") {
    std::filesystem::rename(away, files[1]);
    REQUIRE(other.start().has_value());
    CHECK(other.total_capacity() == 2 * kVolSize);
  }
}

TEST_CASE("reset gate: after an upgrade an unsized opener finds the new file",
          "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  // An old volume under the configured name itself, and nothing else yet.
  std::filesystem::rename(create_populated_volume(path, 1), path);
  set_format(path, uint16_t{VolumeHeader::kFormatVersionMajor - 1});
  const std::string before = file_bytes(path);
  auto early = make_cache(mp_config(), path, 0);
  check_refused(*early, CacheError::IncompatibleVersion);

  auto owner = make_cache(mp_config(), path, kVolSize);
  REQUIRE(owner->start().has_value());
  put(*owner, "key");
  const std::string file = owner->volume_files()[0].file_path;
  REQUIRE(file != path);
  // The old file is no candidate, not even as the newer one.
  std::filesystem::last_write_time(
      path, std::filesystem::last_write_time(file) + std::chrono::hours(1));
  auto peer = make_cache(mp_config(), path, 0);
  CHECK(peer->volume_files()[0].file_path == file);
  REQUIRE(peer->start().has_value());
  CHECK(has(*peer, "key"));
  // The early one chose its file when the volume was added.
  check_refused(*early, CacheError::IncompatibleVersion);
  CHECK((file_bytes(path) == before));
}

TEST_CASE("reset gate: the layout check does not depend on the file's name",
          "[reset-gate-spawn][multiprocess][open]") {
  constexpr size_t kMiB = size_t{1024} * 1024;
  TempCacheDir tmp;
  VolumeConfig volume;
  volume.path = tmp.path();
  volume.size = 2100 * kMiB;
  volume.stripe_size = 128 * kMiB;
  std::string file;
  const auto start = [](const VolumeConfig& config) {
    auto cache = Cache::create(config_for(true));
    REQUIRE(cache.has_value());
    REQUIRE((*cache)->add_volume(config).has_value());
    auto started = (*cache)->start();
    return std::pair{std::move(*cache), started};
  };
  SECTION("configured with the name of another layout") {
    // The name automatic stripes would give.
    file = fingerprint_cache_path(tmp.path(), volume.size, 0,
                                  /*mmap_directory=*/true);
    volume.path = file;
    const auto [owner, started] = start(volume);
    REQUIRE(started.has_value());
    put(*owner, "key");
    // An opener with a size and that other layout does not attach either.
    VolumeConfig sized = volume;
    sized.stripe_size = 0;
    const auto [peer, peer_started] = start(sized);
    REQUIRE_FALSE(peer_started.has_value());
    CHECK(peer_started.error() == CacheError::ResetRefusedLivePeer);
    CHECK(has(*owner, "key"));
  }
  SECTION("renamed") {
    std::string created;
    {
      const auto [owner, started] = start(volume);
      REQUIRE(started.has_value());
      put(*owner, "key");
      created = owner->volume_files()[0].file_path;
    }
    file = tmp.path("renamed.dat");
    std::filesystem::rename(created, file);
  }
  volume.path = file;
  volume.size = 0;
  volume.stripe_size = 0;
  {
    const auto [opener, started] = start(volume);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error() == CacheError::InvalidConfiguration);
  }
  volume.stripe_size = 128 * kMiB;
  {
    const auto [opener, started] = start(volume);
    REQUIRE(started.has_value());
    CHECK(has(*opener, "key"));
  }
  // A volume that does not say what its layout is.
  {
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(offsetof(VolumeHeader, layout_fingerprint));
    f.write(std::string(8, '\0').data(), 8);
    REQUIRE(f.good());
  }
  const auto [opener, started] = start(volume);
  REQUIRE_FALSE(started.has_value());
  CHECK(started.error() == CacheError::InvalidConfiguration);
}

TEST_CASE(
    "reset gate: a sized opener still resets a file whose recorded process "
    "mode is not its own",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();
  const std::string file = create_populated_volume(path, 1);
  {
    // As an unsized single-process opener of an earlier version left it.
    std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(f.is_open());
    f.seekp(offsetof(VolumeHeader, mmap_directory));
    f.put('\0');
    REQUIRE(f.good());
  }
  auto cache = make_cache(mp_config(), path, kVolSize);
  REQUIRE(cache->start().has_value());
  CHECK(cache->stats().resets_gate_verified == 1);
  CHECK_FALSE(has(*cache, "gate-key-0"));
  put(*cache, "new");
  CHECK(has(*cache, "new"));
}

TEST_CASE(
    "reset gate: an unsized opener of the same process mode attaches "
    "without a reset",
    "[reset-gate-spawn][multiprocess][open]") {
  TempCacheDir tmp;
  const std::string path = tmp.path();

  SECTION("multi-process, beside the owner") {
    auto owner = make_cache(config_for(true), path, kVolSize);
    REQUIRE(owner->start().has_value());
    put(*owner, "first");
    auto peer = make_cache(config_for(true), path, 0);
    REQUIRE(peer->start().has_value());
    CHECK(peer->stats().resets_gate_verified == 0);
    CHECK(has(*peer, "first"));
    put(*peer, "second");
    CHECK(has(*owner, "second"));
    CHECK(has(*owner, "first"));
  }
  SECTION("multi-process, after the owner") {
    auto owner = make_cache(config_for(true), path, kVolSize);
    REQUIRE(owner->start().has_value());
    put(*owner, "first");
    owner->stop();
    auto peer = make_cache(config_for(true), path, 0);
    REQUIRE(peer->start().has_value());
    CHECK(peer->stats().resets_gate_verified == 0);
    CHECK(has(*peer, "first"));
  }
  SECTION("single-process, after the owner") {
    auto owner = make_cache(config_for(false), path, kVolSize);
    REQUIRE(owner->start().has_value());
    owner->stop();
    auto peer = make_cache(config_for(false), path, 0);
    REQUIRE(peer->start().has_value());
    CHECK(peer->stats().resets_gate_verified == 0);
    put(*peer, "key");
    CHECK(has(*peer, "key"));
  }
}
