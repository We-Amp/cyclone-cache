// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include "volume.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "../io/mapped_file.hpp"
#include "../io/mapped_fill.hpp"
#include "../io/win_path.hpp"
#include "../ram_cache/ram_cache.hpp"
#include "cyclone/detail/expected_compat.hpp"
#include "document.hpp"
#include "fork_gate.hpp"
#include "hit_tracker.hpp"

#ifdef _WIN32
#ifdef _MSC_VER
// MSVC uses different function names
#include <BaseTsd.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
using ssize_t = SSIZE_T;
#define CYCLONE_OPEN _open
#define CYCLONE_CLOSE _close
#define CYCLONE_FSTAT _fstat64
#define CYCLONE_STAT_STRUCT struct _stat64
#define CYCLONE_FTRUNCATE _chsize_s
#define CYCLONE_LSEEK _lseeki64
#define CYCLONE_READ _read
#define CYCLONE_WRITE _write
#define CYCLONE_FSYNC _commit
#define CYCLONE_NOINHERIT _O_NOINHERIT
#define CYCLONE_OPEN_FLAGS (O_RDWR | O_CREAT | O_BINARY | CYCLONE_NOINHERIT)
#define CYCLONE_OPEN_MODE (_S_IREAD | _S_IWRITE)
#else
// MinGW uses POSIX-style functions but _commit for sync
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <unistd.h>
#define CYCLONE_OPEN ::open
#define CYCLONE_CLOSE ::close
#define CYCLONE_FSTAT ::fstat
#define CYCLONE_STAT_STRUCT struct stat
#define CYCLONE_FTRUNCATE ::ftruncate
#define CYCLONE_LSEEK ::lseek
#define CYCLONE_READ ::read
#define CYCLONE_WRITE ::write
#define CYCLONE_FSYNC ::_commit
#define CYCLONE_NOINHERIT _O_NOINHERIT
#define CYCLONE_OPEN_FLAGS (O_RDWR | O_CREAT | O_BINARY | CYCLONE_NOINHERIT)
#define CYCLONE_OPEN_MODE 0666
#endif
#else
// POSIX systems
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>  // pwritev
#include <unistd.h>
#define CYCLONE_OPEN ::open
#define CYCLONE_CLOSE ::close
#define CYCLONE_FSTAT ::fstat
#define CYCLONE_STAT_STRUCT struct stat
#define CYCLONE_FTRUNCATE ::ftruncate
#define CYCLONE_LSEEK ::lseek
#define CYCLONE_READ ::read
#define CYCLONE_WRITE ::write
#define CYCLONE_FSYNC ::fsync
// Every descriptor Cyclone opens is close-on-exec (not inherited by a
// spawned child).  fork() still shares them, so a pre-fork cache (nginx
// master -> workers) is unaffected; an exec'd helper no longer keeps the
// volume open, which would pin the file and hold its byte-range locks.
#define CYCLONE_NOINHERIT O_CLOEXEC
// The volume must be a plain file owned by the configured user: the open
// does not resolve a symbolic link at the volume path and does not wait on a
// path that is not a file (see check_volume_file()).
#define CYCLONE_VOLUME_OPEN_GUARD (O_NOFOLLOW | O_NONBLOCK)
#define CYCLONE_OPEN_FLAGS \
  (O_RDWR | O_CREAT | CYCLONE_NOINHERIT | CYCLONE_VOLUME_OPEN_GUARD)
#define CYCLONE_OPEN_MODE 0666
#endif

// cross-process serialization of Volume::open() initialization.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX  // windows.h min/max macros would break std::min/std::max
#endif
#include <windows.h>
#ifdef _MSC_VER
// File owner queries (reclaim), for builds that do not link it by default.
#pragma comment(lib, "advapi32.lib")
#endif
#else
#include <dirent.h>
#include <sys/file.h>  // flock
#if defined(__linux__)
#include <sys/vfs.h>  // fstatfs
#else
#include <sys/mount.h>  // fstatfs
#include <sys/param.h>
#endif
#endif

namespace cyclone {

#ifdef _WIN32
namespace {
// Opens a volume file as a CRT descriptor whose underlying handle allows
// FILE_SHARE_DELETE.  The CRT _open/::open path cannot request delete sharing,
// and the descriptor lives as long as the volume, so it would keep another
// process from removing or renaming a live volume.  Same semantics as the
// former `_open(path, O_RDWR [| O_CREAT [| O_EXCL]] | O_BINARY |
// _O_NOINHERIT)`: read/write access, a non-inheritable handle (no
// SECURITY_ATTRIBUTES), CREATE_NEW / OPEN_ALWAYS / OPEN_EXISTING for
// exclusive-create / create / open-existing, and errno set on failure (EEXIST
// for an existing file).  The handle stays usable by LockFileEx through
// _get_osfhandle.
int open_volume_fd(const std::string& path, bool create, bool exclusive) {
  const DWORD creation =
      create ? (exclusive ? CREATE_NEW : OPEN_ALWAYS) : OPEN_EXISTING;
  HANDLE h =
      create_file_utf8(path, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       creation, FILE_ATTRIBUTE_NORMAL);
  if (h == INVALID_HANDLE_VALUE) {
    switch (GetLastError()) {
      case ERROR_FILE_EXISTS:
      case ERROR_ALREADY_EXISTS:
        errno = EEXIST;
        break;
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        errno = ENOENT;
        break;
      case ERROR_SHARING_VIOLATION:
        // Another handle allows no sharing: a reclaimer proving the file
        // unused holds one for a moment (Cache::start() retries; see
        // Volume::OpenRetry::kSharingViolation).
        errno = EBUSY;
        break;
      case ERROR_ACCESS_DENIED:
      case ERROR_DELETE_PENDING:
      case ERROR_LOCK_VIOLATION:
        // A real permission error, or a file that goes away once its last
        // handle closes (Volume::OpenRetry::kAccessDenied).
        errno = EACCES;
        break;
      default:
        errno = EIO;
        break;
    }
    return -1;
  }
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    errno = EMFILE;
  }
  return fd;
}
}  // namespace
#endif

namespace {

// The header fields a concurrent in-place update may store into while a
// document is being copied out of the shared mapping (update_hit_count_sync,
// and the chain repoint of remove_alternate_sync, both via std::atomic_ref).
// They sit back to back, outside the checksum.
static_assert(Document::kHitCountOffset + sizeof(Document::hit_count) ==
              Document::kNextAlternateOffsetPos);
static_assert(Document::kNextAlternateOffsetPos +
                  sizeof(Document::next_alternate_offset) ==
              Document::kLastAccessOffset);
static_assert(Document::kLastAccessOffset + sizeof(Document::last_access) ==
              Document::kAlternateIdOffset);
static_assert(sizeof(Document::hit_count) == sizeof(uint32_t));
static_assert(sizeof(Document::next_alternate_offset) == sizeof(uint64_t));
static_assert(sizeof(Document::last_access) == sizeof(int64_t));

template <typename T>
void append_atomic_field(std::vector<std::byte>& out, const std::byte* field) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  const T v =
      std::atomic_ref<T>(*reinterpret_cast<T*>(const_cast<std::byte*>(field)))
          .load(std::memory_order_acquire);
  const auto* bytes = reinterpret_cast<const std::byte*>(&v);
  out.insert(out.end(), bytes, bytes + sizeof(T));
}

// Copy a whole document (header and content) out of the shared mapping into
// `out`.  The three in-place updated header fields are loaded atomically, as
// Document::deserialize does; every other byte is a plain copy.  A buffer
// that is shorter than a header or not 8-aligned is never updated in place,
// so it is copied plainly.
void copy_document_bytes(std::span<const std::byte> src,
                         std::vector<std::byte>& out) {
  out.clear();
  const bool aligned = reinterpret_cast<std::uintptr_t>(src.data()) % 8 == 0;
  if (src.size() < Document::kHeaderSize || !aligned) {
    out.assign(src.begin(), src.end());
    return;
  }
  out.reserve(src.size());
  const std::byte* base = src.data();
  out.insert(out.end(), base, base + Document::kHitCountOffset);
  append_atomic_field<uint32_t>(out, base + Document::kHitCountOffset);
  append_atomic_field<uint64_t>(out, base + Document::kNextAlternateOffsetPos);
  append_atomic_field<int64_t>(out, base + Document::kLastAccessOffset);
  out.insert(out.end(), base + Document::kAlternateIdOffset, base + src.size());
}

}  // namespace

namespace {

// How much of a fill write to do: `length`, unless a test asked for a failure
// (a negative errno) or a short write.
int64_t fill_write_length([[maybe_unused]] uint64_t offset, size_t length) {
#ifdef CYCLONE_TEST_SEAMS
  if (const auto* hook =
          Volume::s_fill_write_hook_for_test.load(std::memory_order_acquire)) {
    return (*hook)(offset, length);
  }
#endif
  return static_cast<int64_t>(length);
}

// The disk, or the user's quota on it, has no block left for the write.
bool is_disk_full(int error) {
#ifdef EDQUOT
  if (error == EDQUOT) {
    return true;
  }
#endif
  return error == ENOSPC;
}

// An error of the data flush that leaves the bytes in doubt.  Some filesystems
// have no flush at all and say so; there a flush can promise nothing, and
// failing on it would only make the volume unusable.  Windows has no such
// answer (_commit reports most failures as EBADF), so every error counts.
constexpr bool is_flush_failure([[maybe_unused]] int error) {
#ifdef _WIN32
  return true;
#else
  return error != EINVAL && error != ENOSYS && error != ENOTSUP &&
         error != EOPNOTSUPP;
#endif
}

#ifndef _WIN32
// The most one write call is given: Linux stops just below 2 GiB, and macOS
// refuses a larger request instead of shortening it.
constexpr size_t kMaxWriteBytes = size_t{1} << 30;

// One pwrite of a fill.
ssize_t fill_pwrite(int fd, std::span<const std::byte> bytes, uint64_t offset) {
  bytes = bytes.first(std::min(bytes.size(), kMaxWriteBytes));
  const int64_t length = fill_write_length(offset, bytes.size());
  if (length < 0) {
    errno = static_cast<int>(-length);
    return -1;
  }
  return pwrite(fd, bytes.data(), static_cast<size_t>(length),
                static_cast<off_t>(offset));
}

// Write `parts` back to back at `offset`: the fill of one document written as
// its head and its content from the caller's buffer, never joined into one
// contiguous copy first.  Retries short writes and EINTR; returns 0, or the
// errno of any other error.
int pwrite_parts(int fd, std::span<const std::span<const std::byte>> parts,
                 uint64_t offset) {
  for (auto part : parts) {
    while (!part.empty()) {
      const ssize_t n = fill_pwrite(fd, part, offset);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return n < 0 ? errno : EIO;
      }
      part = part.subspan(static_cast<size_t>(n));
      offset += static_cast<uint64_t>(n);
    }
  }
  return 0;
}

// The same, as ONE pwritev: the write of a document with a tail fill (see
// Volume::kTailFillPage; opt-in, VolumeConfig::fill_large_document_tail).
// The kernel's buffered write walks the page cache page by page across all
// the iovecs, so a page the parts cover between them is written whole.
// Split into separate pwrites, a head that starts on a page boundary would
// cover only the start of its first page, and a filesystem that must read a
// partially written, uncached block first (ext4, XFS) would read it
// synchronously inside the write -- the read the fill exists to avoid.
int pwritev_parts(int fd, std::span<const std::span<const std::byte>> parts,
                  uint64_t offset) {
  constexpr size_t kMaxParts = 4;
  std::array<iovec, kMaxParts> iov{};
  size_t count = 0;
  size_t total = 0;
  for (auto part : parts) {
    if (part.empty()) {
      continue;
    }
    if (count == kMaxParts) {
      return EINVAL;  // a caller bug: every fill has at most three parts
    }
    total += part.size();
    // iovec takes a non-const pointer; pwritev only reads through it.
    iov[count].iov_base =
        const_cast<void*>(static_cast<const void*>(part.data()));
    iov[count].iov_len = part.size();
    ++count;
  }
  if (total > kMaxWriteBytes) {
    return pwrite_parts(fd, parts, offset);  // cannot be one call anyway
  }
  if (const int64_t length = fill_write_length(offset, total); length < 0) {
    return static_cast<int>(-length);
  }
  size_t first = 0;
  while (first < count) {
    const ssize_t n = pwritev(fd, &iov[first], static_cast<int>(count - first),
                              static_cast<off_t>(offset));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return n < 0 ? errno : EIO;
    }
    // Short write: skip the iovecs it completed and trim the one it ended in.
    auto done = static_cast<size_t>(n);
    offset += done;
    while (first < count && done >= iov[first].iov_len) {
      done -= iov[first].iov_len;
      ++first;
    }
    if (first < count) {
      iov[first].iov_base = static_cast<std::byte*>(iov[first].iov_base) + done;
      iov[first].iov_len -= done;
    }
  }
  return 0;
}

// Zeros for the tail fill (Volume::kTailFillPage): it runs from a document's
// last byte to the next page boundary, so at most one page minus a byte.
constexpr std::array<std::byte, Volume::kTailFillPage> kZeroPage{};
#endif

// --- Cross-process lock substrate (init lock + reset gate) --------
//
// TWO advisory locks live on the volume fd, both fcntl OFD byte-range locks at
// distinct past-EOF bytes (real volume I/O never reaches them):
//
//   * INIT lock (kInitLockByte): EXCLUSIVE, held only across open_locked() to
//     serialize concurrent openers.  A non-creator waits (up to
//     its open wait limit) until the creator finished initializing (ftruncate
//     -> reset() -> init_stripes()), or the creator died -- the kernel drops
//     the lock on the LAST close of the OFD, so a creator crash cannot wedge
//     future openers; the next opener then repairs the partial state under this
//     lock (reset() publishes the header LAST, so a torn init reads as a
//     missing header => rerun reset()).
//
//   * LIFETIME lock (kLifetimeLockByte): SHARED, held for the whole life of an
//     open Volume.  A would-be resetter first PROBES it exclusively
//     (non-blocking); if any live peer holds it shared, the probe fails and we
//     REFUSE TO OPEN instead of resetting a volume a worker is still serving.
//
// WHY fcntl OFD byte-range locks and not flock (load-bearing -- this substrate
// was gotten wrong twice):
//
//   1. On macOS, flock() and fcntl() locks are NOT independent: a flock and an
//      fcntl byte-range lock on the same inode CONFLICT -- even across
//      different fds and at a far byte (verified empirically on the target
//      SDK).  So the init lock and the lifetime lock cannot live in different
//      lock families; both must be fcntl, on DIFFERENT bytes (fcntl byte ranges
//      ARE mutually independent).  Linux keeps flock and fcntl independent, but
//      the two-byte fcntl scheme is equally correct there, so we run ONE scheme
//      on both. (An earlier sidecar-file + whole-file-flock design deadlocked
//      here and wiped live caches; see the git history of this file.)
//
//   2. OFD locks (F_OFD_SETLK) are owned by the OPEN FILE DESCRIPTION, so an
//      nginx/Apache master that opens the volume and then forks shares ONE OFD
//      with every worker: the lifetime lock survives as long as ANY of them
//      holds the fd and is released only by the LAST close.  Old workers
//      outliving a graceful reload therefore keep the volume held down -- so a
//      new master that would reset REFUSES TO OPEN instead of wiping their
//      cache.  This is why the
//      lifetime lock is NEVER explicitly unlocked: an explicit F_UNLCK on one
//      worker's graceful close would drop the lock for the WHOLE family (the
//      exact bug that made a graceful reload wipe the cache).  It is released
//      ONLY by close(_fd).
//
//   3. The lifetime lock lives on the REAL volume inode, not a sidecar -- so it
//      cannot be defeated by deleting a sidecar out from under a live peer.
//      `rm cyclone.dat` under a peer is fine: the peer keeps its now-unlinked
//      inode's lock, and a new opener's O_CREAT gets a FRESH empty inode with
//      no peer to protect, so it resets an empty file.
//
// Corollary (the EX probe's two uses): a process in the same fork family that
// constructs a NEW Volume and open()s gets a FRESH OFD, so its EX probe WOULD
// conflict with its own family's shared lock.
//   - The RESET gate probes only when needs_reset is set, and it REFUSES on a
//     conflict.  Harmless because a same-version, same-geometry, same-mode
//     process never sets needs_reset and so never takes that path.
//   - The crash-REPAIR probe (see "Exclusive open" in open_locked) runs on
//     every multi-process open that is not resetting, and a conflict there
//     only skips the repair -- the open proceeds.  For a same-family opener
//     that is the right answer: the family is live, so its wrap state is not
//     a dead writer's.
//
// Windows has no fork and independent byte-range locks, so each process is
// simply independent (correct for IIS overlapped recycle); the two locks sit on
// the same two past-EOF bytes, taken with LockFileEx on the HANDLE behind _fd
// (_get_osfhandle), and the lifetime lock is likewise released only by closing
// the handle.  Win32 byte-range locks conflict between handles of the SAME
// process too, matching the OFD semantics this substrate is built on.  The one
// asymmetry: LockFileEx has no atomic downgrade, so the EX probe is dropped
// before the shared acquire -- see the downgrade-gap note in open_locked.
//
// Degradation vs. fail-closed (asymmetric, and deliberately so): the reset gate
// only ever DEGRADES to the historical ungated behaviour (reset allowed) when
// byte-range locking is PROVEN absent -- fcntl returns EINVAL/ENOTSUP/
// EOPNOTSUPP (some NFS/overlay), or LockFileEx returns ERROR_NOT_SUPPORTED /
// ERROR_INVALID_FUNCTION (exotic redirectors: WebDAV, Dokan-alikes).  There an
// ungated reset is strictly better than a cache that cannot start, and with no
// locks there is provably no peer to protect.  On any AMBIGUOUS status -- above
// all ENOLCK, which on Linux is TRANSIENT kernel-lock-table exhaustion and can
// occur while a real peer holds the lock, and its Win32 analogue
// ERROR_INVALID_PARAMETER -- the gate fails CLOSED: it does NOT reset (it
// refuses to open), and a later opener resets once the transient clears.  Note
// ERROR_LOCK_VIOLATION is the ordinary Win32 CONFLICT (a peer holds it), never
// a no-support signal.  See the reset-gate probe below.
// Degradation is surfaced via stats (reset_gate_degraded).  The init lock falls
// back to whole-file flock when OFD is unsupported so the init-lock
// serialization still holds (there is then no fcntl lifetime lock for the flock
// to fight).

// Outcome of an advisory-lock attempt.
// Ambiguous: POSIX only, for an errno that neither names a holder nor proves
// the filesystem has no locks (ENOLCK, ...).
enum class LockResult : std::uint8_t {
  Acquired,
  Conflict,
  Unsupported,
  Ambiguous
};

// How the init lock was actually taken (so release matches; mixing flock and
// fcntl unlocks on macOS is unsafe -- they share a lock space there).
enum class InitLockKind : std::uint8_t { None, Ofd, Flock };

// Under WHICH gate state did this open decide to reset?  Recorded as an
// explicit local in open_locked because the reset counters must NOT be derived
// from the _reset_gate_degraded gauge: on a lock-less filesystem the
// created_new (F1) path resets PERFECTLY SAFELY -- a fresh inode has no peer --
// and only degrades the gauge LATER, at the shared acquire.  Keying the alarm
// off the gauge would therefore make every routine `rm cyclone.dat` + reload
// raise a false "we may have wiped a live peer".
//   NotNeeded    no reset ran
//   FreshInode   F1: we O_CREAT'd the inode and it is still empty; no peer
//                possible, gate not needed
//   GateDegraded reset ran with the gate NOT in effect -- THE ALARM
//   GateVerified reset ran with the exclusive lifetime lock proven held
enum class ResetProvenance : std::uint8_t {
  NotNeeded,
  FreshInode,
  GateVerified,
  GateDegraded
};

// Past-EOF bytes for the two advisory locks.  Distinct from each other so the
// byte ranges are independent (fcntl on POSIX, LockFileEx on Win32); both far
// past any real volume offset.
//
// std::uint64_t, NOT off_t: off_t is 32-bit on MSVC and would TRUNCATE these to
// 0xFFFFFFFE / 0xFFFFFFFD -- collapsing the two locks toward each other and
// dragging them into a range a real (huge) volume could reach.  The POSIX
// ofd_lock() casts back to off_t at the fcntl call, where off_t is 64-bit.
//
// The two values MUST stay distinct: the init lock is held across the WHOLE of
// open_locked, so if the lifetime byte aliased it the reset gate's exclusive
// probe would always self-succeed -- a gate that reports healthy while never
// actually gating anything.
constexpr std::uint64_t kInitLockByte = 0x7FFFFFFFFFFFFFFEULL;
constexpr std::uint64_t kLifetimeLockByte = 0x7FFFFFFFFFFFFFFDULL;
#ifndef _WIN32
static_assert(sizeof(off_t) == 8,
              "the lock bytes are cast to off_t at the fcntl call; a 32-bit "
              "off_t would truncate them (_FILE_OFFSET_BITS=64 on 32-bit "
              "targets)");
#endif
static_assert(kInitLockByte != kLifetimeLockByte,
              "the init and lifetime locks must sit on DISTINCT bytes or the "
              "reset-gate probe self-succeeds against our own init lock");

#ifdef _WIN32
// Split a 64-bit lock byte into the OVERLAPPED offset pair LockFileEx/
// UnlockFileEx read the range start from.  (Win32 has no 64-bit scalar offset
// argument; the low DWORD goes in Offset, the high DWORD in OffsetHigh.)
inline OVERLAPPED lock_overlapped(std::uint64_t byte) {
  OVERLAPPED ov{};
  ov.Offset = static_cast<DWORD>(byte & 0xFFFFFFFFULL);
  ov.OffsetHigh = static_cast<DWORD>(byte >> 32);
  return ov;
}

// BROAD Unsupported: for the INIT lock and the SHARED lifetime acquire,
// Unsupported is SAFE (the open fails / shared degrades to ungated) and
// Conflict is the DANGEROUS one -- a spurious Conflict at the shared acquire
// fails the open outright (see open_locked).  The RESET-GATE probe must NOT use
// this; see win_error_is_persistent_unsupported.
LockResult classify_lock_win32(DWORD e) {
  if (e == ERROR_LOCK_VIOLATION || e == ERROR_SHARING_VIOLATION ||
      e == ERROR_IO_PENDING) {
    return LockResult::Conflict;
  }
  return LockResult::Unsupported;
}

// Mirror of ofd_errno_is_persistent_unsupported, and just as NARROW.  ONLY
// these may degrade the RESET GATE to ungated: if byte-range locking cannot
// exist on this volume, there is provably no peer to protect.  Every other
// status is AMBIGUOUS and the gate MUST fail CLOSED on it (-> Conflict =
// "assume a peer, do not reset").  ERROR_LOCK_VIOLATION is the documented
// LOCKFILE_FAIL_IMMEDIATELY conflict and is NEVER a no-support signal.  Local
// NTFS/ReFS and the SMB redirector all implement byte-range locks; only exotic
// redirectors (WebDAV, Dokan-alikes) report no-support, and they report it
// PERSISTENTLY.
//
// Deliberately NOT in this set: ERROR_INVALID_PARAMETER (87).  It is the shape
// of "this filesystem dislikes a past-EOF offset", indistinguishable from a
// transient, so it must fail closed -- the Win32 analogue of ENOLCK.
constexpr bool win_error_is_persistent_unsupported(DWORD e) {
  return e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION;
}
static_assert(!win_error_is_persistent_unsupported(ERROR_LOCK_VIOLATION),
              "ERROR_LOCK_VIOLATION is a PEER CONFLICT and must never degrade "
              "the reset gate");
#endif  // _WIN32

#ifndef _WIN32
// Errnos that PROVE the filesystem/kernel has no OFD byte-range locking at all.
// ONLY these may degrade the RESET GATE to ungated (and thus allow reset()):
// if OFD locks cannot exist here, there is provably no peer to protect.
//
// This set is deliberately NARROW.  Every other errno is AMBIGUOUS and the
// reset gate must fail CLOSED on it -- most importantly ENOLCK, which on Linux
// means the kernel lock table is momentarily EXHAUSTED: a TRANSIENT condition
// under which a real live peer may hold the lifetime lock that the kernel just
// could not evaluate.  Misread as "lockless filesystem" it would degrade and
// reset under the live peer -- the exact 400/400 -> 0/400 wipe this whole gate
// exists to prevent.  On ambiguity we simply do not reset THIS time (refuse to
// open); a later opener resets once the
// transient clears.  Strictly the safe direction.
constexpr bool ofd_errno_is_persistent_unsupported(int e) {
  return e == EINVAL
#ifdef ENOTSUP
         || e == ENOTSUP
#endif
#ifdef EOPNOTSUPP
         || e == EOPNOTSUPP
#endif
      ;
}
// Lock the intent at compile time: ENOLCK must NEVER be treated as persistent
// (it is transient), and a genuine no-support errno must be.
static_assert(
    !ofd_errno_is_persistent_unsupported(ENOLCK),
    "ENOLCK is transient (kernel lock-table exhaustion) and must fail "
    "CLOSED at the reset-gate probe, not degrade-and-reset");
static_assert(ofd_errno_is_persistent_unsupported(EINVAL),
              "EINVAL (OFD unsupported) must be allowed to degrade the gate");

// Classify an fcntl lock errno for the init lock.  EAGAIN/EACCES => a peer
// holds a conflicting lock.  Unsupported only with proof that there are no OFD
// locks here, so that no peer can hold one either; anything else is Ambiguous.
// The RESET-GATE probe does not use this: it has to fail CLOSED on an
// ambiguous errno (see the probe below).
LockResult classify_lock_errno(int e) {
  if (e == EAGAIN || e == EACCES) {
    return LockResult::Conflict;
  }
  return ofd_errno_is_persistent_unsupported(e) ? LockResult::Unsupported
                                                : LockResult::Ambiguous;
}

// fcntl OFD lock on a single past-EOF byte.  cmd is F_OFD_SETLK (non-blocking)
// or F_OFD_SETLKW (blocking); type is F_RDLCK / F_WRLCK / F_UNLCK.
LockResult ofd_lock(int fd, int cmd, int type, std::uint64_t byte) {
#if defined(F_OFD_SETLK)
  struct flock fl{};
  fl.l_type = static_cast<short>(type);
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(byte);
  fl.l_len = 1;
#ifdef CYCLONE_TEST_SEAMS
  if (type != F_UNLCK && Volume::s_all_locks_errno_for_test.load() != 0) {
    return classify_lock_errno(Volume::s_all_locks_errno_for_test.load());
  }
  if (byte == kInitLockByte && type == F_WRLCK &&
      Volume::s_init_lock_failures_for_test.load() > 0) {
    Volume::s_init_lock_failures_for_test.fetch_sub(1);
    return classify_lock_errno(Volume::s_init_lock_errno_for_test.load());
  }
#endif
  int rc = 0;
  do {
    rc = fcntl(fd, cmd, &fl);
  } while (rc != 0 && errno == EINTR);
  if (rc == 0) {
    return LockResult::Acquired;
  }
  return classify_lock_errno(errno);
#else
  (void)fd;
  (void)cmd;
  (void)type;
  (void)byte;
  return LockResult::Unsupported;
#endif
}
#endif  // !_WIN32

// One attempt at the EXCLUSIVE init lock, without waiting.  `kind`: how it was
// taken, so that the matching release undoes the right lock family (None
// unless Acquired).  `flock_on_ambiguous`: take the flock fallback also when
// the byte-range lock fails with an error that proves nothing.
LockResult try_init_lock(int fd, InitLockKind& kind,
                         [[maybe_unused]] bool flock_on_ambiguous) {
  kind = InitLockKind::None;
#ifdef _WIN32
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) {
    return LockResult::Unsupported;
  }
  OVERLAPPED ov = lock_overlapped(kInitLockByte);
  if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                 1, 0, &ov) == 0) {
    return classify_lock_win32(GetLastError());
  }
  kind = InitLockKind::Ofd;  // (Windows: single kind; value unused)
  return LockResult::Acquired;
#else
  const LockResult r = ofd_lock(fd, F_OFD_SETLK, F_WRLCK, kInitLockByte);
  if (r == LockResult::Acquired) {
    kind = InitLockKind::Ofd;
  }
  if (r == LockResult::Acquired || r == LockResult::Conflict ||
      (r == LockResult::Ambiguous && !flock_on_ambiguous)) {
    return r;
  }
  // OFD locks unavailable on this fs: fall back to whole-file flock so
  // the init-lock serialization still holds: every opener here gets the same
  // answer and takes the same lock.  After an ambiguous error that is not
  // sure, so it is the last resort of an open that would otherwise never
  // succeed.
  int rc = 0;
  do {
    rc = ::flock(fd, LOCK_EX | LOCK_NB);
  } while (rc != 0 && errno == EINTR);
  if (rc == 0) {
    kind = InitLockKind::Flock;
    return LockResult::Acquired;
  }
  return errno == EWOULDBLOCK ? LockResult::Conflict : LockResult::Unsupported;
#endif
}

// Acquires the init lock, waiting for another opener until `deadline` at the
// latest.  Conflict: still held by then.  Unsupported: it cannot be taken at
// all.  Ambiguous (see try_init_lock): returned at once, the caller retries.
// Polls, because a blocking lock call cannot be given a limit.  The pause
// between two attempts grows, to half a millisecond at first, so that many
// processes that start together get through quickly, and after a while to 5 ms,
// so that a long wait costs nothing.
LockResult acquire_init_lock(int fd, InitLockKind& kind,
                             std::chrono::steady_clock::time_point deadline,
                             bool flock_on_ambiguous) {
  constexpr std::chrono::microseconds kLongestPauseAtFirst{500};
  constexpr std::chrono::microseconds kLongestPause{5000};
  constexpr std::chrono::milliseconds kAtFirst{500};
  std::chrono::microseconds pause{50};
  const auto began = std::chrono::steady_clock::now();
  for (;;) {
    const LockResult r = try_init_lock(fd, kind, flock_on_ambiguous);
    const auto now = std::chrono::steady_clock::now();
    if (r != LockResult::Conflict || now >= deadline) {
      return r;
    }
    std::this_thread::sleep_for(pause);
    pause = std::min(pause * 2, now - began < kAtFirst ? kLongestPauseAtFirst
                                                       : kLongestPause);
  }
}

void release_init_lock(int fd, InitLockKind kind) {
  if (kind == InitLockKind::None) {
    return;
  }
#ifdef _WIN32
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  OVERLAPPED ov = lock_overlapped(kInitLockByte);
  UnlockFileEx(handle, 0, 1, 0, &ov);
#else
  if (kind == InitLockKind::Ofd) {
    (void)ofd_lock(fd, F_OFD_SETLK, F_UNLCK, kInitLockByte);
  } else {
    ::flock(fd, LOCK_UN);
  }
#endif
}

// Non-blocking EXCLUSIVE probe of the lifetime byte, for the RESET GATE only.
// Acquired iff NO other process holds the volume open.  Must be taken BEFORE
// this Volume takes its own shared lock (never hold both; a blocking EX against
// our own shared lock on a second OFD would self-deadlock).  Openers are
// serialized by the init lock, so at most one probe runs at a time.
//
// FAILS CLOSED on an ambiguous errno.  The caller resets ONLY on Acquired and
// degrades-then-resets ONLY on Unsupported, so this returns Unsupported for a
// PROVEN no-OFD-support errno only -- see ofd_errno_is_persistent_unsupported.
// Anything ambiguous means "assume a peer, do not reset": Ambiguous on POSIX,
// Conflict on Windows.  open_locked() has one exception, for its own new file.
LockResult try_lock_lifetime_exclusive(int fd) {
#ifdef _WIN32
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) {
    return LockResult::Conflict;  // FAIL CLOSED: cannot prove absence of a peer
  }
  OVERLAPPED ov = lock_overlapped(kLifetimeLockByte);
  if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                 1, 0, &ov) != 0) {
    return LockResult::Acquired;
  }
  const DWORD e = GetLastError();
  if (win_error_is_persistent_unsupported(e)) {
    return LockResult::Unsupported;
  }
  return LockResult::Conflict;  // ERROR_LOCK_VIOLATION and every ambiguity
#else
  struct flock fl{};
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(kLifetimeLockByte);
  fl.l_len = 1;
  int rc = 0;
#ifdef CYCLONE_TEST_SEAMS
  if (Volume::s_all_locks_errno_for_test.load() != 0) {
    return classify_lock_errno(Volume::s_all_locks_errno_for_test.load());
  }
#endif
  do {
    rc = fcntl(fd, F_OFD_SETLK, &fl);
  } while (rc != 0 && errno == EINTR);
  if (rc == 0) {
    return LockResult::Acquired;
  }
  const int e = errno;
  if (e == EAGAIN || e == EACCES) {
    return LockResult::Conflict;  // a peer holds it
  }
  // ONLY a proven no-OFD-support errno may degrade the gate to ungated.  Every
  // other errno -- notably ENOLCK (transient lock-table exhaustion, under which
  // a live peer may hold the lock) -- fails CLOSED: assume a peer and do NOT
  // reset.  See ofd_errno_is_persistent_unsupported.
  if (ofd_errno_is_persistent_unsupported(e)) {
    return LockResult::Unsupported;
  }
  return LockResult::Ambiguous;
#endif
}

#if !defined(_WIN32) && defined(F_OFD_SETLK)
// The fcntl of lock_lifetime_shared: 0, or the errno it failed with.
int shared_lifetime_errno(int fd) {
#ifdef CYCLONE_TEST_SEAMS
  if (Volume::s_all_locks_errno_for_test.load() != 0) {
    return Volume::s_all_locks_errno_for_test.load();
  }
  if (Volume::s_shared_lock_failures_for_test.load() > 0) {
    Volume::s_shared_lock_failures_for_test.fetch_sub(1);
    return Volume::s_shared_lock_errno_for_test.load();
  }
#endif
  struct flock fl{};
  fl.l_type = F_RDLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(kLifetimeLockByte);
  fl.l_len = 1;
  int rc = 0;
  do {
    rc = fcntl(fd, F_OFD_SETLK, &fl);
  } while (rc != 0 && errno == EINTR);
  return rc == 0 ? 0 : errno;
}
#endif

// Take the SHARED lifetime lock (RDLCK / LockFileEx without the EXCLUSIVE
// flag).  On POSIX this ALSO performs the in-place downgrade from a held
// exclusive probe: F_OFD_SETLK replaces whatever this OFD holds on the byte
// atomically, with no release gap (and we still hold the init lock throughout,
// so no opener can slip in).  Win32 has NO atomic downgrade, so the caller
// drops the EX first -- see the downgrade-gap note in open_locked.  Never
// explicitly released -- see the substrate comment: release is the LAST close
// of _fd only.
//
// Reached on EVERY successful open on both platforms, including the ordinary
// steady-state one: _reset_gate_degraded is cleared at the top of open() and is
// only ever set inside the needs_reset branch, so a same-format open (the
// overwhelmingly common case) arrives here with the gate NOT degraded and takes
// the shared lock.  This is the acquire that makes a live process VISIBLE to a
// future resetter's probe -- on Windows it is what makes the gate exist at all.
LockResult lock_lifetime_shared(int fd) {
#ifdef _WIN32
  // A bad HANDLE DEGRADES here rather than failing the open: unlike the reset
  // gate, a missing shared lock carries no wipe risk of its own (it only means
  // a FUTURE opener cannot see us), and Conflict would fail this open outright.
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) {
    return LockResult::Unsupported;
  }
  // NO LOCKFILE_EXCLUSIVE_LOCK: this is the SHARED acquire, and shared locks
  // stack -- every live peer holds this same byte shared at the same time.
  OVERLAPPED ov = lock_overlapped(kLifetimeLockByte);
  if (LockFileEx(handle, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0) {
    return LockResult::Acquired;
  }
  return classify_lock_win32(GetLastError());
#elif defined(F_OFD_SETLK)
  // The NARROW classification, as at the reset gate: only an errno that
  // proves the filesystem has no OFD locks degrades the open to unlocked.
  // Any other failure (ENOLCK above all, which is transient) is Ambiguous:
  // the open fails and Cache::start() retries it, so a live open is never
  // left invisible to a reclaimer's or resetter's exclusive probe because of
  // a passing error.
  const int e = shared_lifetime_errno(fd);
  if (e == 0) {
    return LockResult::Acquired;
  }
  if (e == EAGAIN || e == EACCES) {
    return LockResult::Conflict;
  }
  if (ofd_errno_is_persistent_unsupported(e)) {
    return LockResult::Unsupported;
  }
  return LockResult::Ambiguous;
#else
  (void)fd;
  return LockResult::Unsupported;
#endif
}

// Drop a held EXCLUSIVE lifetime probe WITHOUT taking the shared lock (used on
// error paths, and on Windows before taking the shared lock).
void unlock_lifetime(int fd) {
#ifdef _WIN32
  HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) {
    return;
  }
  OVERLAPPED ov = lock_overlapped(kLifetimeLockByte);
  UnlockFileEx(handle, 0, 1, 0, &ov);
#else
  (void)ofd_lock(fd, F_OFD_SETLK, F_UNLCK, kLifetimeLockByte);
#endif
}

// Does another open volume hold the lifetime lock?  For the warning in
// open_locked only.  Called under the init lock, before this volume takes its
// own.
bool lifetime_held_by_another(int fd) {
#ifdef _WIN32
  // Windows has no query.  The probe every multi-process opener makes at this
  // point does: whoever could meet it waits for the init lock.
  switch (try_lock_lifetime_exclusive(fd)) {
    case LockResult::Acquired:
      unlock_lifetime(fd);
      return false;
    case LockResult::Conflict:
      return GetLastError() == ERROR_LOCK_VIOLATION;
    default:
      return false;
  }
#elif defined(F_OFD_GETLK)
  // A query takes no lock, so it cannot make another process's open fail.  A
  // conflicting exclusive lock is a cleanup looking at the file, not an open
  // volume.
  struct flock fl{};
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = static_cast<off_t>(kLifetimeLockByte);
  fl.l_len = 1;
  return ::fcntl(fd, F_OFD_GETLK, &fl) == 0 && fl.l_type == F_RDLCK;
#else
  (void)fd;
  return false;
#endif
}

// kMinStripeSize and the directory sizing (directory_buckets_for) live in
// volume.hpp (shared with the small-tier sizing in cache.cpp and the tests).
// LAYOUT-CONSTANT INVARIANT: see the note next to the layout constants in
// volume.hpp; changing any of them REQUIRES bumping
// VolumeHeader::kFormatVersionMajor.

// Single source of truth for auto/explicit stripe geometry: init_stripes()
// lays it out, reset() stamps the count into the header, open() validates a
// reopened volume against it.  One definition keeps the three paths from ever
// disagreeing on the on-disk layout.
struct StripeGeometry {
  size_t num_stripes;
  size_t base_stripe_size;
  size_t stripe_remainder;
  // Directory buckets of EVERY stripe (directory_buckets_for over the base
  // stripe size): the last stripe's remainder adds none, so every directory
  // span, and with it every data offset, is the same.
  size_t directory_buckets;
};
StripeGeometry compute_stripe_geometry(size_t volume_size,
                                       size_t explicit_stripe_size, Tier tier) {
  const size_t usable_size = volume_size - VolumeHeader::kSize;
  constexpr size_t kStripeAlign = 4096;
  size_t num_stripes;
  size_t base_stripe_size;
  size_t stripe_remainder = 0;
  if (explicit_stripe_size == 0) {
    // Auto (default): target ~kAutoStripeGranularity per stripe, ROUNDED to
    // the nearest count and capped at kAutoStripeTarget.  Rounding closes the
    // single-stripe gap; the granularity is only a heuristic (a stripe's sole
    // hard floor is its ~700KB directory), so a slightly-under stripe is safe.
    // Even-tile the whole usable region (stripes SUM to usable_size, no wasted
    // tail); page-floor the base so every stripe offset stays 8-byte aligned
    // (the mmap directory's seq_cst atomics fault if misaligned) and let the
    // LAST stripe absorb the page-aligned remainder.
    num_stripes =
        (usable_size + kAutoStripeGranularity / 2) / kAutoStripeGranularity;
    num_stripes = std::clamp<size_t>(num_stripes, size_t{1}, kAutoStripeTarget);
    base_stripe_size = (usable_size / num_stripes) & ~(kStripeAlign - 1);
    if (base_stripe_size == 0) {
      num_stripes = 1;
      base_stripe_size = usable_size;
    } else {
      stripe_remainder = usable_size - base_stripe_size * num_stripes;
    }
  } else {
    // Explicit stripe_size: fixed-size stripes at the configured granularity,
    // clamped to kMinStripeSize and page-floored (a non-page-aligned value
    // would drift offsets out of alignment and fault the mmap atomics under
    // multi-process mode).  Any sub-stripe tail stays unused rather than
    // growing the last stripe, preserving the geometry the small-tier
    // carve-out depends on.
    base_stripe_size =
        std::max(explicit_stripe_size, kMinStripeSize) & ~(kStripeAlign - 1);
    num_stripes = usable_size / base_stripe_size;
    if (num_stripes == 0) {
      num_stripes = 1;
      base_stripe_size = usable_size;
    }
  }
  return {num_stripes, base_stripe_size, stripe_remainder,
          directory_buckets_for(base_stripe_size, tier)};
}

// Bytes from a stripe's start to its data area: the directory, page-rounded
// for an mmap directory, 8-aligned for an in-memory one so document starts
// stay 8-aligned (the v6 atomic-ref RMW requirement; DirEntry::kSize is 10).
size_t stripe_directory_span(bool mmap_directory, size_t buckets) {
  if (mmap_directory) {
    constexpr size_t kPageSize = 4096;
    const size_t dir_size = MmapDirectory::required_size(buckets);
    return ((dir_size + kPageSize - 1) / kPageSize) * kPageSize;
  }
  const size_t dir_area =
      buckets * Directory::kEntriesPerBucket * DirEntry::kSize;
  return (dir_area + 7u) & ~static_cast<size_t>(7u);
}

// True when every stripe of the geometry holds its directory and at least
// one document header after it.  A smaller stripe would seat its data area
// past the stripe end, so the capacity arithmetic underflows and every
// write extends the file before it fails.
bool stripe_geometry_fits(size_t volume_size, size_t explicit_stripe_size,
                          bool mmap_directory, Tier tier) {
  if (volume_size <= VolumeHeader::kSize) {
    return false;
  }
  // The last stripe only ever gains the remainder, so the base stripe is
  // the smallest one.
  const StripeGeometry geom =
      compute_stripe_geometry(volume_size, explicit_stripe_size, tier);
  return geom.base_stripe_size >=
         stripe_directory_span(mmap_directory, geom.directory_buckets) +
             Document::kHeaderSize;
}

// The stored time (milliseconds since the epoch) as a time_point.  The value
// comes from the cache file and may be damaged: one that is not positive reads
// as the epoch, and one past what system_clock can hold as the last
// millisecond it can.  The clock's resolution differs per standard library, so
// the limit does too.
std::chrono::system_clock::time_point time_from_stored_ms(int64_t ms) {
  using std::chrono::milliseconds;
  using std::chrono::system_clock;
  constexpr int64_t kLatestMs =
      std::chrono::duration_cast<milliseconds>(system_clock::duration::max())
          .count();
  return system_clock::time_point(
      milliseconds(std::clamp<int64_t>(ms, 0, kLatestMs)));
}

// Helper function to build AlternateInfo from a document
// Extracts common code from chain traversal lambdas
AlternateInfo build_alternate_info(const DocumentReader& reader,
                                   uint64_t disk_offset) {
  const Document& doc = reader.document();

  AlternateInfo info;
  info.id = static_cast<AlternateId>(doc.alternate_id);
  info.disk_offset = disk_offset;
  info.content_length = doc.total_len;
  info.hit_count = doc.hit_count;
  info.last_access = time_from_stored_ms(doc.last_access);
  auto header_span = reader.header();
  info.header.assign(header_span.begin(), header_span.end());

  return info;
}

// Map a document at abs_offset, validate the header, and optionally remap
// if the on-disk document is larger than initial_size.  Returns the mapped
// region (caller must unmap) and a valid DocumentReader, or nullopt.
struct MappedDocument {
  std::span<std::byte> region;
  DocumentReader reader;
};

// Every document starts on an 8-byte boundary, so every write cursor is one.
constexpr bool is_aligned_cursor(uint64_t position) {
  return position % 8 == 0;
}

// How much to map of a document whose length is not known yet: `length`, but
// not past the end of its stripe, which can be the end of the file.  No
// document reaches further.
uint64_t map_length_within(const Stripe& stripe, uint64_t abs_offset,
                           uint64_t length) {
  const uint64_t end = stripe.offset + stripe.size;
  return abs_offset < end ? std::min(length, end - abs_offset) : length;
}

static std::optional<MappedDocument> map_document(MappedFile& mf,
                                                  uint64_t abs_offset,
                                                  size_t initial_size,
                                                  uint64_t stripe_size,
                                                  bool allow_remap) {
  auto mapped =
      mf.map_region(abs_offset, initial_size, MappedFile::MapMode::ReadOnly);
  if (!mapped) return std::nullopt;

  DocumentReader reader(kSharedMapping, *mapped);
  if (!reader.is_valid()) {
    mf.unmap_region(*mapped);
    return std::nullopt;
  }

  if (allow_remap && reader.document().len > initial_size) {
    if (reader.document().len > stripe_size) {
      mf.unmap_region(*mapped);
      return std::nullopt;  // Corrupted len
    }
    mf.unmap_region(*mapped);
    size_t full_size = reader.document().len;
    mapped =
        mf.map_region(abs_offset, full_size, MappedFile::MapMode::ReadOnly);
    if (!mapped) return std::nullopt;
    reader = DocumentReader(kSharedMapping, *mapped);
    if (!reader.is_valid()) {
      mf.unmap_region(*mapped);
      return std::nullopt;
    }
  }

  return MappedDocument{*mapped, reader};
}

class VolumeReadHandleImpl : public ReadHandleImpl {
 public:
  // per-thread-shard lifetime anchor (see VolumeReadAnchor in
  // volume.hpp).  Set on disk-hit reads of a Cache-owned Volume; pins the
  // Volume AND the MappedFile for the handle's lifetime through one
  // thread-affine refcount.  When null (a Volume not owned by a Cache),
  // the members below carry the lifetime instead: mapped_file pins the
  // mapping the spans alias, as the anchor does, and volume_weak reaches
  // the Volume while it lives.
  std::shared_ptr<VolumeReadAnchor> anchor;
  std::shared_ptr<MappedFile> mapped_file;  // no-anchor path: strong pin
  // No-anchor path: the stripe generation this handle was read in.  The
  // raw `stripe` belongs to it; a close() frees that generation and a
  // later open() builds a new one, so every call through `stripe` passes
  // it and is refused once it has gone (as a write handle's commit is).
  uint64_t stripe_generation = Volume::kAnyStripeGeneration;
  std::span<std::byte> mapping;
  Document doc;
  std::vector<std::byte> ram_buffer;  // Owns RAM cache data (spans point here)
  std::span<const std::byte> header_data;
  std::span<const std::byte> content_data;
  bool is_ram_hit = false;
  // Lease amendment (2026-07-07): references for the checked
  // ReadHandle::renew_lease().  Set only on disk-hit (mmap-borrow) paths.
  // volume_weak PINS the Volume for the duration of a renew (see
  // renew_lease below) so the raw `stripe` and the mapping outlive a
  // client-paced drain that races Cache::stop() — the borrow-lifetime
  // use-after-free the old raw Volume* left open (the mapping pin alone
  // does not keep the Volume or its _stripes alive).  epoch_start is
  // the served document's exposure threshold (BorrowEpoch); the checked
  // renew fails (so the embedder copies/aborts) iff G passed it.
  std::weak_ptr<Volume> volume_weak;
  Stripe* stripe = nullptr;
  BorrowEpoch epoch_start{};
  // receipt for this borrow's entry in the stripe's
  // outstanding-borrow slot; surrendered below so that CLOSING the handle
  // (not lease expiry) is what returns write capacity to the stripe.
  BorrowToken borrow{};

  ~VolumeReadHandleImpl() override {
    if (anchor) {
      // Anchored path: the Volume object and the MappedFile are
      // strongly pinned.  The raw Stripe* is NOT — anchor->torn (see its
      // comment in volume.hpp) says this handle's stripe generation was
      // freed, so the borrow count died with it and must not be touched.
      // release_borrow loads the latch itself, inside its HandleCall: a
      // check out here would not be ordered against a stop() that frees
      // the stripes on another thread.  The unmap is unconditional: the
      // pinned MappedFile owns that mapping regardless of stripe teardown.
      if (borrow.active && stripe != nullptr) {
        anchor->volume->release_borrow(stripe, borrow, &anchor->torn);
      }
      if (!mapping.empty()) {
        anchor->mapped_file->unmap_region(mapping);
      }
      return;
    }
    // Legacy weak path (no anchor: direct Volume use).
    // drop this borrow from the stripe's outstanding-borrow
    // slot.  Same Volume-pin as renew_lease(): lock the weak_ptr so
    // `stripe` is not freed mid-release; if the Volume is gone the slot's
    // memory is gone with it (nothing to release — a slot persisted in a
    // shared mmap is cleared by the next ceiling-forced wrap's reset).
    if (borrow.active && stripe != nullptr) {
      if (auto vol = volume_weak.lock()) {
        vol->release_borrow(stripe, borrow, nullptr, stripe_generation);
      }
    }
    // The pinned MappedFile owns the mapping whether or not the Volume
    // still exists; the last handle to drop it releases the whole mapping.
    if (mapped_file && !mapping.empty()) {
      mapped_file->unmap_region(mapping);
    }
  }

  [[nodiscard]] std::span<const std::byte> header() const override {
    return header_data;
  }
  [[nodiscard]] std::span<const std::byte> content() const override {
    return content_data;
  }
  [[nodiscard]] uint64_t content_length() const override {
    return doc.total_len;
  }
  [[nodiscard]] bool is_ram_cache_hit() const override { return is_ram_hit; }
  [[nodiscard]] std::optional<std::span<const std::byte>> mapped_view()
      const override {
    if (!mapping.empty()) {
      return std::span<const std::byte>(mapping);
    }
    return std::nullopt;
  }

  [[nodiscard]] uint64_t content_file_offset() const override {
    if (is_ram_hit || content_data.empty()) return kNoFileOffset;
    const std::byte* base = nullptr;
    if (anchor) {
      base = anchor->mapped_file->persistent_base();
    } else if (mapped_file) {
      base = mapped_file->persistent_base();
    }
    if (base == nullptr) return kNoFileOffset;
    return static_cast<uint64_t>(
        reinterpret_cast<const std::byte*>(content_data.data()) - base);
  }

  bool renew_lease() override {
    if (is_ram_hit || stripe == nullptr) {
      return false;
    }
    // Lease amendment (2026-07-07): pin the Volume (hence its _stripes, the raw
    // `stripe` we deref, and its _mapped_file mapping) for the duration of
    // the call.  A client-paced zero-copy drain can outlive Cache::stop();
    // locking the Volume weak_ptr guarantees `stripe` is not freed
    // mid-renew (the prior raw Volume* + a mapping pin kept the
    // mapping but NOT the Volume/_stripes -> a use-after-free under nginx
    // reload / worker exit).  Expired == cache torn down: nothing to renew.
    if (anchor) {  // strong pin, Volume always reachable
      // False when this handle's stripe generation was torn down (the
      // latch is loaded inside the call, see Volume::HandleCall).
      return anchor->volume->renew_read_lease(stripe, epoch_start, borrow,
                                              &anchor->torn);
    }
    auto vol = volume_weak.lock();
    if (!vol) {
      return false;
    }
    return vol->renew_read_lease(stripe, epoch_start, borrow, nullptr,
                                 stripe_generation);
  }

  LeaseRenewal renew_lease_strict() override {
    // Aliased-path per-send validation.  Same Volume-pin as
    // renew_lease(): a client-paced aliased drain can outlive Cache::stop(),
    // so lock the Volume weak_ptr to keep `stripe` and the mapping alive for
    // the call.  RAM hit / torn-down cache / no stripe: no lease applies.
    if (is_ram_hit || stripe == nullptr) {
      return LeaseRenewal::kLeasesOff;
    }
    if (anchor) {  // strong pin; torn generation => kTorn, do not alias
      return anchor->volume->renew_read_lease_strict(stripe, epoch_start,
                                                     borrow, &anchor->torn);
    }
    auto vol = volume_weak.lock();
    if (!vol) {
      return LeaseRenewal::kTorn;  // cache gone mid-drain: do not keep
                                   // aliasing.
    }
    return vol->renew_read_lease_strict(stripe, epoch_start, borrow, nullptr,
                                        stripe_generation);
  }

  uint64_t ns_until_forced_wrap() const override {
    if (is_ram_hit || stripe == nullptr) {
      return UINT64_MAX;
    }
    if (anchor) {  // strong pin; torn generation => no ceiling to report
      return anchor->volume->ns_until_forced_wrap(stripe, &anchor->torn);
    }
    auto vol = volume_weak.lock();
    if (!vol) {
      return UINT64_MAX;
    }
    return vol->ns_until_forced_wrap(stripe, nullptr, stripe_generation);
  }
};

// A std::allocator that default-initializes on resize(): growing a write
// handle's buffer for WriteHandle::reserve() must not zero megabytes the
// caller is about to overwrite anyway.
template <class T>
struct DefaultInitAllocator : std::allocator<T> {
  template <class U>
  struct rebind {
    using other = DefaultInitAllocator<U>;
  };
  DefaultInitAllocator() noexcept = default;
  template <class U>
  explicit DefaultInitAllocator(
      const DefaultInitAllocator<U>& /*other*/) noexcept {}
  template <class U>
  void construct(U* p) noexcept(std::is_nothrow_default_constructible_v<U>) {
    ::new (static_cast<void*>(p)) U;
  }
  template <class U, class... Args>
  void construct(U* p, Args&&... args) {
    std::construct_at(p, std::forward<Args>(args)...);
  }
};

// Common base class for write handle implementations
// Eliminates code duplication between regular and alternate write handles
class VolumeWriteHandleBase : public WriteHandleImpl {
 public:
  // The Volume is NOT owned by this handle, and the handle can outlive it: an
  // embedder that still holds an open write handle when the Cache is reset or
  // torn down is exactly the case Cache::Impl's volume vector destroys out
  // from under it.  A raw Volume* here read freed memory the moment any
  // operation dereferenced it, which is the same borrow-lifetime fault
  // VolumeReadHandleImpl already carries a weak_ptr to avoid.  So: hold a weak
  // reference and take a strong one for the duration of any operation that
  // touches the Volume -- including `stripe`, which points INTO the Volume's
  // storage and is only valid while the Volume is pinned.  A handle whose
  // Volume is gone fails with CacheError::Closed, the same error the adjacent
  // aborted/closed branches return, so a caller sees a clean failure rather
  // than undefined behaviour.
  //
  // NOT every Volume is shared-owned. Cache::add_volume_locked builds them
  // with make_shared, and those are the ones destroyed under an open handle;
  // a Volume constructed DIRECTLY (as several tests and any standalone
  // embedder do) has no shared owner, so weak_from_this() is empty and there
  // is nothing to track. Its lifetime stays the caller's contract, exactly as
  // before this guard existed, so that case keeps the raw pointer rather than
  // failing every write. `guarded` records which of the two applies.
  std::weak_ptr<Volume> volume_weak;
  Volume* volume_raw = nullptr;
  bool guarded = false;
  // `stripe` is valid only while the stripe generation this handle was
  // created in is alive.  Pinning the Volume object is not enough for
  // that: Cache::stop() frees the stripes (Volume::close) and keeps the
  // Volume, and a later start() builds new stripes in the same object.
  // So the handle never dereferences `stripe` itself; the commit hands it
  // to the Volume together with `generation`, and the Volume refuses it
  // (CacheError::Closed, nothing written) once that generation is gone.
  Stripe* stripe = nullptr;
  uint64_t generation = 0;
  CacheKey key;
  std::vector<std::byte> header;
  std::vector<std::byte, DefaultInitAllocator<std::byte>> content;
  uint64_t expected_length = 0;
  size_t written = 0;
  bool closed = false;
  bool aborted = false;
  // Told about a successful commit (see Volume::set_commit_observer).
  std::weak_ptr<WriteCommitObserver> commit_observer;

  ~VolumeWriteHandleBase() override = default;

  // The Volume to operate on, pinned for the caller's scope when it is
  // shared-owned. `pin` is null in the unguarded case; `ptr` is null only
  // when a shared-owned Volume has already been destroyed -- the stale-handle
  // case every caller reports as CacheError::Closed.
  struct VolumeRef {
    std::shared_ptr<Volume> pin;
    Volume* ptr = nullptr;
    explicit operator bool() const { return ptr != nullptr; }
    Volume* operator->() const { return ptr; }
    Volume& operator*() const { return *ptr; }
  };

  [[nodiscard]] VolumeRef acquire_volume() const {
    if (!guarded) {
      return VolumeRef{nullptr, volume_raw};
    }
    auto pin = volume_weak.lock();
    if (!pin) {
      return VolumeRef{};
    }
    Volume* const ptr = pin.get();
    return VolumeRef{std::move(pin), ptr};
  }

  void set_header(std::span<const std::byte> h) override {
    header.assign(h.begin(), h.end());
  }

  void set_content_length(uint64_t length) override {
    expected_length = length;
  }

  std::expected<size_t, CacheError> write(
      std::span<const std::byte> data) override {
    auto admitted = admit_append(data.size());
    if (!admitted) {
      return make_unexpected(admitted.error());
    }
    content.insert(content.end(), data.begin(), data.end());
    written += data.size();
    return data.size();
  }

  // WriteHandle::reserve: grow the buffer by `length` bytes, without zeroing
  // them (DefaultInitAllocator), and hand them to the caller to fill.  The
  // commit takes the buffer as it stands at close, so the checksum covers
  // whatever the caller wrote into the span.
  std::expected<std::span<std::byte>, CacheError> reserve(
      size_t length) override {
    auto admitted = admit_append(length);
    if (!admitted) {
      return make_unexpected(admitted.error());
    }
    const size_t start = content.size();
    content.resize(start + length);
    written += length;
    return std::span<std::byte>(content).subspan(start, length);
  }

  std::expected<void, CacheError> close() override {
    if (aborted) {
      return make_unexpected(CacheError::Closed);
    }
    if (closed) {
      return {};
    }
    // Pin the Volume across the commit, for the same reason write() does.
    // Taken HERE rather than inside each do_commit() override so that a new
    // subclass cannot reintroduce the raw dereference by forgetting to.
    const VolumeRef vol = acquire_volume();
    closed = true;
    if (!vol) {
      return make_unexpected(CacheError::Closed);
    }

    auto committed = do_commit(*vol);
    if (committed) {
      if (auto observer = commit_observer.lock()) {
        observer->on_write_committed(written);
      }
    }
    return committed;
  }

  void abort() override { aborted = true; }

  [[nodiscard]] size_t bytes_written() const override { return written; }

 protected:
  // The checks every append (write or reserve) passes BEFORE anything is
  // buffered, and the one-time buffer reservation from the declared length.
  std::expected<void, CacheError> admit_append(size_t length) {
    if (aborted || closed) {
      return make_unexpected(CacheError::Closed);
    }
    // Pin the Volume for this call: it may have been destroyed while this
    // handle stayed open.  Nothing below may touch it (or `stripe`) without
    // this.
    const VolumeRef vol = acquire_volume();
    if (!vol) {
      return make_unexpected(CacheError::Closed);
    }
    // The cache was stopped (and perhaps started again) since this handle
    // was created: its commit would be refused, so do not buffer for it.
    // An early answer only; the commit makes the check that counts.
    if (vol->stripe_generation() != generation) {
      return make_unexpected(CacheError::Closed);
    }
    // Configured per-object bound, checked on the running total
    // BEFORE anything is buffered, so a streamed write fails at the first
    // chunk that would cross the bound.  Covers both the plain and the
    // alternate write paths (they share this base).  0 = unbounded.
    // When max_object_size is set above the kMaxContentSize guard below
    // (~4 GB), kMaxContentSize fires first with NoSpace instead of
    // ObjectTooLarge — both reject; the ordering only picks which error
    // the caller sees.
    const size_t max_object_size = vol->config().max_object_size;
    if (max_object_size > 0 && written + length > max_object_size) {
      return make_unexpected(CacheError::ObjectTooLarge);
    }
    // Enforce size limit: Document::len is uint32_t, so the maximum
    // content size is bounded.  Also prevents unbounded memory
    // accumulation from a malicious origin that never ends a response.
    // (Checked as `length > max - written` so a huge reserve() length
    // cannot wrap the sum.)
    constexpr size_t kMaxContentSize =
        std::numeric_limits<uint32_t>::max() - Document::kHeaderSize;
    if (written > kMaxContentSize || length > kMaxContentSize - written) {
      return make_unexpected(CacheError::NoSpace);
    }
    // Reserve space if we know the expected length to avoid reallocations
    if (content.empty() && expected_length > 0) {
      content.reserve(expected_length);
    }
    return {};
  }

  // Subclasses implement this to perform the actual commit
  virtual std::expected<void, CacheError> do_commit(Volume& vol) = 0;
};

class VolumeWriteHandleImpl : public VolumeWriteHandleBase {
 protected:
  std::expected<void, CacheError> do_commit(Volume& vol) override {
    return vol.commit_write(stripe, key, std::span<const std::byte>(header),
                            std::span<const std::byte>(content), generation);
  }
};

class VolumeAlternateWriteHandleImpl : public VolumeWriteHandleBase {
 public:
  AlternateId alternate_id = AlternateId::Original;

 protected:
  std::expected<void, CacheError> do_commit(Volume& vol) override {
    return vol.commit_alternate_write(
        stripe, key, alternate_id, std::span<const std::byte>(header),
        std::span<const std::byte>(content), generation);
  }
};

// Convert a lease config duration to steady-clock ns (0 = disabled).
uint64_t lease_ms_to_ns(std::chrono::milliseconds ms) {
  if (ms.count() <= 0) {
    return 0;
  }
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(ms).count());
}

// Reader stamp for a process-local lease slot (non-mmap stripes):
// CAS-max with the write-avoidance guard, seq_cst — mirrors
// MmapDirectory::stamp_lease_expiry for the shared slot.
void cas_max_lease(std::atomic<uint64_t>& slot, uint64_t new_expiry_ns,
                   uint64_t skip_if_at_least_ns) {
  uint64_t cur = slot.load(std::memory_order_seq_cst);
  while (cur < skip_if_at_least_ns) {
    if (slot.compare_exchange_weak(cur, new_expiry_ns,
                                   std::memory_order_seq_cst,
                                   std::memory_order_seq_cst)) {
      return;
    }
  }
}

// Monotonic high-water-mark update for a telemetry counter.  A plain
// load-compare-store loses a concurrent higher sample (the reader that
// observed the real maximum can be the one whose store is overwritten), so
// the update is a CAS loop and the mark only ever moves up.
void cas_max_counter(std::atomic<uint64_t>& slot, uint64_t candidate) {
  uint64_t cur = slot.load(std::memory_order_relaxed);
  while (candidate > cur) {
    if (slot.compare_exchange_weak(cur, candidate, std::memory_order_relaxed,
                                   std::memory_order_relaxed)) {
      return;
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// fingerprint_cache_path (declared in volume.hpp): encode on-disk FORMAT +
// GEOMETRY into the cache filename so peers with different layouts open
// DIFFERENT files during an overlapping upgrade and never share a ring.
//
// Lives just OUTSIDE the anonymous namespace above so it has external linkage
// for cache.cpp, but pairs with compute_stripe_geometry (visible here via the
// unnamed namespace) which it calls directly for the canonical geometry.
namespace {

// FNV-1a 64-bit.  offset basis / prime are the canonical constants.
constexpr uint64_t kFnv1a64OffsetBasis = 0xcbf29ce484222325ULL;
constexpr uint64_t kFnv1a64Prime = 0x100000001b3ULL;

inline uint64_t fnv1a64_step(uint64_t h, uint8_t byte) {
  return (h ^ static_cast<uint64_t>(byte)) * kFnv1a64Prime;
}

}  // namespace

// Shared fingerprint-name classifier (declared in volume.hpp).  External
// linkage so the name generator's idempotency guard and the superseded-file GC
// classifier share ONE definition of the shape rule.  True iff `stem` ends with
// a "-<one-or-more-digits>-<16 lowercase hex>" tail (manual parse; no <regex>).
bool stem_is_fingerprinted(const std::string& stem) {
  const size_t n = stem.size();
  // Minimum shape: "-" + one digit + "-" + 16 hex == 19 chars.
  if (n < 19) {
    return false;
  }
  const size_t hex_begin = n - 16;
  for (size_t j = hex_begin; j < n; ++j) {
    const char c = stem[j];
    const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!is_hex) {
      return false;
    }
  }
  // '-' immediately before the 16-hex hash.
  if (hex_begin < 1 || stem[hex_begin - 1] != '-') {
    return false;
  }
  // One-or-more decimal digits (the format major) before that '-'.
  size_t d = hex_begin - 1;
  while (d > 0 && stem[d - 1] >= '0' && stem[d - 1] <= '9') {
    --d;
  }
  if (d == hex_begin - 1) {
    return false;  // no digits
  }
  // '-' immediately before the digit run.
  return d >= 1 && stem[d - 1] == '-';
}

// The base stem preceding a fingerprint tail (declared in volume.hpp).  Parse
// mirrors stem_is_fingerprinted EXACTLY so the two never disagree on where the
// tail begins.  Returns `stem` unchanged when it carries no fingerprint tail.
std::string fingerprint_base_stem(const std::string& stem) {
  if (!stem_is_fingerprinted(stem)) {
    return stem;
  }
  const size_t n = stem.size();
  const size_t hex_begin = n - 16;  // start of the 16-hex hash
  // Walk the decimal digit run backward (same scan as the classifier).
  size_t d = hex_begin - 1;  // sits on the '-' before the hash
  while (d > 0 && stem[d - 1] >= '0' && stem[d - 1] <= '9') {
    --d;
  }
  // stem[d - 1] is the '-' that opens the tail (guaranteed by the classifier);
  // the base stem is everything strictly before it.
  return stem.substr(0, d - 1);
}

std::optional<uint32_t> fingerprint_major(const std::string& stem) {
  if (!stem_is_fingerprinted(stem)) {
    return std::nullopt;
  }
  const size_t begin = fingerprint_base_stem(stem).size() + 1;
  const size_t end = stem.size() - 17;  // the '-' before the 16-hex hash
  // No generated name has a leading zero or a major past 32 bits.
  if (stem[begin] == '0' || end - begin > 10) {
    return std::nullopt;
  }
  uint64_t major = 0;
  for (size_t i = begin; i < end; ++i) {
    major = major * 10 + static_cast<uint64_t>(stem[i] - '0');
  }
  if (major > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(major);
}

std::string resolve_unsized_cache_path(const std::string& path) {
  namespace fs = std::filesystem;
  const fs::path p = utf8_to_path(path);
  const std::string stem = path_to_utf8(p.stem());
  const std::string ext = path_to_utf8(p.extension());
  const std::string prefix =
      stem + "-" + std::to_string(VolumeHeader::kFormatVersionMajor) + "-";
  const size_t expected_size = prefix.size() + 16 + ext.size();

  std::error_code ec;
  const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
  std::string best;
  fs::file_time_type best_mtime{};
  for (fs::directory_iterator it(dir, ec), end; it != end && !ec;
       it.increment(ec)) {
    const std::string name = path_to_utf8(it->path().filename());
    if (name.size() != expected_size ||
        name.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    if (!ext.empty() &&
        name.compare(name.size() - ext.size(), ext.size(), ext) != 0) {
      continue;
    }
    bool all_hex = true;
    for (size_t i = prefix.size(); i < prefix.size() + 16; ++i) {
      const char c = name[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
        all_hex = false;
        break;
      }
    }
    if (!all_hex) {
      continue;
    }
    std::error_code mtime_ec;
    const auto mtime = fs::last_write_time(it->path(), mtime_ec);
    if (mtime_ec) {
      continue;
    }
    const std::string full = path_to_utf8(it->path());
    if (best.empty() || mtime > best_mtime ||
        (mtime == best_mtime && full > best)) {
      best = full;
      best_mtime = mtime;
    }
  }
  return best.empty() ? path : best;
}

namespace {

// What the file name and VolumeHeader::layout_fingerprint carry: a hash over
// everything that decides where the entries of a volume are.
uint64_t layout_fingerprint(const StripeGeometry& g, bool mmap_directory) {
  // geohash = FNV-1a 64-bit over a CANONICAL, fixed-width, LITTLE-ENDIAN byte
  // serialization, emitted via EXPLICIT byte extraction (never memcpy a struct,
  // never hash a raw size_t) so the value is stable across compiler, word size
  // and host endianness.  Field ORDER is load-bearing.
  uint64_t h = kFnv1a64OffsetBasis;
  const auto mix_u16_le = [&](uint16_t v) {
    h = fnv1a64_step(h, static_cast<uint8_t>(v & 0xFFu));
    h = fnv1a64_step(h, static_cast<uint8_t>((v >> 8) & 0xFFu));
  };
  const auto mix_u8 = [&](uint8_t v) { h = fnv1a64_step(h, v); };
  const auto mix_u64_le = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i) {
      h = fnv1a64_step(h, static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
    }
  };

  mix_u16_le(VolumeHeader::kFormatVersionMajor);          // 1. format major
  mix_u8(static_cast<uint8_t>(mmap_directory ? 1 : 0));   // 2. mmap flag
  mix_u64_le(static_cast<uint64_t>(g.num_stripes));       // 3. stripe count
  mix_u64_le(static_cast<uint64_t>(g.base_stripe_size));  // 4. base stripe size
  mix_u64_le(static_cast<uint64_t>(g.stripe_remainder));  // 5. remainder
  // 6. The shared directory's layout/protocol version, for mmap volumes
  // only: peers whose MmapDirectory versions differ must never map the same
  // file (a v1 binary would count its borrows where a v2 writer never
  // looks, and init() over the other's directory).  Single-process files
  // carry no shared directory, so their names are unaffected.
  if (mmap_directory) {
    mix_u16_le(MmapDirectory::kVersion);
  }
  // 7. Directory buckets per stripe (format 10): peers whose binaries size
  // the directory differently never share a file.
  mix_u64_le(static_cast<uint64_t>(g.directory_buckets));
  return h;
}

}  // namespace

std::string fingerprint_cache_path(const std::string& path, size_t size,
                                   size_t stripe_size, bool mmap_directory,
                                   Tier tier) {
  namespace fs = std::filesystem;
  const fs::path p = utf8_to_path(path);
  const std::string stem = path_to_utf8(p.stem());
  const std::string ext = path_to_utf8(p.extension());

  // Unsized mode: a size below the header floor (notably the documented
  // size == 0 "resolve from the file at open()" mode, see Cache::add_volume)
  // has no derivable geometry -- compute_stripe_geometry's `size - kSize`
  // would underflow and hash garbage that even differs by word size.
  // Resolve to the file a sized current-major peer would be using (see
  // resolve_unsized_cache_path), falling back to the raw legacy path.
  if (size < VolumeHeader::kSize) {
    return resolve_unsized_cache_path(path);
  }

  // Idempotency: never re-fingerprint an already-fingerprinted path.
  //
  // Known limitation (inherent to the no-<regex> tail parse): a contrived
  // operator-supplied filename whose stem literally ends in
  // "-<digits>-<16 lowercase hex>" is mistaken for one of our fingerprints and
  // returned unchanged, so that one hand-named cache does not gain the
  // fingerprint's cross-format isolation.  It never collides with a genuinely
  // fingerprinted sibling (whose hash is a 64-bit function of the real
  // geometry), and same-named peers normally carry the same layout the
  // operator gave them.  Same-named MP peers whose configs derive DIFFERENT
  // layouts are told apart by the header (VolumeHeader::layout_fingerprint) in
  // open_locked's geometry gate.
  if (stem_is_fingerprinted(stem)) {
    return path;
  }

  const StripeGeometry g = compute_stripe_geometry(size, stripe_size, tier);

  const uint64_t h = layout_fingerprint(g, mmap_directory);

  // Render the full u64 as 16 lowercase hex chars, most-significant nibble
  // first.
  static constexpr char kHex[] = "0123456789abcdef";
  char geohash[17];
  for (int i = 0; i < 16; ++i) {
    geohash[15 - static_cast<size_t>(i)] = kHex[(h >> (4 * i)) & 0xFu];
  }
  geohash[16] = '\0';

  const std::string new_stem =
      stem + "-" + std::to_string(VolumeHeader::kFormatVersionMajor) + "-" +
      geohash;
  // Rejoin under the ORIGINAL parent (filesystem-correct; empty parent stays a
  // bare relative name).  Multi-dot inputs (e.g. cyclone.dat.small) split on
  // the LAST dot, giving stem "cyclone.dat" + ext ".small" -> a distinct,
  // correct "cyclone.dat-<fmt>-<hash>.small".
  const fs::path result = p.parent_path() / utf8_to_path(new_stem + ext);
  return path_to_utf8(result);
}

#ifndef _WIN32
// POSIX opener-side inode re-validation (declared in volume.hpp).  True iff
// `fd` and `path` still resolve to the SAME live inode; false if either stat
// fails, the device/inode differ, or the path's link count is 0 -- meaning the
// file was unlinked or replaced out from under the caller.  Kept tiny and free
// of side effects so open_locked's fail-closed branch, and its unit test, share
// one definition.
bool inodes_match(int fd, const std::string& path) {
  struct stat st_fd{};
  struct stat st_path{};
  if (::fstat(fd, &st_fd) != 0) {
    return false;
  }
  if (::stat(path.c_str(), &st_path) != 0) {
    return false;
  }
  return st_fd.st_dev == st_path.st_dev && st_fd.st_ino == st_path.st_ino &&
         st_fd.st_nlink != 0;
}
#endif

#ifndef _WIN32
// Live backing-file identity from the OPEN fd (declared in volume.hpp).  The GC
// keep-set is built from this kernel {dev,ino}, never from string paths, so a
// symlinked / relative / ".."-laden alias of a live volume can never be
// mistaken for a deletable superseded file.
std::optional<FileIdentity> Volume::backing_identity() const {
  if (_fd < 0) {
    return std::nullopt;
  }
  struct stat st{};
  if (::fstat(_fd, &st) != 0) {
    return std::nullopt;
  }
  return std::make_pair(st.st_dev, st.st_ino);
}
#endif

#ifndef _WIN32
namespace {

// Age floor for GC candidates: skip any file modified within this window of
// now.  This is a RACE-REDUCER, NOT a safety property -- the exclusive
// lifetime-lock probe below is what actually proves a file is unheld.  The
// floor merely spares a brand-new superseded-named file that a peer just
// created but has not yet opened+locked (a narrow open()->lock() window) from
// being probed at all.  Overridable per call for deterministic tests.
constexpr std::chrono::seconds kDefaultGcAgeFloor{60};

}  // namespace

// ===========================================================================
// gc_superseded_volumes  --  opt-in startup GC of SUPERSEDED fingerprint files
// ===========================================================================
//
// Disk hygiene ONLY.  Structural-fingerprint filenames (fingerprint_cache_path)
// make peers with different on-disk layouts open DIFFERENT files, so an upgrade
// leaves the OLD fingerprinted file on disk forever.  This reclaims those, and
// it must NEVER weaken the upgrade-safety the fingerprinting bought.  Each
// candidate is proven safe THREE independent ways before unlink -- keep-set +
// exclusive lifetime-lock probe + inode revalidation + header magic -- and any
// failure on any path is a non-fatal SKIP.  GC must never fail start().
//
// SCOPE / "superseded" is STRUCTURAL, not provenance-based: a candidate is any
// unheld, aged, valid-header, fingerprint-shaped file whose base stem matches a
// live volume ROOTED IN THE SAME DIRECTORY.  GC does not (and cannot cheaply)
// distinguish a file THIS cache wrote earlier from a co-located FOREIGN but
// valid Cyclone volume under a matching name -- both are reclaimed.  The
// base-stem match is scoped PER DIRECTORY (not against any live volume
// anywhere) so a same-base coincidence across two directories cannot make an
// unrelated cache's file in one a candidate on the strength of a live volume in
// the other.  Callers enable this only for a cache-exclusive directory (see the
// CacheConfig::gc_superseded_on_start note).
//
// SAFETY INVARIANTS (each maps to a reviewer-mandated property):
//
//   I1  We unlink ONLY while THIS call holds the volume's EXCLUSIVE lifetime
//       lock (try_lock_lifetime_exclusive == Acquired).  A live peer holds that
//       byte SHARED for the whole life of its open Volume
//       (lock_lifetime_shared, released only by its last close), and
//       shared/exclusive conflict, so an Acquired exclusive PROVES no peer
//       currently holds the file open.  We keep the exclusive lock held THROUGH
//       the unlink, so no peer can open+lock in the gap between the proof and
//       the unlink.
//
//   I2  A DRAINING peer (an old worker still serving mid-upgrade) keeps its
//       inode open and its shared OFD lock held until its last close, so our
//       exclusive probe returns Conflict and we skip -- we never wipe a file a
//       worker is still serving from.
//
//   I3  The REAL protection for a peer that opens the SAME superseded file
//   while
//       GC runs is the lock conflict at its lock_lifetime_shared vs our
//       exclusive probe, plus its own open_locked inode revalidation -- NOT the
//       reset-gate exclusive probe inside open_locked (a same-format opener has
//       needs_reset == false and never reaches that probe).  GC couples to
//       inodes_match for exactly the name->inode TOCTOU that revalidation
//       covers on the opener side.
//
//   I4  A legacy un-fingerprinted cyclone.dat is never even a candidate: its
//       stem fails stem_is_fingerprinted, so we skip it before any fd work.
//
//   I5  Live volumes -- INCLUDING the ".small" sibling, which is its own entry
//       in the live set -- are never candidates: their inode is in the keep-set
//       (skipped at classification) and, even if a backing_identity() lookup
//       failed, they still hold the shared lifetime lock so the exclusive probe
//       would Conflict (I1/I2).  Two independent guards.
//
// POSIX-ONLY, and that is a deliberate SCOPE choice -- NOT a claim that Windows
// has no live peers.  It once was: this function used to argue that an
// MSI/package upgrade fully stops every old worker before the new binary opens
// the cache.  That is false (a w3wp can outlive a WAS stop, and an overlapped
// recycle deliberately runs two), which is exactly why the lifetime lock is now
// implemented on Windows too.
//
// GC stays compiled out on Windows because the safety argument it needs is not
// established there, not because it would be pointless.  Specifically: the
// Windows open path drops its exclusive probe before taking the shared lock (no
// atomic downgrade), leaving a window in which a GC that took the exclusive
// lock would wrongly conclude a LIVE volume is unheld -- and the POSIX
// opener-side inodes_match revalidation that backstops precisely this TOCTOU is
// itself POSIX-only.  Enabling GC on Windows therefore requires closing that
// downgrade gap and providing an inode-revalidation equivalent first; see the
// WINDOWS DOWNGRADE GAP note in open_locked.
void gc_superseded_volumes(const std::vector<Volume*>& live_volumes,
                           std::chrono::seconds age_floor) {
  namespace fs = std::filesystem;

  // (a) Build the GLOBAL keep-set K of live backing identities, plus a
  //     PER-DIRECTORY map from each directory to the base stems of the live
  //     volumes ROOTED IN IT.  The keep-set is global because a live inode is
  //     live regardless of which name resolves to it, but the base-stem match
  //     MUST be scoped per directory: a candidate in directory B may share a
  //     base stem with a live volume that lives only in directory A, and it is
  //     NOT superseded-by-us just because an unrelated cache elsewhere happens
  //     to use the same base name.  Two independent global sets would let such
  //     a cross-directory base-stem coincidence make a valid FOREIGN Cyclone
  //     volume in B a candidate (the lock + keep-set still stop a LIVE/held
  //     file, but we must not even consider an unrelated cache's file).
  std::set<std::pair<dev_t, ino_t>> keep;  // K: identities we must never delete
  std::map<fs::path, std::set<std::string>>
      dir_base_stems;  // dir -> base stems of live volumes rooted THERE
  for (const Volume* v : live_volumes) {
    if (v == nullptr) {
      continue;
    }
    if (auto id = v->backing_identity()) {
      keep.insert(*id);
    }
    const fs::path vpath =
        utf8_to_path(v->config().path);  // public accessor (_config private)
    fs::path parent = vpath.parent_path();
    if (parent.empty()) {
      parent = fs::path(".");
    }
    dir_base_stems[parent].insert(
        fingerprint_base_stem(path_to_utf8(vpath.stem())));
  }
  // Fail closed if we learned no live identity or no directory/base stem:
  // without a keep-set we cannot prove a candidate is not one of the live
  // files.  (The per-file lock probe would still protect a live file, but
  // refusing here is strictly safer and costs nothing -- start() always opens
  // the volumes first.)
  if (keep.empty() || dir_base_stems.empty()) {
    return;
  }

  const auto now = std::chrono::system_clock::now();

  for (const auto& [dir, base_stems] : dir_base_stems) {
    std::error_code ec;
    // ERROR_CODE overload: never throws (a GC that threw would fail start()).
    fs::directory_iterator it(dir, ec);
    const fs::directory_iterator end;
    if (ec) {
      continue;  // unreadable directory -> skip it
    }
    for (; it != end; it.increment(ec)) {
      if (ec) {
        break;  // iteration error -> abandon this directory, do not throw
      }
      const fs::path f = it->path();

      // --- Classify (cheap, no fd) --------------------------------------
      // (a) fingerprint NAME shape: strip the FINAL extension, require the
      //     remainder to end "-<digits>-<16 hex>".  (I4: legacy names fail.)
      const std::string stem = path_to_utf8(f.stem());
      if (!stem_is_fingerprinted(stem)) {
        continue;
      }
      // (b) base stem must match a live volume ROOTED IN THIS directory (not
      //     merely any live volume anywhere -- see the per-dir map above).
      if (base_stems.find(fingerprint_base_stem(stem)) == base_stems.end()) {
        continue;
      }
      // (c) not a live inode (keep-set).  stat by NAME here; the authoritative
      //     re-check is inodes_match on the locked fd below.
      struct stat st{};
      if (::stat(f.c_str(), &st) != 0) {
        continue;  // vanished / raced away
      }
      if (keep.find(std::make_pair(st.st_dev, st.st_ino)) != keep.end()) {
        continue;  // I5: a live volume's own file
      }
      // (d) age floor (race-reducer only; see kDefaultGcAgeFloor).
      if (age_floor.count() > 0) {
        const auto mtime = std::chrono::system_clock::from_time_t(st.st_mtime);
        if (now - mtime < age_floor) {
          continue;
        }
      }

      // --- Prove-safe-then-delete ---------------------------------------
      // O_RDWR (NOT O_RDONLY): an O_RDONLY fd rejects the F_WRLCK exclusive
      // probe with EBADF, which we would misread as "no lock support".  Any
      // open failure (any errno) -> skip.
      const int fd = CYCLONE_OPEN(
          f.c_str(), O_RDWR | CYCLONE_NOINHERIT | CYCLONE_VOLUME_OPEN_GUARD);
      if (fd < 0) {
        continue;
      }

      const LockResult probe = try_lock_lifetime_exclusive(fd);
      // POLARITY FOOTGUN (deliberate -- the OPPOSITE of the reset gate): the
      // reset gate in open_locked treats LockResult::Unsupported as "advisory
      // locking is proven absent -> DEGRADE -> ALLOW the reset".  GC treats the
      // SAME enum value as its opposite: Unsupported means we CANNOT PROVE that
      // no peer holds this file, so we FAIL CLOSED and SKIP (keep it).  Only an
      // Acquired exclusive lock proves the file is unheld; Conflict means a
      // live peer holds the shared lock (skip); the persistent-unsupported
      // errno classification (ofd_errno_is_persistent_unsupported) is already
      // folded into try_lock_lifetime_exclusive, which returns Unsupported ONLY
      // for a proven no-lock medium and Ambiguous for every ambiguous errno.
      if (probe == LockResult::Acquired) {
        // Holding the EXCLUSIVE lifetime lock (I1): no peer holds the shared
        // one.  Two more proofs, both REQUIRED, before we unlink:
        //   (i) name->inode TOCTOU (I3): the lock proof is on fd's inode, but
        //       unlink is BY NAME.  Require that f still resolves to fd's inode
        //       with nlink>0 (inodes_match), so a file swapped in at this name
        //       after our stat/open is never the one we delete.
        //  (ii) header magic: a FOREIGN look-alike that merely matches the name
        //       shape and holds no lock must never be deleted -- require a
        //       valid VolumeHeader (the same magic check read_header uses).
        if (inodes_match(fd, f.string())) {
          std::byte buf[VolumeHeader::kSize];
          const ssize_t nread = ::pread(fd, buf, VolumeHeader::kSize, 0);
          if (nread == static_cast<ssize_t>(VolumeHeader::kSize) &&
              VolumeHeader::deserialize(buf).is_valid()) {
            // Unlink WHILE STILL HOLDING the exclusive lock (I1): closes the
            // proof->unlink gap for every actor honoring the open+lock
            // protocol.  (A lockless rename() onto this NAME could still swap
            // the target -- the library never renames volume files, and
            // external renamers are excluded by the cache-exclusive-directory
            // contract on gc_superseded_on_start.)  Failure is non-fatal
            // (best-effort hygiene).
            (void)::unlink(f.c_str());
          }
        }
      }
      // Conflict / Unsupported / anything else -> skip (fail closed).  Closing
      // fd releases any exclusive lock we took (last close of this OFD).
      CYCLONE_CLOSE(fd);
    }
  }
}
#endif  // !_WIN32

// ===========================================================================
// reclaim_directory  --  remove old cache files (cyclone/reclaim.hpp)
// ===========================================================================
//
// Which files: by NAME only, before anything is opened (classify_reclaim_name).
// Whether one may go: the proofs in reclaim_file, in order.  Every failure of
// either is a silent skip; nothing here throws or fails the caller.
//
// Why no opener can lose a file it uses (POSIX).  An opener holds the volume's
// INIT lock from just after its open() until it has the SHARED lifetime lock,
// and keeps the latter until its last close.  reclaim_file holds both bytes
// exclusively from before its checks until after the unlink.  So an opener is
// in one of three places: past the shared lock (the lifetime probe conflicts),
// inside the init lock (the init try-lock conflicts), or before the init lock
// (it waits, then finds that the name is no longer its inode, fails with
// OpenRetry::kFileRemoved, or kInodeMismatch when it only attaches, and
// Cache::start() opens again).
//
// Windows needs neither lock: every opener keeps a handle for as long as it
// uses the volume, so an open that allows no sharing succeeds only when no
// process has the file open, and keeps every other open out until it closes.

bool reclaim_fs_magic_is_local(uint64_t f_type) {
  switch (f_type) {
    case 0xEF53:      // ext2, ext3, ext4
    case 0x58465342:  // XFS
    case 0x9123683E:  // Btrfs
    case 0x2FC12FC1:  // ZFS
    case 0xF2F52010:  // F2FS
    case 0xCA451A4E:  // bcachefs
    case 0x01021994:  // tmpfs
    case 0x858458F6:  // ramfs
    case 0x794C7630:  // overlayfs (its writable layer has to be local)
      return true;
    default:
      return false;
  }
}

bool reclaim_fs_name_is_local(const std::string& f_fstypename) {
  return f_fstypename == "apfs" || f_fstypename == "hfs" ||
         f_fstypename == "ufs" || f_fstypename == "zfs" ||
         f_fstypename == "tmpfs";
}

bool fs_magic_is_copy_on_write(uint64_t f_type) {
  switch (f_type) {
    case 0x9123683E:  // Btrfs
    case 0x2FC12FC1:  // ZFS
    case 0xCA451A4E:  // bcachefs
      return true;
    default:
      return false;
  }
}

bool fs_name_is_copy_on_write(const std::string& f_fstypename) {
  return f_fstypename == "zfs";
}

bool reclaim_owner_allows(const std::set<uint32_t>& owners, uint32_t file_uid,
                          uint32_t effective_uid, bool valid_header) {
  if (owners.find(file_uid) != owners.end()) {
    return true;
  }
  // The rule by which check_volume_file gives a root-owned volume to its
  // configured owner: left by an earlier run as root.
  return file_uid == 0 && effective_uid == 0 && valid_header;
}

namespace {

// The file names reclaim may remove in one directory, each with the users a
// file of that name may belong to.
struct ReclaimNames {
  // (base stem, extension) of the fingerprinted names.
  std::map<std::pair<std::string, std::string>, std::set<uint32_t>> bases;
  // Un-fingerprinted names, exact.
  std::map<std::string, std::set<uint32_t>> legacy;

  // `name`: the file name a volume is configured with.
  void add(const std::string& name, Tier tier, uint32_t owner) {
    const std::filesystem::path p = utf8_to_path(name);
    const std::string stem = path_to_utf8(p.stem());
    if (stem.empty()) {
      return;
    }
    bases[{fingerprint_base_stem(stem), path_to_utf8(p.extension())}].insert(
        owner);
    if (stem_is_fingerprinted(stem)) {
      return;  // configured with a fingerprinted name: it has no legacy file
    }
    legacy[name].insert(owner);
    if (tier == Tier::kDefault) {
      legacy[name + ".small"].insert(owner);
    }
  }
};

struct ReclaimCandidate {
  std::string name;
  ReclaimClass cls;
  const std::set<uint32_t>* owners;
};

std::optional<ReclaimCandidate> classify_reclaim_name(const ReclaimNames& names,
                                                      const std::string& name) {
  const std::filesystem::path p = utf8_to_path(name);
  const std::string stem = path_to_utf8(p.stem());
  if (stem_is_fingerprinted(stem)) {
    const auto major = fingerprint_major(stem);
    const auto it = names.bases.find(
        {fingerprint_base_stem(stem), path_to_utf8(p.extension())});
    if (!major || it == names.bases.end()) {
      return std::nullopt;
    }
    return ReclaimCandidate{name,
                            *major == VolumeHeader::kFormatVersionMajor
                                ? ReclaimClass::kOrphan
                                : ReclaimClass::kSupersededFormat,
                            &it->second};
  }
  const auto it = names.legacy.find(name);
  if (it == names.legacy.end()) {
    return std::nullopt;
  }
  return ReclaimCandidate{name, ReclaimClass::kLegacy, &it->second};
}

#ifdef _WIN32

// The directory of a pass.  The handle shares no deletion, so the directory
// cannot be renamed or replaced while it is open, and `path` is the
// directory's own, with every link resolved: all work goes through it.
struct ReclaimDirHandle {
  HANDLE handle;
  std::wstring path;  // empty: could not be opened or resolved

  explicit ReclaimDirHandle(const std::string& dir)
      : handle(create_file_utf8(dir, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS)) {
    if (handle == INVALID_HANDLE_VALUE) {
      return;
    }
    std::wstring buffer(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(handle, buffer.data(),
                                              static_cast<DWORD>(buffer.size()),
                                              FILE_NAME_NORMALIZED);
    if (n != 0 && n < buffer.size()) {
      buffer.resize(n);
      path = std::move(buffer);
    }
  }
  ReclaimDirHandle(const ReclaimDirHandle&) = delete;
  ReclaimDirHandle& operator=(const ReclaimDirHandle&) = delete;
  ~ReclaimDirHandle() {
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};

// True only when `path` (ReclaimDirHandle::path) is on a local drive.
bool reclaim_directory_is_local(std::wstring path) {
  if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    return false;
  }
  if (path.rfind(L"\\\\?\\", 0) == 0) {
    path.erase(0, 4);
  }
  std::wstring root(path.size() + 2, L'\0');
  if (GetVolumePathNameW(path.c_str(), root.data(),
                         static_cast<DWORD>(root.size())) == 0) {
    return false;
  }
  const UINT type = GetDriveTypeW(root.c_str());
  return type == DRIVE_FIXED || type == DRIVE_REMOVABLE ||
         type == DRIVE_RAMDISK;
}

std::optional<FileIdentity> identity_of_handle(HANDLE file) {
  BY_HANDLE_FILE_INFORMATION info{};
  if (GetFileInformationByHandle(file, &info) == 0) {
    return std::nullopt;
  }
  return FileIdentity{
      info.dwVolumeSerialNumber,
      (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow};
}

// The identity of the file at `path`; a link is not followed.
std::optional<FileIdentity> identity_at(const std::string& path) {
  // Attributes only: allowed whatever the holders of the file share.
  HANDLE h =
      create_file_utf8(path, FILE_READ_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT);
  if (h == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  const auto identity = identity_of_handle(h);
  CloseHandle(h);
  return identity;
}

// The Windows owner rule: the file belongs to this process's user; or, when
// the process is elevated and the file has a valid header, to Administrators
// or SYSTEM (what an elevated run leaves behind).
bool reclaim_owner_allows_handle(HANDLE file, bool valid_header) {
  // Room for a descriptor with only an owner in it.
  alignas(void*) std::array<std::byte, 512> descriptor{};
  DWORD needed = 0;
  PSID owner = nullptr;
  BOOL defaulted = FALSE;
  if (GetKernelObjectSecurity(
          file, OWNER_SECURITY_INFORMATION, descriptor.data(),
          static_cast<DWORD>(descriptor.size()), &needed) == 0 ||
      GetSecurityDescriptorOwner(descriptor.data(), &owner, &defaulted) == 0) {
    return false;
  }
  bool allowed = false;
  if (owner != nullptr) {
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0) {
      alignas(TOKEN_USER) std::array<std::byte, 256> user{};
      DWORD len = 0;
      if (GetTokenInformation(token, TokenUser, user.data(),
                              static_cast<DWORD>(user.size()), &len) != 0) {
        allowed =
            EqualSid(owner,
                     reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid) != 0;
      }
      CloseHandle(token);
    }
    if (!allowed && valid_header) {
      alignas(DWORD) std::array<std::byte, SECURITY_MAX_SID_SIZE> admins{};
      DWORD len = static_cast<DWORD>(admins.size());
      BOOL elevated = FALSE;
      if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr,
                             admins.data(), &len) != 0 &&
          CheckTokenMembership(nullptr, admins.data(), &elevated) != 0 &&
          elevated != FALSE) {
        allowed = IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != 0 ||
                  IsWellKnownSid(owner, WinLocalSystemSid) != 0;
      }
    }
  }
  return allowed;
}

// A plain file with one link, of an allowed owner.
bool reclaim_acceptable_handle(HANDLE file, bool valid_header,
                               BY_HANDLE_FILE_INFORMATION& info) {
  return GetFileInformationByHandle(file, &info) != 0 &&
         (info.dwFileAttributes &
          (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
         info.nNumberOfLinks == 1 &&
         reclaim_owner_allows_handle(file, valid_header);
}

// Marks the file for deletion through its only handle.  With POSIX semantics
// the name is free once the handle closes; older systems and other
// filesystems get the classic disposition.
bool reclaim_delete_handle(HANDLE file) {
  // FileDispositionInfoEx and its flags, spelled out: the SDK declares them
  // only for a Windows 10 1709 or later target.
  constexpr auto kDispositionInfoEx =
      static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);
  struct DispositionInfoEx {
    DWORD flags;
  } ex{0x1 /* DELETE */ | 0x2 /* POSIX_SEMANTICS */};
  if (SetFileInformationByHandle(file, kDispositionInfoEx, &ex, sizeof(ex)) !=
      0) {
    return true;
  }
  const DWORD e = GetLastError();
  if (e != ERROR_INVALID_PARAMETER && e != ERROR_NOT_SUPPORTED &&
      e != ERROR_INVALID_FUNCTION && e != ERROR_CALL_NOT_IMPLEMENTED) {
    return false;  // for example, a view of the file is still mapped
  }
  FILE_DISPOSITION_INFO info{};
  info.DeleteFile = TRUE;
  return SetFileInformationByHandle(file, FileDispositionInfo, &info,
                                    sizeof(info)) != 0;
}

// Proves that `path` may go and removes it; its size, or nullopt for a skip.
std::optional<uint64_t> reclaim_file(const std::string& path,
                                     const ReclaimCandidate& candidate,
                                     std::chrono::seconds floor) {
  if (floor.count() > 0) {
    return std::nullopt;  // the write time does not follow mapped writes
  }
  BY_HANDLE_FILE_INFORMATION info{};
  // First through a handle that keeps nobody out: a file that may not go in
  // any case is not opened exclusively, not even for a moment.
  HANDLE look =
      create_file_utf8(path, FILE_READ_ATTRIBUTES | READ_CONTROL,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT);
  if (look == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  const bool may_go =
      reclaim_acceptable_handle(look, /*valid_header=*/true, info);
  CloseHandle(look);
  if (!may_go) {
    return std::nullopt;
  }
  // No sharing: fails with ERROR_SHARING_VIOLATION while any process has the
  // file open.
  HANDLE h = create_file_utf8(path, GENERIC_READ | DELETE, /*share=*/0,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT);
  if (h == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  std::optional<uint64_t> removed;
  std::byte buf[VolumeHeader::kSize];
  DWORD n = 0;
  const bool valid_header =
      ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &n, nullptr) != 0 &&
      n == sizeof(buf) && VolumeHeader::deserialize(buf).is_valid();
  if (reclaim_acceptable_handle(h, valid_header, info)) {
    const uint64_t size =
        (uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    const bool empty_legacy =
        candidate.cls == ReclaimClass::kLegacy && size == 0;
    if ((valid_header || empty_legacy) && reclaim_delete_handle(h)) {
      removed = size;
    }
  }
  CloseHandle(h);
  return removed;
}

#else  // POSIX

// True only when the directory's filesystem is known to be local.
bool reclaim_directory_is_local(int dir_fd) {
#ifdef CYCLONE_TEST_SEAMS
  if (const uint64_t magic = Volume::s_reclaim_fs_magic_for_test.load();
      magic != 0) {
    return reclaim_fs_magic_is_local(magic);
  }
#endif
  struct statfs fs{};
  if (::fstatfs(dir_fd, &fs) != 0) {
    return false;
  }
#if defined(__linux__)
  // Through 32 bits: f_type is signed, and some values have the top bit set.
  return reclaim_fs_magic_is_local(static_cast<uint32_t>(fs.f_type));
#else
  return reclaim_fs_name_is_local(fs.f_fstypename);
#endif
}

// Closes the descriptor, first dropping the locks it holds.  Lifetime before
// init: an opener waiting for the init lock must not then meet our lifetime
// lock and take us for a live peer.
struct ReclaimFd {
  int fd = -1;
  bool init_locked = false;
  bool lifetime_locked = false;

  explicit ReclaimFd(int f) : fd(f) {}
  ReclaimFd(const ReclaimFd&) = delete;
  ReclaimFd& operator=(const ReclaimFd&) = delete;
  ~ReclaimFd() {
    if (lifetime_locked) {
      unlock_lifetime(fd);
    }
    if (init_locked) {
      release_init_lock(fd, InitLockKind::Ofd);
    }
    if (fd >= 0) {
      CYCLONE_CLOSE(fd);
    }
  }
};

void reclaim_seam([[maybe_unused]] bool before_unlink,
                  [[maybe_unused]] const std::string& name) {
#ifdef CYCLONE_TEST_SEAMS
  if (auto* hook = Volume::s_reclaim_hook_for_test.load(); hook != nullptr) {
    hook(before_unlink, name.c_str());
  }
#endif
}

// Proves that the candidate may go and removes it; its size, or nullopt for a
// skip.  The order of the steps is part of the safety argument.
std::optional<uint64_t> reclaim_file(int dir_fd,
                                     const ReclaimCandidate& candidate,
                                     const std::set<FileIdentity>& keep,
                                     std::chrono::seconds floor) {
  const char* const name = candidate.name.c_str();
  // A plain file with one link, of an allowed owner.
  const auto acceptable = [&](const struct stat& st, bool valid_header) {
    return S_ISREG(st.st_mode) && st.st_nlink == 1 &&
           reclaim_owner_allows(*candidate.owners, st.st_uid, ::geteuid(),
                                valid_header);
  };

  // Not a file of the live set, and one that may go as far as can be told
  // without opening it (hence a header that is taken to be valid).
  struct stat named{};
  if (::fstatat(dir_fd, name, &named, AT_SYMLINK_NOFOLLOW) != 0 ||
      keep.find({named.st_dev, named.st_ino}) != keep.end() ||
      !acceptable(named, /*valid_header=*/true)) {
    return std::nullopt;
  }

  // O_RDWR: a write lock needs a writable descriptor.
  ReclaimFd file(::openat(
      dir_fd, name, O_RDWR | CYCLONE_NOINHERIT | CYCLONE_VOLUME_OPEN_GUARD));
  if (file.fd < 0) {
    return std::nullopt;
  }
  // The file that was just checked: a lock is never taken on another one.
  struct stat st{};
  if (::fstat(file.fd, &st) != 0 || st.st_dev != named.st_dev ||
      st.st_ino != named.st_ino || !acceptable(st, /*valid_header=*/true)) {
    return std::nullopt;
  }

  // Nobody is opening it (init lock) and nobody has it open (lifetime lock).
  // Both stay held through the unlink.  Only Acquired is proof: Unsupported
  // means a holder could not be seen, the opposite of what it means to the
  // reset gate.
  if (ofd_lock(file.fd, F_OFD_SETLK, F_WRLCK, kInitLockByte) !=
      LockResult::Acquired) {
    return std::nullopt;
  }
  file.init_locked = true;
  if (try_lock_lifetime_exclusive(file.fd) != LockResult::Acquired) {
    return std::nullopt;
  }
  file.lifetime_locked = true;
  reclaim_seam(/*before_unlink=*/false, candidate.name);

  // Again, now that it is locked and with its header: a plain file with one
  // link, of an allowed owner, old enough.  From the locked descriptor, never
  // from the name.
  if (::fstat(file.fd, &st) != 0) {
    return std::nullopt;
  }
  std::byte buf[VolumeHeader::kSize];
  const bool valid_header = ::pread(file.fd, buf, sizeof(buf), 0) ==
                                static_cast<ssize_t>(sizeof(buf)) &&
                            VolumeHeader::deserialize(buf).is_valid();
  if (!acceptable(st, valid_header)) {
    return std::nullopt;
  }
  // In whole seconds: a huge floor must not overflow into an elapsed one.
  if (floor.count() > 0 && static_cast<int64_t>(std::time(nullptr)) -
                                   static_cast<int64_t>(st.st_mtime) <
                               floor.count()) {
    return std::nullopt;
  }

  // Still the file at that name.
  struct stat at_name{};
  if (::fstatat(dir_fd, name, &at_name, AT_SYMLINK_NOFOLLOW) != 0 ||
      at_name.st_dev != st.st_dev || at_name.st_ino != st.st_ino) {
    return std::nullopt;
  }

  // A volume, or for the legacy name an empty file.
  if (!valid_header &&
      !(candidate.cls == ReclaimClass::kLegacy && st.st_size == 0)) {
    return std::nullopt;
  }

  reclaim_seam(/*before_unlink=*/true, candidate.name);
  if (::unlinkat(dir_fd, name, 0) != 0) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(st.st_size);
}

#endif  // POSIX

// Whether two paths are the same as written, once both are absolute, without
// "." and ".." and without a final separator.  Looks at no file.
bool same_path(const std::filesystem::path& a, const std::filesystem::path& b) {
  const auto plain = [](const std::filesystem::path& p) {
    std::filesystem::path n = std::filesystem::absolute(p).lexically_normal();
    return n.has_filename() ? n : n.parent_path();
  };
#ifdef _WIN32
  const std::wstring x = plain(a).wstring();
  const std::wstring y = plain(b).wstring();
  return CompareStringOrdinal(x.c_str(), static_cast<int>(x.size()), y.c_str(),
                              static_cast<int>(y.size()), TRUE) == CSTR_EQUAL;
#else
  return plain(a) == plain(b);
#endif
}

}  // namespace

std::vector<ReclaimedFile> reclaim_directory(
    const std::string& dir, const std::vector<ReclaimLiveVolume>& live,
    bool complete, const ReclaimOptions& options) {
  namespace fs = std::filesystem;
  std::vector<ReclaimedFile> removed;
  try {
    const fs::path dir_path = utf8_to_path(dir);
#ifdef _WIN32
    const ReclaimDirHandle dir_handle(dir);
    if (dir_handle.path.empty()) {
      return removed;
    }
    const fs::path work_path(dir_handle.path);
    const bool local = reclaim_directory_is_local(dir_handle.path);
    const uint32_t self = 0;  // users are compared by SID, on the handle
    // The path itself first: a lookup can give another answer than when the
    // directory was opened.
    const auto in_dir = [&](const fs::path& parent) {
      if (same_path(parent, dir_path)) {
        return true;
      }
      std::error_code ec;
      return fs::equivalent(parent, dir_path, ec) && !ec;
    };
    const auto identity_in_dir = [&](const fs::path& name) {
      return identity_at(path_to_utf8(work_path / name));
    };
#else
    // Everything below goes through this descriptor, so the directory whose
    // filesystem was checked is the one that is scanned and changed.
    const ReclaimFd dir_fd(
        ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | CYCLONE_NOINHERIT));
    struct stat dir_st{};
    if (dir_fd.fd < 0 || ::fstat(dir_fd.fd, &dir_st) != 0) {
      return removed;
    }
    const bool local = reclaim_directory_is_local(dir_fd.fd);
    const uint32_t self = ::geteuid();
    // The path itself first: a lookup can give another answer than when the
    // directory was opened.
    const auto in_dir = [&](const fs::path& parent) {
      if (same_path(parent, dir_path)) {
        return true;
      }
      struct stat st{};
      return ::stat(parent.c_str(), &st) == 0 && st.st_dev == dir_st.st_dev &&
             st.st_ino == dir_st.st_ino;
    };
    const auto identity_in_dir =
        [&](const fs::path& name) -> std::optional<FileIdentity> {
      struct stat st{};
      if (::fstatat(dir_fd.fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return std::nullopt;
      }
      return FileIdentity{st.st_dev, st.st_ino};
    };
#endif
    if (!local) {
      std::fprintf(stderr,
                   "cyclone: not removing old cache files in %s: the directory "
                   "is not on a local filesystem\n",
                   dir.c_str());
      return removed;
    }

#ifdef CYCLONE_TEST_SEAMS
    if (auto* const hook =
            Volume::s_reclaim_dir_hook_for_test.exchange(nullptr)) {
      hook();
    }
#endif

    ReclaimNames names;
#ifdef _WIN32
    // File names, compared as the filesystem does: without regard to case.
    // The held-open proof covers these files as well.
    struct NameLess {
      bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
                                    b.c_str(), static_cast<int>(b.size()),
                                    TRUE) == CSTR_LESS_THAN;
      }
    };
    std::set<std::wstring, NameLess> keep;
#else
    std::set<FileIdentity> keep;
#endif
    // A live volume shows that this is its cache's directory, and not another
    // one that took the place at the path since the volume was opened: the
    // volume's file name in it is the file the volume has open.
    bool expected_here = false;
    bool proven = false;
    for (const ReclaimLiveVolume& volume : live) {
#ifndef _WIN32
      keep.insert(volume.identity);
#endif
      const fs::path configured = utf8_to_path(volume.configured_path);
      const fs::path parent = configured.has_parent_path()
                                  ? configured.parent_path()
                                  : fs::path(".");
      if (!in_dir(parent)) {
        continue;
      }
      expected_here = true;
      const fs::path file_name = utf8_to_path(volume.file_path).filename();
#ifdef _WIN32
      keep.insert(file_name.wstring());
#endif
      if (identity_in_dir(file_name) != volume.identity) {
        continue;  // lends no names either
      }
      proven = true;
      names.add(path_to_utf8(configured.filename()), volume.tier,
                volume.owner_uid.value_or(self));
    }
    if (expected_here && !proven) {
      std::fprintf(stderr,
                   "cyclone: not removing old cache files in %s: the cache "
                   "files in use are not in it\n",
                   dir.c_str());
      return removed;
    }
    // Without a live volume configured here there is nothing to compare with:
    // the caller vouches for the directory by naming the base names.
    for (const std::string& name : options.extra_base_stems) {
      names.add(name, Tier::kDefault, self);
    }

    // Orphans: a caller without any live volume has to ask for it with a
    // zero floor, whatever it says about the set.
    // None at all while a live volume is open without its lifetime lock:
    // locks are failing here, so another cache may have an orphan open just
    // as invisibly.
    const bool floor_waived = options.incomplete_floor.count() <= 0;
    const bool unlocked =
        std::any_of(live.begin(), live.end(),
                    [](const ReclaimLiveVolume& v) { return v.lock_degraded; });
    const bool orphans =
        options.include_orphans && !unlocked && (!live.empty() || floor_waived);
    const std::chrono::seconds orphan_floor = complete || floor_waived
                                                  ? std::chrono::seconds(0)
                                                  : options.incomplete_floor;

    // At most kMaxReclaimCandidates of them, so that a directory full of
    // files that match but cannot be removed does not hold up the caller.  Of
    // more, a uniform random choice (reservoir sampling): a pass keeps no
    // record for the next one, and this way every file has its chance in each.
    std::vector<ReclaimCandidate> candidates;
    uint64_t found = 0;
    std::minstd_rand rng(std::random_device{}());
    const auto consider = [&](const std::string& name) {
      auto candidate = classify_reclaim_name(names, name);
      if (!candidate || (candidate->cls == ReclaimClass::kOrphan && !orphans)) {
        return;
      }
      ++found;
      if (candidates.size() < kMaxReclaimCandidates) {
        candidates.push_back(std::move(*candidate));
        return;
      }
      const uint64_t at =
          std::uniform_int_distribution<uint64_t>(0, found - 1)(rng);
      if (at < candidates.size()) {
        candidates[static_cast<size_t>(at)] = std::move(*candidate);
      }
    };
#ifdef _WIN32
    std::error_code ec;
    for (fs::directory_iterator it(work_path, ec), end; !ec && it != end;
         it.increment(ec)) {
      const fs::path name = it->path().filename();
      if (keep.find(name.wstring()) == keep.end()) {
        consider(path_to_utf8(name));
      }
    }
#else
    {
      const int scan_fd = ::fcntl(dir_fd.fd, F_DUPFD_CLOEXEC, 0);
      DIR* const raw = scan_fd >= 0 ? ::fdopendir(scan_fd) : nullptr;
      if (raw == nullptr) {
        if (scan_fd >= 0) {
          CYCLONE_CLOSE(scan_fd);
        }
        return removed;
      }
      struct CloseDir {
        void operator()(DIR* d) const { ::closedir(d); }
      };
      const std::unique_ptr<DIR, CloseDir> scan(raw);
      while (const dirent* entry = ::readdir(scan.get())) {
        consider(entry->d_name);
      }
    }
#endif

    if (found > candidates.size()) {
      std::fprintf(stderr,
                   "cyclone: checking %llu of %llu old cache files in %s; the "
                   "others are left for a later pass\n",
                   static_cast<unsigned long long>(candidates.size()),
                   static_cast<unsigned long long>(found), dir.c_str());
    }

    for (const ReclaimCandidate& candidate : candidates) {
      // Allocate the report first: nothing may throw once the file is gone.
      ReclaimedFile report{
          path_to_utf8(dir_path / utf8_to_path(candidate.name)), 0,
          candidate.cls};
      removed.reserve(removed.size() + 1);
      const std::chrono::seconds floor = candidate.cls == ReclaimClass::kOrphan
                                             ? orphan_floor
                                             : std::chrono::seconds(0);
#ifdef _WIN32
      const auto bytes =
          reclaim_file(path_to_utf8(work_path / utf8_to_path(candidate.name)),
                       candidate, floor);
#else
      const auto bytes = reclaim_file(dir_fd.fd, candidate, keep, floor);
#endif
      if (bytes) {
        report.bytes = *bytes;
        removed.push_back(std::move(report));
      }
    }
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
    // Out of memory, in practice.  What was removed so far stands.
  }
  return removed;
}

#ifdef _WIN32
std::optional<FileIdentity> Volume::backing_identity() const {
  if (_fd < 0) {
    return std::nullopt;
  }
  return identity_of_handle(reinterpret_cast<HANDLE>(_get_osfhandle(_fd)));
}
#endif

// VolumeHeader implementation — sizeof(VolumeHeader) == kSize (64 bytes),
// verified by static_assert in volume.hpp, so single-memcpy is safe.
void VolumeHeader::serialize(std::byte* buffer) const {
  std::memcpy(buffer, this, kSize);
}

VolumeHeader VolumeHeader::deserialize(const std::byte* buffer) {
  VolumeHeader header;
  std::memcpy(&header, buffer, kSize);
  return header;
}

Volume::Volume(VolumeConfig config)
    : _config(std::move(config)),
      _mp_config(),
      _lease_t_ns(lease_ms_to_ns(_config.read_lease_duration)),
      _lease_ceiling_ns(lease_ms_to_ns(_config.lease_wrap_ceiling)) {}

Volume::Volume(VolumeConfig config, const MultiProcessConfig& mp_config)
    : _config(std::move(config)),
      _mp_config(mp_config),
      _lease_t_ns(lease_ms_to_ns(_config.read_lease_duration)),
      _lease_ceiling_ns(lease_ms_to_ns(_config.lease_wrap_ceiling)) {}

Volume::~Volume() { close(); }

std::array<uint64_t, 4> Volume::make_checksum_salt(const void* self) noexcept {
  // splitmix64 over a seed that differs per Volume (its address and a
  // process-wide counter) and per run (the clock).  The salt only has to be
  // unpredictable enough that no stored document can be crafted to collide
  // with a cached token; it is not a secret key.
  static std::atomic<uint64_t> counter{0};
  uint64_t state =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count()) ^
      (counter.fetch_add(1, std::memory_order_relaxed) *
       uint64_t{0xD6E8FEB86659FD93});
  std::array<uint64_t, 4> salt{};
  for (uint64_t& word : salt) {
    state += uint64_t{0x9E3779B97F4A7C15};
    uint64_t z = state;
    z = (z ^ (z >> 30U)) * uint64_t{0xBF58476D1CE4E5B9};
    z = (z ^ (z >> 27U)) * uint64_t{0x94D049BB133111EB};
    word = z ^ (z >> 31U);
  }
  return salt;
}

uint64_t Volume::checksum_revalidation_seed() noexcept {
  // Same splitmix64 finaliser as make_checksum_salt, over a seed that
  // differs per thread (a thread-local's address and a process-wide
  // counter) and per run (the clock).  Only spreads the draws; not secret.
  static std::atomic<uint64_t> counter{0};
  thread_local const char tag = 0;
  uint64_t z =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&tag)) ^
      static_cast<uint64_t>(
          std::chrono::steady_clock::now().time_since_epoch().count()) ^
      (counter.fetch_add(1, std::memory_order_relaxed) *
       uint64_t{0xD6E8FEB86659FD93});
  z += uint64_t{0x9E3779B97F4A7C15};
  z = (z ^ (z >> 30U)) * uint64_t{0xBF58476D1CE4E5B9};
  z = (z ^ (z >> 27U)) * uint64_t{0x94D049BB133111EB};
  z ^= z >> 31U;
  return z != 0 ? z : 1;
}

#ifndef _WIN32
namespace {

// The volume must be a plain file owned by the configured user.  Checked
// on the descriptor just opened, before anything is read, written, resized
// or mapped through it:
//
//   - a regular file with a single link;
//   - with VolumeConfig::owner set, owned by that user.  A process running
//     as root gives the owner a root-owned file it just created, or one that
//     is empty or starts with a volume header (an earlier root run's), with
//     fchown() on this descriptor.  Any other file is not used.
//
// Also clears the O_NONBLOCK of the open.  Prints the reason on stderr.
std::expected<void, CacheError> check_volume_file(int fd,
                                                  const VolumeConfig& config,
                                                  bool created_new) {
  const char* const path = config.path.c_str();
  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    return make_unexpected(CacheError::IoError);
  }
  if (!S_ISREG(st.st_mode) || st.st_nlink > 1) {
    std::fprintf(stderr, "cyclone: not using volume %s: not a plain file\n",
                 path);
    return make_unexpected(CacheError::VolumeFileRefused);
  }
  if (config.owner.has_value()) {
    const uid_t uid = static_cast<uid_t>(config.owner->uid);
    const gid_t gid = static_cast<gid_t>(config.owner->gid);
    if (st.st_uid != uid) {
      bool give = st.st_uid == 0 && ::geteuid() == 0;
      if (give && !created_new && st.st_size != 0) {
        std::byte buf[VolumeHeader::kSize];
        const ssize_t n = ::pread(fd, buf, sizeof(buf), 0);
        give = n == static_cast<ssize_t>(sizeof(buf)) &&
               VolumeHeader::deserialize(buf).is_valid();
      }
      if (!give) {
        std::fprintf(stderr,
                     "cyclone: not using volume %s: owned by uid %llu, "
                     "expected uid %llu; delete the file to have it "
                     "recreated\n",
                     path, static_cast<unsigned long long>(st.st_uid),
                     static_cast<unsigned long long>(uid));
        return make_unexpected(CacheError::VolumeFileRefused);
      }
      if (::fchown(fd, uid, gid) != 0) {
        std::fprintf(stderr,
                     "cyclone: not using volume %s: could not give it to uid "
                     "%llu: %s\n",
                     path, static_cast<unsigned long long>(uid),
                     std::strerror(errno));
        return make_unexpected(CacheError::VolumeFileRefused);
      }
    }
  }
  const int flags = ::fcntl(fd, F_GETFL);
  if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) {
    return make_unexpected(CacheError::IoError);
  }
  return {};
}

}  // namespace
#endif

uint64_t directory_bytes(size_t volume_size, size_t explicit_stripe_size,
                         bool mmap_directory, Tier tier) {
  const StripeGeometry geom =
      compute_stripe_geometry(volume_size, explicit_stripe_size, tier);
  return uint64_t{geom.num_stripes} *
         (mmap_directory ? MmapDirectory::required_size(geom.directory_buckets)
                         : geom.directory_buckets * DirEntry::kSize);
}

namespace {

// The header at the start of the plain file at `path`, and the file's length.
// Takes no lock and waits for nothing.
std::optional<VolumeHeader> peek_header(const std::string& path,
                                        uint64_t& length) {
  std::byte buf[VolumeHeader::kSize];
  bool got = false;
#ifdef _WIN32
  HANDLE h =
      create_file_utf8(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT);
  if (h == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  LARGE_INTEGER size{};
  DWORD n = 0;
  got = GetFileSizeEx(h, &size) != 0 &&
        ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &n, nullptr) != 0 &&
        n == sizeof(buf);
  CloseHandle(h);
  length = static_cast<uint64_t>(size.QuadPart);
#else
  const int fd = ::open(
      path.c_str(), O_RDONLY | CYCLONE_NOINHERIT | CYCLONE_VOLUME_OPEN_GUARD);
  if (fd < 0) {
    return std::nullopt;
  }
  struct stat st{};
  got = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        ::pread(fd, buf, sizeof(buf), 0) == static_cast<ssize_t>(sizeof(buf));
  CYCLONE_CLOSE(fd);
  length = static_cast<uint64_t>(st.st_size);
#endif
  if (!got) {
    return std::nullopt;
  }
  return VolumeHeader::deserialize(buf);
}

}  // namespace

uint64_t Volume::initialization_bytes() const {
  if (!attaches()) {
    if (!stripe_geometry_fits(_config.size, _config.stripe_size,
                              _mp_config.enabled, _config.tier)) {
      return 0;  // open() refuses it
    }
    uint64_t bytes = directory_bytes(_config.size, _config.stripe_size,
                                     _mp_config.enabled, _config.tier);
#ifdef _WIN32
    // _chsize_s extends a file by writing zeros to its new end.
    std::error_code ec;
    const uint64_t length =
        std::filesystem::file_size(utf8_to_path(_config.path), ec);
    bytes += ec ? _config.size
                : _config.size - std::min<uint64_t>(length, _config.size);
#endif
    return bytes;
  }
  uint64_t length = 0;
  const auto header = peek_header(_config.path, length);
  if (!header || !header->is_compatible() || header->volume_size > length ||
      !stripe_geometry_fits(static_cast<size_t>(header->volume_size),
                            _config.stripe_size, _mp_config.enabled,
                            _config.tier) ||
      layout_fingerprint(
          compute_stripe_geometry(static_cast<size_t>(header->volume_size),
                                  _config.stripe_size, _config.tier),
          _mp_config.enabled) != header->layout_fingerprint) {
    return 0;
  }
  // The header is written last, so the file has its full length by now.
  return directory_bytes(static_cast<size_t>(header->volume_size),
                         _config.stripe_size, _mp_config.enabled, _config.tier);
}

std::chrono::milliseconds Volume::automatic_open_wait(
    uint64_t initialization_bytes) {
  const std::chrono::milliseconds wait =
      kInitWaitBase + std::chrono::milliseconds(initialization_bytes /
                                                (kInitBytesPerSecond / 1000));
  return std::min<std::chrono::milliseconds>(wait, kLongestAutomaticOpenWait);
}

namespace {

// True when the filesystem of `fd` is known to be a copy-on-write one.
bool is_on_copy_on_write_fs([[maybe_unused]] int fd) {
#ifdef CYCLONE_TEST_SEAMS
  if (const uint64_t magic = Volume::s_volume_fs_magic_for_test.load();
      magic != 0) {
    return fs_magic_is_copy_on_write(magic);
  }
#endif
#ifdef _WIN32
  return false;
#else
  struct statfs fs{};
  if (::fstatfs(fd, &fs) != 0) {
    return false;
  }
#if defined(__linux__)
  // Through 32 bits, as in reclaim_directory_is_local.
  return fs_magic_is_copy_on_write(static_cast<uint32_t>(fs.f_type));
#else
  return fs_name_is_copy_on_write(fs.f_fstypename);
#endif
#endif
}

#ifndef _WIN32
CreatedFile created_file(const struct stat& st) {
#ifdef __APPLE__
  const struct timespec& changed = st.st_ctimespec;
#else
  const struct timespec& changed = st.st_ctim;
#endif
  return {{st.st_dev, st.st_ino}, changed.tv_sec, changed.tv_nsec};
}
#else
// Only an ambiguous lock error asks for it, and Windows has none.
CreatedFile created_file(const CYCLONE_STAT_STRUCT& /*st*/) { return {}; }
#endif

}  // namespace

std::expected<void, CacheError> Volume::open() {
  _last_open_retry = OpenRetry::kNone;
  // For this attempt only: later the same inode can be another file.
  const auto created_before = std::exchange(_created_empty, std::nullopt);
  if (_fd >= 0) {
    return make_unexpected(CacheError::AlreadyOpen);
  }
  _volume_size = _config.size;  // never what an earlier open found in the file
  // Refuse a geometry that cannot hold its directories before creating or
  // growing any file (an unsized volume is checked once its size is known).
  if (_config.size != 0 &&
      !stripe_geometry_fits(_config.size, _config.stripe_size,
                            _mp_config.enabled, _config.tier)) {
    return make_unexpected(CacheError::InvalidArgument);
  }
  _teardown.store(false, std::memory_order_seq_cst);  // (Re)opening.
  clear_checksum_cache();  // no verdict from an earlier open carries over
  _lock_degraded_open = false;

  // Two-stage open to prevent TOCTOU race when multiple processes initialize
  // the same volume file concurrently.  O_EXCL ensures only one process
  // creates the file; others see EEXIST and open the existing file.
  bool created_new = false;
  if (attaches()) {
    // Attach to an existing volume and take its size from the file.
    // Never create the file here: an empty file left at the volume's name
    // would get in the way of the process that creates and sizes the volume.
#ifdef _WIN32
    _fd = open_volume_fd(_config.path, /*create=*/false,
                         /*exclusive=*/false);
#else
    _fd = CYCLONE_OPEN(_config.path.c_str(),
                       O_RDWR | CYCLONE_NOINHERIT | CYCLONE_VOLUME_OPEN_GUARD);
#endif
    if (_fd < 0 && errno == ENOENT) {
      if (_config.attach_only) {
        return make_unexpected(CacheError::NotFound);
      }
      // No volume to attach to.  Report what the creating open reported
      // before, without creating the file: a missing file in an existing
      // directory is the zero size (InvalidArgument), a missing directory
      // an I/O error.
      std::error_code ec;
      const std::filesystem::path dir =
          utf8_to_path(_config.path).parent_path();
      if (dir.empty() || std::filesystem::is_directory(dir, ec)) {
        return make_unexpected(CacheError::InvalidArgument);
      }
      return make_unexpected(CacheError::IoError);
    }
  } else {
#ifdef _WIN32
    _fd = open_volume_fd(_config.path, /*create=*/true,
                         /*exclusive=*/true);
#else
    _fd = CYCLONE_OPEN(_config.path.c_str(),
                       O_RDWR | O_CREAT | O_EXCL | CYCLONE_NOINHERIT |
                           CYCLONE_VOLUME_OPEN_GUARD,
                       CYCLONE_OPEN_MODE);
#endif
    if (_fd >= 0) {
      created_new = true;
    } else if (errno == EEXIST) {
      // File already exists — open normally without O_CREAT to avoid racing
      // another process's initialization.  We re-add O_CREAT as a fallback
      // so that the call matches the original semantics for corner cases
      // (e.g. the file was deleted between our two open() calls).
#ifdef _WIN32
      _fd = open_volume_fd(_config.path, /*create=*/true,
                           /*exclusive=*/false);
#else
      _fd = CYCLONE_OPEN(_config.path.c_str(), CYCLONE_OPEN_FLAGS,
                         CYCLONE_OPEN_MODE);
#endif
    }
  }

  if (_fd < 0) {
#ifdef _WIN32
    if (errno == EBUSY) {
      _last_open_retry = OpenRetry::kSharingViolation;
    } else if (errno == EACCES) {
      _last_open_retry = OpenRetry::kAccessDenied;
    }
#else
    if (errno == ELOOP) {
      // O_NOFOLLOW: the volume path is a symbolic link.
      std::fprintf(stderr, "cyclone: not using volume %s: not a plain file\n",
                   _config.path.c_str());
      return make_unexpected(CacheError::VolumeFileRefused);
    }
#endif
    return make_unexpected(CacheError::IoError);
  }

#ifndef _WIN32
  if (auto checked = check_volume_file(_fd, _config, created_new); !checked) {
    CYCLONE_CLOSE(_fd);
    _fd = -1;
    return checked;
  }
#endif

  _reset_gate_degraded.store(false, std::memory_order_relaxed);
  _whole_file_map_failed.store(false, std::memory_order_relaxed);
  _copy_on_write_fs = is_on_copy_on_write_fs(_fd);

  // the two-stage open above only picks the CREATOR of the file
  // -- it does not order a non-creator against the creator's initialization
  // sequence (ftruncate -> reset() -> init_stripes()).  Without further
  // synchronization a non-creator can observe any prefix of that sequence:
  // read a not-yet-written header and run a SECOND reset() that zero-fills
  // the shared directory underneath the creator's live mmap, race
  // MmapDirectory::init against the creator's zero-fill, or fstat a 0-byte
  // file.  Hold an exclusive lock across the whole validate + initialize
  // sequence: the creator initializes under the lock, non-creators wait
  // until it is done and then observe a fully initialized volume.  The wait
  // is bounded (set_open_wait); an opener that runs into the bound fails.
  //
  // Crash safety: the kernel releases the lock when its holder exits or
  // crashes, so a creator dying mid-init cannot wedge future openers.  The
  // next opener then repairs the partial state under this lock: reset()
  // publishes the volume header only AFTER the directory region is zeroed
  // (header-last, see reset()), so a torn init reads as a missing/invalid
  // header => rerun reset(); and init_stripes() open-or-inits each stripe
  // directory, so a zeroed directory region behind a valid header is
  // rebuilt.
#ifdef CYCLONE_TEST_SEAMS
  s_opens_at_init_lock_for_test.fetch_add(1);
  if (auto* const hook = s_before_init_lock_hook_for_test.exchange(nullptr)) {
    hook();
  }
#endif
  OpenWait wait{};
  if (_open_wait) {
    wait = *_open_wait;
  } else {
    wait.limit = automatic_open_wait(initialization_bytes());
    wait.deadline = std::chrono::steady_clock::now() + wait.limit;
  }
  InitLockKind init_lock = InitLockKind::None;
  const LockResult locked = acquire_init_lock(_fd, init_lock, wait.deadline,
                                              _unlocked_open_on_ambiguous_lock);
  if (locked != LockResult::Acquired) {
#ifndef _WIN32
    if (struct stat st{}; locked == LockResult::Ambiguous &&
                          ::fstat(_fd, &st) == 0 && st.st_size == 0) {
      // After check_volume_file(), which can change the owner.
      const CreatedFile file = created_file(st);
      if (created_new || created_before == file) {
        _created_empty = file;  // see open_locked
      }
    }
#endif
    close();
    if (locked == LockResult::Conflict) {
      // Never go ahead without the lock: its holder may be writing the layout.
      std::fprintf(stderr,
                   "cyclone: not using volume %s: gave up waiting for another "
                   "process that is opening it; the limit for all volumes "
                   "together is %.1f s (CacheConfig::open_wait_limit)\n",
                   _config.path.c_str(),
                   static_cast<double>(wait.limit.count()) / 1000.0);
      return make_unexpected(CacheError::Timeout);
    }
    if (locked == LockResult::Ambiguous) {
      // As for the lifetime lock: Cache::start() retries, and on its last
      // attempt accepts the other kind of lock, which it counts.
      _last_open_retry = OpenRetry::kAmbiguousLock;
    }
    return make_unexpected(CacheError::IoError);
  }
#ifndef _WIN32
  if (init_lock == InitLockKind::Flock && _unlocked_open_on_ambiguous_lock) {
    _lock_degraded_open = true;
  }
#endif

  auto result = open_locked(created_new, created_before);
  release_init_lock(_fd, init_lock);
  if (!result) {
#ifndef _WIN32
    if (struct stat st{}; !attaches() &&
                          _last_open_retry == OpenRetry::kInodeMismatch &&
                          ::fstat(_fd, &st) == 0 && st.st_nlink == 0) {
      _last_open_retry = OpenRetry::kFileRemoved;
    }
#endif
    close();
    _volume_size = _config.size;  // nothing is open: no size from a file
  }
  return result;
}

namespace {

constexpr const char* kDamagedDirectory = "a stripe directory in it is damaged";

constexpr const char* kOtherLayout =
    "its layout is not the one this cache derives; use the stripe_size and the "
    "library version of the process that created it";

std::expected<void, CacheError> refuse_attach(
    const VolumeConfig& config, const std::string& reason,
    CacheError error = CacheError::InvalidConfiguration) {
  std::fprintf(stderr, "cyclone: not using volume %s, opened %s: %s\n",
               config.path.c_str(),
               config.size == 0 ? "without a size" : "to attach only",
               reason.c_str());
  return make_unexpected(error);
}

}  // namespace

// An opener that attaches (unsized, or attach_only) never resets a volume,
// whether or not a peer is live (one of another format is refused before
// this).  The file is another process's, so a mismatch means this opener's
// settings are wrong, not the volume: a reset would empty the cache of an
// owner that is only restarting, and keep that owner out while this opener
// runs.  Nor does it attach with another layout than the volume's, in either
// process mode: it would place its entries and directories over the owner's.
// So its layout has to be the recorded one, and a volume that records none is
// refused.
std::expected<void, CacheError> Volume::check_attach(
    const VolumeHeader& header) const {
  if ((header.mmap_directory != 0) != _mp_config.enabled) {
    return refuse_attach(
        _config, header.mmap_directory != 0
                     ? "it is a multi-process volume and this cache is "
                       "configured for a single process"
                     : "it is a single-process volume and this cache is "
                       "configured for multiple processes");
  }
  if ((header.retain_chunks != 0) != _config.wrap_retention) {
    return refuse_attach(
        _config, header.retain_chunks != 0
                     ? "it was created with wrap_retention on and this "
                       "cache has it off"
                     : "it was created with wrap_retention off and this "
                       "cache has it on");
  }
  if (header.layout_fingerprint == 0) {
    return refuse_attach(_config, "it does not record its layout");
  }
  const auto gives_layout = [&](size_t size) {
    const StripeGeometry geom =
        compute_stripe_geometry(size, _config.stripe_size, _config.tier);
    return header.layout_fingerprint ==
               layout_fingerprint(geom, _mp_config.enabled) &&
           header.stripe_count == geom.num_stripes &&
           header.directory_buckets == geom.directory_buckets;
  };
  // The recorded size too: the volume is sized from it, so a header must not
  // claim one that its own layout does not follow from.
  if (!gives_layout(static_cast<size_t>(header.volume_size)) ||
      (_config.size != 0 && !gives_layout(_config.size))) {
    return refuse_attach(_config, kOtherLayout);
  }
  return {};
}

// Body of open() that runs under the exclusive init lock: size
// validation/allocation, header validation, reset when needed, and stripe
// (directory) initialization.  Error paths return without cleanup; open()
// releases the lock and closes the volume on failure.
std::expected<void, CacheError> Volume::open_locked(
    bool created_new, const std::optional<CreatedFile>& created_before) {
  CYCLONE_STAT_STRUCT st;
  if (CYCLONE_FSTAT(_fd, &st) < 0) {
    return make_unexpected(CacheError::IoError);
  }

  // Creating the file and taking the init lock are two steps: between them
  // another opener can have taken the lock and initialized the volume, and
  // may be serving from it now.  Our file is still ours alone only while it
  // is empty (every initializer sizes it before anything else, under the
  // init lock).  Otherwise it is an existing file like any other: its header
  // decides, and a reset goes through the live-peer gate.
  if (st.st_size != 0) {
    created_new = false;
  }

  const bool attach = attaches();
  if (_config.attach_only && st.st_size == 0) {
    // Its creator has not come to the init lock yet, or died before it did.
    return make_unexpected(CacheError::NotFound);
  }
  if (attach && st.st_size > 0) {
    // The volume's size is the one its creator recorded, not the length of
    // the file: the layout and the memory for the directories follow from it.
    // A file without a valid header, or shorter than it says, is not a volume
    // to attach to, and this opener does not give it a layout.
    const auto header = read_header();
    // First: what the other fields of another format mean is not known.
    if (header && !header->is_compatible()) {
      return refuse_attach(
          _config,
          "its format number is " +
              std::to_string(header->format_version_major) +
              " and this library uses " +
              std::to_string(VolumeHeader::kFormatVersionMajor),
          CacheError::IncompatibleVersion);
    }
    if (!header || header->volume_size <= VolumeHeader::kSize ||
        header->volume_size > static_cast<uint64_t>(st.st_size)) {
      return refuse_attach(_config,
                           "it has no valid volume header, or is shorter than "
                           "its header says",
                           CacheError::Corrupted);
    }
    // Before anything is sized from the header: nothing is allocated, mapped
    // or read for a volume this opener does not match.
    if (auto checked = check_attach(*header); !checked) {
      return checked;
    }
    _volume_size = static_cast<size_t>(header->volume_size);
  }

  if (_volume_size == 0 ||
      !stripe_geometry_fits(_volume_size, _config.stripe_size,
                            _mp_config.enabled, _config.tier)) {
    return make_unexpected(CacheError::InvalidArgument);
  }

  // ORDER MATTERS.  The header decision comes FIRST -- before the
  // pre-allocating ftruncate and before the mmap: read_header()
  // preads through _fd, so it needs neither the mapping nor the allocation;
  // reset() likewise pwrites through _fd only.
  //
  // Check volume header for version compatibility
  bool needs_reset = false;
  if (created_new) {
    // We just created this file and nobody has initialized it since.
    needs_reset = true;
  } else {
    auto header_result = read_header();
    if (!header_result) {
      if (attach) {  // it was readable above; never reset
        return make_unexpected(header_result.error());
      }
      // No valid header - treat as incompatible (new or corrupted file)
      needs_reset = true;
    } else {
      const VolumeHeader& header = *header_result;
      // Multi-process geometry guard: stripe layout (count, offsets, and the
      // shared mmap directory positions) is derived from the volume size, so
      // processes opening the SAME file with divergent geometry would corrupt
      // the shared directory.  As of the structural-fingerprint filenames
      // (fingerprint_cache_path), format+geometry are encoded in the FILENAME,
      // so geometry divergence is now prevented UPSTREAM -- differing layouts
      // resolve to different files and never reach this guard on one inode.
      // The check below is retained as a defence-in-depth backstop only.
      // Single-process mode: fingerprinting applies there too, so a
      // geometry-CHANGING resize now resolves to a DIFFERENT file (fresh cold
      // cache; the old file is orphaned).  The historical graceful-shrink
      // behavior survives only for raw-size drift WITHIN one derived layout
      // (e.g. an explicit-stripe band), where peers still open the same file
      // (in-memory directories are rebuilt per run; self-contained stripes
      // tolerate the tail change).
      // Persisted stripe_count is authoritative (v5+): if the count this
      // build would derive disagrees with what created the volume, the
      // on-disk per-stripe directory offsets no longer line up -- reset
      // rather than read a mp directory at the wrong offset.  0 = pre-v5
      // (unrecorded); those are already caught by is_compatible() above.
      const StripeGeometry derived = compute_stripe_geometry(
          _volume_size, _config.stripe_size, _config.tier);
      const size_t derived_count = derived.num_stripes;
      // With structural-fingerprint filenames (see fingerprint_cache_path),
      // any two configs that resolve to the SAME on-disk file have IDENTICAL
      // derived geometry by construction, so a raw `volume_size != size`
      // comparison would spuriously reset/refuse two same-layout peers that
      // differ only in raw size -- a whole 128MB band maps to one layout in
      // explicit-stripe mode.  The raw-size clause is therefore DROPPED.  The
      // persisted stripe_count clause stays as the hash-collision /
      // pre-fingerprint-legacy backstop: 0 = unrecorded (pre-v5, already caught
      // by is_compatible()); a nonzero disagreement means the on-disk
      // per-stripe directory offsets no longer line up -> reset rather than
      // read at the wrong offset.
      // The persisted directory_buckets is authoritative the same way (v10):
      // the bucket count sets every stripe's directory span and data offset.
      // The recorded fingerprint covers these and the stripe size, which can
      // differ at the same count.
      const uint64_t derived_layout =
          layout_fingerprint(derived, _mp_config.enabled);
      const bool geometry_mismatch =
          _mp_config.enabled &&
          ((header.stripe_count != 0 && header.stripe_count != derived_count) ||
           header.directory_buckets != derived.directory_buckets ||
           (header.layout_fingerprint != 0 &&
            header.layout_fingerprint != derived_layout));
      // A stripe directory of ANOTHER MmapDirectory version (valid magic,
      // wrong version) belongs to a binary whose reader protocol differs
      // from ours (v1 counts borrows in the retired header slot and never
      // honours the exposure generation).  kVersion in the fingerprint keeps
      // such binaries on different files; reaching one here means an
      // explicit or legacy path.  Treat it exactly like an incompatible
      // format: through the live-peer reset gate below, never an in-place
      // init() under a peer that may still be serving from it.
      const bool directory_version_mismatch =
          _mp_config.enabled && has_foreign_directory_version();
      // Eviction-mode mismatch (design section 4.13): the persisted
      // retain_chunks is authoritative.  A retaining and a flushing process
      // must never run on one ring -- mixing is unsafe in both directions
      // (a flushing writer overwrites retained documents a retaining reader
      // still admits; a retaining writer's wrap does not expose what a
      // flushing reader's whole-epoch check expects).  Same live-peer gate as
      // any incompatible format.
      const bool mode_mismatch =
          header.retain_chunks != expected_retain_chunks();
      // Process-mode mismatch: a multi-process volume keeps its directories
      // in the file, a single-process one keeps them in memory and lays out
      // its data differently, so an opener of one mode overwrites what a
      // process of the other relies on.  Sized openers of the two modes use
      // different files (the flag is in the fingerprint); an unsized one
      // takes the newest file of either mode and can get here.
      const bool process_mode_mismatch =
          (header.mmap_directory != 0) != _mp_config.enabled;
      if (!header.is_compatible() || geometry_mismatch ||
          directory_version_mismatch || mode_mismatch ||
          process_mode_mismatch) {
        // An opener that attaches never resets.  check_attach has compared
        // most of this by now; the directories' version is left.
        if (attach) {
          return refuse_attach(_config, kOtherLayout);
        }
        if (!_config.auto_reset_on_incompatible) {
          return make_unexpected(CacheError::IncompatibleVersion);
        }
        needs_reset = true;
      }
    }
  }

  // --- The reset gate: NEVER reset under a live peer -----------------------
  // The init lock we hold here orders OPENERS only -- a process that already
  // has this volume open and mapped is invisible to it -- so probe for the
  // exclusive lifetime lock (see the lock substrate above).  The probe is
  // deliberately CONDITIONAL on needs_reset; the substrate comment explains
  // why that matters for the post-fork case.
  bool holding_exclusive = false;
  ResetProvenance provenance = ResetProvenance::NotNeeded;
  if (needs_reset && created_new) {
    // F1: a freshly O_CREAT'd inode that is still empty cannot be in use by
    // anyone -- a peer sizes the file under the init lock we now hold before
    // it takes its lifetime lock.  Skip the peer probe and the refuse logic
    // entirely and just initialize the empty file below.  Without this
    // shortcut, `rm cyclone.dat` + reload would create a new inode, read no
    // header, and fall into the live-peer refuse path -- BRICKING the new
    // master on a routine cache wipe.
    // (holding_exclusive stays false: there is no peer, so no lock to take
    // around the reset; the shared lifetime lock is acquired after reset.)
    provenance = ResetProvenance::FreshInode;
  } else if (needs_reset) {
    const LockResult ex = try_lock_lifetime_exclusive(_fd);
    // Where every lock call fails with an unclear error, only the last attempt
    // goes on, and by then the file exists.  It still counts as new if an
    // earlier attempt of this same open sequence created it and it is still
    // empty: it is this opener's own file, as with created_new above.  Its
    // change time has to be the same too, not only its inode number.  Every
    // other file is refused here, an empty one included.
    if (ex == LockResult::Ambiguous && _lock_degraded_open && st.st_size == 0 &&
        created_before && *created_before == created_file(st)) {
      created_new = true;
      provenance = ResetProvenance::FreshInode;
    } else if (ex == LockResult::Unsupported) {
      // The reset gate FAILS CLOSED on ambiguity: try_lock_lifetime_exclusive
      // returns Unsupported ONLY for a PROVEN no-lock-support medium (POSIX:
      // EINVAL / ENOTSUP / EOPNOTSUPP; Win32: ERROR_NOT_SUPPORTED /
      // ERROR_INVALID_FUNCTION), never for a transient/ambiguous status like
      // ENOLCK or ERROR_INVALID_PARAMETER (those come back as Conflict ->
      // refuse).  So reaching here means byte-range locking genuinely does not
      // exist on this filesystem (NFS/overlay, or an exotic Win32 redirector);
      // DEGRADE to the historical ungated behaviour -- allow the reset rather
      // than refuse to boot -- since with no locks there is provably no peer to
      // protect.  Surfaced via stats().
      _reset_gate_degraded.store(true, std::memory_order_relaxed);
      provenance = ResetProvenance::GateDegraded;
    } else if (ex == LockResult::Acquired) {
      // No other process holds the volume: safe to wipe it.  Keep the
      // exclusive lock until reset() has run, then downgrade to shared.
      holding_exclusive = true;
      provenance = ResetProvenance::GateVerified;
    } else {
      // A live peer (an old worker still serving, e.g. mid Apache `graceful`
      // reload across a format/geometry bump) has the volume open and mapped.
      // NEVER reset under a live peer: that wipes the shared directory and the
      // lock bytes out from under a process that is actively serving.  We do
      // not coexist/adopt the peer's layout either (that machinery was more
      // risk than it bought) -- REFUSE TO OPEN at the new format and let the
      // embedder serve pass-through until the peers drain, at which point the
      // next opener probes clean and resets.
      //
      // Reachability: needs_reset is only set on a format/geometry change, so a
      // normal same-version graceful reload never reaches here.  Beyond that,
      // do NOT assume this path is exotic.  It is reachable on every port that
      // can overlap an old- and new-format process on one cyclone.dat: Apache
      // `graceful`, and -- now that the gate actually exists on Windows -- IIS,
      // where an overlapped recycle or a w3wp that outlives a WAS stop leaves a
      // live peer holding the volume across an upgrade.  On IIS this refusal is
      // a PRIMARY reachable path, not a theoretical one.
      //
      // ResetRefusedLivePeer, deliberately NOT IncompatibleVersion: this is the
      // ONLY observability channel a refusal has.  A refused open makes open()
      // close() the volume and Cache::start() close every volume and fail, so
      // the Cache never starts and no stats reader can ever observe a counter
      // for this event -- the error string is all an operator ever sees (the
      // embedder logs it verbatim).  "cache format version incompatible" would
      // MISDIAGNOSE it: the format is fine, a live peer is holding the volume
      // and the cure is to drain the peer, not to touch the format.
      return make_unexpected(CacheError::ResetRefusedLivePeer);
    }
  }

  // --- Exclusive open: repair a crashed writer's wrap state ----------------
  // A multi-process opener that finds NO live peer (the exclusive lifetime
  // probe succeeds) may reset the shared reader-exclusion state that dead
  // processes left behind: a stuck wrap_intent (a writer killed inside its
  // wrap window makes every read of the stripe miss for a whole pass),
  // leaked borrow counts, a stale lease, and a phase that drifted from the
  // pass count (see repair_wrap_state).  The probe is safe to run on every
  // such open, unlike the reset gate's: a Conflict here only means "not
  // exclusive" and the open proceeds without the repair -- it never refuses.
  // A fresh inode (created_new) or a reset volume has nothing to repair.
  // (A same-fork-family opener conflicts with its own family's shared lock;
  // it simply skips the repair, which is the correct answer: the family is
  // live.)
  bool exclusive_open = created_new;
  if (!needs_reset && !created_new && _mp_config.enabled) {
    if (try_lock_lifetime_exclusive(_fd) == LockResult::Acquired) {
      holding_exclusive = true;
      exclusive_open = true;
    }
  }

  // Without multi-process mode every process keeps its own directory and
  // write position, so two of them write over each other's documents.  Not
  // refused: the old and the new process of a restart overlap like this.
  const bool shared_unawares = !needs_reset && !created_new &&
                               !_mp_config.enabled &&
                               lifetime_held_by_another(_fd);

  // Extending and resetting a file start here and nowhere else, and only for
  // an opener that does not just attach, whatever the checks above concluded.
  if (attach &&
      (needs_reset || static_cast<uint64_t>(st.st_size) < _volume_size)) {
    if (holding_exclusive) {
      unlock_lifetime(_fd);
    }
    return refuse_attach(_config, "it would have to be initialized",
                         CacheError::Corrupted);
  }

  // Pre-allocate the file to the configured size.  On POSIX this uses
  // ftruncate(); on Windows it uses _chsize_s() which also extends files.
  // _chsize_s returns 0 on success and a positive errno on failure (unlike
  // ftruncate which returns -1), so we use != 0 for cross-platform compat.
  //
  if (static_cast<size_t>(st.st_size) < _volume_size) {
    if (CYCLONE_FTRUNCATE(_fd, _volume_size) != 0) {
      if (holding_exclusive) {
        unlock_lifetime(_fd);
      }
      return make_unexpected(CacheError::IoError);
    }
  }

  // reset() pwrites through _fd; it needs the file at full size (above) but
  // not the mapping (below).  Runs while we still hold the EXCLUSIVE lifetime
  // probe (holding_exclusive), or -- for created_new / degraded -- with no
  // peer possible.
  if (needs_reset) {
    auto reset_result = reset(/*had_content=*/st.st_size != 0);
    if (!reset_result) {
      if (holding_exclusive) {
        unlock_lifetime(_fd);
      }
      return reset_result;
    }
    // Count only a reset that ACTUALLY WIPED data (past the early return
    // above), and key off the provenance recorded at the gate -- never off
    // _reset_gate_degraded, which the F1/fresh-inode path also sets later at
    // the shared acquire (see ResetProvenance).  FreshInode and NotNeeded count
    // nothing: an empty inode we just created had no peer to endanger.
    if (provenance == ResetProvenance::GateDegraded) {
      _resets_under_degraded_gate.fetch_add(1, std::memory_order_relaxed);
    } else if (provenance == ResetProvenance::GateVerified) {
      _resets_gate_verified.fetch_add(1, std::memory_order_relaxed);
    }
  }

  _mapped_file = MappedFile::create();
  if (!_mapped_file) {
    return make_unexpected(CacheError::InternalError);
  }

  auto open_result =
      _mapped_file->open(_config.path, MappedFile::OpenMode::ReadWrite);
  if (!open_result) {
#ifndef _WIN32
    // The name went away or changed hands since our open(), for example a
    // reclaimer held the init lock first and removed the file.
    if (!inodes_match(_fd, _config.path)) {
      _last_open_retry = OpenRetry::kInodeMismatch;
    }
#endif
    return make_unexpected(CacheError::IoError);
  }
#ifndef _WIN32
  // The volume must be a plain file owned by the configured user: the
  // mapping opens the path again, so map only the file checked through _fd.
  {
    struct stat ours{};
    struct stat mapped{};
    if (::fstat(_fd, &ours) != 0 ||
        ::fstat(static_cast<int>(_mapped_file->native_fd()), &mapped) != 0 ||
        ours.st_dev != mapped.st_dev || ours.st_ino != mapped.st_ino) {
      _last_open_retry = OpenRetry::kInodeMismatch;
      return make_unexpected(CacheError::IoError);
    }
  }
#endif

  // Map the entire volume file persistently.  All subsequent map_region()
  // calls become pointer arithmetic (zero syscalls).  Failure is non-fatal:
  // falls back to per-region mapping (e.g., on 32-bit systems).
  // The fallback is kept, but it costs an mmap/munmap pair per operation, so
  // it is surfaced: a gauge in stats() and one warning per open.
  if (auto whole = _mapped_file->map_whole_file(MappedFile::MapMode::ReadWrite);
      !whole) {
    _whole_file_map_failed.store(true, std::memory_order_relaxed);
    std::fprintf(stderr,
                 "cyclone: could not map volume %s as a whole (%s); falling "
                 "back to per-operation mappings, which is much slower\n",
                 _config.path.c_str(), whole.error().message().c_str());
  }

  // Hold the SHARED lifetime lock for the whole life of this open Volume, so
  // any future opener that wants to reset sees us and refuses.  On POSIX this
  // atomically REPLACES a held exclusive probe (holding_exclusive) with the
  // shared lock -- no release gap, and we still hold the init lock so no opener
  // can slip in.  Windows has no atomic downgrade, so drop the EX first (still
  // under the init lock).  Skipped entirely when the gate degraded (no advisory
  // locking on this fs).
  //
  // WINDOWS DOWNGRADE GAP -- currently safe, but safe BY ACCIDENT.  Between the
  // UnlockFileEx below and the shared acquire that follows, this volume holds
  // NO lifetime lock at all.  Nothing exploits that window today because:
  //   (a) OPENERS cannot slip in: we hold the init lock across the whole of
  //       open_locked (see open()), so every other opener is blocked; and
  //   (b) the ONE actor that probes the lifetime byte WITHOUT the init lock --
  //       gc_superseded_volumes -- is compiled out on Windows (it lives inside
  //       an #ifndef _WIN32 block).
  // reclaim_directory does run on Windows, but its proof is an open that allows
  // no sharing, which fails while any process has the file open; it never reads
  // the lifetime byte, so this gap does not concern it.
  // (b) is a compile fence in a DIFFERENT part of this file, not a property of
  // the code here, and Windows additionally lacks the POSIX inodes_match
  // backstop below (also #ifndef _WIN32).  IF GC IS EVER ENABLED ON WINDOWS,
  // THIS GAP BECOMES A REAL WIPE-UNDER-PEER WINDOW WITH NO BACKSTOP: a GC
  // probing this file during the gap would acquire the exclusive lock, conclude
  // the file is unheld, and unlink it out from under this live open -- and no
  // inode revalidation would catch it.  Anyone enabling GC on Windows must
  // close this gap FIRST (e.g. hold the init lock as the interlock and have GC
  // take it too, or acquire the shared lock on a second handle before dropping
  // the EX on this one).
  if (!_reset_gate_degraded.load(std::memory_order_relaxed)) {
#ifdef _WIN32
    if (holding_exclusive) {
      unlock_lifetime(_fd);
    }
#endif
    const LockResult life = lock_lifetime_shared(_fd);
    if (life == LockResult::Unsupported) {
      // Locking turned out to be unsupported at shared-acquire time (e.g. the
      // created_new / degraded paths that never probed).  Degrade rather than
      // fail: an unlocked open is the historical behaviour.
      _reset_gate_degraded.store(true, std::memory_order_relaxed);
    } else if (life == LockResult::Ambiguous) {
      // Neither a holder nor proof that the filesystem lacks locks (ENOLCK,
      // or a syscall filter's EPERM/ENOSYS).  Fail, so Cache::start()
      // retries; on its last attempt it allows the historical unlocked open
      // instead, which it counts (CacheStats::lock_degraded_opens).  A
      // reclaimer on such a filesystem gets the same error from its
      // exclusive probe and keeps the file.
#ifndef _WIN32
      // Never leave with the exclusive probe held: the next opener would
      // take it for a live peer.
      if (holding_exclusive) {
        unlock_lifetime(_fd);
      }
#endif
      if (!_unlocked_open_on_ambiguous_lock) {
        _last_open_retry = OpenRetry::kAmbiguousLock;
        return make_unexpected(CacheError::IoError);
      }
      _reset_gate_degraded.store(true, std::memory_order_relaxed);
      _lock_degraded_open = true;
    } else if (life != LockResult::Acquired) {
      // A Conflict here means an EXCLUSIVE holder exists on this byte.  Under
      // the init lock only shared holders (peers) can race us -- and shared
      // locks stack -- but gc_superseded_volumes takes the exclusive lifetime
      // lock WITHOUT the init lock, so another process's GC probing this file
      // (even a candidate it will end up skipping) can legitimately Conflict
      // this shared acquire.  Fail closed either way rather than proceed
      // without the lifetime lock: if the racer was GC and it unlinks us, the
      // inode re-validation below refuses the orphaned inode on retry; if it
      // skips us, the very next open succeeds.  Transient, availability-only,
      // never a corruption path -- Cache::start() retries the open.
      _last_open_retry = OpenRetry::kLockConflict;
      return make_unexpected(CacheError::IoError);
    }
  }

#ifndef _WIN32
  // Opener-side inode re-validation (defense-in-depth; POSIX only).  We now
  // hold the SHARED lifetime lock on _fd, but the lifetime lock protects the
  // OPEN INODE, not the NAME: between our open() and here, the path could have
  // been unlinked and a fresh file created in its place (a manual `rm
  // cyclone.dat` / `--reset`, or a future GC of superseded fingerprinted
  // files).  If so, _fd now points at a dead/replaced inode while other openers
  // attach to the NEW one -> split-brain on two rings behind one name.  Fail
  // CLOSED so the embedder falls back to pass-through rather than serving from
  // an orphaned inode.  The normal create/attach paths leave the name pointing
  // at exactly this inode with nlink>=1, so this never fires there.
  if (!inodes_match(_fd, _config.path)) {
    _last_open_retry = OpenRetry::kInodeMismatch;
    return make_unexpected(CacheError::IoError);
  }
#endif

  auto opened = init_stripes(exclusive_open);
  if (opened && shared_unawares) {
    std::fprintf(stderr,
                 "cyclone: another process (or another cache in this one) "
                 "already has volume %s open, and multi-process mode is off: "
                 "they do not see each other's entries and overwrite them. "
                 "Expected for a moment during a restart; otherwise enable "
                 "multi-process mode or use a path per process\n",
                 _config.path.c_str());
  }
#ifdef _WIN32
  if (opened && !attach) {
    // Writes through a mapping leave the file's modification time alone, and
    // an open without a size takes the newest file.  Best effort.
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    (void)SetFileTime(reinterpret_cast<HANDLE>(_get_osfhandle(_fd)), nullptr,
                      nullptr, &now);
  }
#endif
  return opened;
}

void Volume::wait_for_handle_calls() noexcept {
  // Only counts made in this process (this fork epoch): a count inherited
  // across fork() belongs to a thread this process does not have (see
  // _handle_calls in volume.hpp).
  const uint64_t epoch = uint64_t{fork_epoch()} << 32;
  const auto busy = [epoch](const HandleCallShard& shard) {
    const uint64_t seen = shard.in_flight.load(std::memory_order_seq_cst);
    return (seen & ~kHandleCallCountMask) == epoch &&
           (seen & kHandleCallCountMask) != 0;
  };
#ifdef CYCLONE_TEST_SEAMS
  bool announced = false;
#endif
  for (const HandleCallShard& shard : _handle_calls) {
    unsigned rounds = 0;
    while (busy(shard)) {
#ifdef CYCLONE_TEST_SEAMS
      if (!announced) {
        announced = true;
        teardown_seam(TeardownSeam::kCloseWaiting);
      }
#endif
      // A handle call is a handful of atomic operations: yield, and fall
      // back to short sleeps only if its thread was descheduled inside it.
      if (++rounds < 64) {
        std::this_thread::yield();
      } else {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
    }
  }
}

void Volume::close() {
  // Publish teardown BEFORE freeing the stripes, then wait for the handle
  // calls that were already past the check: the handle-facing paths that
  // dereference a raw Stripe* (release_borrow, renew, ns_until_forced_wrap)
  // run on other threads, outside any lock close() could take.  From here
  // on a new call bails; the wait covers the ones in flight (see
  // _handle_calls in volume.hpp).
  _teardown.store(true, std::memory_order_seq_cst);
  // Retire the stripe generation: write handles created before this point
  // are refused from here on, for good (a later open() re-arms _teardown
  // but never this).
  _stripe_generation.fetch_add(1, std::memory_order_seq_cst);
  wait_for_handle_calls();
  _stripes.clear();
  _mapped_file.reset();
  clear_checksum_cache();
  // After the stripes (nothing can take the write lock any more), before the
  // fd (Windows registers on it).
  _writer_liveness.detach();
  _writer_liveness_attached.store(false, std::memory_order_relaxed);

  // Closing _fd releases the SHARED lifetime lock -- but only when this is the
  // LAST close of the OFD.  That is deliberate and load-bearing: an
  // nginx/Apache master that forked shares one OFD with its workers, so the
  // lock (and the reset protection) persists until the last worker exits.  The
  // lifetime lock is NEVER explicitly unlocked; an explicit unlock on one
  // worker's graceful close would drop it for the whole family (the bug that
  // made a graceful reload wipe the cache).
  if (_fd >= 0) {
    CYCLONE_CLOSE(_fd);
    _fd = -1;
  }
}

std::expected<VolumeHeader, CacheError> Volume::read_header() const {
  if (_fd < 0) {
    return make_unexpected(CacheError::NotInitialized);
  }

  std::byte buffer[VolumeHeader::kSize];

  // Read header from file start
#ifdef _WIN32
  if (CYCLONE_LSEEK(_fd, 0, SEEK_SET) != 0) {
    return make_unexpected(CacheError::IoError);
  }
  ssize_t bytes_read = CYCLONE_READ(_fd, buffer, VolumeHeader::kSize);
#else
  ssize_t bytes_read = pread(_fd, buffer, VolumeHeader::kSize, 0);
#endif

  if (bytes_read < 0) {
    return make_unexpected(CacheError::IoError);
  }

  if (static_cast<size_t>(bytes_read) < VolumeHeader::kSize) {
    // File too small to have a valid header
    return make_unexpected(CacheError::Corrupted);
  }

  VolumeHeader header = VolumeHeader::deserialize(buffer);
  if (!header.is_valid()) {
    return make_unexpected(CacheError::Corrupted);
  }

  return header;
}

std::expected<void, CacheError> Volume::write_header(
    const VolumeHeader& header) const {
  if (_fd < 0) {
    return make_unexpected(CacheError::NotInitialized);
  }

  std::byte buffer[VolumeHeader::kSize];
  header.serialize(buffer);

#ifdef _WIN32
  if (CYCLONE_LSEEK(_fd, 0, SEEK_SET) != 0) {
    return make_unexpected(CacheError::IoError);
  }
  ssize_t bytes_written = CYCLONE_WRITE(_fd, buffer, VolumeHeader::kSize);
#else
  ssize_t bytes_written = pwrite(_fd, buffer, VolumeHeader::kSize, 0);
#endif

  if (bytes_written < 0 ||
      static_cast<size_t>(bytes_written) != VolumeHeader::kSize) {
    return make_unexpected(CacheError::IoError);
  }

  return {};
}

std::expected<void, CacheError> Volume::reset(bool had_content) {
  if (_fd < 0) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Minimum size: must fit at least the volume header
  if (_volume_size <= VolumeHeader::kSize) {
    return make_unexpected(CacheError::InvalidArgument);
  }

  // Clear stripes (they'll be reinitialized by init_stripes), and with them
  // every cached CRC verdict.
  _stripes.clear();
  clear_checksum_cache();

  // Zero-fill EVERY stripe's directory region.
  //
  // This used to zero ONE directory's worth of bytes at VolumeHeader::kSize --
  // i.e. stripe 0's directory only.  Production volumes are multi-stripe (the
  // auto geometry gives a 512MB volume 16 stripes), so the MmapDirectory
  // structures in stripes 1..N-1 survived the "reset" with their MDIR magic,
  // their entries AND their shared_write_pos intact; init_stripes() then
  // re-ADOPTED them and the reset volume happily kept serving pre-reset
  // documents.  Only multi-process (mmap-directory) volumes have a persistent
  // on-disk directory -- single-process volumes rebuild an in-memory Directory
  // on every open -- so the bug bit exactly the production configuration.
  //
  // _stripes was just cleared, so the geometry is recomputed from _config
  // rather than read back off the (now empty) stripe vector.  Same helper
  // init_stripes() uses, so the two cannot disagree about the layout.
  //
  // Cost: a 512MB/16-stripe multi-process volume zeroes 16 x ~720KB ~= 11.3MB,
  // once, on an incompatible/geometry-changed open.  That is fine.
  //
  // The DATA area deliberately stays untouched: with the directory gone,
  // shared_write_pos is zeroed too, init_stripes() re-seeds write_pos to
  // data_offset, and the phase-ABA positional guard rejects every stale
  // document as ahead-of-cursor.  Zeroing the whole volume would turn a reset
  // into a multi-GB write for no added safety.
  const StripeGeometry geom =
      compute_stripe_geometry(_volume_size, _config.stripe_size, _config.tier);
  const size_t dir_size =
      _mp_config.enabled ? MmapDirectory::required_size(geom.directory_buckets)
                         : geom.directory_buckets * DirEntry::kSize;

  // Write in 64KB chunks to avoid a single huge allocation.
  constexpr size_t kChunkSize = static_cast<const size_t>(64 * 1024);
  std::vector<std::byte> zeros(std::min(kChunkSize, dir_size), std::byte{0});

  uint64_t stripe_offset = VolumeHeader::kSize;
  for (size_t i = 0; i < geom.num_stripes; ++i) {
    const size_t stripe_size =
        geom.base_stripe_size +
        (i + 1 == geom.num_stripes ? geom.stripe_remainder : 0);

    // Clamp twice: a directory can never exceed its own stripe, and no write
    // may run past the end of the file (paranoia for tiny/odd test volumes,
    // where a stripe can be smaller than a full directory).
    size_t remaining = std::min(dir_size, stripe_size);
    if (stripe_offset >= _volume_size) {
      break;
    }
    remaining = std::min<size_t>(remaining, _volume_size - stripe_offset);

    uint64_t clear_offset = stripe_offset;
    while (remaining > 0) {
      const size_t to_write = std::min(remaining, zeros.size());
#ifdef _WIN32
      if (CYCLONE_LSEEK(_fd, clear_offset, SEEK_SET) !=
          static_cast<int64_t>(clear_offset)) {
        return make_unexpected(CacheError::IoError);
      }
      ssize_t bytes_written = CYCLONE_WRITE(_fd, zeros.data(), to_write);
#else
      ssize_t bytes_written =
          pwrite(_fd, zeros.data(), to_write, static_cast<off_t>(clear_offset));
#endif
      // <= 0, not < 0: a 0-byte write makes no progress, so treating it as
      // success (as this loop used to) would spin here forever.
      if (bytes_written <= 0) {
        return make_unexpected(CacheError::IoError);
      }
      clear_offset += static_cast<size_t>(bytes_written);
      remaining -= static_cast<size_t>(bytes_written);
    }

    stripe_offset += stripe_size;
  }

  // The header below vouches for the zeroed directories, so after a power
  // loss it must not be there without them: an old directory behind it would
  // be adopted.  A new file has no old directory.
  if (had_content && !flush_data()) {
    return make_unexpected(CacheError::IoError);
  }

  // publish the header LAST, after the directory region has
  // been zeroed, making a valid header an init-complete marker for reset():
  // a creator that dies mid-reset leaves a missing/invalid header behind,
  // and the next opener (serialized by the open() init lock) simply reruns
  // reset().  A crash between reset() and the end of init_stripes() is
  // likewise recoverable: init_stripes() open-or-inits each stripe
  // directory, so a zeroed directory region behind a valid header is
  // rebuilt on the next open.
  VolumeHeader header;
  header.magic = VolumeHeader::kMagic;
  header.format_version_major = VolumeHeader::kFormatVersionMajor;
  header.format_version_minor = VolumeHeader::kFormatVersionMinor;
  header.creation_time = static_cast<uint64_t>(std::time(nullptr));
  header.volume_size = _volume_size;
  header.directory_buckets = static_cast<uint32_t>(geom.directory_buckets);
  header.mmap_directory = _mp_config.enabled ? 1 : 0;
  header.stripe_count = geom.num_stripes;
  header.retain_chunks = expected_retain_chunks();
  header.layout_fingerprint = layout_fingerprint(geom, _mp_config.enabled);

  auto write_result = write_header(header);
  if (!write_result) {
    return write_result;
  }

  // Sync to ensure the header and zeroed directory are on disk.  A failure
  // is harmless: without this header the next open resets again.
  fsync_fd();

  return {};
}

// The retention region (G + 64 per-chunk borrow slots) lives in the slack
// between the mmap directory's entries and the page-rounded data offset, so
// adding it moved no stripe's data offset.  Both numbers are on-disk format.
// At the 16,384-bucket floor (a default stripe below ~256 MiB) the data
// offset stays where format 9 had it.
static_assert(MmapDirectory::required_size(kMinDirectoryBuckets) == 721240,
              "mmap directory size (header + versions + entries + retention "
              "+ shared counters)");
static_assert((MmapDirectory::required_size(kMinDirectoryBuckets) + 4095) /
                      4096 ==
                  177,
              "the data offset at the bucket floor stays at 177 pages");
static_assert(kMaxDirectoryBuckets <= UINT32_MAX,
              "VolumeHeader::directory_buckets is 32 bits");

bool Volume::has_foreign_directory_version() const {
  const StripeGeometry geom =
      compute_stripe_geometry(_volume_size, _config.stripe_size, _config.tier);
  uint64_t offset = VolumeHeader::kSize;
  std::array<std::byte, sizeof(MmapDirectory::Header)> head{};
  for (size_t i = 0; i < geom.num_stripes; ++i) {
    const size_t stripe_size =
        geom.base_stripe_size +
        (i + 1 == geom.num_stripes ? geom.stripe_remainder : 0);
#ifdef _WIN32
    // Open path only (under the init lock, before any I/O thread exists),
    // like read_header's lseek+read pair.
    if (CYCLONE_LSEEK(_fd, static_cast<int64_t>(offset), SEEK_SET) !=
        static_cast<int64_t>(offset)) {
      return false;
    }
    const auto got =
        CYCLONE_READ(_fd, head.data(), static_cast<unsigned>(head.size()));
#else
    const ssize_t got =
        pread(_fd, head.data(), head.size(), static_cast<off_t>(offset));
#endif
    if (got == static_cast<decltype(got)>(head.size()) &&
        MmapDirectory::is_foreign_version(head)) {
      return true;
    }
    offset += stripe_size;
  }
  return false;
}

void Volume::count_evictions(Stripe* stripe, bool collision_evicted,
                             bool bucket_full_evicted) {
  MmapDirectory* shared = stripe->use_mmap_directory && stripe->mmap_directory
                              ? &*stripe->mmap_directory
                              : nullptr;
  if (collision_evicted) {
    _tag_collision_evictions.fetch_add(1, std::memory_order_relaxed);
    if (shared != nullptr) {
      shared->count_tag_collision_eviction();
    }
  }
  if (bucket_full_evicted) {
    _bucket_full_evictions.fetch_add(1, std::memory_order_relaxed);
    if (shared != nullptr) {
      shared->count_bucket_full_eviction();
    }
  }
}

void Volume::configure_frontier(Stripe& stripe) const {
  const uint64_t data_area = stripe.size - stripe.data_start_rel();
  stripe.retain = _config.wrap_retention;
  if (stripe.retain) {
    // D2: a pure function of this stripe's own data area.
    const FrontierGeometry g = retention_geometry(data_area);
    stripe.chunks = g.chunks;
    stripe.chunk_size = g.chunk_size;
  } else {
    // Flush mode: one chunk spanning the whole data area.
    stripe.chunks = 1;
    stripe.chunk_size = data_area;
  }
  stripe.gen_div = FastDivU64(uint64_t{stripe.chunks} + 1);
  stripe.chunk_div = FastDivU64(stripe.chunk_size);
}

std::expected<void, CacheError> Volume::init_stripes(bool exclusive) {
  // Account for volume header at the start
  size_t usable_size = _volume_size - VolumeHeader::kSize;

  // Stripe count matters for lease-based region pinning: wraps gate at
  // STRIPE granularity, so a single-stripe volume lets one live read borrow
  // block every write to the whole cache (writes dropped -> hit rate
  // collapses).  Spreading across stripes keeps a hot borrow local to its own
  // stripe.
  //
  // Every stripe offset MUST stay 8-byte aligned: the mmap directory places
  // seq_cst uint64_t atomics at a fixed offset within each stripe, and a
  // misaligned atomic faults (SIGBUS on arm64).  The volume header is a whole
  // number of 8-byte words, so offsets stay aligned as long as each stripe's
  // size is a multiple of the page size -- which is why BOTH paths page-floor
  // their base stripe size.
  const StripeGeometry geom =
      compute_stripe_geometry(_volume_size, _config.stripe_size, _config.tier);
  const size_t num_stripes = geom.num_stripes;
  const size_t base_stripe_size = geom.base_stripe_size;
  const size_t stripe_remainder = geom.stripe_remainder;

  // Determine if we should use mmap'd directories
  bool use_mmap_dir = _mp_config.enabled;

  // An attach-only opener does not initialize a stripe's directory either.
  // All are looked at first: the steps below can write to the file.
  if (_config.attach_only && use_mmap_dir) {
    for (size_t i = 0; i < num_stripes; ++i) {
      auto region = _mapped_file->map_region(
          VolumeHeader::kSize + (uint64_t{i} * base_stripe_size),
          MmapDirectory::required_size(geom.directory_buckets),
          MappedFile::MapMode::ReadWrite);
      if (!region) {
        return make_unexpected(CacheError::IoError);
      }
      const auto dir = MmapDirectory::open(*region);
      const bool usable = dir && dir->bucket_count() == geom.directory_buckets;
      _mapped_file->unmap_region(*region);
      if (!usable) {
        return refuse_attach(_config, kDamagedDirectory, CacheError::Corrupted);
      }
    }
  }

  // Claim this process's write-lock liveness slot on the volume file (issue
  // #32) before any stripe can take the write lock, so a peer can tell our
  // death from a stall in any PID namespace.  Idempotent across reset().
  // Attached even when no slot could be claimed (no locks here, all taken,
  // or no fork handlers): the attachment still probes peers, and stats()
  // reports the missing slot (write_lock_liveness_unregistered).  A claim
  // that failed for a reason that can pass is retried now and then
  // (WriterLiveness::slot_for); the next open() tries again in any case.
  if (use_mmap_dir &&
      !_writer_liveness_attached.load(std::memory_order_relaxed)) {
    (void)_writer_liveness.attach(_fd, _config.path);
    _writer_liveness_attached.store(true, std::memory_order_relaxed);
  }

  // Stripes start after the volume header
  uint64_t offset = VolumeHeader::kSize;
  for (size_t i = 0; i < num_stripes; ++i) {
    const size_t stripe_size =
        base_stripe_size + (i + 1 == num_stripes ? stripe_remainder : 0);
    auto stripe = std::make_unique<Stripe>();
    stripe->offset = offset;
    stripe->size = stripe_size;
    stripe->index = static_cast<uint32_t>(i);
    stripe->use_mmap_directory = use_mmap_dir;

    if (use_mmap_dir) {
      // Calculate directory size and map it from the file
      size_t dir_size = MmapDirectory::required_size(geom.directory_buckets);

      // Map the directory region from the file
      auto dir_region = _mapped_file->map_region(
          offset, dir_size, MappedFile::MapMode::ReadWrite);
      if (!dir_region) {
        return make_unexpected(CacheError::IoError);
      }

      // Check if directory needs initialization or can be opened
      auto mmap_dir = MmapDirectory::open(*dir_region);
      if (mmap_dir && mmap_dir->bucket_count() != geom.directory_buckets) {
        // A directory of another size behind a header that passed the
        // directory_buckets check (a damaged file): never adopt it, and never
        // init() over it under a possible live peer -- same rule as a
        // foreign version below.
        if (!exclusive) {
          _mapped_file->unmap_region(*dir_region);
          return make_unexpected(CacheError::IncompatibleVersion);
        }
        mmap_dir.reset();
      }
      if (!mmap_dir) {
        // Never init() over a directory another binary version is using
        // unless this opener PROVED there is no live peer: an old opener's
        // failed open() would otherwise zero a live peer's header.
        // open_locked routes a foreign version through the reset gate, so
        // reaching this with one means a peer raced us in; fail closed.
        if (!exclusive && MmapDirectory::is_foreign_version(*dir_region)) {
          _mapped_file->unmap_region(*dir_region);
          return make_unexpected(CacheError::IncompatibleVersion);
        }
        if (_config.attach_only) {  // damaged since the look above
          _mapped_file->unmap_region(*dir_region);
          return refuse_attach(_config, kDamagedDirectory,
                               CacheError::Corrupted);
        }
        // Initialize new directory
        auto new_dir = MmapDirectory::init(*dir_region, geom.directory_buckets);
        if (!new_dir) {
          _mapped_file->unmap_region(*dir_region);
          return make_unexpected(CacheError::IoError);
        }
        stripe->mmap_directory = std::move(*new_dir);
      } else {
        stripe->mmap_directory = std::move(*mmap_dir);
        // An existing directory may be entirely cold (a restart after the
        // page cache was dropped or reclaimed).  Under the mapping's
        // MADV_RANDOM every first lookup in a bucket then takes a serial
        // 4 KiB major fault before the document read can even start --
        // measured, that made a cold 64 KiB read after a restart 5x slower
        // than the same read before it.  One readahead hint over the
        // directory region (~0.7 MiB per stripe) at open turns those into a
        // few large asynchronous reads.  A pure hint, errors ignored; off
        // together with the cold-read hint (cold_readahead_min_bytes = 0).
        if (_config.cold_readahead_min_bytes != 0) {
          advise_range(offset, *dir_region);
        }
      }
      stripe->mmap_directory->set_liveness(&_writer_liveness);

      // Data starts after directory, aligned to page size
      stripe->data_offset =
          offset + stripe_directory_span(true, geom.directory_buckets);
      configure_frontier(*stripe);

      // Recover write_pos from the mmap'd directory header.
      // This ensures cross-process writes don't overwrite each other.
      uint64_t saved_write_pos = stripe->mmap_directory->get_shared_write_pos();
      // Reject a non-8-aligned persisted cursor (v6): every legitimate advance
      // is a multiple of 8 from an 8-aligned base, so a misaligned value is a
      // foreign/corrupt header.  Restoring it would seat documents at
      // unaligned offsets and SIGBUS the atomic_ref header RMW on ARM64 -- fail
      // closed to data_offset instead.
      if (saved_write_pos > 0 && saved_write_pos >= stripe->data_offset &&
          saved_write_pos <= offset + stripe_size &&
          is_aligned_cursor(saved_write_pos)) {
        stripe->write_pos = saved_write_pos;
      } else {
        stripe->write_pos = stripe->data_offset;
      }

      // Exclusive open: no live peer can hold a borrow, a lease or a wrap
      // window on this stripe, so whatever those shared slots still carry
      // was left by processes that are gone.  Clear it and re-derive the
      // phase (see repair_wrap_state).  NEVER done on a shared open: a live
      // peer's borrow or in-flight wrap would be torn out from under it.
      if (exclusive) {
        stripe->mmap_directory->reset_reader_state_exclusive();
        // A writer killed while it held the write lock left it taken.
        // Freed only if its holder is proven dead; any other holder is left
        // to the waiters' time limit, as always.
        (void)stripe->mmap_directory->recover_dead_write_lock();
        // The readers' positional guard reads the SHARED cursor, so a
        // persisted value the check above refused (crash-torn, misaligned,
        // out of bounds) is repaired there too, not only in write_pos.
        const uint64_t seated = stripe->write_pos.load();
        if (saved_write_pos != seated) {
          stripe->mmap_directory->set_shared_write_pos(seated);
        }
        repair_wrap_state(stripe.get());
      }
    } else {
      // Use in-memory directory
      stripe->directory = std::make_unique<Directory>(geom.directory_buckets);

      stripe->data_offset =
          stripe->offset + stripe_directory_span(false, geom.directory_buckets);
      stripe->write_pos = stripe->data_offset;
      configure_frontier(*stripe);
    }

    // Multi-process: mark stripe ownership
    stripe->owned = is_stripe_owned(i);

    _stripes.push_back(std::move(stripe));
    offset += stripe_size;
  }

  return {};
}

void Volume::maybe_advise_readahead(uint64_t doc_offset,
                                    std::span<std::byte> region) noexcept {
  // 0 disables the hint entirely; below the threshold small objects keep the
  // open-time MADV_RANDOM behaviour (no readahead pollution).
  const size_t threshold = _config.readahead_min_bytes;
  if (threshold == 0 || region.size() < threshold) {
    return;
  }
  // _readahead_cache is non-null whenever the threshold is non-zero (it is
  // allocated at construction from the same, immutable, config); the check
  // is defensive and sits past the size gate, so small reads never pay it.
  if (!_mapped_file || !_readahead_cache) {
    return;
  }
  // Re-advise filter: at most one hint per document placement per
  // kReadaheadReadviseSeconds (see _readahead_cache).  A warm re-read must
  // not pay for a range walk it cannot benefit from, but a placement that
  // has since been evicted from the page cache must get its hint back --
  // on a cache larger than RAM that is the common case, not the exception.
  const uint64_t disc = readahead_discriminator(doc_offset, region.size());
  const uint32_t tick = readahead_tick();
  auto& slot = (*_readahead_cache)[readahead_cache_index(doc_offset)];
  const uint64_t stored = slot.load(std::memory_order_relaxed);
  if ((stored >> kReadaheadTickBits) == disc) {
    // Modular difference: correct across the tick wrap, and ticks only ever
    // move forward, so a stale slot reads as "old" and re-advises.
    const uint32_t stored_tick =
        static_cast<uint32_t>(stored) & kReadaheadTickMask;
    const uint32_t age = (tick - stored_tick) & kReadaheadTickMask;
    if (age < kReadaheadReadviseSeconds) {
      return;
    }
  }
  slot.store((disc << kReadaheadTickBits) | tick, std::memory_order_relaxed);
  // Best-effort hint over exactly this document's byte range.  WHICH call
  // is a platform decision, because the two families behave very
  // differently (measured; see doc/architecture.md):
  //
  //   Linux/Windows — advise the ADDRESS range of the mapping.
  //     MADV_WILLNEED is honoured on a file mapping even though the mapping
  //     carries MADV_RANDOM: the kernel queues a few large asynchronous
  //     reads and returns, so the CRC pass below walks already-in-flight or
  //     resident pages instead of taking one serial major fault per 4 KB
  //     page.  Windows uses PrefetchVirtualMemory, same shape.
  //
  //   Darwin — advise the FILE range through the descriptor.
  //     Darwin's madvise(MADV_WILLNEED) is NOT the asynchronous queue-and-
  //     return of Linux: it walks and populates the range under the shared
  //     VM object's lock, so it both costs far more per call and serialises
  //     across every process mapping the same volume.  Probed on an M5 over
  //     a 2 MiB range of a MAP_SHARED read-write mapping: 50 us with one
  //     process, 305 us with four concurrent ones, against 5 us / 10 us for
  //     fcntl(F_RDADVISE) doing the same job.  F_RDADVISE is the native
  //     asynchronous readahead and is what advise_readahead() issues, so
  //     Darwin takes that path and never the madvise one.
  //
  // supports_advise_readahead() is a static property of the build, not an
  // error code: a runtime failure of F_RDADVISE must NOT reroute Darwin
  // onto the madvise path, which is the expensive one there.  Errors from
  // either call are discarded — a failed hint only costs the old
  // behaviour.
  if (_mapped_file->supports_advise_readahead()) {
    (void)_mapped_file->advise_readahead(doc_offset, region.size());
  } else {
    (void)_mapped_file->advise_willneed(region);
  }
  _readahead_hints.fetch_add(1, std::memory_order_relaxed);
}

namespace {

// Per-thread sequential-read detector for Volume::advise_cold_read().  One
// entry per (volume, stripe), direct-mapped: a stripe's index within its
// volume plus a per-volume salt picks the slot, so the stripes of one volume
// never collide with each other while there are at most kSeqReadSlots of
// them.  Only ever compared, never dereferenced: a stale entry (a destroyed
// volume whose address was reused, a collision between two volumes) reads as
// "not sequential" or at worst costs one extra hint.  thread_local, so the
// detector adds no shared cache line to the read path (invariant 6), and it
// is only touched on a CRC-pending read.
struct SeqReadSlot {
  const void* volume = nullptr;
  uint64_t stripe_offset = 0;  // which stripe of `volume`
  uint64_t next = 0;           // 8-aligned end of the last cold read
  uint64_t ahead = 0;          // end of what this run has already advised
  bool resident = false;       // the run's last window was all resident
  uint64_t cursor = 0;         // the stripe's write cursor at the last read
};
constexpr size_t kSeqReadSlots = 64;
// A read continues a run when it starts at most this far past the previous
// read's end: documents this reader never asks for (another sequence's
// blocks appended in between) do not break the run.
constexpr uint64_t kSeqReadMaxGap = uint64_t{64} * 1024;
// Once a run's window was found fully resident, later windows of the run
// check only their first this-many bytes (see advise_cold_read).
constexpr size_t kResidentProbeBytes = size_t{64} * 1024;
// A document ending at most this far behind its stripe's write cursor was
// written by the stripe's last few MiB of puts and is treated as resident:
// a non-sequential CRC-pending read of it gets no per-document hint.  Why
// 4 MiB per stripe: pwrite() leaves the pages in the page cache, and across
// a volume the window is stripes x 4 MiB (64 MiB for 16 stripes), a sliver
// of any machine's page cache, so those pages are evicted only under real
// memory pressure; and it covers a write-then-read on the next request
// unless the stripe took more than 4 MiB of other puts in between (a few
// hundred small HTTP objects).  Wider would start to include pages that
// may have been reclaimed; the cost of being wrong is a document faulting
// in page by page, as before this change.
constexpr uint64_t kRecentWriteBytes = uint64_t{4} * 1024 * 1024;
thread_local std::array<SeqReadSlot, kSeqReadSlots> t_seq_read{};

}  // namespace

void Volume::advise_cold_read(const Stripe* stripe, uint64_t cursor_rel,
                              uint64_t doc_offset,
                              std::span<std::byte> doc) noexcept {
  // Below cold_readahead_min_bytes (and with it 0) nothing changes: one- to
  // three-page HTTP objects keep the open-time MADV_RANDOM behaviour, with
  // no hint and no detector, exactly as before.
  const size_t small_min = _config.cold_readahead_min_bytes;
  const size_t len = doc.size();
  if (small_min == 0 || len < small_min || stripe == nullptr || !_mapped_file) {
    return;
  }
  const size_t window = _config.sequential_readahead_bytes;
  const uint64_t doc_end = doc_offset + len;
  // The large-document hint (maybe_advise_readahead) already covered the
  // document itself; this one then only adds the window past it.
  const size_t large_min = _config.readahead_min_bytes;
  const bool doc_advised = large_min != 0 && len >= large_min;
  const bool doc_wanted = !doc_advised;

  // [lo, hi): the file range to advise.  Empty unless the document wants
  // its own hint, or the detector extends it.
  uint64_t lo = doc_advised ? doc_end : doc_offset;
  uint64_t hi = doc_wanted ? doc_end : lo;
  bool extended = false;
  bool sequential = false;
  bool recent_skip = false;  // a hint skipped as recently written
  SeqReadSlot* run = nullptr;
  const uint64_t cursor = stripe->offset + cursor_rel;

  if (window != 0) {
    const size_t ordinal = stripe->index;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto salt =
        static_cast<size_t>(reinterpret_cast<uintptr_t>(this) >> 6);
    SeqReadSlot& slot = t_seq_read[(ordinal + salt) % kSeqReadSlots];
    sequential = slot.volume == this && slot.stripe_offset == stripe->offset &&
                 doc_offset >= slot.next &&
                 doc_offset - slot.next <= kSeqReadMaxGap;
    uint64_t ahead = sequential ? slot.ahead : 0;
    if (sequential && ahead < doc_end + window / 2) {
      // Re-issue once less than half a window is left ahead of this read,
      // so the next documents are in flight before they are asked for.
      // Never past the stripe (the next stripe is another log), and, for a
      // document behind the write cursor, never past the cursor: the run
      // continues in the current pass, and beyond the cursor is either
      // space not yet written or the previous pass in another order.  A
      // hint there still pays page setup for pages no read wants --
      // measured before this clamp, the ends of the 16 runs cost resident
      // CRC-pending 64 KiB reads about 20 %.
      uint64_t run_end = stripe->offset + stripe->size;
      if (doc_offset < cursor) {
        run_end = std::min(run_end, cursor);
      }
      const uint64_t want = std::min<uint64_t>(doc_end + window, run_end);
      lo = std::max(lo, ahead);
      // Caught up with a writer: the cursor moved since this run's last
      // read and what is left to advise lies within kRecentWriteBytes behind
      // it, i.e. the run is reading documents as fast as they are appended
      // (a write-then-read loop).  Those were written by the stripe's last
      // few MiB of puts and are resident, so the window stops there instead
      // of re-issuing a tiny hint up to the moving cursor on every read.  A
      // run over data that is no longer being appended to -- every cold
      // read-back, where the cursor stands still -- is not affected.
      const bool chasing_writer = doc_offset < cursor &&
                                  cursor != slot.cursor &&
                                  cursor - lo <= kRecentWriteBytes;
      if (chasing_writer) {
        lo = hi;
        recent_skip = true;
      } else if (want > lo) {
        hi = std::max(hi, want);
        extended = hi > doc_end;
      }
    } else if (sequential) {
      // Still well inside the window: an earlier hint of the run covered
      // this document.
      lo = hi;
    }
    slot.volume = this;
    slot.stripe_offset = stripe->offset;
    slot.cursor = cursor;
    slot.next = (doc_end + 7U) & ~uint64_t{7};
    slot.ahead = std::max({ahead, hi, doc_end});
    if (!sequential) {
      slot.resident = false;
    }
    run = &slot;
  }

  // Recently written, so almost certainly resident: a read that does not
  // continue a sequential run skips its per-document hint when the document
  // ends at most kRecentWriteBytes behind the stripe's write cursor.  That
  // is the common first read after a write -- PageSpeed writes an optimized
  // alternate and serves it on the next request -- which otherwise pays
  // for a hint it cannot use (one madvise(), ~2 us on the Linux benchmark
  // machine, for a resident 64 KiB document).  No syscall: the cursor comes
  // from the read's stripe snapshot.  A sequential run is handled above (it
  // stops only when it is chasing a writer, so a cold read-back of recent
  // data keeps its window), and a document of the previous pass, ahead of
  // the cursor, is never "recent".
  if (!sequential && doc_offset < cursor &&
      cursor - doc_end <= kRecentWriteBytes) {
    recent_skip = true;
    lo = hi;
  }
  if (recent_skip) {
    _recent_write_hint_skips.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  hi = std::min<uint64_t>(hi, _mapped_file->file_size());
  if (hi <= lo) {
    return;
  }
  // Same platform split as maybe_advise_readahead: Darwin advises the FILE
  // range (F_RDADVISE, ~0.3 us on a resident range on an M5), Linux and
  // Windows the mapping.
  const auto length = static_cast<size_t>(hi - lo);
  if (_mapped_file->supports_advise_readahead()) {
    (void)_mapped_file->advise_readahead(lo, length);
  } else if (const std::byte* base = _mapped_file->persistent_base()) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    const std::span<std::byte> range(const_cast<std::byte*>(base) + lo, length);
    // No residency check before a hint: on pages this process has not
    // mapped yet -- which is what a CRC-pending read touches -- mincore() is
    // dearer than the madvise() it would save (16 pages: 1.6 against
    // 1.0 us, measured), and a cold range needs the hint anyway.  The
    // exception is a window of a resident run (documents read back soon
    // after they were written, or after a restart with a warm page cache),
    // where every window would be advised for nothing: once a full check
    // found one window of the run all resident, the next windows check
    // their first 64 KiB only and are skipped while that stays resident.  A
    // window resident at its head but not beyond then goes unadvised, and
    // its missing pages fault in one at a time until the run's next window;
    // the run drops back to full checks as soon as a head check misses.
    if (extended && run != nullptr) {
      if (run->resident) {
        if (_mapped_file->range_resident(
                range.first(std::min(length, kResidentProbeBytes)))) {
          _sequential_readahead_hints.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        run->resident = false;
      } else if (_mapped_file->range_resident(range)) {
        run->resident = true;
        _sequential_readahead_hints.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    }
    (void)_mapped_file->advise_willneed_unchecked(range);
  } else {
    // No whole-file mapping: only the document's own range is addressable.
    const uint64_t doc_hi = std::min(hi, doc_end);
    if (lo < doc_offset || doc_hi <= lo) {
      return;
    }
    (void)_mapped_file->advise_willneed_unchecked(
        doc.subspan(static_cast<size_t>(lo - doc_offset),
                    static_cast<size_t>(doc_hi - lo)));
  }
  if (extended) {
    _sequential_readahead_hints.fetch_add(1, std::memory_order_relaxed);
  } else {
    _cold_readahead_hints.fetch_add(1, std::memory_order_relaxed);
  }
}

void Volume::advise_range(uint64_t file_offset,
                          std::span<std::byte> region) noexcept {
  if (!_mapped_file || region.empty()) {
    return;
  }
  if (_mapped_file->supports_advise_readahead()) {
    (void)_mapped_file->advise_readahead(file_offset, region.size());
  } else {
    (void)_mapped_file->advise_willneed(region);
  }
}

uint32_t Volume::readahead_tick() noexcept {
  // Seconds off the steady clock.  Only modular differences are ever
  // compared, so the arbitrary epoch and the ~194-day truncation wrap are
  // both harmless -- see the slot layout in volume.hpp.
  auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                  std::chrono::steady_clock::now().time_since_epoch())
                  .count();
  return static_cast<uint32_t>(secs) & kReadaheadTickMask;
}

Stripe* Volume::select_stripe(const CacheKey& key) {
  if (_stripes.empty()) {
    return nullptr;
  }
  uint32_t idx = key.segment_hash() % _stripes.size();
  return _stripes[idx].get();
}

Task<std::expected<ReadHandle, CacheError>> Volume::open_read(
    const CacheKey& key) {
  auto result = read_sync(key);
  co_return result;
}

Task<std::expected<WriteHandle, CacheError>> Volume::open_write(
    const CacheKey& key, uint64_t content_length) {
  auto result = write_sync(key, content_length);
  co_return result;
}

Task<std::expected<void, CacheError>> Volume::remove(const CacheKey& key) {
  auto result = remove_sync(key);
  co_return result;
}

Task<std::expected<bool, CacheError>> Volume::exists(const CacheKey& key) {
  auto result = exists_sync(key);
  co_return result;
}

std::expected<ReadHandle, CacheError> Volume::read_sync(const CacheKey& key) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Retry loop for torn/raced read handling.  Retries were historically
  // multi-process-only (only remote writers could race a read); readers now
  // take no stripe lock in ANY mode, so a local writer's wrap can race a
  // read the same way a remote one always could — checksum validation and
  // the wrap-epoch revalidation catch it and land here for another
  // attempt.
  uint32_t max_attempts = _mp_config.max_read_retries + 1;
  uint32_t publish_race_retries = 0;

  bool saw_checksum_failure = false;

  for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
    if (attempt > 0) {
      std::this_thread::yield();  // Brief pause before retry
    }

    // Track whether to record a hit after the probe section (record_hit()
    // can trigger a synchronous HitTracker flush → update_hit_count_sync →
    // exclusive stripe->mutex; deferring keeps that heavyweight path out of
    // the hot probe window).
    bool should_record_hit = false;

    // Lock-free read: readers take NO stripe lock.  A shared_mutex reader
    // count is an atomic RMW on one shared cache line, which bounces across
    // cores and serializes concurrent readers (measured: read throughput
    // DROPS below single-threaded past ~4 threads).  Safety comes from the
    // same protocol that has always covered non-owned stripes in
    // multi-process mode, where remote writers commit with no common lock
    // at all:
    //   - the directory's own synchronization for probe consistency,
    //   - commit-path publish ordering (document bytes are fully written
    //     and synced BEFORE the directory entry is inserted),
    //   - CRC validation for torn reads, and
    //   - the stamp-then-revalidate wrap protocol (epoch capture +
    //     lease stamp + wrap-intent recheck) for the eviction-overwrite
    //     race,
    // with the outer retry loop as the recovery path.

    // Check RAM cache first (non-alternate reads use Original).
    if (_ram_cache) {
      // RAM-coherence gate (d).  read_sync serves (key, Original) from RAM
      // without consulting the directory at all and never repopulates it (the
      // only put_if in this file is on the alternate path), so it is the path
      // on which a peer's re-record or purge would otherwise be served
      // indefinitely.  When coherence is active, revalidate the entry's
      // stamp against the shared bucket version and drop it on a mismatch.
      //
      // OPERATIONAL CONSEQUENCE, by design: a read_sync-dominant workload
      // progressively DRAINS its RAM tier under this toggle — it rejects and
      // removes stale entries but never refills them; refill depends on
      // read_alternate_sync traffic.
      const bool validate = ram_coherence_active(stripe);
      uint32_t stamp = 0;
      auto ram_data = _ram_cache->get(key, AlternateId::Original,
                                      validate ? &stamp : nullptr);
      if (ram_data && validate && stamp != stripe->bucket_version(key)) {
        // Stale: the bucket moved since this entry was admitted.  Removing it
        // (rather than merely skipping it) is what keeps this path from
        // re-validating and re-rejecting the same entry on every subsequent
        // read; nothing here ever re-populates it.
        _ram_cache->remove(key, AlternateId::Original);
        _ram_coherence_rejections.fetch_add(1, std::memory_order_relaxed);
        ram_data.reset();
      }
      if (ram_data) {
        auto impl = std::make_shared<VolumeReadHandleImpl>();
        impl->ram_buffer = std::move(*ram_data);
        DocumentReader ram_reader(impl->ram_buffer);
        if (ram_reader.is_servable()) {
          bump_reads();
          should_record_hit = true;

          impl->is_ram_hit = true;
          impl->doc = ram_reader.document();
          impl->header_data = ram_reader.header();
          impl->content_data = ram_reader.content();

          if (_hit_tracker && should_record_hit && stripe->owned) {
            _hit_tracker->record_hit(key);
          }
          return ReadHandle(impl);
        }
      }
    }

    // Try each candidate until we find the right one (allocation-free
    // iteration)
    std::expected<ReadHandle, CacheError> result =
        make_unexpected(CacheError::NotFound);
    bool found = false;
    bool checksum_failed = false;  // Track if we had a checksum failure
    bool epoch_changed = false;    // wrap raced the read

    // Snapshot the stripe at probe start: every candidate is admitted
    // against it, and a borrow revalidates against its epoch
    // (stamp-then-revalidate; disk borrows only).
    const StripeSnapshot snap = snapshot(stripe);
    ProbeRejects rejects;

    const bool probe_complete = stripe->probe_each(
        key, snap,
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          if (found) {
            return false;  // Already found, stop iteration
          }

          uint64_t doc_offset = stripe->offset + dir_entry.offset();

          size_t map_size =
              map_length_within(*stripe, doc_offset, dir_entry.approx_size());
          auto mapped = _mapped_file->map_region(doc_offset, map_size,
                                                 MappedFile::MapMode::ReadOnly);
          if (!mapped) {
            return true;  // Continue to next candidate
          }

          DocumentReader reader(kSharedMapping, *mapped);
          if (!reader.is_valid()) {
            _mapped_file->unmap_region(*mapped);
            return true;  // Continue to next candidate
          }

          // If the directory's approx_size underestimates the actual document
          // length, remap with the correct size.  This can happen because
          // DirEntry encodes sizes in a compact format that caps at ~256KB.
          if (reader.document().len > map_size) {
            // Bounds check: reject documents claiming to be larger than the
            // stripe
            if (reader.document().len > stripe->size) {
              _mapped_file->unmap_region(*mapped);
              return true;  // Skip corrupted entry
            }
            _mapped_file->unmap_region(*mapped);
            map_size = reader.document().len;
            mapped = _mapped_file->map_region(doc_offset, map_size,
                                              MappedFile::MapMode::ReadOnly);
            if (!mapped) {
              return true;
            }
            reader = DocumentReader(kSharedMapping, *mapped);
            if (!reader.is_valid()) {
              _mapped_file->unmap_region(*mapped);
              return true;
            }
          }

          // Verify the key matches, and that the fixed header's length and
          // type fields agree with each other: they sit outside the CRC, so
          // a document whose fields disagree is corrupt whatever the
          // checksum pass below would say about its payload.
          CacheKey stored_key = reader.first_key();
          if (stored_key != key || !reader.is_servable() ||
              !entry_binds(dir_entry, reader.document())) {
            _mapped_file->unmap_region(*mapped);
            return true;  // Continue to next candidate
          }

          // Pass stamp + exposure against the snapshot (admission legs 2 and 4;
          // design section 4.4).  In flush mode this never rejects.
          const std::optional<BorrowEpoch> admitted = admit_document(
              stripe, snap, cls, dir_entry.offset(), reader.document());
          if (!admitted) {
            _mapped_file->unmap_region(*mapped);
            return true;  // Continue to next candidate
          }

          // Large-document readahead.  The key matched, so this IS the document
          // the caller asked for and its exact byte range is known — but
          // nothing has touched its content yet (is_valid()/first_key() read
          // header fields only).  Issue the hint HERE, before the CRC pass
          // below makes the first content touch, so a cold 2 MiB document
          // costs a few large asynchronous reads instead of ~512 serial page
          // faults.  Pure address-range hint: no lock, no shared state, no
          // dereference — it is outside the borrow/lease window by design and
          // does not participate in the reader protocols (see
          // maybe_advise_readahead).  Advise exactly the document, never the
          // slack a coarse approx_size mapping may carry past its end.
          const std::span<std::byte> doc_span = mapped->first(
              std::min<size_t>(mapped->size(), reader.document().len));
          maybe_advise_readahead(doc_offset, doc_span);

          // Verify checksum to detect corruption or torn reads.  Skip it only
          // if this exact incarnation -- the token of the header just read
          // and key-verified above -- already passed in this process (see
          // _checksum_cache).  NOT the overwrite guard: the wrap-epoch
          // revalidation below is.
          // A stored checksum of 0 is not a "no checksum" marker: every
          // writer stores the computed CRC-32C, so a zero is either that
          // genuine value (which verifies) or damage (which must not).
          // A cached verdict is still re-checked on about one in
          // kChecksumRevalidateInterval warm reads (see _checksum_cache).
          uint64_t token = 0;
          bool cached = false;
          bool crc_pending = false;
          if (_config.verify_checksum_on_read) {
            token = checksum_token(doc_offset, reader.document());
            cached = is_checksum_validated(doc_offset, token);
            crc_pending = !cached || checksum_revalidation_due();
          }
          if (crc_pending) {
            // Cold-read and sequential readahead: only on the read that
            // makes the first content touch (see advise_cold_read).  A
            // validated warm re-read, re-checked or not, never advises.
            if (!cached) {
              advise_cold_read(stripe, snap.cursor_rel, doc_offset, doc_span);
            }
#ifdef CYCLONE_TEST_SEAMS
            reader_seam(ReaderSeam::kCrcVerify);
#endif
            if (!reader.document().verify_checksum(reader.payload())) {
              forget_checksum_validated(doc_offset, token);
              _mapped_file->unmap_region(*mapped);
              checksum_failed = true;
              return true;  // Continue to next candidate
            }
            mark_checksum_validated(doc_offset, token);
          }

          // Lease protocol + register the borrow (count+1) and stamp the
          // read lease (seq_cst CAS-max now + T, with the write-avoidance
          // guard) BEFORE the borrow escapes, then revalidate: wrap-intent
          // flag clear AND wrap epoch (captured at probe start) unchanged
          // (Dekker closure — see allocate_write_slot).  A failure means a
          // wrap raced (or is racing) this read between probe and stamp — the
          // bytes may be (about to be) overwritten: release, discard and
          // retry/miss.  This revalidation is deliberately independent of the
          // checksum-validation cache above (a cached CRC verdict must never
          // short-circuit it).  The borrow counts against the chunk of the
          // document it aliases, and revalidates against that document's own
          // exposure threshold.
          const BorrowEpoch epoch_start = *admitted;
#ifdef CYCLONE_TEST_SEAMS
          reader_seam(ReaderSeam::kBeforeBorrow);
#endif
          BorrowToken borrow =
              acquire_borrow(stripe, stripe->chunk_of(dir_entry.offset()));
          stamp_read_lease(stripe);
#ifdef CYCLONE_TEST_SEAMS
          reader_seam(ReaderSeam::kAfterBorrow);
#endif
          // Read-side acquire fence (see renew_read_lease), as in
          // read_alternate_sync: the header (and, unless the checksum
          // verdict was cached, the payload) was read above from the live
          // mmap with plain loads.  Do NOT rely on the RMWs
          // just above to order them -- the stamp can degrade to a pure
          // load via the write-avoidance skip guard, and with leases
          // disabled both degrade to nothing.  Pin all preceding reads
          // ahead of the epoch verdict below.
          std::atomic_thread_fence(std::memory_order_acquire);
          if (!borrow_still_valid(stripe, epoch_start, borrow)) {
            release_borrow(stripe, borrow);
            _mapped_file->unmap_region(*mapped);
            epoch_changed = true;
            return false;  // Stop iteration; retry the whole attempt
          }

          // Found the right entry
          if (cls == AdmitClass::kRetained) {
            _retained_hits.fetch_add(1, std::memory_order_relaxed);
          }
          bump_reads();
          should_record_hit = true;

          auto impl = std::make_shared<VolumeReadHandleImpl>();
          // pin Volume + MappedFile through this thread's shard
          // anchor — one refcount RMW on a thread-affine control block — with
          // a per-read mapping pin and Volume weak_ptr as the anchor-less
          // fallback.
          impl->anchor = read_anchor();
          if (!impl->anchor) {
            impl->mapped_file = _mapped_file;
            impl->volume_weak = weak_from_this();  // pin for lease renew
            impl->stripe_generation = stripe_generation();
          }
          impl->mapping = *mapped;
          impl->doc = reader.document();
          impl->header_data = reader.header();
          impl->content_data = reader.content();
          impl->stripe = stripe;
          impl->epoch_start = epoch_start;  // checked-renew snapshot
          impl->borrow = borrow;            // released on handle destruction

          result = ReadHandle(impl);
          found = true;
          return false;  // Stop iteration
        },
        &rejects);

    // Only the stripe's owner can land a hit-count delta (a non-owner's
    // flush is refused with NotOwned), so a non-owner records none.
    if (_hit_tracker && should_record_hit && stripe->owned) {
      _hit_tracker->record_hit(key);
    }

    // A writer held the key's bucket for the whole seqlock wait budget: the
    // probe never saw the bucket consistent, so "nothing found" means
    // "unknown", not a miss (issue #21).  The budget was already spent
    // waiting; report Busy rather than retry.
    if (!found && !probe_complete) {
      return directory_busy();
    }

    // Publish-after-snapshot: the key's entry moved under the probe (see
    // probe_raced_publish).  Not a miss -- try again with a fresh snapshot.
    if (!found && probe_raced_publish(stripe, rejects)) {
      extend_for_publish_race(max_attempts, publish_race_retries);
      continue;
    }

    // If we found a valid entry, or neither a checksum failure nor an
    // epoch change occurred, return
    if (found || (!checksum_failed && !epoch_changed)) {
      return result;
    }
    if (checksum_failed) {
      saw_checksum_failure = true;
    }
    // Otherwise, checksum failed or a wrap raced the read (wrap epoch
    // revalidation) — retry if we have attempts left
  }

  // All retries exhausted.  Checksum failures indicate corruption; pure
  // epoch churn means the entry kept being evicted mid-read — a miss.
  return make_unexpected(saw_checksum_failure ? CacheError::Corrupted
                                              : CacheError::NotFound);
}

std::expected<WriteHandle, CacheError> Volume::write_sync(
    const CacheKey& key, uint64_t content_length) {
  // The generation BEFORE the stripe: if a close() runs in between, the
  // handle carries the older generation and its commit is refused, never
  // the other way round (a stripe of the old generation paired with the
  // new value).  Under a Cache the gate already rules that out; a bare
  // Volume relies on this order.
  const uint64_t generation = stripe_generation();
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  // Per-object bound: a declared length already over the configured limit
  // fails here, before a handle (and its buffer) exists.  0 = unbounded.
  if (_config.max_object_size > 0 && content_length > _config.max_object_size) {
    return make_unexpected(CacheError::ObjectTooLarge);
  }

  auto impl = std::make_shared<VolumeWriteHandleImpl>();
  impl->volume_raw = this;
  impl->volume_weak = weak_from_this();
  // Empty weak_ptr => no shared owner (constructed directly, not via
  // Cache::add_volume): nothing can free it behind our back, so the raw
  // pointer stands.
  impl->guarded = (impl->volume_weak.use_count() > 0);
  impl->stripe = stripe;
  impl->generation = generation;
  impl->key = key;
  impl->expected_length = content_length;

  return WriteHandle(impl);
}

std::expected<void, CacheError> Volume::remove_sync(const CacheKey& key) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  if (!_mapped_file) {
    return make_unexpected(CacheError::NotInitialized);
  }

  std::unique_lock lock(stripe->mutex);

  // Phase 1: Collect all candidate directory entries matching the 12-bit tag.
  // The two-phase collect-then-remove discipline is still required now that
  // the directory is a per-bucket seqlock: calling remove_entry_at from
  // inside a probe_each callback would bump the same bucket's version
  // mid-scan, so the scan's own validation could never succeed (futile
  // retries, then a silent inconsistent return) — not a deadlock anymore,
  // but still wrong.  Since we hold stripe->mutex exclusively, no
  // concurrent modifications can happen between phases.
  struct Candidate {
    uint64_t dir_offset;  // DirEntry::offset() (relative to stripe start)
    uint64_t approx_size;
    AdmitClass cls;
    DirEntry entry;  // for the fill-serial binding (entry_binds)
  };
  std::array<Candidate, Directory::kEntriesPerBucket> candidates;
  size_t num_candidates = 0;

  const StripeSnapshot snap = snapshot(stripe);
  // A partial candidate list would report NotFound, or remove one same-key
  // entry and leave another behind: never act on one (writer_probe).
  if (!writer_probe(
          stripe, key, snap, [&] { num_candidates = 0; },
          [&](const DirEntry& dir_entry, AdmitClass cls) {
            if (num_candidates < candidates.size()) {
              candidates[num_candidates++] = {
                  dir_entry.offset(), dir_entry.approx_size(), cls, dir_entry};
            }
            return true;  // Continue — collect all matching entries
          })) {
    return make_unexpected(CacheError::Busy);
  }

  // Phase 2: For each candidate, read the document to verify the full SHA-256
  // key (not just the 12-bit tag); then remove every verified entry at once.
  std::array<uint64_t, Directory::kEntriesPerBucket> verified_offsets{};
  std::array<bool, Directory::kEntriesPerBucket> verified_live{};
  size_t num_verified = 0;
  for (size_t ci = 0; ci < num_candidates; ++ci) {
    const auto& candidate = candidates[ci];

    uint64_t doc_offset = stripe->offset + candidate.dir_offset;

    size_t map_size =
        map_length_within(*stripe, doc_offset, candidate.approx_size);
    auto mapped = _mapped_file->map_region(doc_offset, map_size,
                                           MappedFile::MapMode::ReadOnly);
    if (!mapped) {
      continue;
    }

    DocumentReader reader(kSharedMapping, *mapped);
    if (!reader.is_valid()) {
      _mapped_file->unmap_region(*mapped);
      continue;
    }

    // If approx_size underestimates the actual document length, remap with
    // the correct size (same pattern as read_sync).  This can happen because
    // DirEntry encodes sizes in a compact format that caps at ~256KB.
    if (reader.document().len > map_size) {
      if (reader.document().len > stripe->size) {
        _mapped_file->unmap_region(*mapped);
        continue;  // Skip corrupted entry
      }
      _mapped_file->unmap_region(*mapped);
      map_size = reader.document().len;
      mapped = _mapped_file->map_region(doc_offset, map_size,
                                        MappedFile::MapMode::ReadOnly);
      if (!mapped) {
        continue;
      }
      reader = DocumentReader(kSharedMapping, *mapped);
      if (!reader.is_valid()) {
        _mapped_file->unmap_region(*mapped);
        continue;
      }
    }

    CacheKey stored_key = reader.first_key();
    // Live only if the entry binds the document (entry_binds), as for every
    // read: an entry over another fill's bytes resolves nothing, so the key
    // it alone names removes as NotFound -- the entry still goes.
    const bool stamp_ok =
        stamp_admits(stripe, snap, candidate.cls, reader.document()) &&
        entry_binds(candidate.entry, reader.document());
    _mapped_file->unmap_region(*mapped);

    if (stored_key != key) {
      continue;  // Tag collision — not our entry
    }

    // Full key match.  EVERY same-key entry goes (B2d), retained ones
    // included, and stale survivors of the key with it.  Only a live one
    // makes the key "found".
    verified_offsets[num_verified] = candidate.dir_offset;
    verified_live[num_verified] = stamp_ok;
    ++num_verified;
  }

  // Remove them in ONE bucket bracket (all four slots share the bucket), by
  // precise offset match; each clear decrements the entry count, so count()
  // stays exact.  All-or-nothing matters since the bucket wait is capped
  // (issue #27): removing them one bracket at a time, a wait that gave up
  // after the current version's entry went could leave a retained or stale
  // entry of the key behind -- and reads would then serve that OLDER
  // version while the remove reported Busy.  Now a Busy remove changed
  // nothing, and the key still reads as it did.
  bool remove_busy = false;
  const uint32_t removed_mask = stripe->remove_entries_at(
      key, std::span<const uint64_t>(verified_offsets.data(), num_verified),
      &remove_busy);
  if (remove_busy) {
    return make_unexpected(CacheError::Busy);
  }
  bool removed_live = false;
  for (size_t i = 0; i < num_verified; ++i) {
    if ((removed_mask & (1U << i)) != 0 && verified_live[i]) {
      removed_live = true;
    }
  }

  if (removed_live) {
    {
      // ---- Invalidate the RAM copies this remove orphans (post-removal) --
      //
      // ORDERING (load-bearing).  Both steps run AFTER the directory entry
      // is gone, in this order: bump the stripe's remove generation, then
      // drop the RAM entries.  The mirror-image placement this function used
      // to have — bumping the generation at the TOP, evicting here — left a
      // permanent resurrection hole: a lock-free reader that sampled
      // the generation between that bump and the removal above still probed
      // the LIVE directory entry and copied the document into RAM, its
      // re-check saw no second bump, and our eviction below had already run —
      // so nothing ever withdrew the put.  read_sync serves a RAM hit for
      // (key, Original) without consulting the directory, so the removed
      // document kept being served indefinitely.
      //
      // Placed here, the reader's own resurrection guard closes both sides
      // (see read_alternate_sync, which samples the generation before its
      // probe and re-checks it in its conditional RAM-cache put):
      //
      //   * a reader that sampled BEFORE our bump either lands its put before
      //     our remove_all — we evict it — or after it, and then its put's
      //     predicate sees the bump and the put is dropped at insert time;
      //   * a reader that sampled AFTER our bump synchronizes-with that
      //     bump, and therefore with the removal sequenced before it, so its
      //     probe can no longer see the entry and it never puts the removed
      //     document.
      //
      // So no copy of the removed document SURVIVES in RAM: every raced put
      // is either evicted by us or rejected by its own author (a bump that
      // lands inside the put's own critical section is withdrawn by the
      // reader's post-put re-check, or by our eviction).  This is the same
      // post-publish ordering the commit paths adopted with the ordering fix;
      // the full argument lives in commit_alternate_write.  Sited after every
      // early return, so a remove that found nothing never bumps or evicts.
      if (_ram_cache) {
        stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
        _ram_cache->remove_all(key);
      }
      return {};
    }
  }

  return make_unexpected(CacheError::NotFound);
}

std::expected<bool, CacheError> Volume::exists_sync(const CacheKey& key) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Lock-free read — pure directory probe (no borrow escapes), covered by
  // the directory's own synchronization; see the note in read_sync().  A
  // publish that raced the snapshot is retried like the other readers do
  // (see probe_raced_publish and extend_for_publish_race).
  uint32_t max_attempts = _mp_config.max_read_retries + 1;
  uint32_t publish_race_retries = 0;
  for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
    bool found = false;
    ProbeRejects rejects;
    const bool probe_complete = stripe->probe_each(
        key, snapshot(stripe),
        [&](const DirEntry&, AdmitClass) {
          found = true;
          return false;  // Stop iteration
        },
        &rejects);
    if (!found && !probe_complete) {
      return directory_busy();  // Bucket held past the budget (see read_sync)
    }
    if (found || !probe_raced_publish(stripe, rejects)) {
      return found;
    }
    extend_for_publish_race(max_attempts, publish_race_retries);
  }
  return false;
}

namespace {

// Monotonic timestamp for wrap-cadence telemetry. Never returns 0 so that
// 0 can serve as the "never wrapped" sentinel.
uint64_t steady_now_ns() noexcept {
#ifdef CYCLONE_TEST_SEAMS
  // Test-seam builds only: a test may own the clock (see
  // Volume::s_steady_clock_ns_for_test).  The release library has no load
  // and no branch here.
  if (const uint64_t test_now_ns =
          Volume::s_steady_clock_ns_for_test.load(std::memory_order_acquire);
      test_now_ns != 0) {
    return test_now_ns;
  }
#endif
  auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
  return now_ns > 0 ? static_cast<uint64_t>(now_ns) : 1;
}

}  // namespace

void Volume::record_wrap(Stripe* stripe) noexcept {
  uint64_t now_ns = steady_now_ns();

  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    // Cross-process visibility: count the wrap in the shared per-stripe
    // directory header (we are under the stripe's write_lock here, which
    // serializes the update with other writer processes).
    stripe->mmap_directory->record_shared_wrap(now_ns);
  } else {
    _wrap_count.fetch_add(1, std::memory_order_relaxed);
  }
  // TELEMETRY ONLY.  The reader epoch is the exposure generation G (see
  // StripeSnapshot); the wrap counts above are statistics.

  // Process-local interval tracking: covers only wraps performed by this
  // process, volume-wide across stripes (see VolumeStats for semantics).
  uint64_t prev_ns =
      _last_wrap_time_ns.exchange(now_ns, std::memory_order_acq_rel);
  if (prev_ns == 0 || now_ns <= prev_ns) {
    // First wrap ever, or a concurrent wrap on another stripe published a
    // later timestamp first — no meaningful interval to record.
    return;
  }

  uint64_t interval = now_ns - prev_ns;
  _last_wrap_interval_ns.store(interval, std::memory_order_relaxed);

  uint64_t cur_min = _min_wrap_interval_ns.load(std::memory_order_relaxed);
  while ((cur_min == 0 || interval < cur_min) &&
         !_min_wrap_interval_ns.compare_exchange_weak(
             cur_min, interval, std::memory_order_relaxed)) {
  }
}

void Volume::repair_wrap_state(Stripe* stripe) {
  if (!(stripe->use_mmap_directory && stripe->mmap_directory)) {
    return;  // Process-local state dies with the process: nothing to repair.
  }
  MmapDirectory& dir = *stripe->mmap_directory;
  const uint8_t intent = dir.wrap_intent_value();
  uint64_t pass = stripe->pass_of(dir.exposure_gen());
  if (intent == MmapDirectory::kIntentWrapEven ||
      intent == MmapDirectory::kIntentWrapOdd) {
    // The dead writer had COMMITTED a wrap to pass P' (parity in the intent
    // value; review R1).  Its stores run cursor -> phase -> G, so it may
    // have died with the cursor at S (or still high) and G in the old pass.
    // Clearing the flag alone would let the next writer fill the CURRENT
    // pass from S, over documents a live borrow still reads as kOk.
    // Complete the wrap, in the writer's own order, still inside the intent
    // window (readers keep retrying until the clear below):
    //   cursor := S (release) -> phase := P' & 1 -> G := P' (seq_cst).
    // G moves at most one pass per wrap under the write lock, so the parity
    // tells whether G was already published: equal parity means P' is out.
    const uint64_t target_parity =
        intent == MmapDirectory::kIntentWrapOdd ? 1U : 0U;
    stripe->write_pos = stripe->data_offset;
    dir.set_shared_write_pos(stripe->data_offset);
    if ((pass & 1U) != target_parity) {
      ++pass;
      publish_wrap_phase(stripe, pass);
      // Retention: G := P'(N+1), frontier at chunk 0.  Flush: the frontier
      // at N, the whole previous pass exposed (as the flush wrap stores).
      const uint64_t n = stripe->chunks;
      store_exposure_gen(stripe, pass * (n + 1) + (stripe->retain ? 0 : n));
      record_wrap(stripe);
    }
  }
  // Phase FIRST, intent LAST: a writer that observes the cleared intent
  // must also observe the re-derived phase (both seq_cst, program order).
  // The pass P = G / (N + 1) is the authoritative epoch; the phase entries
  // are stamped with is only ever its low bit.  A writer that died between
  // the phase store and the G store left the two disagreeing (new inserts
  // would carry the wrong class); re-deriving closes that drift.  Readers
  // derive the phase from G themselves, so they never saw the drift.
  dir.set_current_phase((pass & 1U) != 0);
  dir.set_wrap_intent(false);
}

void Volume::repair_after_forced_release(
    Stripe* stripe, const MmapDirectory::WriteLockToken& token) {
  // Proven dead ONLY.  An escalated takeover usurps a holder we could not
  // prove dead: it may still be alive and inside its wrap window, and
  // clearing its intent would let a reader borrow bytes that holder is
  // about to publish over.  Leave the flag to that holder (or to the next
  // proven-dead recovery / wrap).
  if (token.acquired && token.forced_release && !token.escalated_takeover) {
    repair_wrap_state(stripe);
  }
}

// --- Lease-based region pinning -------------------------------------------
// --- + borrow-scoped wrap gating (the write-starvation fix) ---------------
//
// Reader protocol (mmap-borrow paths ONLY — read_sync and
// read_alternate_sync disk hits; RAM-cache hits and misses never stamp or
// count): after locating the entry, register the borrow in the stripe's
// outstanding-borrow accounting (acquire_borrow — a seq_cst CAS count+1 on
// the served document's CHUNK slot: in THIS THREAD's borrow shard for
// non-mmap stripes, in the shared retention region for mmap stripes) and
// stamp the stripe lease (seq_cst CAS-max now + T, with the write-avoidance
// guard) BEFORE the borrow escapes, then revalidate via
// borrow_still_valid(): the writer's wrap-intent flag must be clear
// (loaded FIRST) and a fresh exposure generation G must not have passed
// the document's exposure threshold.  If either check fails, a wrap or an
// advance raced (or is racing) the read between probe and stamp: release
// the borrow, discard, and retry/miss.  The revalidation is deliberately NOT
// routed through the checksum-validation cache.  The count is dropped on
// ReadHandle close/destruction (release_borrow) — closing the handle is what
// returns write capacity to the stripe.
//
// Writer protocol: inside allocate_write_slot (the single shared
// allocation helper used by BOTH wrap sites), the writer sets the shared
// wrap-intent flag (seq_cst) BEFORE the gate loads; the gate
// (lease_gate) runs BEFORE the phase / exposure-generation publish and
// defers the wrap only while BOTH hold:
//   - the stripe's outstanding-borrow count is nonzero (a live ReadHandle
//     still aliases the region), AND
//   - the read lease is live (the liveness bound: holders must renew at a
//     cadence <= 3T/4, so a crashed/leaked holder stops blocking within T;
//     an open handle whose lease lapsed is unprotected, as before).
// A count leaked past its lease (crashed holder + steady fresh reads
// re-stamping) is cleared by the anti-starvation ceiling: the forced wrap
// resets the slot (generation+1, count 0), so leaked state costs at most
// one lease_wrap_ceiling episode.  Before the borrow gate the lease alone
// gated wraps,
// so ANY stripe read more often than once per T sat write-starved at
// capacity (~one forced admission per ceiling) — a promptly-closed read
// now costs writers nothing beyond its open window.
// A deferred wrap has zero side effects — no phase toggle, no directory
// invalidation, no write_pos mutation; only counters — the intent flag is
// cleared and the fill dropped (cache writes are best-effort).  On a
// permitted wrap the intent flag stays set across the entire decision +
// publish window (toggle/reset/record_shared_wrap) and is cleared after.
// The Dekker closure proof lives at the intent-set site in
// allocate_write_slot.

void Volume::stamp_read_lease(Stripe* stripe) const {
  if (_lease_t_ns == 0 || stripe == nullptr) {
    return;  // Leases disabled.
  }
  uint64_t now = steady_now_ns();
  uint64_t new_expiry = now + _lease_t_ns;
  // Write-avoidance guard: skip the CAS when the current expiry already
  // covers now + T - slack (slack = T/4).  Protection floor is 3T/4.
  uint64_t skip_if_at_least = now + _lease_t_ns - _lease_t_ns / 4;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->stamp_lease_expiry(new_expiry, skip_if_at_least);
  } else {
    cas_max_lease(stripe->local_lease_expiry_ns, new_expiry, skip_if_at_least);
  }
}

BorrowToken Volume::acquire_borrow(Stripe* stripe, uint32_t chunk) const {
  if (_lease_t_ns == 0 || stripe == nullptr) {
    return {};  // Leases disabled: the wrap gate is off, nothing to count.
  }
  if (chunk >= MmapDirectory::kMaxChunks) {
    chunk = MmapDirectory::kMaxChunks - 1;  // defensive; chunk_of clamps
  }
  borrow_slot::Acquired acquired;
  uint8_t shard = 0;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    acquired = stripe->mmap_directory->chunk_borrow_acquire(chunk);
  } else {
    // THIS THREAD's shard: the CAS stays on a thread-local
    // cache line instead of bouncing one stripe-global slot line across
    // every reading core.  The token records the shard (and the chunk) so
    // the release lands on the same slot.
    shard = static_cast<uint8_t>(thread_shard_index(Stripe::kBorrowShards));
    acquired =
        borrow_slot::acquire(stripe->local_borrow_shards[shard].slots[chunk]);
  }
  return {acquired.generation, acquired.counted, true, shard,
          static_cast<uint8_t>(chunk)};
}

void Volume::release_borrow(Stripe* stripe, BorrowToken token,
                            const std::atomic<bool>* generation_torn,
                            uint64_t handle_generation) {
  if (!token.active || !token.counted || stripe == nullptr) {
    return;  // RAM hit, leases disabled, or saturated ride-along.
  }
  const HandleCall call(*this);
  if (!call.admitted(generation_torn, handle_generation)) {
    return;  // close() freed the stripes: leaked-count case, documented.
  }
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->chunk_borrow_release(token.chunk, token.generation);
  } else {
    borrow_slot::release(
        stripe->local_borrow_shards[token.shard].slots[token.chunk],
        token.generation);
  }
}

std::vector<std::shared_ptr<VolumeReadAnchor>> Volume::make_read_anchors() {
  // One anchor per thread shard, each with its OWN control block — that
  // separation is the point (see VolumeReadAnchor in volume.hpp).  All of
  // them pin the same Volume and the MappedFile of the CURRENT open;
  // callers must rebuild after a close()/open() cycle (Cache::start()
  // does).  Requires this Volume to be shared_ptr-owned.
  std::vector<std::shared_ptr<VolumeReadAnchor>> anchors;
  if (!_mapped_file) {
    return anchors;  // Not open: no mapping to pin.
  }
  anchors.reserve(kReadAnchorShards);
  for (size_t i = 0; i < kReadAnchorShards; ++i) {
    auto anchor = std::make_shared<VolumeReadAnchor>();
    anchor->volume = shared_from_this();
    anchor->mapped_file = _mapped_file;
    anchors.push_back(std::move(anchor));
  }
  return anchors;
}

void Volume::set_read_anchors(const std::shared_ptr<VolumeReadAnchor>* slots,
                              size_t count) {
  // Caller must exclude concurrent reads (Cache installs/detaches under
  // its exclusive gate).  thread_shard_index requires a power of two.
  if (slots == nullptr || count == 0 || (count & (count - 1)) != 0) {
    _read_anchor_slots = nullptr;
    _read_anchor_count = 0;
    return;
  }
  _read_anchor_slots = slots;
  _read_anchor_count = count;
}

void Volume::store_exposure_gen(Stripe* stripe, uint64_t gen) {
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->set_exposure_gen(gen);
  } else {
    stripe->local_exposure_gen.store(gen, std::memory_order_seq_cst);
  }
}

void Volume::set_wrap_intent(Stripe* stripe, bool active) {
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->set_wrap_intent(active);
  } else {
    stripe->local_wrap_intent.store(active ? 1 : 0, std::memory_order_seq_cst);
  }
}

bool Volume::wrap_intent_set(const Stripe* stripe) const {
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    return stripe->mmap_directory->wrap_intent();
  }
  return stripe->local_wrap_intent.load(std::memory_order_seq_cst) != 0;
}

bool Volume::borrow_still_valid(const Stripe* stripe,
                                const BorrowEpoch& epoch_start) const {
  // Order is load-bearing (see the Dekker proof in allocate_write_slot):
  // the intent flag is loaded FIRST.  If intent == 0 was read from a
  // completed wrap's or advance's clear, that clear is seq_cst-after its G
  // store, so the G load below (later in the seq_cst total order) observes
  // the new G -- which exposes this borrow's chunk if the operation crossed
  // it.  If intent == 0 predates a concurrent writer's intent-store, that
  // writer's later count load is seq_cst-after our count CAS and defers.
  if (wrap_intent_set(stripe)) {
    return false;  // A wrap/advance is in flight — discard and retry.
  }
  return stripe->exposure_gen() <= epoch_start.threshold;
}

bool Volume::borrow_still_valid(const Stripe* stripe,
                                const BorrowEpoch& epoch_start,
                                const BorrowToken& token) const {
  // The count check comes AFTER the intent and G loads.  A forced step
  // resets the slots inside its intent window, before its G store: if we
  // read intent == 0 from that step's clear, the reset is seq_cst-before it
  // and the load below sees the new generation.
  return borrow_still_valid(stripe, epoch_start) &&
         borrow_still_counted(stripe, token);
}

bool Volume::borrow_still_counted(const Stripe* stripe,
                                  const BorrowToken& token) const {
  if (!token.active) {
    return true;  // RAM hit / leases off: nothing was counted.
  }
  // One seq_cst load of the borrow's own slot.  Generations only move on a
  // forced reset (borrow_slot::force_reset) or an exclusive open, and a
  // forced reset only bumps a slot whose count is nonzero -- ours is, while
  // we are counted.  An uncounted ride-along (saturated slot) is checked
  // the same way; it was never protected by the count either.
  uint8_t current;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    current = borrow_slot::generation_of<uint32_t>(
        stripe->mmap_directory->chunk_borrow_raw(token.chunk));
  } else {
    current = borrow_slot::generation_of<uint32_t>(
        stripe->local_borrow_shards[token.shard].slots[token.chunk].load(
            std::memory_order_seq_cst));
  }
  return current == token.generation;
}

void Volume::mark_wrap_committed(Stripe* stripe, uint64_t new_pass) {
  const uint8_t value = (new_pass & 1U) != 0 ? MmapDirectory::kIntentWrapOdd
                                             : MmapDirectory::kIntentWrapEven;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->set_wrap_intent_value(value);
  } else {
    stripe->local_wrap_intent.store(value, std::memory_order_seq_cst);
  }
}

void Volume::end_deferral_episode(Stripe* stripe) {
  if (stripe->wrap_deferred_since_ns.load(std::memory_order_relaxed) == 0) {
    return;  // No episode open: keep the shared deadline line untouched.
  }
  stripe->wrap_deferred_since_ns.store(0, std::memory_order_relaxed);
  publish_wrap_deferred_deadline(stripe, 0);
}

StripeSnapshot Volume::snapshot(const Stripe* stripe) const {
  StripeSnapshot snap;
  // G FIRST (seq_cst), cursor after (acquire) -- see the declaration.
  snap.gen = stripe->exposure_gen();
#ifdef CYCLONE_TEST_SEAMS
  reader_seam(ReaderSeam::kSnapshotGen);
#endif
  const uint64_t n = stripe->chunks;
  snap.pass = stripe->pass_of(snap.gen);
  // Clamp, never repair: a corrupt or foreign G with f > N reads as a
  // fully exposed pass.
  snap.frontier = std::min<uint64_t>(snap.gen - (snap.pass * (n + 1)), n);
  snap.phase = (snap.pass & 1U) != 0;
  // Clamp to the stripe: a shared cursor left outside it (a crash-torn header
  // a shared opener may still see) must neither underflow nor run past the
  // stripe into a cursor that admits every same-phase entry.  A low cursor
  // only widens rejection, which is a benign miss.
  const uint64_t cursor = stripe->current_write_cursor();
  snap.cursor_rel =
      cursor > stripe->offset
          ? std::min<uint64_t>(cursor - stripe->offset, stripe->size)
          : 0;
  snap.frontier_rel = stripe->frontier_rel_of(snap.frontier);
#ifdef CYCLONE_TEST_SEAMS
  reader_seam(ReaderSeam::kSnapshotDone);
#endif
  return snap;
}

bool Volume::probe_raced_publish(const Stripe* stripe,
                                 const ProbeRejects& rejects) const {
  if (rejects.count == 0) {
    return false;  // Nothing was turned away: a genuine miss.
  }
  // A fresh sample, taken AFTER the probe.  Why it sees the racing publish:
  // a writer advances the cursor (commit_write_slot) strictly before it
  // publishes the entry under the bucket seqlock, and the probe accepted
  // that entry only on a matching even version -- acquire-ordered after the
  // writer's release -- so this cursor load reads at least the cursor that
  // made the entry legitimate.  The same recheck also catches a wrap that
  // landed between the snapshot and the probe (the new pass's entry carries
  // the other phase).  A genuine phase-ABA survivor stays ahead of the live
  // cursor and is still rejected here, so it triggers no retry until the
  // forward fill has passed it -- and then the retry is exactly the read any
  // new caller would make.  Each retry runs the full admission against its
  // OWN fresh snapshot, so invariant 9's guard applies to every attempt
  // unchanged: nothing here ever admits an entry against a stale cursor.
  const StripeSnapshot now = snapshot(stripe);
  for (size_t i = 0; i < rejects.count; ++i) {
    if (stripe->admit_position(rejects.rel[i], rejects.phase[i], now) !=
        AdmitClass::kReject) {
      return true;
    }
  }
  return false;
}

bool Volume::renew_read_lease(Stripe* stripe, const BorrowEpoch& epoch_start,
                              const BorrowToken& token,
                              const std::atomic<bool>* generation_torn,
                              uint64_t handle_generation) {
  if (_lease_t_ns == 0) {
    // Leases disabled: no protection to extend.  The embedder treats a
    // false renew as "cannot prove this borrow still safe" and copies.
    return false;
  }
  const HandleCall call(*this);
  if (!call.admitted(generation_torn, handle_generation)) {
    return false;  // close() freed the stripes: nothing left to renew.
  }
  // Read-side acquire fence: order the caller's PRECEDING data reads (the
  // embedder's memcpy of the borrowed mmap span) before the epoch verdict
  // below.  This is the directory seqlock reader's fence (mmap_directory:
  // the acquire fence between the entry copy and the version re-check),
  // applied to the copy-then-verify contract.  As a LoadLoad barrier it
  // pins the memcpy loads ahead of the epoch load; without it a seq_cst
  // LOAD is only an acquire on itself and does NOT keep an earlier plain
  // load from sinking below it, so on a weakly-ordered ISA a memcpy load
  // could bind AFTER the epoch load and copy bytes a wrap already
  // overwrote while we still read the pre-wrap epoch.  No-op on x86 (loads
  // are already acquire; the initial-borrow path is fence-correct there
  // only because seq_cst RMWs happen to interpose).  Like the directory
  // seqlock reader it mirrors, the plain-load-then-acquire-fence idiom is
  // ISA-correct but technically UB under strict ISO C++ (the plain loads
  // race) — a pre-existing, deliberate trade shared with mmap_directory.
  std::atomic_thread_fence(std::memory_order_acquire);
  // Epoch-ONLY, check-before-stamp (2026-07-07 lease amendment).  If the
  // stripe's wrap epoch moved since the borrow was taken, a committed or
  // ceiling-forced wrap may have overwritten the borrowed region in place:
  // fail so the embedder copies/aborts, and do NOT re-stamp — extending a
  // lease on a doomed borrow only marches the anti-starvation deferral
  // clock and needlessly starves writers.  A bare wrap_intent is
  // deliberately NOT a failure here (unlike the initial borrow's
  // borrow_still_valid): a deferred wrap has zero side effects, so failing
  // on transient intent would spuriously abort valid in-flight serves on a
  // hot leased stripe (every writer attempt sets-then-clears intent).  An
  // in-flight wrap that actually commits moves the epoch and is caught on
  // the next renew or by the embedder's pre-write revalidation.
  //
  // "The epoch moved" is now "a fresh G passed THIS borrow's exposure
  // threshold": only the wrap or advance that exposes the borrow's own
  // chunk fails it (doc/design/wrap-retention.md section 4.4).
  if (stripe->exposure_gen() > epoch_start.threshold) {
    return false;
  }
  // A ceiling-forced step may have reset this borrow's slot without
  // exposing its chunk: the bytes are intact NOW, but nothing defers the
  // advance that will cross them (review R2).
  if (!borrow_still_counted(stripe, token)) {
    return false;
  }
  stamp_read_lease(stripe);  // Still valid — extend the lease.
  return true;
}

LeaseRenewal Volume::renew_read_lease_strict(
    Stripe* stripe, const BorrowEpoch& epoch_start, const BorrowToken& token,
    const std::atomic<bool>* generation_torn, uint64_t handle_generation) {
  // Lease amendment (2026-07-07): the ALIASED zero-copy path's per-send
  // validation.  Unlike renew_read_lease (epoch-only, safe only for
  // copy-then-verify where the read is observable), an aliased writev's read
  // is an unobservable socket send: it needs the SAME Dekker-ordered protocol
  // as the initial borrow — stamp the lease FIRST, then load wrap_intent
  // before epoch — so a normal wrap racing at the lease-lapse boundary
  // observes our fresh stamp (seq_cst-after its lease load) and defers
  // instead of overwriting the region mid-send.  The stamp+revalidate and
  // the caller's writev run in the same synchronous call stack (µs apart),
  // so the fresh T-lease covers the whole sendfile_chain writev burst.
  if (_lease_t_ns == 0) {
    // Leases disabled: no wrap-overwrite protection exists (legacy
    // no-lease semantics).  Tell the embedder to copy but NOT abort — the
    // copy is a plain immediate snapshot as it was before leases existed.
    return LeaseRenewal::kLeasesOff;
  }
  // Read-side acquire fence (same rationale as renew_read_lease, and the
  // directory seqlock reader's fence): order the caller's PRECEDING data
  // reads before the epoch/teardown verdict.  Load-bearing here beyond the
  // Dekker stamp: the stamp can degrade to a pure load via the
  // write-avoidance skip guard (stamp_read_lease), so it is not guaranteed
  // to be the seq_cst RMW that would otherwise fence the epoch load — this
  // LoadLoad barrier pins the preceding reads ahead of the epoch verdict
  // regardless.  No-op on x86.
  std::atomic_thread_fence(std::memory_order_acquire);
  const HandleCall call(*this);
  if (!call.admitted(generation_torn, handle_generation)) {
    return LeaseRenewal::kTorn;  // Cache stopping mid-drain: do not alias.
  }
  stamp_read_lease(stripe);  // Stamp FIRST — Dekker (matches the borrow).
  // borrow_still_valid LOAD order: wrap_intent loaded FIRST, then epoch (the
  // seq_cst ordering the Dekker proof needs).  But the returned VERDICT gives
  // epoch-move PRECEDENCE over intent: any overwrite of a borrowed region is a
  // wrap, and a wrap always calls record_wrap (epoch++) BEFORE its pwrite, so
  // a moved epoch means the region may already be (or is being) overwritten
  // and MUST be kTorn -- even if a (possibly different, pipelined) wrap also
  // holds intent right now.  A bare intent with an UNMOVED epoch is a wrap
  // still in its pre-record_wrap decision window: the region is intact but a
  // commit may land during the aliased send, so de-alias by copying.
  // "Epoch moved" = a fresh G passed this borrow's exposure threshold (the
  // wrap or advance that exposes its own chunk has published).
  const bool intent = wrap_intent_set(stripe);  // load intent FIRST
  const bool epoch_moved =
      stripe->exposure_gen() > epoch_start.threshold;  // then G
  // PREMISE (restored): "any overwrite of a borrowed region is a wrap" holds
  // for every borrow this protocol can hand out, because a borrow is only
  // ever taken through a node BEHIND the write cursor — the phase-ABA
  // positional guard rejects at/ahead-of-cursor nodes on BOTH paths that can
  // yield a borrow target: directory probes (Stripe::probe_each) and
  // alternate-chain hops (Stripe::admit_hop).  A before-the-cursor
  // region is only ever revisited by WRAPPING back to it, and a wrap always
  // record_wrap()s (epoch++) before its pwrite; the ORDINARY forward fill
  // only advances INTO not-yet-borrowable ahead-of-cursor space, so it can
  // never cross a live borrow.  This closes both forward-fill tears that
  // formerly voided this premise: the two-wrap trailing-gap directory
  // survivor, and the one-wrap dark chain tail (a head committed across a
  // wrap keeps next pointing at the pre-wrap, now ahead-of-cursor old head).
  if (epoch_moved) {
    return LeaseRenewal::kTorn;
  }
  // Uncounted since a ceiling-forced reset (review R2): the bytes are
  // intact, but the next advance over this chunk will not defer for us, so
  // the embedder must stop aliasing now.  kTorn, not kCopyNow: a copy made
  // later is not protected either.
  if (!borrow_still_counted(stripe, token)) {
    return LeaseRenewal::kTorn;
  }
  if (intent) {
    return LeaseRenewal::kCopyNow;
  }
  return LeaseRenewal::kOk;
}

bool Volume::lease_gate(Stripe* stripe, uint32_t chunk_lo, uint32_t chunk_hi,
                        bool episode) {
  if (_lease_t_ns == 0) {
    return true;  // Leases disabled — pre-lease behavior.
  }
  chunk_hi = std::min<uint32_t>(chunk_hi, MmapDirectory::kMaxChunks);

  // Both gate loads are seq_cst and run AFTER the caller's wrap-intent
  // store (Dekker pairing with the reader's acquire/stamp RMWs — proof at
  // allocate_write_slot).  Only the chunks about to be exposed are summed:
  // a borrow elsewhere in the stripe is not endangered by this step.
  uint64_t expiry;
  uint64_t borrow_count = 0;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    expiry = stripe->mmap_directory->lease_expiry_ns();
    for (uint32_t c = chunk_lo; c < chunk_hi; ++c) {
      borrow_count += borrow_slot::count_of<uint32_t>(
          stripe->mmap_directory->chunk_borrow_raw(c));
    }
  } else {
    expiry = stripe->local_lease_expiry_ns.load(std::memory_order_seq_cst);
    // Sum every borrow shard's slots for the exposed chunks.  Each seq_cst
    // load pairs with that shard's acquire CAS: for any given reader,
    // either its CAS precedes this load in the seq_cst total order (the sum
    // counts it and the step defers), or this gate's earlier intent-store
    // precedes the reader's intent-load (the reader discards its borrow) —
    // the single-slot Dekker argument, quantified per shard and per chunk.
    for (const auto& shard : stripe->local_borrow_shards) {
      for (uint32_t c = chunk_lo; c < chunk_hi; ++c) {
        borrow_count += borrow_slot::count_of<uint32_t>(
            shard.slots[c].load(std::memory_order_seq_cst));
      }
    }
  }

  uint64_t now = steady_now_ns();
  // Reboot/clock staleness clamp: CLOCK_MONOTONIC restarts at boot, so a
  // persisted expiry from a prior boot can read as unexpired for days.
  // Any expiry further out than now + T + ceiling is stale — ignore it.
  bool lease_active = expiry != 0 && expiry > now &&
                      expiry <= now + _lease_t_ns + _lease_ceiling_ns;
  // a wrap endangers only bytes a live borrow still aliases.
  // Gate on the outstanding-borrow count AND the lease: no open handles
  // (the common promptly-closed read) means the residual lease timestamp
  // must not block the wrap; open handles whose lease lapsed (holder
  // stopped renewing, or crashed) are unprotected exactly as before.
  bool borrows_outstanding = borrow_count != 0;
  if (!lease_active || !borrows_outstanding) {
    // Nothing to protect: this step proceeds, which ends any
    // continuous-deferral episode -- the early advance included (review
    // R3; allocate_write_slot also ends it on every granted slot).
    end_deferral_episode(stripe);
    return true;
  }
  if (!episode) {
    // The early (optional) advance is a pure gate check (S1): no deferral
    // clock, no published deadline, never a force.  A borrow burst shorter
    // than the runway therefore never drops a write.
    return false;
  }

  // Anti-starvation ceiling: the backstop for counted-but-dead borrows — a
  // crashed holder's leaked count combined with fresh reads re-stamping the
  // lease would otherwise starve writers forever.
  uint64_t since =
      stripe->wrap_deferred_since_ns.load(std::memory_order_relaxed);
  if (since != 0 && now - since > _lease_ceiling_ns) {
    _wraps_forced_past_lease.fetch_add(1, std::memory_order_relaxed);
    stripe->wrap_deferred_since_ns.store(0, std::memory_order_relaxed);
    publish_wrap_deferred_deadline(stripe, 0);  // STEP-3: force consumed
    // Clear EVERY chunk's outstanding-borrow slot (generation+1, count 0),
    // not only the exposed ones (S4): one ceiling episode clears leaked
    // counts everywhere.  Live holders invalidated here find out via G on
    // their next renew/strict-renew (kTorn) once their own chunk is
    // exposed, exactly as forced wraps always worked; their late releases
    // are dropped by the generation check.
    if (stripe->use_mmap_directory && stripe->mmap_directory) {
      stripe->mmap_directory->chunk_borrows_force_reset_all();
    } else {
      for (auto& shard : stripe->local_borrow_shards) {
        for (auto& slot : shard.slots) {
          borrow_slot::force_reset(slot);
        }
      }
    }
    return true;  // Forced: >ceiling holds are unprotected (documented).
  }
  if (since == 0) {
    stripe->wrap_deferred_since_ns.store(now, std::memory_order_relaxed);
    // STEP-3: publish the instant a forced wrap becomes reachable so a
    // reader serving a zero-copy borrow can copy-out before it fires.
    publish_wrap_deferred_deadline(stripe, now + _lease_ceiling_ns);
  }
  return false;  // Defer; the caller drops the fill.
}

void Volume::publish_wrap_deferred_deadline(Stripe* stripe,
                                            uint64_t deadline_ns) {
  // 0 = no deferral pending.  Otherwise coarsen to ms; guarantee a
  // nonzero value so the ms==0 sentinel is never confused with a live
  // deadline that truncates to 0 at boot.
  uint32_t deadline_ms = 0;
  if (deadline_ns != 0) {
    deadline_ms = static_cast<uint32_t>(deadline_ns / 1000000);
    if (deadline_ms == 0) deadline_ms = 1;
  }
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->set_wrap_deferred_deadline_ms(deadline_ms);
  } else {
    stripe->local_wrap_deferred_deadline_ms.store(deadline_ms,
                                                  std::memory_order_seq_cst);
  }
}

uint64_t Volume::ns_until_forced_wrap(const Stripe* stripe,
                                      const std::atomic<bool>* generation_torn,
                                      uint64_t handle_generation) const {
  if (_lease_t_ns == 0 || stripe == nullptr) {
    return UINT64_MAX;  // Leases disabled: no ceiling force.
  }
  const HandleCall call(*this);
  if (!call.admitted(generation_torn, handle_generation)) {
    return UINT64_MAX;  // Closing: no ceiling force.
  }
  uint32_t deadline_ms;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    deadline_ms = stripe->mmap_directory->wrap_deferred_deadline_ms();
  } else {
    deadline_ms =
        stripe->local_wrap_deferred_deadline_ms.load(std::memory_order_seq_cst);
  }
  if (deadline_ms == 0) {
    return UINT64_MAX;  // No wrap currently deferred on this stripe.
  }
  uint32_t now_ms = static_cast<uint32_t>(steady_now_ns() / 1000000);
  uint32_t remaining_ms = deadline_ms - now_ms;  // unsigned, wrap-safe
  // A remaining value larger than the ceiling means the deadline already
  // passed (unsigned underflow) or a stale/rebooted publisher: treat as
  // imminent (0) so the embedder copies -- fail-safe.
  uint64_t ceiling_ms = _lease_ceiling_ns / 1000000;
  if (remaining_ms > ceiling_ms) {
    return 0;
  }
  return static_cast<uint64_t>(remaining_ms) * 1000000;
}

std::expected<Volume::WriteSlot, CacheError> Volume::allocate_write_slot(
    Stripe* stripe, size_t doc_size, const WriteSlot* wrap_from) {
  // v6: round the reservation up to 8 bytes so every document starts on an
  // 8-byte boundary.  The in-place header RMW sites store hit_count /
  // next_alternate_offset / last_access through std::atomic_ref on the shared
  // mapping, which is UB on ARM64 unless those fields are naturally aligned;
  // together with v6's aligned wire offsets, an 8-aligned doc start
  // guarantees it.  The 0-7 pad bytes are dead space the directory never maps
  // (reads are directory-driven, not a sequential scan).
  doc_size = (doc_size + 7u) & ~static_cast<size_t>(7u);
  // Acquire the cross-process write lock for write_pos allocation AND hold it
  // across the caller's pwrite (F6).  The original rationale for releasing the
  // lock here -- "holding it through pwrite() could exceed the spin timeout and
  // get force-released, causing overlapping writes" -- is obsolete since the
  // write-lock lifetime fix: a force-release now PROVES the holder dead
  // (WriterLiveness) before recovering it, so a live process mid-pwrite is
  // never usurped by routine recovery. (The multi-second last-resort escalation
  // remains the bounded W2-class residual -- see the honesty note on WriteSlot
  // in volume.hpp and the commit_write_slot usurp comment below.)  Releasing
  // the lock BEFORE the pwrite instead opened the reservation-to-pwrite tear
  // window this change closes: the guard-visible write cursor was advanced past
  // bytes that the pwrite had not yet filled, so a phase-ABA survivor inside
  // the reserved span passed the positional guard, handed out a zero-copy
  // borrow, and was then torn by the pwrite.  We now reserve here, RETURN WITH
  // THE LOCK HELD, and let commit_write_slot() advance the cursor + release
  // only after the fill completes.
  bool has_write_lock = false;
  MmapDirectory::WriteLockToken write_token;
  if (wrap_from != nullptr) {
    // The caller's reservation, with its lock (if any) still held, so the
    // cursor is the one adopted for it.
    write_token = wrap_from->write_token;
    has_write_lock = wrap_from->holds_write_lock;
    if (has_write_lock &&
        !stripe->mmap_directory->revalidate_write_lock(write_token)) {
      return make_unexpected(CacheError::Busy);  // the caller counts it
    }
  } else if (stripe->use_mmap_directory && stripe->mmap_directory) {
    write_token = stripe->mmap_directory->acquire_write_lock();
    if (!write_token.acquired) {
      // The capped wait gave up behind live holders that kept changing
      // (kLockWaitCap): nothing reserved, nothing published, no lock held.
      return make_unexpected(CacheError::Busy);
    }
    has_write_lock = true;

    // Write-lock recovery telemetry (see MmapDirectory::acquire_write_lock).
    // forced_release counts routine crash recovery (holder PROVEN dead);
    // escalated_takeover counts the last-resort takeover of a holder we
    // could NOT prove dead — THE alertable event.
    if (write_token.forced_release) {
      _write_lock_force_releases.fetch_add(1, std::memory_order_relaxed);
    }
    if (write_token.escalated_takeover) {
      _write_lock_escalation_takeovers.fetch_add(1, std::memory_order_relaxed);
    }
    if (write_token.live_waits != 0) {
      _write_lock_live_holder_waits.fetch_add(write_token.live_waits,
                                              std::memory_order_relaxed);
    }

    // HOISTED usurpation gate: abort BEFORE any shared side effect (wrap
    // intent, phase toggle, eviction, wrap record, write_pos publish) when
    // a force-release has already invalidated this acquisition — the
    // acquire-tail stall (escalated between the winning CAS and here) and
    // the sample-race stale token.  Without this gate a resumed usurped
    // holder would commit the wrap branch's shared mutations before the
    // publish-time gate below caught it.  Do NOT release on failure: the
    // lock is either the usurper's now, or (stale-token race) still ours
    // and recovered by the next waiter's escalation — an availability
    // blip, never an overlap.
    if (!stripe->mmap_directory->revalidate_write_lock(write_token)) {
      _write_lock_usurp_aborts.fetch_add(1, std::memory_order_relaxed);
      return make_unexpected(CacheError::Busy);
    }

    // Stuck-intent recovery: a holder PROVEN dead may have died inside its
    // wrap window (see repair_wrap_state).  We hold the lock, so no writer
    // is in that window now.
    repair_after_forced_release(stripe, write_token);

    // Adopt the shared cursor UNCONDITIONALLY whenever it is a valid in-bounds
    // position -- in EITHER direction.  It is loaded under the cross-process
    // write lock, so it is authoritative: by construction it is the end of the
    // last reservation made by ANY process (or, after a wrap, the low position
    // that peer wrapped to).
    //
    // Adopting only a HIGHER value (the pre-fix `shared_pos > write_pos`) is
    // unsound, because a WRAP legitimately drives the shared cursor DOWN.  A
    // peer whose process-local write_pos was left stale-HIGH would refuse the
    // post-wrap value, compute `available` from its stale cursor, conclude it
    // must wrap too, and reserve [data_area_start, ...) -- ALIASING the range
    // the wrapping peer just reserved.  Two writers then pwrite the same bytes,
    // each holding the write lock legitimately in turn and passing
    // revalidate_write_lock(): an overlap produced UNDER the lock, which the
    // usurpation machinery is blind to.  It also toggles the phase once per
    // process per wrap round (phase ABA).  Regression test:
    // tests/integration/test_multiprocess_writers.cpp.
    //
    // The bounds mirror the recovery guard in init_stripes(): a fresh volume
    // has shared_write_pos == 0, which is below data_offset and correctly
    // rejected, leaving the process-local cursor untouched.
    //
    // A misaligned value is damage, and documents placed from it would be
    // unreadable until the next wrap.  Round it UP: everything reserved so
    // far lies below it, which is not sure of the process-local cursor.
    const uint64_t stripe_end = stripe->offset + stripe->size;
    uint64_t shared_pos = stripe->mmap_directory->get_shared_write_pos();
    if (shared_pos >= stripe->data_offset && shared_pos <= stripe_end) {
      if (!is_aligned_cursor(shared_pos)) {
        shared_pos = std::min((shared_pos + 7u) & ~uint64_t{7}, stripe_end);
      }
      stripe->write_pos = shared_pos;
    }
  }

  uint64_t data_area_start = stripe->data_offset;
  uint64_t data_area_end = stripe->offset + stripe->size;
  // A failed early wrap leaves the lock to the caller's reservation.
  const bool release_on_failure = has_write_lock && wrap_from == nullptr;

  // Reject documents that can never fit in the data area
  if (doc_size > data_area_end - data_area_start) {
    if (release_on_failure) {
      stripe->mmap_directory->release_write_lock(write_token);
    }
    return make_unexpected(CacheError::NoSpace);
  }

  uint64_t available = data_area_end - stripe->write_pos;

  // Wrap retention: an ungated wrap plus gated frontier advances replace the
  // gated flush-everything wrap below (design section 4.3).
  std::optional<uint64_t> retained_pass;
  if (stripe->retain) {
    retained_pass =
        retention_prepare(stripe, doc_size, has_write_lock, write_token,
                          /*early_wrap=*/wrap_from != nullptr);
    if (!retained_pass) {
      if (release_on_failure) {
        stripe->mmap_directory->release_write_lock(write_token);
      }
      return make_unexpected(CacheError::NoSpace);
    }
  } else if (wrap_from != nullptr || doc_size > available) {
    // Need to wrap around.  Wrap-intent flag + lease gate.
    //
    // The intent flag is stored (seq_cst) BEFORE the gate loads (lease
    // AND the outstanding-borrow count — a
    // per-shard sum on non-mmap stripes, so "gate-load" below means the
    // gate's load of the READER'S OWN shard; the pairing quantifies per
    // shard), making the
    // writer store-then-load against the reader's store-then-load
    // (borrow-count CAS + lease stamp, then intent/epoch loads) — the
    // shape that closes the Dekker window a bare load-then-store gate
    // leaves open.  Proof, in the seq_cst total order S (identical for
    // the lease stamp and the count RMW; "stamp" below stands for
    // either): if the writer's gate load missed the reader's stamp, then
    // (program order)
    // intent-store <S gate-load <S reader-stamp <S reader-intent-load,
    // so the reader observes intent == 1 and discards the borrow; if the
    // reader instead read intent == 0 from this wrap's CLEAR, the clear
    // is <S-after the wrap-count publish, so the reader's later epoch
    // load sees the changed epoch and discards; and if the reader's
    // intent-load predates this intent-store, its stamp predates our
    // gate load, which therefore sees it and defers.  Either the writer
    // defers or the reader retries — no interleaving lets a borrow escape
    // into a wrapping region.
    //
    // The gate itself runs BEFORE evict_if_needed()/toggle_phase().  A
    // deferred wrap has ZERO side effects (no phase toggle, no directory
    // invalidation, no write_pos mutation; counters only) — the intent
    // flag is cleared and the fill dropped.
    set_wrap_intent(stripe, true);
    writer_seam(WriterSeam::kAfterIntentSet);
    // Flush mode: the wrap exposes the whole previous pass at once, so it is
    // gated over every chunk (N = 1: the one slot every borrow counts in).
    // An early wrap is optional, so it only ever defers: no episode, no force.
    if (!lease_gate(stripe, 0, stripe->chunks,
                    /*episode=*/wrap_from == nullptr)) {
      set_wrap_intent(stripe, false);
      if (wrap_from == nullptr) {  // else the full disk dropped the write
        _wraps_deferred_by_lease.fetch_add(1, std::memory_order_relaxed);
        _writes_dropped_by_lease.fetch_add(1, std::memory_order_relaxed);
      }
      if (release_on_failure) {
        stripe->mmap_directory->release_write_lock(write_token);
      }
      return make_unexpected(CacheError::NoSpace);
    }

    // Usurpation composition note (write-lock hardening): the hoisted gate
    // above ran BEFORE set_wrap_intent, so a holder escalated earlier
    // commits nothing here.  A holder escalated AFTER that gate (a second
    // multi-second escalation landing inside this short section) can still
    // commit these wrap mutations alongside the usurper's own wrap.  The
    // exposure is bounded: intent-flag and G perturbations are
    // reader-detectable (retry/miss) -- G only ever moves forward, since
    // each wrap re-reads it -- and a phase published out of step with G is
    // caught per-read by the full-key verify + CRC envelope and the
    // positional guard at both read choke points (probe + hop).  Detectable
    // degradation, not silent overlap; the undetectable channel stays gated
    // at publish/pwrite below.
    writer_seam(WriterSeam::kAfterGatePassed);
    const uint64_t pass = stripe->pass_of(stripe->exposure_gen());
    // The wrap is decided: mark it COMMITTED before the first irreversible
    // store (the cursor drop below), so a writer that dies from here on is
    // completed, not merely un-flagged, by crash recovery (review R1; see
    // repair_wrap_state).  Readers only test intent != 0.
    mark_wrap_committed(stripe, pass + 1);

    // Wrap to beginning of data area
    stripe->write_pos = data_area_start;
    // Multi-process: lower the SHARED guard cursor to the wrap target NOW,
    // inside the intent window, not at commit_write_slot.  Readers' phase-
    // ABA positional guard reads shared_write_pos; the wrap below makes
    // every two-wrap survivor in [data_area_start, old cursor) current-phase
    // again, and this wrap's own reservation starts at data_area_start.
    // Left HIGH until commit, the guard would admit such a survivor for the
    // whole reservation->pwrite window, and its borrow revalidates cleanly
    // (intent already cleared, G already stored) -- a torn live borrow once
    // the pwrite lands.  It would also make a wrap whose first fill never
    // commits wrap AGAIN on the next write (the next writer adopts the stale
    // high cursor above), a second pass with no fill in between.
    //
    // Ordering proof (in the style of the wrap-intent Dekker proof above).
    // This release store is program-order BEFORE the seq_cst G store below.
    // A reader loads G (seq_cst) before it loads the cursor (acquire):
    //  - G reads the post-wrap value: it synchronizes with the store, so
    //    the cursor load sees this store or a later one.  Later stores are
    //    commit_write_slot's, published only after the fill completes, so
    //    the guard never covers unfilled bytes (F6 holds).  Everything
    //    at/after data_area_start is rejected until then.
    //  - G reads the pre-wrap value: borrow_still_valid's later G load (or
    //    its intent load) is where the reader catches this wrap, exactly as
    //    before; the cursor value is irrelevant there.
    // Lowering the cursor only ever REJECTS more (a miss), never exposes
    // unfilled bytes.  Revalidate the lock first, like commit_write_slot: a
    // usurped holder must not move the usurper's cursor (its
    // commit_write_slot then fails the same check and skips the insert).
    if (has_write_lock &&
        stripe->mmap_directory->revalidate_write_lock(write_token)) {
      stripe->mmap_directory->set_shared_write_pos(data_area_start);
    }
    writer_seam(WriterSeam::kWrapAfterCursor);
    // New pass P + 1.  The phase new entries carry is derived from it, then
    // G publishes the pass with the frontier at N: flush mode exposes the
    // whole previous pass (every borrow of it now reads as exposed).
    publish_wrap_phase(stripe, pass + 1);
    store_exposure_gen(
        stripe, (pass + 1) * (uint64_t{stripe->chunks} + 1) + stripe->chunks);
    record_wrap(stripe);  // telemetry
    writer_seam(WriterSeam::kAfterEpochStore);

    // Wrap decision + publish complete — only now release the intent flag.
    // ORDER IS LOAD-BEARING: the reader-side Dekker leg "intent read as 0
    // from this clear => the G load sees the change" holds only because the
    // G store stays program-order BEFORE this store.
    set_wrap_intent(stripe, false);
  }

  // The write proceeds: any continuous-deferral episode is over (review
  // R3).  Without this a write that fit the tail (flush) or the runway
  // (retention) left the clock running from an old deferral, and the next
  // first contact with a FRESH borrow was forced at once -- while the stale
  // published deadline told embedders a force was imminent.
  end_deferral_episode(stripe);

  // Reserve the write offset.  F6: do NOT advance the guard-visible write
  // cursor here.  stripe->write_pos (the single-process guard cursor) is left
  // at the reservation start, and shared_write_pos (the multi-process guard
  // cursor) is NOT published, until commit_write_slot() runs AFTER the caller's
  // pwrite.  The cross-process write lock is likewise held across the pwrite
  // (see the rationale at the top of this function), so no peer can allocate an
  // overlapping range in the meantime.  The reservation therefore reserves the
  // span WITHOUT ever making it guard-visible before its bytes are durable --
  // closing the reservation-to-pwrite tear window.
  uint64_t write_offset = stripe->write_pos.load(std::memory_order_relaxed);

  WriteSlot slot;
  slot.write_offset = write_offset;
  slot.new_write_pos = write_offset + doc_size;
  slot.write_token = write_token;
  slot.holds_write_lock = has_write_lock;
  slot.deferred_publish = true;
  // The pass this reservation fills (stamped into write_serial).  Under the
  // lock G cannot move, so a fresh load equals what the prologue saw.
  slot.pass =
      retained_pass ? *retained_pass : stripe->pass_of(stripe->exposure_gen());
  slot.fill_serial = has_write_lock ? write_token.generation : uint16_t{0};
  // Tail fill (issue #35, kTailFillPage; opt-in through
  // VolumeConfig::fill_large_document_tail, default off, in which case
  // fill_end stays 0 and both commit paths write exactly as before): let a
  // large document's fill run to the next page boundary of the file so it
  // never covers only part of its last page.  The cursor still advances only to
  // new_write_pos, so packing, capacity and every cursor and frontier
  // computation above are untouched. The extra bytes lie ahead of the cursor,
  // where nothing is admitted (invariant 9): with wrap retention they are
  // clamped to the clean frontier, which this reservation already moved to or
  // past new_write_pos, so they never reach a retained document or a chunk a
  // borrow still counts in; in flush mode the whole previous pass ahead of the
  // cursor was exposed at the wrap.  Page boundaries are 8-aligned, so the
  // rounded end sits on the same boundary as the document's true end would.  (A
  // usurped holder's late pwrite, the bounded residual noted on WriteSlot, now
  // carries these zeros too: less than a page more of the same detectable
  // tear.)
  if (_config.fill_large_document_tail && doc_size > kTailFillAboveBytes) {
    uint64_t fill_end =
        (slot.new_write_pos + kTailFillPage - 1) & ~(kTailFillPage - 1);
    fill_end = std::min(fill_end, data_area_end);
    if (stripe->retain) {
      // G is stable here: only a writer moves it, under this stripe's
      // mutex and, across processes, the write lock we hold.
      const uint64_t n = stripe->chunks;
      const uint64_t f =
          std::min<uint64_t>(stripe->exposure_gen() % (n + 1), n);
      fill_end =
          std::min(fill_end, stripe->offset + stripe->frontier_rel_of(f));
    }
    // Never below new_write_pos: the data area and the frontier both cover
    // the reservation.  Equal still counts: the caller then zeroes the 0-7
    // rounding bytes, which may be all that is left of the last page.
    if (fill_end >= slot.new_write_pos) {
      slot.fill_end = fill_end;
    }
  }

  // Pre-F6 demonstrator seam (TEST ONLY): revert to advancing the guard cursor
  // + releasing the lock AT RESERVATION, before the caller's pwrite --
  // reopening the tear window so the regression tests can exhibit the torn
  // read.
  if (s_advance_cursor_at_reservation_for_test.load(
          std::memory_order_relaxed)) {
    stripe->write_pos.store(slot.new_write_pos, std::memory_order_release);
    if (has_write_lock) {
      // Mirror the original pre-pwrite usurpation gate (old :2036): a peer
      // that force-released us mid-section must not have its position
      // clobbered.
      if (!stripe->mmap_directory->revalidate_write_lock(write_token)) {
        _write_lock_usurp_aborts.fetch_add(1, std::memory_order_relaxed);
        return make_unexpected(CacheError::Busy);
      }
      stripe->mmap_directory->set_shared_write_pos(slot.new_write_pos);
      stripe->mmap_directory->release_write_lock(write_token);
    }
    slot.holds_write_lock = false;
    slot.deferred_publish = false;
  }

  return slot;
}

bool Volume::wrap_on_full_disk(Stripe* stripe, const WriteSlot& slot,
                               size_t doc_size, int fill_error) {
  if (!is_disk_full(fill_error) || !slot.deferred_publish) {
    return false;
  }
  // There, the blocks behind the cursor cannot be written again either: a
  // wrap would only cost the documents in them.
  if (_copy_on_write_fs) {
    return false;
  }
  // How long the disk has been full here.  In the pass in which the shortage
  // began, a cursor past the last refused write means that some process stored
  // a document in the meantime, however small: the disk had room, and this is
  // a new shortage.  In a later pass it says nothing below where that write
  // would have ended, because the stripe has blocks there.
  const uint64_t now = steady_now_ns();
  const uint64_t pass = stripe->pass_of(stripe->exposure_gen());
  if (stripe->disk_full_since_ns == 0 ||
      slot.write_offset >= stripe->disk_full_end ||
      (pass == stripe->disk_full_pass &&
       slot.write_offset > stripe->disk_full_offset)) {
    stripe->disk_full_since_ns = now;
    stripe->disk_full_pass = pass;
  }
  stripe->disk_full_offset = slot.write_offset;
  stripe->disk_full_end = slot.new_write_pos;
  // Enough must lie behind the cursor to be worth going around in.  This is
  // also the limit on how often it happens: the next early wrap comes only
  // after that much has been written again.  And where rewriting a block
  // needs a new one after all (a copy-on-write filesystem that open() could
  // not recognize, a snapshot), the first write after the wrap fails too and
  // the stripe stays at its start, with no more wraps.
  const uint64_t area = stripe->offset + stripe->size - stripe->data_offset;
  const uint64_t worthwhile =
      std::max<uint64_t>(stripe->retain ? 2 * stripe->chunk_size : area / 32,
                         4 * uint64_t{doc_size});
  if (slot.write_offset - stripe->data_offset < worthwhile ||
      now - stripe->disk_full_since_ns < kDiskFullGraceNs) {
    return false;
  }
  return allocate_write_slot(stripe, doc_size, &slot).has_value();
}

std::expected<void, CacheError> Volume::commit_write_slot(Stripe* stripe,
                                                          const WriteSlot& slot,
                                                          bool fill_ok) {
  // F6: advance the guard-visible write cursor to cover the completed fill,
  // then release the cross-process write lock.  Runs AFTER the caller's
  // pwrite, so the cursor never covers un-filled bytes.  (The optional
  // sync_on_write fsync runs AFTER this, before the caller's directory
  // insert: the cursor needs the fill, the ENTRY needs durability.)  On fill
  // failure NOTHING is advanced (invariant: the guard/shared cursor never
  // exceeds the filled frontier) -- the reserved span is
  // simply left un-advanced and reused by the next writer, which holds
  // stripe->mutex and (multi-process) re-syncs its local cursor from the
  // unchanged shared cursor.
  if (fill_ok && slot.new_write_pos > stripe->disk_full_end) {
    stripe->disk_full_since_ns = 0;  // the disk has room again
  }
  if (!slot.deferred_publish) {
    // Pre-F6 demonstrator path already advanced + released at reservation.
    return {};
  }

  if (!slot.holds_write_lock) {
    // Single-process (non-mmap) stripe: stripe->write_pos IS the guard cursor.
    // Publish the advance only now, after the fill completes.
    if (fill_ok) {
      stripe->write_pos.store(slot.new_write_pos, std::memory_order_release);
    }
    return {};
  }

  // Multi-process: the write lock has been held since allocate_write_slot.
  // Re-validate we still own it -- a multi-second last-resort escalation could
  // have usurped us mid-pwrite -- BEFORE mutating the shared cursor.  On usurp,
  // publish nothing and release nothing (the lock is the usurper's now); the
  // caller then skips its directory insert and OUR fill self-heals as a miss.
  // Honesty note (bounded residual, not closed): this gate cannot recall a
  // pwrite already in flight.  A stalled holder's late pwrite can land over
  // the span the usurper reserved at the same un-advanced cursor and already
  // published, replacing the usurper's bytes under a live entry.  A tear is
  // detectable (CRC + full-key resolve it to Corrupted/miss -- pinned by
  // F6-F); a complete document of ours, which passes those, carries our
  // fill serial and not the usurper's, so the entry does not bind it and no
  // read serves it (WriteSlot::fill_serial).  Only the escalation deadline
  // bounds how late it lands.
  if (!stripe->mmap_directory->revalidate_write_lock(slot.write_token)) {
    _write_lock_usurp_aborts.fetch_add(1, std::memory_order_relaxed);
    return make_unexpected(CacheError::Busy);
  }
  if (fill_ok) {
    // Keep the process-local cursor coherent with the shared one for the next
    // in-process writer, then publish the shared (guard-visible) cursor.
    stripe->write_pos.store(slot.new_write_pos, std::memory_order_release);
    stripe->mmap_directory->set_shared_write_pos(slot.new_write_pos);
  }
  stripe->mmap_directory->release_write_lock(slot.write_token);
  return {};
}

VolumeStats Volume::stats() const {
  VolumeStats result;
  result.bytes_capacity = _volume_size;
  result.stripe_count = _stripes.size();
  result.reset_gate_degraded =
      _reset_gate_degraded.load(std::memory_order_relaxed) ? 1 : 0;
  result.whole_file_map_failed =
      _whole_file_map_failed.load(std::memory_order_relaxed) ? 1 : 0;
  result.write_lock_liveness_unregistered =
      _writer_liveness_attached.load(std::memory_order_relaxed) &&
              _writer_liveness.slot_of() < 0
          ? 1
          : 0;
  result.resets_under_degraded_gate =
      _resets_under_degraded_gate.load(std::memory_order_relaxed);
  result.resets_gate_verified =
      _resets_gate_verified.load(std::memory_order_relaxed);
  result.reads = reads_total();
  result.writes = _writes.load();
  result.evictions = _evictions.load();
  result.directory_syncs = _directory_syncs.load();
  result.directory_sync_failures = _directory_sync_failures.load();
  result.fsyncs = _fsyncs.load();
  result.readahead_hints_issued = _readahead_hints.load();
  result.cold_readahead_hints =
      _cold_readahead_hints.load(std::memory_order_relaxed);
  result.sequential_readahead_hints =
      _sequential_readahead_hints.load(std::memory_order_relaxed);
  result.recent_write_hint_skips =
      _recent_write_hint_skips.load(std::memory_order_relaxed);
  result.write_behind_ranges =
      _write_behind_ranges.load(std::memory_order_relaxed);
  result.write_behind_us =
      _write_behind_ns.load(std::memory_order_relaxed) / 1000;

  // Wrap-cadence telemetry. Count: process-local counter (non-mmap
  // stripes) plus the shared per-stripe counters (mmap stripes), so in
  // multi-process mode wraps by other processes are included. Age: most
  // recent wrap seen locally or published by any process. Intervals:
  // process-local by design (see VolumeStats).
  result.wrap_count = _wrap_count.load(std::memory_order_relaxed);
  result.last_wrap_interval_ns =
      _last_wrap_interval_ns.load(std::memory_order_relaxed);
  result.min_wrap_interval_ns =
      _min_wrap_interval_ns.load(std::memory_order_relaxed);

  // Read-lease counters (process-local; see VolumeStats).
  result.wraps_deferred_by_lease =
      _wraps_deferred_by_lease.load(std::memory_order_relaxed);
  result.writes_dropped_by_lease =
      _writes_dropped_by_lease.load(std::memory_order_relaxed);
  result.wraps_forced_past_lease =
      _wraps_forced_past_lease.load(std::memory_order_relaxed);
  result.tag_collision_evictions =
      _tag_collision_evictions.load(std::memory_order_relaxed);
  result.bucket_full_evictions =
      _bucket_full_evictions.load(std::memory_order_relaxed);
  result.alternate_shadows_unlinked =
      _alternate_shadows_unlinked.load(std::memory_order_relaxed);
  result.alternate_splice_deferred =
      _alternate_splice_deferred.load(std::memory_order_relaxed);
  result.alternate_chain_resets =
      _alternate_chain_resets.load(std::memory_order_relaxed);
  result.alternate_max_chain_depth =
      _alternate_max_chain_depth.load(std::memory_order_relaxed);
  result.alternate_wrap_refusals =
      _alternate_wrap_refusals.load(std::memory_order_relaxed);
  result.alternate_publish_retries =
      _alternate_publish_retries.load(std::memory_order_relaxed);
  result.alternate_publish_rewrites =
      _alternate_publish_rewrites.load(std::memory_order_relaxed);
  result.frontier_advances = _frontier_advances.load(std::memory_order_relaxed);
  result.advances_deferred_by_lease =
      _advances_deferred_by_lease.load(std::memory_order_relaxed);
  result.early_advances_skipped =
      _early_advances_skipped.load(std::memory_order_relaxed);
  result.retained_hits = _retained_hits.load(std::memory_order_relaxed);
  result.stamp_rejections = _stamp_rejections.load(std::memory_order_relaxed);
  result.alternates_carried_forward =
      _alternates_carried_forward.load(std::memory_order_relaxed);
  result.alternate_carry_bytes =
      _alternate_carry_bytes.load(std::memory_order_relaxed);
  result.alternates_carry_dropped =
      _alternates_carry_dropped.load(std::memory_order_relaxed);
  result.write_lock_force_releases =
      _write_lock_force_releases.load(std::memory_order_relaxed);
  result.write_lock_escalation_takeovers =
      _write_lock_escalation_takeovers.load(std::memory_order_relaxed);
  result.write_lock_live_holder_waits =
      _write_lock_live_holder_waits.load(std::memory_order_relaxed);
  result.write_lock_usurp_aborts =
      _write_lock_usurp_aborts.load(std::memory_order_relaxed);
  result.ram_coherence_rejections =
      _ram_coherence_rejections.load(std::memory_order_relaxed);
  result.ram_coherence_put_rejections =
      _ram_coherence_put_rejections.load(std::memory_order_relaxed);
  result.directory_read_timeouts =
      _directory_read_timeouts.load(std::memory_order_relaxed);
  uint64_t last_wrap_ns = _last_wrap_time_ns.load(std::memory_order_acquire);

  bool shared_evictions = false;
  for (const auto& stripe : _stripes) {
    result.entry_count += stripe->entry_count();
    result.bytes_used += stripe->write_pos - stripe->offset;
    result.stripe_bytes += stripe->size;
    if (stripe->use_mmap_directory && stripe->mmap_directory) {
      shared_evictions = true;
      result.volume_tag_collision_evictions +=
          stripe->mmap_directory->shared_tag_collision_evictions();
      result.volume_bucket_full_evictions +=
          stripe->mmap_directory->shared_bucket_full_evictions();
      result.wrap_count += stripe->mmap_directory->shared_wrap_count();
      last_wrap_ns = std::max(
          last_wrap_ns, stripe->mmap_directory->shared_last_wrap_time_ns());
      // Borrow gauge: live borrows registered in the SHARED per-chunk
      // slots (borrows held by all processes).
      for (uint32_t c = 0; c < stripe->chunks; ++c) {
        result.borrows_outstanding += borrow_slot::count_of<uint32_t>(
            stripe->mmap_directory->chunk_borrow_raw(c));
      }
    } else {
      for (const auto& shard : stripe->local_borrow_shards) {
        for (uint32_t c = 0; c < stripe->chunks; ++c) {
          result.borrows_outstanding += borrow_slot::count_of<uint32_t>(
              shard.slots[c].load(std::memory_order_relaxed));
        }
      }
    }
  }

  if (!shared_evictions) {
    result.volume_tag_collision_evictions = result.tag_collision_evictions;
    result.volume_bucket_full_evictions = result.bucket_full_evictions;
  }

  if (last_wrap_ns != 0) {
    uint64_t now_ns = steady_now_ns();
    result.last_wrap_age_ns = now_ns > last_wrap_ns ? now_ns - last_wrap_ns : 0;
  }

  return result;
}

uint64_t Volume::bytes_used() const {
  uint64_t used = 0;
  for (const auto& stripe : _stripes) {
    used += stripe->write_pos - stripe->offset;
  }
  return used;
}

void Volume::set_ram_cache(std::shared_ptr<RamCache> cache) {
  _ram_cache = std::move(cache);
}

void Volume::evict_from_ram_cache(const CacheKey& key, AlternateId id) {
  if (_ram_cache) {
    _ram_cache->remove(key, id);
  }
}

void Volume::set_hit_tracker(std::shared_ptr<HitTracker> tracker) {
  _hit_tracker = std::move(tracker);
}

namespace {
// F6 scope guard for the held-lock window: between allocate_write_slot
// (which returns with the cross-process write lock HELD in multi-process
// mode) and commit_write_slot (which advances the cursor and releases), any
// unexpected unwind -- a future early return added between them, or an
// exception thrown by embedder/plugin code -- would otherwise leak the lock
// until a waiter's multi-second last-resort escalation recovered it,
// wedging the stripe's writers for that long.  On destruction while still
// armed it releases the still-held lock WITHOUT advancing any cursor (the
// invariant that only commit_write_slot advances the guard-visible cursor
// is preserved; the reserved span becomes a gap reused by the next writer).
// release_write_lock is ownership-checked (it revalidates internally), so a
// lock usurped mid-window is left untouched.  The normal path disarms right
// after commit_write_slot, which has then either released the lock or
// determined it is the usurper's.
class HeldWriteSlotReleaser {
 public:
  HeldWriteSlotReleaser(Stripe* stripe, const Volume::WriteSlot& slot)
      : _stripe(stripe), _slot(slot) {}
  HeldWriteSlotReleaser(const HeldWriteSlotReleaser&) = delete;
  HeldWriteSlotReleaser& operator=(const HeldWriteSlotReleaser&) = delete;
  ~HeldWriteSlotReleaser() {
    if (_armed && _slot.holds_write_lock && _stripe->mmap_directory) {
      _stripe->mmap_directory->release_write_lock(_slot.write_token);
    }
  }
  void disarm() { _armed = false; }

 private:
  Stripe* _stripe;
  const Volume::WriteSlot _slot;
  bool _armed = true;
};
}  // namespace

// Write-behind (issue #43; VolumeConfig::write_behind,
// doc/design/writer-admission-control.md).  Called by both public commit
// wrappers AFTER the commit has returned: the stripe mutex and, in
// multi-process mode, the cross-process write lock are released, so the
// call can hold up only the calling thread.  Readers never come here
// (invariant 1 is untouched).  The document is already published; this
// only asks the kernel to start writing its pages now instead of leaving
// them for the flusher.  It is not a durability point (the data sync of
// invariant 2 is sync_on_write's fsync, before the insert), and a range
// the stripe has since wrapped over costs one redundant write-back at
// worst.  SYNC_FILE_RANGE_WRITE does not wait for the write to complete,
// but it submits the I/O from this thread, so the block layer holds the
// thread back while the device queue is full or blk-wbt is throttling
// writes for the sake of reads: that is the admission control.
//
// The range ends at the last page boundary at or before the document's end:
// the page the document ends in is shared with the next document (with the
// tail fill, the zeros from the cursor on; either way, the next document
// starts inside it).  Starting that page's write-back now would write it
// twice, and on devices with stable pages (T10-PI / integrity, some RAID)
// the next writer's pwrite into it would wait for that write-back while
// holding the stripe mutex and the cross-process write lock.  It is
// written back with the next document's range instead (whose start page it
// is), or by the flusher, so every page is started once.
void Volume::start_write_behind(const WrittenRange& range) {
  if (!_config.write_behind || range.length == 0) {
    return;
  }
  const uint64_t end = (range.offset + range.length) & ~(kTailFillPage - 1);
  if (end <= range.offset) {
    return;
  }
  const uint64_t length = end - range.offset;
  if (s_write_behind_for_test) {
    s_write_behind_for_test(range.offset, length);
  }
#ifdef __linux__
  const auto t0 = std::chrono::steady_clock::now();
  const int rc =
      ::sync_file_range(_fd, static_cast<off_t>(range.offset),
                        static_cast<off_t>(length), SYNC_FILE_RANGE_WRITE);
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  if (rc == 0) {  // not on a file system that refuses it (EINVAL, ESPIPE)
    _write_behind_ranges.fetch_add(1, std::memory_order_relaxed);
    _write_behind_ns.fetch_add(static_cast<uint64_t>(ns),
                               std::memory_order_relaxed);
  }
#endif
}

std::expected<void, CacheError> Volume::commit_write(
    Stripe* stripe, const CacheKey& key, std::span<const std::byte> header,
    std::span<const std::byte> content, uint64_t handle_generation) {
  // The handle's Stripe* is only good while the stripe generation the
  // handle was created in is alive: count this call in, then check (see
  // _handle_calls in volume.hpp).  A refused commit writes nothing.
  const HandleCall call(*this);
  if (!call.admitted(handle_generation)) {
    return make_unexpected(CacheError::Closed);
  }
  WrittenRange written;
  bool restart = false;
  auto result =
      commit_write_impl(stripe, key, header, content, &written, &restart);
  if (restart) {  // at most once: the second attempt cannot ask again
    result = commit_write_impl(stripe, key, header, content, &written, nullptr);
  }
  start_write_behind(written);  // stripe mutex released by now
  return result;
}

std::expected<void, CacheError> Volume::commit_write_impl(
    Stripe* stripe, const CacheKey& key, std::span<const std::byte> header,
    std::span<const std::byte> content, WrittenRange* written, bool* restart) {
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  // Build only the document's head (fixed header + header bytes, checksum
  // over header bytes + content).  The content goes to the file straight from
  // the caller's buffer behind it, never copied into one contiguous document:
  // at 2 MiB that copy and the fresh heap buffers it faulted in were most of
  // an insert (issue #16).
  //
  // A small object is still filled from ONE contiguous buffer by one pwrite:
  // below this size copying it behind the head costs less than a second
  // write syscall does (4 KiB objects measurably).  The head is then built
  // with room for the content, so the fold-in below does not reallocate.
  // `tail` is what goes to the file behind doc_head, empty once folded in.
  constexpr size_t kCoalesceMaxBytes = size_t{64} * 1024;
  const bool coalesce = content.size() <= kCoalesceMaxBytes;
  auto doc_head = DocumentBuilder()
                      .set_key(key)
                      .set_header(header)
                      .set_type(Document::Type::SingleFrag)
                      .enable_checksum(true)
                      .build_head(content, coalesce ? content.size() : 0);

  if (doc_head.empty()) {
    return make_unexpected(CacheError::InvalidArgument);
  }

  size_t doc_size = doc_head.size() + content.size();

  std::span<const std::byte> tail = content;
  if (coalesce) {
    doc_head.insert(doc_head.end(), content.begin(), content.end());
    tail = {};
  }

  std::unique_lock lock(stripe->mutex);

  // Allocate the write slot via the shared lease-gated helper
  // (write-lock handling, capacity checks, lease gate, eviction/wrap,
  // offset reservation — identical at both commit sites by construction).
  auto slot_res = allocate_write_slot(stripe, doc_size);
  if (!slot_res) {
    return make_unexpected(slot_res.error());
  }
  const WriteSlot slot = *slot_res;
  // Pass stamp: part of the same pwrite as the document header (design
  // 5.1(2)).
  patch_pass_stamp(doc_head, slot.pass);
  patch_fill_serial(doc_head, slot.fill_serial);
  uint64_t write_offset = slot.write_offset;
  // Release the held lock on any unexpected unwind before commit_write_slot
  // (see HeldWriteSlotReleaser above).
  HeldWriteSlotReleaser slot_releaser(stripe, slot);

  // F6 TEST SEAM: freeze the writer inside the reservation-to-pwrite tear
  // window -- the byte range is reserved (multi-process: the write lock is
  // STILL HELD) but the guard-visible cursor has NOT advanced, so a concurrent
  // reader probing a phase-ABA survivor in the reserved span must miss.
  if (s_write_tear_gate_for_test) {
    s_write_tear_gate_for_test(slot.write_offset, slot.new_write_pos);
  }

  // Write data: the head, then the tail behind it.  F6: the cross-process
  // write lock is STILL HELD across this pwrite (released by
  // commit_write_slot below, after the fill completes) -- no peer can
  // allocate an overlapping range, and the guard-visible cursor is advanced
  // only once the bytes exist.
  // The tail fill's zeros go behind the document in the same write (see
  // Volume::kTailFillPage); none for a small document.
  const size_t tail_fill =
      slot.fill_end != 0
          ? static_cast<size_t>(slot.fill_end - (write_offset + doc_size))
          : 0;
#ifdef _WIN32
  auto map_result = _mapped_file->map_region(write_offset, doc_size + tail_fill,
                                             MappedFile::MapMode::ReadWrite);
  int fill_error = EIO;
  bool flushed = true;
  if (map_result) {
    fill_error = static_cast<int>(
        std::max<int64_t>(-fill_write_length(write_offset, doc_size), 0));
  }
  if (fill_error == 0 && !fill_mapped({.to = map_result->data(),
                                       .head = doc_head,
                                       .tail = tail,
                                       .zeros = tail_fill})) {
    fill_error = EIO;
  }
  if (fill_error == 0 && _config.sync_on_write) {
    flushed = !_mapped_file->sync(*map_result, MappedFile::SyncMode::Sync);
  }
  if (map_result) {
    _mapped_file->unmap_region(*map_result);
  }
#else
  int fill_error = 0;
  if (slot.fill_end != 0) {
    const std::array<std::span<const std::byte>, 3> fill_parts{
        std::span<const std::byte>(doc_head), tail,
        std::span<const std::byte>(kZeroPage.data(), tail_fill)};
    fill_error = pwritev_parts(_fd, fill_parts, write_offset);
  } else {
    const std::array<std::span<const std::byte>, 2> fill_parts{
        std::span<const std::byte>(doc_head), tail};
    fill_error = pwrite_parts(_fd, fill_parts, write_offset);
  }
#endif
  const bool fill_ok = fill_error == 0;
  // The disk is full: go on in the blocks this stripe already has.  The wrap
  // runs under the locks this write holds; the slot then goes back unfilled
  // and the write starts over, once, at the beginning of the ring.
  if (restart != nullptr &&
      wrap_on_full_disk(stripe, slot, doc_size, fill_error)) {
    [[maybe_unused]] const auto released =
        commit_write_slot(stripe, slot, /*fill_ok=*/false);
    slot_releaser.disarm();
    *restart = true;
    return make_unexpected(CacheError::Busy);  // the caller retries
  }
  // The range for the write-behind (VolumeConfig::write_behind), started by
  // commit_write once the stripe mutex is released.  Large documents only;
  // the document's own bytes (start_write_behind drops its last, shared
  // page).
  if (fill_ok && doc_size > kTailFillAboveBytes) {
    *written = WrittenRange{write_offset, doc_size};
  }

  // F6: advance the guard-visible write cursor to cover the completed fill
  // and release the cross-process write lock.  On a mid-pwrite usurp this
  // returns Busy (lock is the usurper's) and we skip the insert -- though our
  // already-landed pwrite may have torn the usurper's span (detectable-only
  // residual; see commit_write_slot); on fill failure it advances nothing and
  // we surface IoError below.
  //
  // The pass the document is written in, taken while the write lock (or,
  // single-process, the stripe mutex alone) still excludes every wrap: the
  // one wrap fence of this commit.  From commit_write_slot on, a wrap can
  // run -- in another process at once, in this one while the mutex is
  // released for the flush -- and refill the bytes just written; every
  // publish round below checks it first.
  const StripeSnapshot snap_at_commit = snapshot(stripe);
  auto committed = commit_write_slot(stripe, slot, fill_ok);
  slot_releaser.disarm();  // lock released (or usurped) by commit_write_slot
  if (!committed) {
    return make_unexpected(committed.error());
  }
  if (!fill_ok) {
    return make_unexpected(CacheError::IoError);
  }

  // Durability flush (sync_on_write).  POSIX only: on Windows the data
  // region was already flushed via MappedFile::sync right after the memcpy
  // in the fill block above.
  //
  // OUTSIDE both the cross-process write lock (released by
  // commit_write_slot above) and the stripe mutex: the flush is device
  // latency (milliseconds on a busy device), and under those locks every
  // writer of the stripe -- other processes' writers, this process's writer
  // threads -- serializes behind it, feeding the write-lock escalation
  // budget.  The stripe mutex is re-taken for the election + insert below,
  // which re-synchronizes this writer with same-process peers exactly as it
  // already does with cross-process peers (the write lock was released
  // before the insert before this change too).
  //
  // ORDERING INVARIANT (power loss), unchanged: the flush must complete
  // before the DIRECTORY INSERT below.  A directory entry may only ever be
  // published after the document bytes it points at are durable, so an
  // entry that survives a power loss always points at durable data.  Do not
  // move it past the insert.  The cursor advance above, however, needs only
  // the COMPLETED pwrite (F6: the bytes exist, read-coherent in the page
  // cache), not the flush -- with sync_on_write off the cursor already
  // advances over merely-pwritten bytes and durability is the periodic
  // sync's job.  See the durability contract on sync_directory().
  if (_config.sync_on_write) {
#ifndef _WIN32
    // While the mutex is released a wrap can run: the stripe's tail may
    // then overwrite the bytes just written, and the election below could
    // point a newer live entry of this key at them.  The first publish
    // round's wrap fence (snap_at_commit) gives up then.
    lock.unlock();
    const bool flushed = flush_data();
    lock.lock();
#endif
    if (!flushed) {
      // Not durable, so not published: the bytes stay dead space, like any
      // fill whose insert never ran, and the key keeps what it had.
      return make_unexpected(CacheError::IoError);
    }
  }

  // Calculate offset relative to stripe start for directory entry
  if (write_offset < stripe->offset) {
    return make_unexpected(CacheError::InternalError);
  }
  uint64_t relative_offset = write_offset - stripe->offset;
  if (relative_offset + doc_size > stripe->size) {
    return make_unexpected(CacheError::InternalError);
  }

  // Resolve the in-place-update election by FULL key before publishing.
  // A DirEntry only holds a 12-bit tag, so a same-tag entry may belong to a
  // DIFFERENT key colliding on (bucket, tag) — blindly updating it in place
  // silently destroys the victim's entry (its reads then key-verify-fail
  // into a clean NotFound).  Map each candidate's document header and
  // compare the stored first_key; only an entry proven to hold this key is
  // eligible for in-place update.  Runs under stripe->mutex AFTER
  // allocate_write_slot (no phase toggle can race the probe), costs one
  // 132-byte header map per same-tag candidate on the write path only —
  // the read path was already full-key-verified.
  //
  // Uniqueness (wrap retention, design section 4.6): the probe yields the
  // retained class too, so a rewrite of a key whose admitted entry is in the
  // previous pass ELECTS that entry and updates it in place (rule 1) -- a
  // current entry is preferred when both exist.  Every other same-key
  // entry, and every candidate whose document proves it dead (bad magic, or
  // a pass stamp its class contradicts), is cleared in the insert's own
  // seqlock bracket (rule 2): at most one entry resolves the key afterwards.
  //
  // CONDITIONAL publish (see PublishView), as in commit_alternate_write_once.
  // The election runs under the stripe mutex, which is per process, after
  // commit_write_slot released the cross-process write lock: another process
  // can publish or remove this key between the election and the insert.  An
  // insert against the election as it WAS would then land beside that
  // process's entry -- two live entries for one key, of which reads stop at
  // the first and the other stays shadowed until a third write.  So the
  // insert publishes only into a bucket that still holds what the election
  // saw; otherwise it publishes nothing and the election runs again against
  // the bucket as it is now.  The document is already written and durable,
  // and nothing in it depends on the election, so a new round re-elects and
  // publishes the same bytes; it does not write again.
  //
  // WHY IT TERMINATES (the alternate path's argument): a round is lost only
  // when another process completed an insert or a removal for this key's
  // bucket and tag since the round's election, or an entry the election's
  // snapshot did not admit became admissible.  Every lost round is paid for
  // by someone else's finished operation, and no lock is held across the
  // rounds' publishes that another writer would need to finish its own.
  //
  // BOUNDED like the alternate path's retries (kMaxStalePublishRetries,
  // with the same jittered backoff, slept with the stripe mutex released):
  // a writer that keeps losing on one hot key gives up as Busy and
  // publishes nothing, and the key holds what the faster writers
  // published.  A lost round here costs no space (the document is
  // published as is, not written again), so the bound is about latency:
  // the caller gets an answer.
  //
  // EVERY round first checks that no wrap has run since the commit
  // (snap_at_commit): the document's bytes belong to the pass they were
  // written in, and a wrap -- during the flush, or between rounds -- may
  // already be filling over them, after which an election could point a
  // newer live entry of this key at them.  Publishing nothing (Busy) then
  // is the outcome of any fill whose insert never ran.  The check runs
  // under the stripe mutex; one fence covers the commit through the last
  // publish.
  bool collision_evicted = false;
  bool bucket_full_evicted = false;
  unsigned stale_retries = 0;
  for (;;) {
    if (wrapped_since(stripe, snap_at_commit)) {
      return make_unexpected(CacheError::Busy);
    }
    uint64_t verified_offset = Directory::kNoVerifiedEntry;
    AdmitClass verified_cls = AdmitClass::kReject;
    std::array<uint64_t, Directory::kEntriesPerBucket> clear_offsets{};
    size_t clear_count = 0;
    // Every same-tag entry the election is handed, this key's and any
    // colliding foreign key's: what the conditional publish below compares
    // the bucket against.
    std::array<uint64_t, Directory::kEntriesPerBucket> seen_offsets{};
    size_t seen_count = 0;
    auto add_clear = [&](uint64_t off) {
      for (size_t i = 0; i < clear_count; ++i) {
        if (clear_offsets[i] == off) {
          return;
        }
      }
      if (clear_count < clear_offsets.size()) {
        clear_offsets[clear_count++] = off;
      }
    };
    const StripeSnapshot snap = snapshot(stripe);
    const bool probe_complete = writer_probe(
        stripe, key, snap,
        [&] {
          verified_offset = Directory::kNoVerifiedEntry;
          verified_cls = AdmitClass::kReject;
          clear_count = 0;
          seen_count = 0;
        },
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          // Recorded before anything can skip the entry: the publish must
          // know about every entry this election was shown, usable or not.
          bool already_seen = false;
          for (size_t i = 0; i < seen_count; ++i) {
            if (seen_offsets[i] == dir_entry.offset()) {
              already_seen = true;
              break;
            }
          }
          if (!already_seen && seen_count < seen_offsets.size()) {
            seen_offsets[seen_count++] = dir_entry.offset();
          }
          if (dir_entry.offset() == verified_offset) {
            return true;  // a retried scan re-yields the elected entry
          }
          auto region = _mapped_file->map_region(
              stripe->offset + dir_entry.offset(), Document::kHeaderSize,
              MappedFile::MapMode::ReadOnly);
          if (!region) {
            // A transient mapping failure proves nothing about the entry: keep
            // it (review N2).  Only a header that was actually read and failed
            // validation below is evidence that the entry is dead.
            return true;
          }
          const DocumentReader reader(kSharedMapping, *region);
          if (!reader.is_valid()) {
            // Bad magic / length: nothing any key can resolve through it.
            _mapped_file->unmap_region(*region);
            if (stripe->in_data_area(dir_entry.offset())) {
              add_clear(dir_entry.offset());
            }
            return true;
          }
          CacheKey stored_key = reader.first_key();
          // A document the entry does not bind is not the one its write
          // published (a taken-over holder's late fill): dead like a stale
          // survivor, whoever's key it carries.
          const bool stamp_ok =
              stamp_admits(stripe, snap, cls, reader.document()) &&
              entry_binds(dir_entry, reader.document());
          _mapped_file->unmap_region(*region);
          if (!stamp_ok) {
            add_clear(dir_entry.offset());  // a stale survivor, whoever's key
            return true;
          }
          if (stored_key != key) {
            return true;  // A live tag collision: another key's entry, keep it
          }
          if (verified_offset == Directory::kNoVerifiedEntry ||
              (cls == AdmitClass::kCurrent &&
               verified_cls != AdmitClass::kCurrent)) {
            if (verified_offset != Directory::kNoVerifiedEntry) {
              add_clear(verified_offset);  // a retained duplicate loses
            }
            verified_offset = dir_entry.offset();
            verified_cls = cls;
          } else {
            add_clear(dir_entry.offset());  // a duplicate
          }
          return true;
        });
    // A partial election could miss this key's live entry and publish a
    // second one beside it (the uniqueness rule above): writer_probe recovers
    // a stuck bucket and re-elects.  If even that fails, publish nothing: the
    // document stays unreachable, like any fill whose insert never ran.
    if (!probe_complete) {
      return make_unexpected(CacheError::Busy);
    }
    writer_seam(WriterSeam::kBeforePlainPublish);

    // Update directory: publishes the entry.  MUST stay after the
    // durability flush above; see the ordering-invariant comment there.
    StripeAdmission admission(*this, *stripe);
    bool insert_busy = false;
    bool insert_stale = false;
    const PublishView publish_view{
        std::span<const uint64_t>(seen_offsets.data(), seen_count)};
    if (stripe->insert(
            key, relative_offset, doc_size, verified_offset, &collision_evicted,
            &bucket_full_evicted, &admission,
            std::span<const uint64_t>(clear_offsets.data(), clear_count),
            &insert_busy, &publish_view, &insert_stale, slot.fill_serial)) {
      break;
    }
    if (insert_stale) {
      // The bucket changed since the election: elect again, up to the bound.
      if (stale_retries == kMaxStalePublishRetries) {
        return make_unexpected(CacheError::Busy);  // Nothing published
      }
      ++stale_retries;
      if (stale_retries > 1) {
        lock.unlock();
        stale_publish_backoff(stale_retries);
        lock.lock();
      }
      continue;
    }
    // A capped lock wait that gave up published nothing: the document stays
    // unreachable, like any fill whose insert never ran (the Busy above).
    return make_unexpected(insert_busy ? CacheError::Busy
                                       : CacheError::InternalError);
  }
  count_evictions(stripe, collision_evicted, bucket_full_evicted);

#ifdef _WIN32
  // Windows: the data region was flushed above, but dirty mapped-view pages
  // (the directory) are not covered by FlushFileBuffers alone — flush the
  // directory view too so sync_on_write covers the entry it just published.
  // Cost: a second FlushFileBuffers per put, and FlushViewOfFile spans the
  // whole directory region — acceptable because sync_on_write is already the
  // slow/durable path.  Best-effort: a failed flush leaves the entry to the
  // periodic sync_directory() pass.
  if (_config.sync_on_write && stripe->use_mmap_directory &&
      stripe->mmap_directory) {
    (void)_mapped_file->sync(stripe->mmap_directory->region(),
                             MappedFile::SyncMode::Sync);
  }
#endif

  // Update stats
  ++_writes;

  // Write-around: do NOT populate RAM cache on writes.
  // In multi-process mode, only the writing process would benefit;
  // other processes (e.g. nginx) would still hold stale RAM entries.
  // Reads populate the RAM cache on miss (see read_alternate_sync).
  //
  // Write-around still has to INVALIDATE, though.  This path publishes a head
  // carrying the Original id (DocumentBuilder's default), which is exactly the
  // (key, id) the RAM cache is keyed by — so a copy an earlier read left in
  // RAM now describes a superseded document, and both read paths would serve
  // it.  Same eviction, same post-publish ordering and the same reasoning as
  // in commit_alternate_write; see the full argument there.
  if (_ram_cache) {
    stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
    _ram_cache->remove(key, AlternateId::Original);
  }

  return {};
}

void Volume::publish_wrap_phase(Stripe* stripe, uint64_t new_pass) {
  // The GC phase new entries carry, DERIVED from the pass (phase = P & 1)
  // rather than toggled.  All directory entries of the previous pass then
  // carry the other phase, which is how admission tells the two passes
  // apart without touching a single entry: the O(1) flush of the
  // ATS-inspired design.
  //
  // INVARIANT (2-wrap phase ABA): the phase is a single bit, so an entry
  // that SURVIVES its bucket through TWO wraps of this stripe carries the
  // current phase again.  Two cases, both covered by admission:
  //
  // - Offset REUSED by a later pass: the entry aliases a DIFFERENT
  //   document.  The read path re-verifies the stored 256-bit first_key (a
  //   DirEntry carries only a 12-bit tag), so the aliased entry resolves to
  //   a clean miss or the correct live document; and any
  //   directory-reachable document is fully written and synced before its
  //   entry publishes (commit_write's ordering invariant).  Pinned by
  //   test_wrap_phase_aba.cpp (A)/(B).
  //
  // - Offset NOT reused (trailing-gap survivor, variable doc sizes): the
  //   entry points at INTACT bytes sitting AHEAD of the write cursor, which
  //   the plain forward fill later overwrites with no wrap event.  The
  //   positional leg of admission (Stripe::admit_position / admit_hop)
  //   rejects it.  Pinned by test_wrap_phase_aba.cpp (C)-(F).
  const bool phase = (new_pass & 1U) != 0;
  if (stripe->use_mmap_directory && stripe->mmap_directory) {
    stripe->mmap_directory->set_current_phase(phase);
  } else if (stripe->directory) {
    stripe->directory->set_current_phase(phase);
  }

  ++_evictions;
}

void Volume::patch_pass_stamp(std::span<std::byte> doc, uint64_t pass) {
  if (doc.size() < Document::kHeaderSize) {
    return;
  }
  const auto stamp = static_cast<uint32_t>(pass);
  std::memcpy(doc.data() + Document::kWriteSerialOffset, &stamp, sizeof(stamp));
}

void Volume::patch_fill_serial(std::span<std::byte> doc, uint16_t serial) {
  if (doc.size() < Document::kHeaderSize) {
    return;
  }
  const uint32_t stamp = serial;
  std::memcpy(doc.data() + Document::kFillSerialOffset, &stamp, sizeof(stamp));
}

bool Volume::stamp_admits(const Stripe* stripe, const StripeSnapshot& snap,
                          AdmitClass cls, const Document& doc) const {
  if (!stripe->retain) {
    return true;  // Flush mode: admission is position + key + CRC only.
  }
  // Stamp leg (design section 5.2): the pass the class implies, mod 2^32.
  // A survivor from two or more passes back carries an older stamp even
  // when every other leg passes (real bytes, same key, valid CRC).
  if (doc.write_serial !=
      static_cast<uint32_t>(Stripe::expected_pass(cls, snap))) {
    _stamp_rejections.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return true;
}

std::optional<BorrowEpoch> Volume::admit_document(const Stripe* stripe,
                                                  const StripeSnapshot& snap,
                                                  AdmitClass cls,
                                                  uint64_t relative_offset,
                                                  const Document& doc) const {
  if (cls == AdmitClass::kReject || !stamp_admits(stripe, snap, cls, doc)) {
    return std::nullopt;
  }
  // Exposure leg against the snapshot: a document whose chunk an advance
  // already crossed is no longer protected by any gate.  Evaluated with the
  // document's OWN pass, so a class misjudged from a snapshot that straddled
  // a wrap still gets the exact verdict (section 5.4).
  const BorrowEpoch epoch =
      borrow_epoch(stripe, Stripe::expected_pass(cls, snap), relative_offset);
  if (snap.gen > epoch.threshold) {
    return std::nullopt;
  }
  return epoch;
}

bool Volume::node_admissible_now(const Stripe* stripe, uint64_t relative_offset,
                                 const Document& doc) const {
  if (!stripe->in_data_area(relative_offset)) {
    return false;
  }
  const StripeSnapshot now = snapshot(stripe);
  if (!stripe->retain) {
    // Flush: a live node sits behind the cursor (invariant 9).
    return relative_offset < now.cursor_rel;
  }
  // The node's stamp names its class; the class's position leg decides.
  if (doc.write_serial == static_cast<uint32_t>(now.pass)) {
    return relative_offset < now.cursor_rel;
  }
  if (now.pass > 0 && doc.write_serial == static_cast<uint32_t>(now.pass - 1)) {
    return relative_offset >= now.frontier_rel;
  }
  return false;
}

uint64_t Volume::chunk_index_ceil(const Stripe* stripe, uint64_t abs_offset) {
  if (abs_offset <= stripe->data_offset || stripe->chunk_size == 0) {
    return 0;
  }
  const uint64_t rel = abs_offset - stripe->data_offset;
  const uint64_t t = (rel + stripe->chunk_size - 1) / stripe->chunk_size;
  return std::min<uint64_t>(t, stripe->chunks);
}

bool Volume::advance_frontier(Stripe* stripe, uint64_t pass, uint64_t from,
                              uint64_t to, bool episode) {
  if (to <= from) {
    return true;  // Already clean that far.
  }
  // Same Dekker shape as the wrap (proof at allocate_write_slot), quantified
  // per chunk (design section 5.1(3)): intent store -> loads of the counts
  // of chunks [from, to) and the lease -> G store -> intent clear, all
  // seq_cst.  A reader counts itself in its chunk, stamps the lease, loads
  // the intent, then loads G: either this gate sees its count and defers,
  // or the reader sees the intent (or the new G, which exposes its chunk)
  // and backs off.
  set_wrap_intent(stripe, true);
  writer_seam(WriterSeam::kAfterIntentSet);
  if (!lease_gate(stripe, static_cast<uint32_t>(from),
                  static_cast<uint32_t>(to), episode)) {
    set_wrap_intent(stripe, false);  // zero side effects
    return false;
  }
  writer_seam(WriterSeam::kAfterGatePassed);
  // Exposes chunks [from, to) of the previous pass to the forward fill.
  store_exposure_gen(stripe, pass * (uint64_t{stripe->chunks} + 1) + to);
  writer_seam(WriterSeam::kAfterEpochStore);
  set_wrap_intent(stripe, false);  // AFTER the G store (Dekker leg)
  _frontier_advances.fetch_add(1, std::memory_order_relaxed);
  return true;
}

std::optional<uint64_t> Volume::retention_prepare(
    Stripe* stripe, size_t doc_size, bool has_write_lock,
    const MmapDirectory::WriteLockToken& write_token, bool early_wrap) {
  const uint64_t n = stripe->chunks;
  const uint64_t data_area_start = stripe->data_offset;
  const uint64_t data_area_end = stripe->offset + stripe->size;
  // Adopt the SHARED G under the lock, never a process-local copy (S3):
  // any process that writes this stripe continues from what the last
  // writer published.  Readers clamp; so do we (f > N reads as N).
  const uint64_t gen = stripe->exposure_gen();
  uint64_t pass = gen / (n + 1);
  uint64_t f = std::min<uint64_t>(gen % (n + 1), n);

  // An early wrap that could not place its document would give up the rest
  // of the previous pass for nothing, so look at the borrows first.  Only a
  // look: the gate that protects them is the advance below, as always.
  if (early_wrap && !lease_gate(stripe, 0,
                                static_cast<uint32_t>(chunk_index_ceil(
                                    stripe, data_area_start + doc_size)),
                                /*episode=*/false)) {
    return std::nullopt;
  }

  if (early_wrap || doc_size > data_area_end - stripe->write_pos) {
    // WRAP.  Ungated: it overwrites nothing.  It makes the tail of the
    // previous pass (chunks >= f) unreachable -- by the exposure formula
    // that tail counts as exposed from now on, so a borrow held there sees
    // kTorn on its next renew (conservative, about one chunk per pass) --
    // while current-class borrows keep their thresholds, (P+1)(N+1)+c >=
    // the new G (test 2).  Still inside an intent window, so a reader
    // straddling it retries.
    // COMMITTED from the start (review R1): the retention wrap is ungated,
    // so the intent value names the target pass before the cursor drops.  A
    // writer that dies anywhere in this window leaves W at S with G still in
    // the old pass (F possibly at E) -- the next writer would then fill the
    // CURRENT pass at S under live borrows whose G verdict never moves.
    // Crash recovery completes the wrap instead (repair_wrap_state).
    mark_wrap_committed(stripe, pass + 1);
    writer_seam(WriterSeam::kAfterIntentSet);
    stripe->write_pos = data_area_start;
    // B3: the shared cursor drops to S inside the intent window (see the
    // flush-mode wrap for the full ordering argument).  A deferred first
    // advance below then leaves it at S, and the next writer retries the
    // advance instead of wrapping again.
    if (has_write_lock &&
        stripe->mmap_directory->revalidate_write_lock(write_token)) {
      stripe->mmap_directory->set_shared_write_pos(data_area_start);
    }
    writer_seam(WriterSeam::kWrapAfterCursor);
    ++pass;
    f = 0;
    publish_wrap_phase(stripe, pass);            // phase := P & 1, derived
    store_exposure_gen(stripe, pass * (n + 1));  // G := P(N+1): f = 0
    record_wrap(stripe);                         // telemetry
    writer_seam(WriterSeam::kAfterEpochStore);
    set_wrap_intent(stripe, false);
  }

  const uint64_t need = stripe->write_pos + doc_size;
  auto frontier_abs = [&](uint64_t fi) {
    return stripe->offset + stripe->frontier_rel_of(fi);
  };
  // MANDATORY advance (S2): exactly the chunks this document needs.  It is
  // the only step that runs the deferral episode (clock, published force
  // deadline, ceiling force); after an early wrap, which is optional, not
  // even this one does.
  if (need > frontier_abs(f)) {
    const uint64_t t = chunk_index_ceil(stripe, need);
    if (!advance_frontier(stripe, pass, f, t, /*episode=*/!early_wrap)) {
      if (!early_wrap) {  // else the full disk dropped the write
        _advances_deferred_by_lease.fetch_add(1, std::memory_order_relaxed);
        _writes_dropped_by_lease.fetch_add(1, std::memory_order_relaxed);
      }
      return std::nullopt;
    }
    f = t;
  }
  // EARLY advance (S1): keep at least Q/2 of clean runway ahead of the
  // fill, so a borrow burst shorter than writing Q/2 bytes never drops a
  // write.  A pure gate check: no deferral clock, no deadline, no force.
  if (f < n) {
    const uint64_t half = stripe->chunk_size / 2;
    if (frontier_abs(f) - need < half) {
      const uint64_t t = chunk_index_ceil(stripe, need + half);
      if (!advance_frontier(stripe, pass, f, t, /*episode=*/false)) {
        _early_advances_skipped.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  return pass;
}

uint16_t Volume::expected_retain_chunks() const {
  if (!_config.wrap_retention) {
    return 0;
  }
  const StripeGeometry geom =
      compute_stripe_geometry(_volume_size, _config.stripe_size, _config.tier);
  const uint64_t dir_bytes =
      stripe_directory_span(_mp_config.enabled, geom.directory_buckets);
  const uint64_t base = geom.base_stripe_size;
  const uint64_t area = base > dir_bytes ? base - dir_bytes : 0;
  return static_cast<uint16_t>(retention_geometry(area).chunks);
}

std::expected<WriteHandle, CacheError> Volume::write_alternate_sync(
    const CacheKey& key, AlternateId alternate_id, uint64_t content_length) {
  // The generation BEFORE the stripe: if a close() runs in between, the
  // handle carries the older generation and its commit is refused, never
  // the other way round (a stripe of the old generation paired with the
  // new value).  Under a Cache the gate already rules that out; a bare
  // Volume relies on this order.
  const uint64_t generation = stripe_generation();
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  // Same declared-length early reject as write_sync.
  if (_config.max_object_size > 0 && content_length > _config.max_object_size) {
    return make_unexpected(CacheError::ObjectTooLarge);
  }

  auto impl = std::make_shared<VolumeAlternateWriteHandleImpl>();
  impl->volume_raw = this;
  impl->volume_weak = weak_from_this();
  // Empty weak_ptr => no shared owner (constructed directly, not via
  // Cache::add_volume): nothing can free it behind our back, so the raw
  // pointer stands.
  impl->guarded = (impl->volume_weak.use_count() > 0);
  impl->stripe = stripe;
  impl->generation = generation;
  impl->key = key;
  impl->alternate_id = alternate_id;
  impl->expected_length = content_length;

  return WriteHandle(impl);
}

void Volume::set_commit_observer(WriteHandle& handle,
                                 std::weak_ptr<WriteCommitObserver> observer) {
  // Every handle a Volume hands out is a VolumeWriteHandleBase (see
  // write_sync / write_alternate_sync).
  if (handle._impl) {
    static_cast<VolumeWriteHandleBase*>(handle._impl.get())->commit_observer =
        std::move(observer);
  }
}

std::expected<void, CacheError> Volume::commit_alternate_write(
    Stripe* stripe, const CacheKey& key, AlternateId alternate_id,
    std::span<const std::byte> header, std::span<const std::byte> content,
    uint64_t handle_generation) {
  // As in commit_write: counted, then checked against the handle's stripe
  // generation, for the whole commit including its retries.
  const HandleCall call(*this);
  if (!call.admitted(handle_generation)) {
    return make_unexpected(CacheError::Closed);
  }
  // Two reasons to run an attempt again, and they are independent.
  //
  // (1) At most one WRAP restart: a wrap-raced write whose live chain became
  //     retained in that wrap (see commit_alternate_write_once) retries
  //     once, and the retry carries the chain forward.  That retry cannot
  //     ask for another: its head is retained or gone, and a carry never
  //     refuses its own links.
  //
  // (2) STALE-PUBLISH retries, up to kMaxStalePublishRetries.  An attempt
  //     resolves the key's chain under the stripe mutex, which is per
  //     process, and publishes after its data is written.  Another process
  //     can publish or remove the same key in between.  The attempt notices
  //     -- right after it holds the write lock, before it writes, or else
  //     at the publish itself (PublishView) -- publishes nothing, and is run
  //     again from the top: a fresh snapshot, a fresh walk, a fresh slot.
  //
  //     WHY THERE IS A BOUND.  A round lost at the publish has already
  //     written its whole document, which nothing will point at: dead
  //     space until the next wrap.  A writer that kept losing on one hot
  //     key would keep adding such documents, moving the wrap closer and
  //     evicting unrelated entries early.  So the retries back off (the
  //     first runs at once, later ones after a jittered, growing sleep, so
  //     that writers of one key stop meeting in lockstep), and past the
  //     bound the write reports Busy and publishes nothing, like a capped
  //     lock wait: the key holds what the faster writers published, and
  //     the caller may write again.  A writer goes stale once per other
  //     directory change to its key that lands in its window, so the bound
  //     is far above what ordinary contention takes (in a burst of sixteen
  //     writers of one key, each loses at most the fifteen others' publishes
  //     plus the three-slot admission changes argued below).
  //     WHY IT TERMINATES EVEN WITHOUT THE BOUND.  A round is lost only
  //     when another process COMPLETED an insert or a removal for this
  //     key's bucket and tag since the round's probe, or when an entry the
  //     probe's snapshot did not admit became admissible -- at most the
  //     bucket's three other slots, each of which is in the next round's
  //     view.  Every lost round is therefore paid for by someone else's
  //     finished operation: the system as a whole always progresses, and
  //     with a finite set of writers each of them publishes.  The loop
  //     holds no lock between rounds (the stripe mutex and the write lock
  //     are released when an attempt returns), so a waiting writer, asleep
  //     or not, is never the reason another one cannot finish.
  //
  //     KNOWN LIMIT (wrap retention, rare).  A round that carries a
  //     RETAINED chain forward copies it before its allocation, and that
  //     allocation may move the frontier over the retained head.  If the
  //     round's publish is then refused although the head's entry is still
  //     in the bucket -- an unseen same-tag entry appeared: a colliding
  //     foreign key published in the window, or a stale entry the cursor
  //     advance made admissible -- the next round's probe no longer admits
  //     the head, sees no key, and writes a fresh chain WITHOUT the carry.
  //     The retained alternates are then dropped (a cache loss, re-created
  //     on demand; never a wrong serve).  Carry rounds are deliberately NOT
  //     exempt from the unseen-entry rule: the far likelier unseen entry is
  //     this key's own, published by another process, and publishing beside
  //     it is the second head this loop exists to prevent.  Closing the
  //     limit needs the retry to keep the verified offset and the copied
  //     carry across rounds.
  //
  //     The two interact in one corner: a stale-publish retry that follows
  //     a wrap restart runs with allow_restart == false, so a SECOND wrap
  //     inside that attempt takes the link-refusal path (a fresh chain; the
  //     retained one is orphaned) instead of carrying it forward.  That is
  //     the pre-existing outcome for a write that wraps twice.
  bool allow_restart = true;
  unsigned stale_retries = 0;
  WrittenRange written;
  std::expected<void, CacheError> result;
  for (;;) {
    bool restart = false;
    bool stale_publish = false;
    written = {};
    result = commit_alternate_write_once(stripe, key, alternate_id, header,
                                         content, allow_restart, &restart,
                                         &stale_publish, &written);
    if (restart) {
      allow_restart = false;
      continue;
    }
    if (stale_publish) {
      if (stale_retries == kMaxStalePublishRetries) {
        result = make_unexpected(CacheError::Busy);  // Nothing published
        break;
      }
      ++stale_retries;
      _alternate_publish_retries.fetch_add(1, std::memory_order_relaxed);
      stale_publish_backoff(stale_retries);  // No lock is held here.
      continue;
    }
    break;
  }
  start_write_behind(written);  // stripe mutex released by now
  return result;
}

void Volume::stale_publish_backoff(unsigned retries) {
  if (retries <= 1) {
    return;
  }
  thread_local uint64_t t_backoff_state = checksum_revalidation_seed();
  uint64_t x = t_backoff_state;
  x ^= x << 13U;
  x ^= x >> 7U;
  x ^= x << 17U;
  t_backoff_state = x;
  const uint64_t ceiling_us = uint64_t{1} << std::min(retries - 1, 8U);
  wait_detail::sleep_for(
      std::chrono::microseconds((x >> 32U) % (ceiling_us + 1)));
}

uint64_t Volume::carry_byte_budget(const Stripe* stripe,
                                   uint64_t new_doc_size) const {
  const uint64_t area = stripe->size - stripe->data_start_rel();
  const uint64_t new_aligned = (new_doc_size + 7U) & ~uint64_t{7};
  if (new_aligned >= area) {
    return 0;
  }
  // A / 8 bounds the stall and the retained bytes one carry can expose; one
  // maximum-size object bounds the copy on large stripes.  Both are far
  // above a PageSpeed chain (tens to hundreds of KiB) at the default
  // geometry (32 MiB stripes: 4 MiB).
  uint64_t budget = area / 8;
  if (_config.max_object_size > 0) {
    budget = std::min<uint64_t>(budget, _config.max_object_size);
  }
  return std::min(budget, area - new_aligned);
}

Volume::CarryPlan Volume::carry_retained_chain(
    const Stripe* stripe, const CacheKey& key, const StripeSnapshot& snap,
    std::span<const CarrySource> chain, uint8_t write_id,
    uint64_t new_doc_size) const {
  CarryPlan plan;
  if (!stripe->retain || snap.pass == 0 || chain.empty()) {
    return plan;
  }
  auto align8 = [](uint64_t n) { return (n + 7U) & ~uint64_t{7}; };

  // Candidates, in walk order (newest first): the FIRST copy of every id
  // except the one being written.  A later copy of an id is a shadow no
  // reader selects, and every copy of write_id is superseded by this write.
  std::array<size_t, Document::kMaxChainTraversalDepth> cand{};
  size_t n = 0;
  std::bitset<256> seen;
  seen.set(write_id);
  for (size_t i = 0; i < chain.size() && n < cand.size(); ++i) {
    if (seen.test(chain[i].id)) {
      continue;
    }
    seen.set(chain[i].id);
    cand[n++] = i;
  }
  if (n == 0) {
    return plan;
  }

  // Caps.  At most kMaxAlternates - 1 nodes (the new head is the last id a
  // key may hold) and carry_byte_budget() bytes.  Priority: the Original
  // (AlternateId 0, the one every client can take, and in the PageSpeed
  // shape the OLDEST node, so plain newest-first would drop it first), then
  // newest first.  What does not fit is dropped and counted.
  const uint64_t budget = carry_byte_budget(stripe, new_doc_size);
  constexpr size_t kMaxCarried = Document::kMaxAlternates - 1;
  std::array<bool, Document::kMaxChainTraversalDepth> keep{};
  uint64_t planned = 0;
  size_t kept = 0;
  auto consider = [&](size_t c) {
    const uint64_t sz = align8(chain[cand[c]].len);
    if (kept < kMaxCarried && sz <= budget - planned) {
      keep[c] = true;
      planned += sz;
      ++kept;
    } else {
      ++plan.dropped;
    }
  };
  size_t original = n;
  for (size_t c = 0; c < n; ++c) {
    if (chain[cand[c]].id == static_cast<uint8_t>(AlternateId::Original)) {
      original = c;
      break;
    }
  }
  if (original < n) {
    consider(original);
  }
  for (size_t c = 0; c < n; ++c) {
    if (c != original) {
      consider(c);
    }
  }

  // Copy the kept nodes out of the mapping, DEEPEST first: in the new slot
  // they then lie oldest-lowest, so every rebuilt link points downward
  // (Stripe::admit_hop) exactly as in a chain written node by node.
  //
  // Exposure (the retention rule that a borrow is never served from bytes
  // the forward fill may overwrite) applies to this copy like to any read:
  // the bytes are read with plain loads while holding no borrow, so after
  // ALL copies an acquire fence pins those loads ahead of one fresh G load,
  // and a node whose chunk G has since exposed is discarded -- an advance
  // publishes G BEFORE any pwrite into the chunk it exposes, so a copy
  // judged unexposed was taken from intact bytes.  The CRC re-check on the
  // copy is the backstop (and catches power-loss damage).  Under the stripe
  // mutex nothing in this process can advance; a peer writer can.
  struct Copied {
    size_t start;
    uint64_t rel;
  };
  std::array<Copied, Document::kMaxChainTraversalDepth> copied{};
  size_t copied_n = 0;
  plan.bytes.reserve(planned);
  const auto want_stamp = static_cast<uint32_t>(snap.pass - 1);
  if (kept != 0) {
    carry_seam(CarrySeam::kSourcesChosen);
  }
  for (size_t c = n; c-- > 0;) {
    if (!keep[c]) {
      continue;
    }
    const CarrySource& src = chain[cand[c]];
    if (src.len < Document::kHeaderSize || !stripe->in_data_area(src.rel) ||
        src.len > stripe->size - src.rel) {
      ++plan.dropped;
      continue;
    }
    auto region = _mapped_file->map_region(stripe->offset + src.rel, src.len,
                                           MappedFile::MapMode::ReadOnly);
    if (!region) {
      ++plan.dropped;
      continue;
    }
    const size_t start = plan.bytes.size();
    plan.bytes.resize(start + align8(src.len));  // zero padding
    std::memcpy(plan.bytes.data() + start, region->data(), src.len);
    [[maybe_unused]] const auto unmapped = _mapped_file->unmap_region(*region);

    const DocumentReader reader(
        std::span<const std::byte>(plan.bytes.data() + start, src.len));
    const Document& doc = reader.document();
    const bool ok =
        reader.is_servable() && doc.len == src.len &&
        doc.alternate_id == src.id && doc.write_serial == want_stamp &&
        doc.fill_serial == src.serial && reader.first_key() == key &&
        doc.verify_checksum(reader.payload());
    if (!ok) {
      plan.bytes.resize(start);
      ++plan.dropped;
      continue;
    }
    copied[copied_n++] = Copied{start, src.rel};
  }

  std::atomic_thread_fence(std::memory_order_acquire);
  const uint64_t gen = stripe->exposure_gen();
  bool any_exposed = false;
  for (size_t i = 0; i < copied_n; ++i) {
    if (gen > stripe->exposure_threshold(snap.pass - 1, copied[i].rel)) {
      any_exposed = true;
      break;
    }
  }
  if (!any_exposed) {
    plan.starts.reserve(copied_n);
    for (size_t i = 0; i < copied_n; ++i) {
      plan.starts.push_back(copied[i].start);
    }
    return plan;
  }
  // Rare (a peer advanced over part of the chain while we copied): keep
  // only the unexposed copies.
  std::vector<std::byte> kept_bytes;
  kept_bytes.reserve(plan.bytes.size());
  for (size_t i = 0; i < copied_n; ++i) {
    const size_t end =
        i + 1 < copied_n ? copied[i + 1].start : plan.bytes.size();
    if (gen > stripe->exposure_threshold(snap.pass - 1, copied[i].rel)) {
      ++plan.dropped;
      continue;
    }
    plan.starts.push_back(kept_bytes.size());
    kept_bytes.insert(
        kept_bytes.end(),
        plan.bytes.begin() + static_cast<ptrdiff_t>(copied[i].start),
        plan.bytes.begin() + static_cast<ptrdiff_t>(end));
  }
  plan.bytes = std::move(kept_bytes);
  return plan;
}

std::expected<void, CacheError> Volume::commit_alternate_write_once(
    Stripe* stripe, const CacheKey& key, AlternateId alternate_id,
    std::span<const std::byte> header, std::span<const std::byte> content,
    bool allow_restart, bool* restart, bool* stale_publish,
    WrittenRange* written_range) {
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  std::unique_lock lock(stripe->mutex);

  // FENCE DISCIPLINE (load-bearing).  ONE wrap-epoch sample, taken here --
  // before the probe below resolves ANY offset.  commit_header_rmw's contract
  // requires the sample to predate the resolution of every offset it is later
  // asked to store into, and this function resolves the whole chain during
  // the probe walk, i.e. BEFORE allocate_write_slot.  A fresh sample taken
  // after the allocation would fence out a wrap that happened inside our OWN
  // allocation, and the splice below could then store into freshly recycled
  // bytes.  The same sample fences the wrap-frontier link refusal further
  // down.  Never re-sample.
  const StripeSnapshot snap = snapshot(stripe);

  // Find the current head document offset
  uint64_t head_relative_offset = 0;
  std::bitset<256> unique_alternate_ids;
  bool key_exists = false;
  bool chain_truncated = false;
  bool cycle_detected = false;
  // True iff the walk saw the WHOLE chain, i.e. it ended on next == 0.  When
  // false the tail beyond the last visited node is not visible to us, so the
  // splice must not drop it.
  bool chain_fully_walked = false;

  // One entry per visited chain node, in walk order (head first).  This is
  // also the cycle-detection visited set: the walk stops on a repeated
  // offset, so it terminates on a cyclic chain without relying on the depth
  // cap.  The walk already loads exactly these three fields for the unique-id
  // count, so tracking them costs no extra I/O at any depth.  Deliberately
  // NOT zero-initialised: only slots [0, node_count) are ever read,
  // and every such slot was written by the walk below.
  struct ChainNode {
    uint64_t rel_offset;
    uint64_t next_rel;
    uint64_t link;  // the link to this node (Document::link_to)
    uint32_t len;   // Document::len (what a carry-forward copies)
    uint8_t id;
    AdmitClass cls;  // the node's admission class (a link may only target
                     // a current node: D5)
  };
  std::array<ChainNode, Document::kMaxChainTraversalDepth> nodes;
  size_t node_count = 0;

  // Resolve the head: every admitted same-key entry, by class.  Uniqueness
  // (design section 4.6): the write below updates the ELECTED entry in
  // place and clears every other same-key entry in the same seqlock
  // bracket, so at most one entry resolves the key afterwards.  A current
  // entry wins over a retained one (it is the newer version).  An entry
  // whose document carries this key but a stamp its class contradicts is a
  // stale survivor: never elected, always cleared.
  AdmitClass head_cls = AdmitClass::kReject;
  uint16_t head_serial = 0;  // the elected head entry's fill serial
  std::array<uint64_t, Directory::kEntriesPerBucket> clear_offsets{};
  size_t clear_count = 0;
  // Every same-tag entry this probe is handed -- this key's and any
  // colliding foreign key's.  Handed to the publish below, which refuses to
  // publish into a bucket that no longer matches it (PublishView).
  std::array<uint64_t, Directory::kEntriesPerBucket> seen_offsets{};
  size_t seen_count = 0;
  {
    struct HeadCandidate {
      uint64_t rel;
      AdmitClass cls;
      bool live;        // key matches AND stamp matches the class
      uint16_t serial;  // the entry's fill serial
    };
    std::array<HeadCandidate, Directory::kEntriesPerBucket> heads{};
    size_t head_count = 0;
    const bool probe_complete = writer_probe(
        stripe, key, snap,
        [&] {
          head_count = 0;
          seen_count = 0;
        },
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          // Recorded before anything can skip the entry: the publish must
          // know about every entry this probe was shown, usable or not.
          bool already_seen = false;
          for (size_t i = 0; i < seen_count; ++i) {
            if (seen_offsets[i] == dir_entry.offset()) {
              already_seen = true;
              break;
            }
          }
          if (!already_seen && seen_count < seen_offsets.size()) {
            seen_offsets[seen_count++] = dir_entry.offset();
          }
          // A version change may retry the scan: never record an entry
          // twice.
          for (size_t i = 0; i < head_count; ++i) {
            if (heads[i].rel == dir_entry.offset()) {
              return true;
            }
          }
          auto mdoc =
              map_document(*_mapped_file, stripe->offset + dir_entry.offset(),
                           Document::kHeaderSize, stripe->size, false);
          if (!mdoc) {
            return true;
          }
          const bool same_key = mdoc->reader.first_key() == key;
          // Not live either when the entry does not bind the document (see
          // entry_binds): such a head is cleared, never elected.
          const bool stamp_ok =
              stamp_admits(stripe, snap, cls, mdoc->reader.document()) &&
              entry_binds(dir_entry, mdoc->reader.document());
          _mapped_file->unmap_region(mdoc->region);
          if (same_key && head_count < heads.size()) {
            heads[head_count++] = {dir_entry.offset(), cls, stamp_ok,
                                   dir_entry.fill_serial()};
          }
          return true;
        });
    // A partial head election could fork the key's chain (see commit_write
    // and writer_probe).  Nothing is allocated or written yet.
    if (!probe_complete) {
      return make_unexpected(CacheError::Busy);
    }
    int elected = -1;
    for (size_t i = 0; i < head_count; ++i) {
      if (heads[i].live &&
          (elected < 0 || (heads[i].cls == AdmitClass::kCurrent &&
                           heads[elected].cls != AdmitClass::kCurrent))) {
        elected = static_cast<int>(i);
      }
    }
    for (size_t i = 0; i < head_count; ++i) {
      if (static_cast<int>(i) != elected) {
        clear_offsets[clear_count++] = heads[i].rel;
      }
    }
    if (elected >= 0) {
      key_exists = true;
      head_relative_offset = heads[elected].rel;
      head_cls = heads[elected].cls;
      head_serial = heads[elected].serial;
    }
  }

  if (key_exists) {
    // Count unique alternate IDs in the chain (duplicates don't count
    // toward the limit — they arise from concurrent nginx writes).
    uint64_t current_rel = head_relative_offset;
    uint64_t current_offset = stripe->offset + current_rel;
    AdmitClass node_cls = head_cls;  // each hop re-derives it
    // The link the walk followed to the current node; the head is bound by
    // its directory entry instead (the election checked entry_binds).
    std::optional<uint64_t> followed_link;
    while (current_offset != 0 &&
           node_count < Document::kMaxChainTraversalDepth) {
      // Cycle guard.  O(d^2) compares with d <= 128 (1-8 in steady state) on
      // an array already in cache — nanoseconds, and it is what makes the
      // splice's "the successor is a descendant in an ACYCLIC walk" argument
      // hold.  (Hops only go downward now, so a cycle can only come from a
      // corrupt chain; the guard stays as defence in depth.)
      bool repeat = false;
      for (size_t i = 0; i < node_count; ++i) {
        if (nodes[i].rel_offset == current_rel) {
          repeat = true;
          break;
        }
      }
      if (repeat) {
        cycle_detected = true;
        break;
      }

      auto doc = map_document(*_mapped_file, current_offset,
                              Document::kHeaderSize, stripe->size, false);
      if (!doc) break;
      if (!stamp_admits(stripe, snap, node_cls, doc->reader.document()) ||
          (followed_link &&
           !doc->reader.document().bound_by_link(*followed_link))) {
        _mapped_file->unmap_region(doc->region);
        // A stale node ends the VISIBLE chain -- for every reader, and for
        // good: a stamp that contradicts its class never matches again.  So
        // does a node the link does not bind (another fill's bytes at the
        // offset the link names): its serial never changes back.
        current_offset = 0;
        chain_fully_walked = true;
        break;
      }

      unique_alternate_ids.set(doc->reader.document().alternate_id);
      const uint64_t next_link = doc->reader.document().next_alternate_offset;
      const uint64_t next_offset = Document::link_offset(next_link);
      nodes[node_count] =
          ChainNode{current_rel,
                    next_offset,
                    doc->reader.document().link_to(current_rel),
                    doc->reader.document().len,
                    static_cast<uint8_t>(doc->reader.document().alternate_id),
                    node_cls};
      ++node_count;
      _mapped_file->unmap_region(doc->region);

      if (next_offset == 0) {
        current_offset = 0;
        chain_fully_walked = true;
        break;
      }
      node_cls = stripe->admit_hop(next_offset, current_rel, node_cls, snap);
      if (node_cls == AdmitClass::kReject) {
        // An inadmissible link ends the visible chain for every reader, and
        // stays inadmissible: a current hop must point downward (static), a
        // retained one at or beyond F (which only grows within a pass).  So
        // the walk HAS seen the whole chain any reader can reach -- which
        // is also how a corrupt cyclic link is terminated without ever
        // being followed.
        current_offset = 0;
        chain_fully_walked = true;
        break;
      }
      current_rel = next_offset;
      current_offset = stripe->offset + next_offset;
      followed_link = next_link;
    }

    // Detect truncated traversal: the loop exited because node_count hit the
    // limit while there were still more nodes to visit.  A detected cycle
    // counts as truncated too — before the cycle guard existed such a chain
    // spun to the cap and landed here, and the heal below is what breaks it.
    if ((current_offset != 0 &&
         node_count >= Document::kMaxChainTraversalDepth) ||
        cycle_detected) {
      chain_truncated = true;
    }
  }

  // Depth high-water mark: recorded for EVERY alternate write, including the
  // ones rejected below — a rejected write is exactly when the operator most
  // needs the number.
  cas_max_counter(_alternate_max_chain_depth, node_count);

  const auto write_id = static_cast<uint8_t>(alternate_id);

  // Chain reset at the traversal boundary (the backstop).  When the walk
  // could not see the whole chain AND every node it did see carries the id we
  // are about to write, all of them are superseded copies of this write, so
  // starting a fresh chain loses nothing a reader could reach: nodes past the
  // cap are already invisible to every walk (readers use the same cap), and a
  // cycle's nodes are all accounted for.  Without this, a key whose splices
  // were deferred often enough becomes permanently unwritable.  Deliberately
  // NOT extended to multi-id chains: those may hide reachable distinct
  // alternates behind the cap, and dropping them is a data loss the caller
  // never asked for -- they still get TooManyAlternates.
  //
  // Independent of the unlink kill switch: this is a safety valve, not the
  // optimization.
  bool chain_reset = false;
  if (chain_truncated) {
    if (unique_alternate_ids.count() == 1 &&
        unique_alternate_ids.test(write_id)) {
      chain_reset = true;
      chain_truncated = false;
    }
  }

  // A retained head is never linked (D5).  Instead this write CARRIES the
  // retained chain forward: its other alternates are rewritten as
  // current-pass documents in this write's own slot, below the new head
  // (carry_retained_chain; design section 4.5).  The carry is bounded by
  // its own count and byte caps and never fails the write, so the old
  // chain's length and alternate count cannot make it fail (review N3).
  const bool carry_forward =
      stripe->retain && key_exists && head_cls == AdmitClass::kRetained;

  // Reject if the chain was too long to fully traverse
  if (chain_truncated && !carry_forward) {
    return make_unexpected(CacheError::TooManyAlternates);
  }

  // Check unique alternate count limit
  if (!carry_forward &&
      unique_alternate_ids.count() >= Document::kMaxAlternates) {
    return make_unexpected(CacheError::TooManyAlternates);
  }

  // ---- Plan the unlink of superseded same-id nodes -----------------------
  //
  // Re-recording an alternate id prepends a new document; without this the
  // superseded copy stays linked forever and the physical chain grows with
  // every refresh until the traversal cap wedges the key.  The plan is the
  // standard delete-all-matching pass over a singly linked list, computed
  // from the walk above (no extra I/O): the new head links to the first
  // surviving node, and each surviving node that is followed by a run of
  // superseded ones is repointed past that run.
  //
  // Two cases, and only the second one costs anything:
  //   * the superseded node is the current head (always, for the dominant
  //     "one id, re-recorded" shape) — handled entirely at BUILD time by
  //     stamping a different next offset into the new document.  Zero extra
  //     I/O, zero extra stores, no new failure mode.
  //   * the superseded node sits mid-chain (multi-id keys) — needs the
  //     in-place repoint, which happens AFTER the new head is published.
  //
  // Ordering is load-bearing: publish first, splice second.  Before the
  // splice a reader sees [new, .., P, S, ..]; after it, [new, .., P, S.next,
  // ..].  Both are well-formed.  The reverse order opens a window in which
  // the id has no reachable version at all.  Deliberately NOT
  // zero-initialised: only slots [0, repoint_count) are ever read,
  // and every such slot was written by the planner below.
  struct PendingRepoint {
    uint64_t pred_rel;      // predecessor, relative to the stripe
    uint64_t new_next;      // what its next_alternate_offset must become
    uint8_t pred_id;        // identity check for commit_header_rmw
    uint32_t shadow_count;  // superseded nodes this store removes
  };
  std::array<PendingRepoint, Document::kMaxChainTraversalDepth> repoints;
  size_t repoint_count = 0;
  uint64_t shadows_unlinked_at_publish = 0;
  uint64_t shadows_deferred = 0;

  // A link carries its target's fill serial (Document::make_link); the
  // head's is the one its entry binds (the election checked entry_binds).
  uint64_t new_next_offset =
      key_exists ? Document::make_link(head_relative_offset, head_serial) : 0;

  if (chain_reset || carry_forward) {
    // A carry-forward links after the allocation, to the carried copies in
    // this slot.  Superseded copies of write_id are simply not carried: the
    // unlink is free there, and there is nothing to splice.
    new_next_offset = 0;
  } else if (_config.unlink_superseded_alternates && key_exists &&
             node_count > 0) {
    // Index of the first surviving (non-superseded) node, and the shadows
    // ahead of it that the build-time splice removes for free.
    size_t first_keeper = node_count;
    for (size_t i = 0; i < node_count; ++i) {
      if (nodes[i].id != write_id) {
        first_keeper = i;
        break;
      }
    }

    if (first_keeper == node_count) {
      // Every visible node is superseded.  Dropping them all is only safe
      // when the walk reached the real end of the chain; otherwise the
      // invisible tail would go with them.
      if (chain_fully_walked) {
        new_next_offset = 0;
        shadows_unlinked_at_publish = node_count;
      } else {
        shadows_deferred += node_count;
      }
    } else {
      if (first_keeper > 0) {
        // The head (and possibly a run behind it) is superseded: link the new
        // document straight past it.  Re-validate the hop the same way the
        // walk did; it passed moments ago under this lock and the cursor has
        // not moved, so a failure here means something is wrong and we fall
        // back to today's plain prepend.
        if (nodes[first_keeper].cls == AdmitClass::kCurrent) {
          new_next_offset = nodes[first_keeper].link;
          shadows_unlinked_at_publish = first_keeper;
        } else {
          shadows_deferred += first_keeper;
        }
      }

      // Mid-chain runs: repoint each surviving node past the superseded nodes
      // that follow it.  Built front-to-back, and executed in that order (see
      // repoint_chain_link's ordering invariant).
      size_t prev_keeper = first_keeper;
      for (size_t i = first_keeper + 1; i <= node_count; ++i) {
        const bool is_keeper = (i < node_count && nodes[i].id != write_id);
        if (!is_keeper && i < node_count) {
          continue;  // still inside a run of superseded nodes
        }
        const size_t run = i - prev_keeper - 1;  // shadows since prev_keeper
        if (run > 0) {
          if (i < node_count) {
            repoints[repoint_count++] = PendingRepoint{
                nodes[prev_keeper].rel_offset, nodes[i].link,
                nodes[prev_keeper].id, static_cast<uint32_t>(run)};
          } else if (chain_fully_walked) {
            // Trailing run: terminate the chain at the last survivor.  Only
            // safe when the walk saw the end of the chain.
            repoints[repoint_count++] = PendingRepoint{
                nodes[prev_keeper].rel_offset, 0, nodes[prev_keeper].id,
                static_cast<uint32_t>(run)};
          } else {
            shadows_deferred += run;
          }
        }
        prev_keeper = i;
      }
    }

    // A cycle means our notion of "predecessor" is unreliable, so no in-place
    // store may run.  (Unreachable today: a detected cycle is treated as a
    // truncated walk above, which either heals or rejects before we get here.
    // Kept because the splice's no-cycle-created proof depends on it.)
    if (cycle_detected) {
      for (size_t i = 0; i < repoint_count; ++i) {
        shadows_deferred += repoints[i].shadow_count;
      }
      repoint_count = 0;
    }
  }

  // Get current time for last_access
  auto now = std::chrono::system_clock::now();
  auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now.time_since_epoch())
                    .count();

  // Build the document with alternate chain fields
  auto doc_data = DocumentBuilder()
                      .set_key(key)
                      .set_header(header)
                      .set_content(content)
                      .set_type(Document::Type::SingleFrag)
                      .set_alternate_id(static_cast<uint8_t>(alternate_id))
                      .set_next_alternate_offset(new_next_offset)
                      .set_hit_count(0)
                      .set_last_access(now_ms)
                      .enable_checksum(true)
                      .build();

  if (doc_data.empty()) {
    return make_unexpected(CacheError::InvalidArgument);
  }

  const size_t doc_size = doc_data.size();

  // ---- Carry the retained chain forward (wrap retention, R4) -------------
  //
  // The slot this write fills is [carried nodes, oldest first][new head]:
  // ONE reservation, ONE pwrite, ONE directory insert.  Crash safety falls
  // out of that shape.  Until the insert publishes the new head, the only
  // entry for the key is the retained head, and the carried copies are
  // unreferenced bytes; after it, the new head and every carried node are
  // durable (the insert runs after the fill and, with sync_on_write, after
  // its fsync -- invariant 2).  So a crash at any step leaves either the
  // old retained chain or the new complete chain resolvable, never a
  // published prefix of the new one.  The carried copies sit in the runway
  // like any fill: no reader can admit them before the cursor covers them
  // (F6) and the entry names them.
  CarryPlan carry;
  std::vector<std::byte> slot_bytes;  // the carry, then the head
  size_t head_pos = 0;                // the head's start inside the slot
  if (carry_forward) {
    std::array<CarrySource, Document::kMaxChainTraversalDepth> sources{};
    for (size_t i = 0; i < node_count; ++i) {
      sources[i] = CarrySource{nodes[i].rel_offset, nodes[i].len, nodes[i].id,
                               Document::link_serial(nodes[i].link)};
    }
    carry = carry_retained_chain(
        stripe, key, snap,
        std::span<const CarrySource>(sources.data(), node_count), write_id,
        doc_size);
    carry_seam(CarrySeam::kSourcesCopied);
    if (!carry.starts.empty()) {
      slot_bytes = std::move(carry.bytes);
      head_pos = slot_bytes.size();  // 8-aligned: every carried node is
      slot_bytes.insert(slot_bytes.end(), doc_data.begin(), doc_data.end());
    }
  }
  const std::span<std::byte> fill = slot_bytes.empty()
                                        ? std::span<std::byte>(doc_data)
                                        : std::span<std::byte>(slot_bytes);
  const std::span<std::byte> head_doc = fill.subspan(head_pos, doc_size);

  // Allocate the write slot via the shared lease-gated helper
  // (write-lock handling, capacity checks, lease gate, eviction/wrap,
  // offset reservation — identical at both commit sites by construction).
  auto slot_res = allocate_write_slot(stripe, fill.size());
  if (!slot_res) {
    return make_unexpected(slot_res.error());
  }
  const WriteSlot slot = *slot_res;
  // Pass stamp: part of the same pwrite as the document (design 5.1(2)).
  patch_pass_stamp(head_doc, slot.pass);
  patch_fill_serial(head_doc, slot.fill_serial);
  uint64_t write_offset = slot.write_offset;
  // Release the held lock on any unexpected unwind before commit_write_slot
  // (see HeldWriteSlotReleaser at commit_write).
  HeldWriteSlotReleaser slot_releaser(stripe, slot);

  // ---- Has the key changed while this write waited for the lock? ---------
  //
  // The chain was resolved before the write lock was asked for, and under
  // contention most of a write's time is spent waiting for it -- behind the
  // very writers that change the key.  So look again now, before anything
  // is written: one lock-free probe of the key's bucket.  If the verified
  // head is gone, or a same-tag entry is there that the first probe did not
  // see, this attempt is already stale: give the reserved slot back
  // unfilled (the cursor has not moved; commit_write_slot releases the
  // write lock and publishes nothing) and let the caller resolve again.  A
  // lost round then costs a chain walk instead of a written document.
  //
  // This is an optimisation of the common case, not the guarantee: a change
  // that lands after this look is caught by the conditional publish below.
  // It runs only where a wrong "stale" answer costs nothing but the round:
  //
  //   * ONLY FOR AN ABSENT KEY OR A CURRENT HEAD.  The probe hands over
  //     admitted entries only, and a RETAINED head stops being admitted as
  //     soon as the frontier passes it -- which this attempt's own
  //     allocation may just have done.  The look would then call the head
  //     gone, and the next round, unable to see the key at all, would write
  //     a fresh chain and drop the retained alternates this round has
  //     already copied for its carry.  The publish has no such problem (it
  //     finds the verified entry by offset, whatever its class), so a round
  //     with a retained head goes straight to it.  A current head cannot
  //     lose admission short of a wrap: the cursor only grows within a
  //     pass, and a frontier advance touches the retained class alone.
  //   * not when this attempt's own allocation wrapped the stripe -- the
  //     wrap changes how every entry is admitted, and the wrap paths below
  //     decide what to do about that;
  //   * not when the probe could not complete (the bucket's contents are
  //     then unknown; the publish decides);
  //   * not when the slot cannot be given back (its cursor advance was
  //     published at the reservation; test seam only).
  if (slot.deferred_publish && !wrapped_since(stripe, snap) &&
      (!key_exists || head_cls == AdmitClass::kCurrent)) {
    const StripeSnapshot recheck = snapshot(stripe);
    bool verified_still_there = !key_exists;
    bool unseen_entry = false;
    const bool recheck_complete = writer_probe(
        stripe, key, recheck,
        [&] {
          verified_still_there = !key_exists;
          unseen_entry = false;
        },
        [&](const DirEntry& dir_entry, AdmitClass /*cls*/) {
          if (key_exists && dir_entry.offset() == head_relative_offset) {
            verified_still_there = true;
            return true;
          }
          bool seen = false;
          for (size_t i = 0; i < seen_count; ++i) {
            if (seen_offsets[i] == dir_entry.offset()) {
              seen = true;
              break;
            }
          }
          if (!seen) {
            unseen_entry = true;
          }
          return true;
        });
    if (recheck_complete && (!verified_still_there || unseen_entry)) {
      // Releases the write lock and publishes nothing; a Busy (usurped
      // lock) changes nothing for the retry, which re-acquires it.
      [[maybe_unused]] const auto released =
          commit_write_slot(stripe, slot, /*fill_ok=*/false);
      slot_releaser.disarm();
      *stale_publish = true;
      return make_unexpected(CacheError::Busy);
    }
  }

  // Link the carried nodes now that their offsets are known: head -> newest
  // carried -> ... -> oldest -> 0, every hop downward inside this slot, so
  // the whole chain lies in ONE pass (D5) and no link names a byte outside
  // the reservation.  They take this pass's stamp like the head.
  const size_t carried_nodes = carry.starts.size();
  if (carried_nodes != 0 && write_offset >= stripe->offset) {
    const uint64_t base_rel = write_offset - stripe->offset;
    for (size_t i = 0; i < carried_nodes; ++i) {
      const std::span<std::byte> node = fill.subspan(carry.starts[i]);
      patch_pass_stamp(node, slot.pass);
      patch_fill_serial(node, slot.fill_serial);
      const uint64_t next =
          i == 0 ? 0
                 : Document::make_link(base_rel + carry.starts[i - 1],
                                       slot.fill_serial);
      std::memcpy(node.data() + Document::kNextAlternateOffsetPos, &next,
                  sizeof(next));
    }
    const uint64_t head_next = Document::make_link(
        base_rel + carry.starts[carried_nodes - 1], slot.fill_serial);
    std::memcpy(head_doc.data() + Document::kNextAlternateOffsetPos, &head_next,
                sizeof(head_next));
  }

  // WRAP-FRONTIER LINK REFUSAL.  The offset we stamped as this document's
  // next_alternate_offset was resolved before the allocation.  Allocating can
  // WRAP the stripe (its own or a peer's), and a wrap is the only way
  // behind-cursor bytes get reused — so on a moved epoch that offset may name
  // bytes the ring is refilling right now.  Linking to it would publish a
  // pointer into a document that is about to become someone else's: the
  // positional hop guard rejects it only until the cursor passes it again,
  // after which walks follow it into foreign or cyclic territory.
  //
  // Refuse the link instead: zero the field in the buffer before the fill, so
  // this write starts a FRESH chain.  The pre-wrap nodes are orphaned, which
  // is the honest outcome — the ring has already begun overwriting them.  The
  // epoch compare is exactly equivalent to "a wrap happened" in both
  // directions (only allocate_write_slot's wrap branch moves the count or the
  // phase), so it cannot spuriously discard a healthy chain.
  //
  // NOT gated by the unlink kill switch: this is a safety guard, and the
  // unlink makes its precondition MORE likely (a spliced head points further
  // back, i.e. at the bytes a wrap recycles first).  The two ship together.
  // Wrap retention (S6, D5): links never cross a pass.  Refuse the link
  // when the allocation wrapped (the pass P moved -- never compare the
  // frontier: an advance does not recycle behind-cursor bytes) or when the
  // head it would point at is a RETAINED document of the previous pass.  A
  // retained head is never linked, so a fixed-size new head that lands on
  // the old head's offset cannot form a self-loop (test 9).
  //
  // A carry-forward write refuses nothing: its links point only into its
  // own slot, and its copies were validated before the allocation (a wrap
  // inside that allocation cannot reach bytes already copied out).
  const bool wrap_raced_write =
      !carry_forward && (wrapped_since(stripe, snap) ||
                         (key_exists && head_cls != AdmitClass::kCurrent));
  // A refusal is only COUNTED when the stamped link was actually live
  //: new_next_offset is still the value the planner stamped into the
  // document, and it is already 0 when there was no pre-wrap chain to orphan
  // -- the first write of a key, a chain reset, or the planner itself
  // choosing a fresh chain.  Zeroing an already-zero field refuses nothing,
  // so those wrap-raced writes are ordinary wraps, not wrap-race events.
  const bool link_refused = wrap_raced_write && new_next_offset != 0;
  // Wrap retention: the wrap did not destroy that chain, it made it
  // RETAINED.  Give the slot back unfilled (the cursor never moved past it,
  // F6) and let the caller retry once: the retry sees a retained head and
  // carries the chain forward instead of orphaning it.
  if (link_refused && allow_restart && stripe->retain &&
      slot.deferred_publish) {
    // Releases the write lock and publishes nothing; a Busy (usurped lock)
    // changes nothing for the retry, which re-acquires it.
    [[maybe_unused]] const auto released =
        commit_write_slot(stripe, slot, /*fill_ok=*/false);
    slot_releaser.disarm();
    *restart = true;
    return make_unexpected(CacheError::Busy);  // the caller retries
  }
  if (wrap_raced_write) {
    std::memset(head_doc.data() + Document::kNextAlternateOffsetPos, 0,
                sizeof(uint64_t));
    // Every offset resolved during the walk is suspect for the same reason,
    // so no in-place splice may run either.  (repoint_chain_link's fence
    // would reject them anyway; dropping the plan here saves the syscalls.)
    // Neither shadow counter moves, including any deferral the planner had
    // already recorded: the refusal detaches the WHOLE old chain, so nothing
    // is left linked (not a deferral) and nothing was spliced (not the
    // mechanism working).
    repoint_count = 0;
    shadows_unlinked_at_publish = 0;
    shadows_deferred = 0;
  }

  // F6 TEST SEAM: freeze inside the reservation-to-pwrite tear window (see
  // commit_write for the full note).
  if (s_write_tear_gate_for_test) {
    s_write_tear_gate_for_test(slot.write_offset, slot.new_write_pos);
  }

  // Write data.  F6: the cross-process write lock is STILL HELD across this
  // pwrite (released by commit_write_slot below, after the fill completes).
  // If the fill fails, the reserved region becomes a harmless "gap" (the cursor
  // is NOT advanced past it), reclaimed at the next wrap-around.
  // Tail fill, as in commit_write (see Volume::kTailFillPage).
  const size_t tail_fill =
      slot.fill_end != 0
          ? static_cast<size_t>(slot.fill_end - (write_offset + fill.size()))
          : 0;
#ifdef _WIN32
  auto map_result = _mapped_file->map_region(
      write_offset, fill.size() + tail_fill, MappedFile::MapMode::ReadWrite);
  int fill_error = EIO;
  bool flushed = true;
  if (map_result) {
    fill_error = static_cast<int>(
        std::max<int64_t>(-fill_write_length(write_offset, fill.size()), 0));
  }
  if (fill_error == 0 && !fill_mapped({.to = map_result->data(),
                                       .head = fill,
                                       .tail = {},
                                       .zeros = tail_fill})) {
    fill_error = EIO;
  }
  if (fill_error == 0 && _config.sync_on_write) {
    flushed = !_mapped_file->sync(*map_result, MappedFile::SyncMode::Sync);
  }
  if (map_result) {
    _mapped_file->unmap_region(*map_result);
  }
#else
  int fill_error = 0;
  if (slot.fill_end != 0) {
    const std::array<std::span<const std::byte>, 2> fill_parts{
        std::span<const std::byte>(fill),
        std::span<const std::byte>(kZeroPage.data(), tail_fill)};
    fill_error = pwritev_parts(_fd, fill_parts, write_offset);
  } else {
    const std::array<std::span<const std::byte>, 1> fill_parts{
        std::span<const std::byte>(fill)};
    fill_error = pwrite_parts(_fd, fill_parts, write_offset);
  }
#endif
  const bool fill_ok = fill_error == 0;
  // The disk is full, as in commit_write_impl.  Starting over also resolves
  // the chain again, which the wrap made retained (or, in flush mode, gone).
  if (allow_restart &&
      wrap_on_full_disk(stripe, slot, fill.size(), fill_error)) {
    [[maybe_unused]] const auto released =
        commit_write_slot(stripe, slot, /*fill_ok=*/false);
    slot_releaser.disarm();
    *restart = true;
    return make_unexpected(CacheError::Busy);  // the caller retries
  }
  // The range for the write-behind, as in commit_write: the whole slot
  // (carried nodes and head, not the tail fill) when the head is a large
  // document.
  if (fill_ok && doc_size > kTailFillAboveBytes) {
    *written_range = WrittenRange{write_offset, fill.size()};
  }

  // F6: advance the guard-visible cursor + release the write lock now that
  // the fill is complete (Busy on a mid-pwrite usurp -> skip the insert;
  // IoError on fill failure).
  //
  // The pass the document is written in, taken while the write lock (or,
  // single-process, the stripe mutex alone) still excludes every wrap: the
  // wrap fence checked right before the publish below, as in commit_write.
  const StripeSnapshot snap_at_commit = snapshot(stripe);
  auto committed = commit_write_slot(stripe, slot, fill_ok);
  slot_releaser.disarm();  // lock released (or usurped) by commit_write_slot
  if (!committed) {
    return make_unexpected(committed.error());
  }
  if (!fill_ok) {
    return make_unexpected(CacheError::IoError);
  }

  // Durability flush (sync_on_write): POSIX only (Windows flushed the fill
  // region in the fill block above).  Outside the cross-process write lock,
  // as in commit_write, but -- unlike commit_write -- UNDER the stripe
  // mutex.  This commit's new head link and its post-publish splices were
  // planned from the chain under this mutex, and a removal of another
  // alternate of the key in this process changes only a link inside that
  // chain, which the conditional publish (it sees the bucket) cannot
  // detect: with the mutex released here, such a removal could complete in
  // the window and the publish below would link the removed alternate back
  // in after the removal returned success.  Holding the mutex makes this
  // process's removals wait.  ORDERING INVARIANT (power loss), unchanged:
  // the flush must complete before the directory insert below -- an entry
  // that survives a power loss must always point at durable data -- while
  // the cursor advance above needs only the completed pwrite.  See the
  // durability contract on sync_directory().
  if (_config.sync_on_write) {
#ifndef _WIN32
    // Another process can still wrap the stripe while this flush runs (the
    // write lock is released); the wrap fence before the publish below
    // covers it.
    const bool flushed = flush_data();
#endif
    if (!flushed) {
      return make_unexpected(CacheError::IoError);  // as in commit_write_impl
    }
  }

  if (carry_forward) {
    carry_seam(CarrySeam::kFilled);
  }

  // Calculate offset relative to stripe start
  if (write_offset < stripe->offset) {
    return make_unexpected(CacheError::InternalError);
  }
  const uint64_t relative_offset = write_offset - stripe->offset + head_pos;
  if (relative_offset + doc_size > stripe->size) {
    return make_unexpected(CacheError::InternalError);
  }
  writer_seam(WriterSeam::kBeforeAlternatePublish);
  // The wrap fence (snap_at_commit), with or without sync_on_write.  From
  // commit_write_slot on another process can wrap the stripe: its tail may
  // then overwrite the bytes just written, and updating the key's head in
  // place to them would leave the key pointing ahead of the new pass's
  // cursor (every alternate of the chain a miss) or, later, at that pass's
  // bytes.  Give up (Busy: the document stays unreachable, like any fill
  // whose insert never ran; the chain stays as it was).  Checked under the
  // stripe mutex, so no wrap of this process can follow it before the
  // insert; a peer's still can, the residual the insert's admission and
  // every read's checks resolve to a miss.
  if (wrapped_since(stripe, snap_at_commit)) {
    return make_unexpected(CacheError::Busy);
  }

  // Update directory to point to new head — publishes the entry.  MUST stay
  // after the durability flush above; see the ordering-invariant comment
  // there.
  // insert() uses its own per-bucket seqlock for synchronization.
  // head_relative_offset was verified by full first_key comparison in the
  // probe above, so only that entry may be updated in place — a same-tag
  // entry holding a colliding foreign key is preserved (or, full bucket,
  // evicted and counted).
  bool collision_evicted = false;
  bool bucket_full_evicted = false;
  //
  // B2a: the verified head is updated IN PLACE even when the link was
  // refused -- never inserted beside it with kNoVerifiedEntry, which would
  // leave the old head resolvable as a stale duplicate.  Every other
  // same-key entry found above is cleared in the same bracket.
  //
  // CONDITIONAL on the bucket still holding what the probe above saw.  The
  // chain this document links to was resolved before the allocation, under
  // a mutex no other process shares; if another process has since published
  // or removed this key, updating "the verified head" would not find it and
  // the entry would land BESIDE the key's real one -- two heads, of which
  // the next write keeps one and clears the other together with every
  // alternate only it held.  So: publish nothing, and let the caller
  // resolve again.
  StripeAdmission admission(*this, *stripe);
  bool insert_busy = false;
  bool insert_stale = false;
  const PublishView publish_view{
      std::span<const uint64_t>(seen_offsets.data(), seen_count)};
  if (!stripe->insert(
          key, relative_offset, doc_size,
          key_exists ? head_relative_offset : Directory::kNoVerifiedEntry,
          &collision_evicted, &bucket_full_evicted, &admission,
          std::span<const uint64_t>(clear_offsets.data(), clear_count),
          &insert_busy, &publish_view, &insert_stale, slot.fill_serial)) {
    if (insert_stale) {
      // Nothing was published and nothing below runs: no splice, no
      // counter, no write-behind for bytes nothing refers to.  The document
      // this attempt wrote stays behind as dead space until the stripe
      // wraps; the caller writes it again.  It is as reachable as the
      // document of a publish that gave up on a capped lock wait (below):
      // only through a stale same-tag entry already naming this offset.
      _alternate_publish_rewrites.fetch_add(1, std::memory_order_relaxed);
      *written_range = {};
      *stale_publish = true;
      return make_unexpected(CacheError::Busy);
    }
    // As in commit_write: a capped lock wait that gave up published nothing.
    return make_unexpected(insert_busy ? CacheError::Busy
                                       : CacheError::InternalError);
  }
  count_evictions(stripe, collision_evicted, bucket_full_evicted);

#ifdef _WIN32
  // Windows: flush the directory view so sync_on_write covers the entry it
  // just published (mirrors commit_write; see the cost note there).
  if (_config.sync_on_write && stripe->use_mmap_directory &&
      stripe->mmap_directory) {
    (void)_mapped_file->sync(stripe->mmap_directory->region(),
                             MappedFile::SyncMode::Sync);
  }
#endif

  ++_writes;

  // ---- Splice the superseded mid-chain nodes out (post-publish) ----------
  //
  // Best-effort by contract: the caller's document is already written and
  // published, so a failure here must never fail the write.  A store that is
  // fenced out (Busy) or a predecessor we cannot map simply leaves the
  // superseded node linked — which is exactly the behaviour of a binary
  // without this mechanism — and the next write retries the splice.  Count it
  // instead, so the degradation is visible rather than silent.
  //
  // Front-to-back (see repoint_chain_link): after each store the chain is a
  // valid, merely longer, list, so a crash or an abandoned pass anywhere in
  // here leaves a chain every reader can walk.
  for (size_t i = 0; i < repoint_count; ++i) {
    const PendingRepoint& r = repoints[i];
    auto res = repoint_chain_link(stripe, stripe->offset + r.pred_rel,
                                  static_cast<AlternateId>(r.pred_id), key,
                                  r.new_next, snap, /*blocking=*/false);
    if (res.has_value()) {
      shadows_unlinked_at_publish += r.shadow_count;
    } else {
      shadows_deferred += r.shadow_count;
    }
  }
  if (shadows_unlinked_at_publish != 0) {
    _alternate_shadows_unlinked.fetch_add(shadows_unlinked_at_publish,
                                          std::memory_order_relaxed);
  }
  if (shadows_deferred != 0) {
    _alternate_splice_deferred.fetch_add(shadows_deferred,
                                         std::memory_order_relaxed);
  }
  if (chain_reset) {
    _alternate_chain_resets.fetch_add(1, std::memory_order_relaxed);
  }
  if (link_refused) {
    // The wrap-frontier refusal: counted here, post-publish, so a
    // write that failed after zeroing the link never moves it -- the counter
    // means "a fresh chain was started because a wrap raced the write, and a
    // live pre-wrap chain was orphaned by it".
    _alternate_wrap_refusals.fetch_add(1, std::memory_order_relaxed);
  }
  if (carry_forward) {
    // Counted post-publish, like the refusal: a write that failed never
    // carried anything, and the retained chain is still where it was.
    if (carried_nodes != 0) {
      _alternates_carried_forward.fetch_add(carried_nodes,
                                            std::memory_order_relaxed);
      _alternate_carry_bytes.fetch_add(head_pos, std::memory_order_relaxed);
    }
    if (carry.dropped != 0) {
      _alternates_carry_dropped.fetch_add(carry.dropped,
                                          std::memory_order_relaxed);
    }
  }

  // ---- Invalidate the RAM copy this write supersedes (post-publish) ------
  //
  // Writes stay write-around: this does NOT populate the RAM cache (see the
  // rationale in commit_write).  But the version we just superseded may
  // already be IN it, put there by an earlier read — and read_alternate_sync
  // consults RAM after the selector picks, keyed by (key, selected id).  With
  // no eviction here, every later read of this id is a RAM hit returning the
  // superseded bytes: pinned, silent, and entirely unaffected by the chain
  // being correct on disk.
  //
  // ONE remove covers the whole write.  Every node this commit detached
  // carries OUR id by construction — the unlink planner only ever drops nodes
  // whose id equals write_id, and the single-id chain reset fires only when
  // every visible node is that same id — so they all share the (key, id) RAM
  // key with the version being superseded.
  //
  // ORDERING (load-bearing).  Both steps run AFTER the directory insert
  // published the new head, in this order: bump the stripe's remove
  // generation, then drop the entry.
  //
  // A lock-free reader that missed RAM copies the OLD document into RAM with
  // no stripe lock held, so its put may land at any point relative to us.  It
  // samples the remove generation before its probe and re-checks it in its
  // conditional put's predicate — evaluated under the same RAM-cache
  // write lock our remove takes — dropping the put at insert time when the
  // generation moved (the resurrection guard remove_sync and
  // remove_alternate_sync already rely on).  That closes both sides:
  //
  //   * a reader that sampled the generation BEFORE our bump either lands its
  //     put before our remove — we evict it — or after it, and then its put's
  //     predicate sees the bump and the put is never inserted;
  //   * a reader that sampled it AFTER our bump synchronizes-with that bump,
  //     and therefore with the publish sequenced before it, so its probe sees
  //     the NEW head and caches the NEW bytes.
  //
  // So no superseded copy SURVIVES: every stale put is either evicted by us
  // or rejected by its own author.  The mirror-image placement —
  // invalidating at the TOP of the function, where the remove paths put
  // their bump before the remove-ordering fix moved it after the mutation —
  // would instead leave a permanent one: a reader sampling between that bump
  // and the publish still walks the OLD chain, and nothing would ever reject
  // its stale put.  So this mirrors the removes' MECHANISM, not their position,
  // and follows the same "publish first, fix up second" rule as the splice
  // above.
  //
  // The reader-side half of this protocol is the conditional put:
  // the read path's predicate re-checks this generation while the RAM
  // cache holds the write lock that serializes our eviction, so a raced
  // put that lands after our eviction is rejected at insert time instead
  // of landing and then being withdrawn — and one that lands before it is
  // removed by that eviction.  No superseded copy OUTLIVES the
  // invalidation.  (Before the conditional put the guard was put-THEN-undo: the
  // raced put was withdrawn only after landing, so for the few instructions in
  // between the older bytes could be served to a third reader — a
  // transient, self-healing version dip.)  A generation bump that lands
  // inside the put's own critical section is still withdrawn, by the
  // reader's post-put re-check or by this eviction, whichever comes
  // first.
  //
  // What the generation alone does NOT buy is ORDER.  It moves here, after
  // the publish, so between the insert above and this bump a reader that
  // walked the OLD head and is copying the old bytes still passes its
  // generation re-check — and a put on an existing RAM entry replaces the
  // bytes in place.  If another reader has meanwhile read the NEW head from
  // disk and admitted it, the stale put replaces the newer copy and every
  // RAM hit until this eviction serves the superseded version: a served
  // version going backwards by one step, then healing (measured in CI as a
  // single 2207→2206 dip on a contended host; the window is the writer's
  // scheduling latency between the insert and this line).  Closing it from
  // this side would mean bumping BEFORE the publish as well, and a reader
  // sampling between that bump and the insert still walks the old chain, so
  // the window would only shrink.  It is closed on the reader's side
  // instead: the put's predicate also re-checks the key's directory bucket
  // version, which the insert above moved.  The concurrency case in
  // tests/integration/test_ram_alternate_invalidation.cpp asserts the
  // per-reader monotonicity the two re-checks buy together, and its
  // seam-driven case pins this exact window (WriterSeam::kAfterPublish).
  //
  // SCOPE: process-local, like the remove paths this follows.  The RAM cache
  // lives in this process's heap and remove_epoch is a process-local counter,
  // so a peer process that has the superseded version in ITS RAM cache is not
  // reached from here and keeps serving it.  That exposure is inherent to a
  // per-process RAM cache in front of a shared volume — it needs a shared
  // invalidation signal, not a commit-side eviction — and is unchanged by this
  // fix, which closes the single-process case completely.
  //
  // Sited after every early return, so a write that failed to publish never
  // evicts a RAM entry that is still the correct answer.
  //
  // A carry that DROPPED alternates (over its caps) detached other ids too,
  // so the one-id argument above does not cover it: evict the whole key,
  // same mechanism and order.  (The carried copies are byte-identical to
  // their sources, so evicting them costs a RAM miss, never correctness.)
  writer_seam(WriterSeam::kAfterPublish);
  if (_ram_cache) {
    stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
    if (carry.dropped != 0) {
      _ram_cache->remove_all(key);
    } else {
      _ram_cache->remove(key, alternate_id);
    }
  }

  return {};
}

std::expected<std::vector<AlternateInfo>, CacheError>
Volume::list_alternates_sync(const CacheKey& key) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Retry loop for torn/raced read handling.  Retries were historically
  // multi-process-only (only remote writers could race a read); readers now
  // take no stripe lock in ANY mode, so a local writer's wrap can race a
  // read the same way a remote one always could — checksum validation and
  // the wrap-epoch revalidation catch it and land here for another
  // attempt.
  uint32_t max_attempts = _mp_config.max_read_retries + 1;
  uint32_t publish_race_retries = 0;

  for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
    if (attempt > 0) {
      std::this_thread::yield();
    }

    // Lock-free read — readers take no stripe lock in any mode; see the
    // correctness note in read_sync().

    // Capture the wrap epoch so a wrap racing the walk is
    // detected.  This walk takes no borrow/lease (no handle escapes), so
    // without the check a mid-walk overwrite could yield AlternateInfo
    // built from freshly overwritten regions.
    const StripeSnapshot snap = snapshot(stripe);

    std::vector<AlternateInfo> alternates;
    std::expected<std::vector<AlternateInfo>, CacheError> result =
        make_unexpected(CacheError::NotFound);
    bool found_head = false;
    bool checksum_failed = false;
    bool chain_incomplete = false;

    // First, find the head document via directory probe
    ProbeRejects rejects;
    const bool probe_complete = stripe->probe_each(
        key, snap,
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          if (found_head) {
            return false;  // Already processing, stop iteration
          }

          uint64_t doc_offset = stripe->offset + dir_entry.offset();

          size_t alt_map_size =
              map_length_within(*stripe, doc_offset, dir_entry.approx_size());
          auto mapped = _mapped_file->map_region(doc_offset, alt_map_size,
                                                 MappedFile::MapMode::ReadOnly);
          if (!mapped) {
            return true;  // Continue to next candidate
          }

          DocumentReader reader(kSharedMapping, *mapped);
          if (!reader.is_valid()) {
            _mapped_file->unmap_region(*mapped);
            return true;  // Continue to next candidate
          }

          // Remap if approx_size underestimates actual document length
          if (reader.document().len > alt_map_size) {
            if (reader.document().len > stripe->size) {
              _mapped_file->unmap_region(*mapped);
              return true;  // Skip corrupted entry
            }
            _mapped_file->unmap_region(*mapped);
            alt_map_size = reader.document().len;
            mapped = _mapped_file->map_region(doc_offset, alt_map_size,
                                              MappedFile::MapMode::ReadOnly);
            if (!mapped) {
              return true;
            }
            reader = DocumentReader(kSharedMapping, *mapped);
            if (!reader.is_valid()) {
              _mapped_file->unmap_region(*mapped);
              return true;
            }
          }

          // Verify the key matches
          CacheKey stored_key = reader.first_key();
          if (stored_key != key ||
              !stamp_admits(stripe, snap, cls, reader.document()) ||
              !entry_binds(dir_entry, reader.document())) {
            _mapped_file->unmap_region(*mapped);
            return true;  // Continue to next candidate
          }

          // Skip checksum during chain enumeration — only header fields
          // are needed for AlternateInfo.

          // Found the head document - now traverse the chain
          found_head = true;
          uint64_t current_offset = doc_offset;
          size_t chain_depth = 0;
          AdmitClass node_cls = cls;  // each hop re-derives it
          // The link followed to the current node; the head is bound by
          // its entry (entry_binds, checked above).
          std::optional<uint64_t> followed_link;

          while (current_offset != 0 &&
                 chain_depth < Document::kMaxChainTraversalDepth) {
            constexpr size_t kInitialMapSize =
                Document::kHeaderSize + static_cast<size_t>(64 * 1024);
            auto doc = map_document(
                *_mapped_file, current_offset,
                map_length_within(*stripe, current_offset, kInitialMapSize),
                stripe->size, true);
            if (!doc) {
              chain_incomplete = true;
              break;
            }

            // Cross-key escape guard — see the identical check in
            // read_alternate_sync's walk.  Same for the pass stamp.
            if (doc->reader.first_key() != key || !doc->reader.is_servable() ||
                !stamp_admits(stripe, snap, node_cls, doc->reader.document()) ||
                (followed_link &&
                 !doc->reader.document().bound_by_link(*followed_link))) {
              _mapped_file->unmap_region(doc->region);
              chain_incomplete = true;
              break;
            }

            alternates.push_back(
                build_alternate_info(doc->reader, current_offset));

            // A link names its target's offset and fill serial: the next
            // node is used only if it is the document the link was made to.
            const uint64_t next_link =
                doc->reader.document().next_alternate_offset;
            const uint64_t next_offset = Document::link_offset(next_link);
            _mapped_file->unmap_region(doc->region);

            if (next_offset == 0) break;
            followed_link = next_link;
            node_cls = stripe->admit_hop(
                next_offset, current_offset - stripe->offset, node_cls, snap);
            if (node_cls == AdmitClass::kReject) break;
            ++chain_depth;
            current_offset = stripe->offset + next_offset;
          }

          // Check for potential chain corruption (cycle detection)
          if (chain_depth >= Document::kMaxChainTraversalDepth) {
            // Possible cycle — keep any alternates collected so far
            checksum_failed = true;  // Trigger retry if alternates empty
          }

          // Graceful degradation: if we collected valid alternates before
          // encountering corruption or chain incompleteness, return them.
          // Only fail if zero alternates were collected.
          if (!alternates.empty()) {
            result = std::move(alternates);
          } else if (chain_incomplete || checksum_failed) {
            // No alternates at all — mark for retry
            checksum_failed = true;
          }
          return false;  // Stop iteration
        },
        &rejects);

    // Bucket held past the seqlock wait budget: unknown, not a miss (see
    // read_sync).
    if (!found_head && !probe_complete) {
      return directory_busy();
    }

    // Publish-after-snapshot: the head moved under the probe (see
    // probe_raced_publish).  Not a miss -- try again with a fresh snapshot.
    if (!found_head && probe_raced_publish(stripe, rejects)) {
      extend_for_publish_race(max_attempts, publish_race_retries);
      continue;
    }

    // Discard and retry if a wrap raced the walk — the collected
    // AlternateInfo may describe overwritten regions.
    // Read-side acquire fence (see renew_read_lease): the walk copied
    // header bytes out of the live mmap with plain loads
    // (build_alternate_info; checksum is skipped during enumeration) and
    // takes no borrow, so no seq_cst RMW interposes between those copies
    // and this verdict — pin the copy loads ahead of the epoch load.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (result.has_value() && wrapped_since(stripe, snap)) {
      result = make_unexpected(CacheError::NotFound);
      checksum_failed = true;
    }

    if (result.has_value()) {
      return result;  // Got alternates (possibly partial), return them
    }
    if (!checksum_failed) {
      return result;  // NotFound or other non-retriable error
    }
    // Checksum failed with no usable alternates, retry if we have attempts left
  }

  // All retries exhausted with checksum failures — report corruption
  // rather than a misleading NotFound.
  return make_unexpected(CacheError::Corrupted);
}

std::expected<ReadHandle, CacheError> Volume::read_alternate_sync(
    const CacheKey& key, const StorageAlternateSelector& selector,
    const AlternateSelectionContext& ctx) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Retry loop for torn/raced read handling.  Retries were historically
  // multi-process-only (only remote writers could race a read); readers now
  // take no stripe lock in ANY mode, so a local writer's wrap can race a
  // read the same way a remote one always could — checksum validation and
  // the wrap-epoch revalidation catch it and land here for another
  // attempt.
  uint32_t max_attempts = _mp_config.max_read_retries + 1;
  uint32_t publish_race_retries = 0;

  bool saw_checksum_failure = false;

  for (uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
    if (attempt > 0) {
      std::this_thread::yield();
    }

    // Track hit recording info to defer until after the probe section
    // (record_hit() can trigger a synchronous HitTracker flush →
    // update_hit_count_sync → exclusive stripe->mutex; deferring keeps that
    // heavyweight path out of the hot probe window).
    bool should_record_hit = false;
    AlternateId hit_alt_id{};

    // Lock-free read — readers take no stripe lock in any mode; see the
    // correctness note in read_sync().

    // NOTE: RAM cache check moved to after selector picks the best
    // alternate (keyed by CacheKey + AlternateId).

    // Collect all alternates for selection
    std::vector<AlternateInfo> alternates;
    std::expected<ReadHandle, CacheError> result =
        make_unexpected(CacheError::NotFound);
    bool found_head = false;
    bool checksum_failed = false;
    bool chain_incomplete = false;
    bool epoch_changed = false;  // wrap raced the read

    // Snapshot the stripe at probe start (see read_sync).
    const StripeSnapshot snap = snapshot(stripe);
    // Resurrection guard (see Stripe::remove_epoch): captured before the
    // probe, re-checked in the RAM-cache put's predicate below and
    // once more after a put that inserted.
    const uint64_t remove_epoch_start =
        stripe->remove_epoch.load(std::memory_order_acquire);
    // Publish guard: the seqlock version of the key's directory bucket,
    // sampled in the same place and for the same reason — BEFORE the probe.
    // The remove generation above moves only AFTER a commit has published its
    // new head (see the invalidation at the end of
    // commit_alternate_write_once), so on its own it cannot tell a put made
    // against the chain as it stood BEFORE a publish from one made after: a
    // reader that walked the old head and is copying the old bytes while the
    // writer sits between its publish and its bump passes the generation
    // re-check, and its put then REPLACES a newer copy another reader already
    // admitted — a served version going backwards until the writer's
    // eviction heals it (a one-step dip, measured in CI).  The bucket version
    // moves AT the publish (the insert's seqlock bracket), so re-checking it
    // in the put's predicate rejects exactly those puts.  It only ever
    // advances, so a stamp taken pre-probe means "nothing in this bucket has
    // moved since we started looking"; once anything moves, the mismatch is
    // PERMANENT.  Taking a fresh reading at put time instead would reintroduce
    // exactly that window.  One acquire load of the word the probe below
    // loads next anyway.  In multi-process mode the same value is also
    // RAM-coherence gate (a): the stamp the entry is admitted with and every
    // RAM hit is validated against (gate (c) below), which extends the guard
    // to peer writers.
    const bool ram_coherence = ram_coherence_active(stripe);
    const uint32_t bucket_version_start = stripe->bucket_version(key);

    ProbeRejects rejects;
    const bool probe_complete = stripe->probe_each(
        key, snap,
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          if (found_head) {
            return false;
          }

          uint64_t doc_offset = stripe->offset + dir_entry.offset();

          const uint64_t head_map_size =
              map_length_within(*stripe, doc_offset, dir_entry.approx_size());
          auto mapped = _mapped_file->map_region(doc_offset, head_map_size,
                                                 MappedFile::MapMode::ReadOnly);
          if (!mapped) {
            return true;
          }

          DocumentReader reader(kSharedMapping, *mapped);
          if (!reader.is_valid()) {
            _mapped_file->unmap_region(*mapped);
            return true;
          }

          // If the directory's approx_size underestimates the actual document
          // length, remap with the correct size.  This can happen because
          // DirEntry encodes sizes in a compact format that caps at ~256KB.
          if (reader.document().len > head_map_size) {
            if (reader.document().len > stripe->size) {
              _mapped_file->unmap_region(*mapped);
              return true;  // Skip corrupted entry
            }
            _mapped_file->unmap_region(*mapped);
            mapped = _mapped_file->map_region(doc_offset, reader.document().len,
                                              MappedFile::MapMode::ReadOnly);
            if (!mapped) {
              return true;
            }
            reader = DocumentReader(kSharedMapping, *mapped);
            if (!reader.is_valid()) {
              _mapped_file->unmap_region(*mapped);
              return true;
            }
          }

          CacheKey stored_key = reader.first_key();
          if (stored_key != key ||
              !stamp_admits(stripe, snap, cls, reader.document()) ||
              !entry_binds(dir_entry, reader.document())) {
            _mapped_file->unmap_region(*mapped);
            return true;
          }

          // Skip checksum during chain enumeration — only the header fields
          // are needed to build AlternateInfo.  The selected alternate's
          // checksum is verified after selector picks it.

          // Found the head - traverse chain to collect all alternates
          found_head = true;
          uint64_t current_offset = doc_offset;
          size_t chain_depth = 0;

          // Store offsets (and each node's admission class) alongside
          // AlternateInfo for later retrieval
          std::vector<uint64_t> alternate_offsets;
          std::vector<AdmitClass> alternate_classes;
          // Each node's fill serial as the walk bound it (to its entry or
          // its link), so the selected node is re-read as the same document.
          std::vector<uint32_t> alternate_serials;
          AdmitClass node_cls = cls;  // each hop re-derives it
          // The link followed to the current node; the head is bound by
          // its entry (entry_binds, checked above).
          std::optional<uint64_t> followed_link;

          while (current_offset != 0 &&
                 chain_depth < Document::kMaxChainTraversalDepth) {
            constexpr size_t kInitialMapSize =
                Document::kHeaderSize + static_cast<size_t>(64 * 1024);
            auto doc = map_document(
                *_mapped_file, current_offset,
                map_length_within(*stripe, current_offset, kInitialMapSize),
                stripe->size, true);
            if (!doc) {
              chain_incomplete = true;
              break;
            }

            // Cross-key escape guard: the walk holds no lock.  The in-place
            // chain repoint (remove_alternate_sync) now stores
            // next_alternate_offset atomically under the write lock and this
            // hop reads it atomically (v6), so the pointer is never read TORN
            // -- but a lock-free walk can still follow a STALE pointer to a
            // node a peer has since wrapped over, landing on an in-bounds
            // document of a DIFFERENT key.  Never accept a node that does not
            // belong to this key — without this check such a walk could
            // enumerate (and later serve) another key's content.
            if (doc->reader.first_key() != key || !doc->reader.is_servable() ||
                !stamp_admits(stripe, snap, node_cls, doc->reader.document()) ||
                (followed_link &&
                 !doc->reader.document().bound_by_link(*followed_link))) {
              _mapped_file->unmap_region(doc->region);
              chain_incomplete = true;
              break;
            }

            alternates.push_back(
                build_alternate_info(doc->reader, current_offset));
            alternate_offsets.push_back(current_offset);
            alternate_classes.push_back(node_cls);
            alternate_serials.push_back(doc->reader.document().fill_serial);

            // A link names its target's offset and fill serial: the next
            // node is used only if it is the document the link was made to.
            const uint64_t next_link =
                doc->reader.document().next_alternate_offset;
            const uint64_t next_offset = Document::link_offset(next_link);
            _mapped_file->unmap_region(doc->region);

            if (next_offset == 0) break;
            followed_link = next_link;
            node_cls = stripe->admit_hop(
                next_offset, current_offset - stripe->offset, node_cls, snap);
            if (node_cls == AdmitClass::kReject) break;
            ++chain_depth;
            current_offset = stripe->offset + next_offset;
          }

          // Graceful degradation: if we collected valid alternates before
          // encountering chain_incomplete, checksum failure, or cycle
          // detection, proceed to selector with what we have. Only fail if zero
          // alternates.
          if (alternates.empty()) {
            if (chain_incomplete || checksum_failed) {
              checksum_failed = true;  // Trigger retry
            }
            _mapped_file->unmap_region(*mapped);
            return false;
          }

          // Use selector to choose the best alternate
          auto selected_idx = selector.select(alternates, ctx);
          if (!selected_idx.has_value()) {
            result = make_unexpected(CacheError::AlternateNotFound);
            _mapped_file->unmap_region(*mapped);
            return false;
          }

          // Bounds check on selected_idx (defensive programming)
          if (*selected_idx >= alternates.size() ||
              *selected_idx >= alternate_offsets.size()) {
            result = make_unexpected(CacheError::Corrupted);
            _mapped_file->unmap_region(*mapped);
            return false;
          }

          // Check RAM cache for the selected alternate.
          // When persistent mmap is active, RAM cache hits lose the file
          // offset (forcing writev instead of kernel sendfile).  Use a
          // size threshold: small entries benefit from RAM cache's fast
          // hashmap lookup; large entries benefit from sendfile zero-copy.
          // 32KB threshold: memcpy of <=32KB is ~2µs (negligible vs per-request
          // overhead), while memcpy of 1MB is ~100µs (dominates).
          static constexpr uint64_t kSendfileThreshold =
              static_cast<const uint64_t>(32 * 1024);
          AlternateId selected_alt_id = alternates[*selected_idx].id;
          uint64_t selected_content_len =
              alternates[*selected_idx].content_length;
          bool use_ram_cache =
              _ram_cache && (!_mapped_file->persistent_base() ||
                             selected_content_len <= kSendfileThreshold);
          if (use_ram_cache) {
            // RAM-coherence gate (c): same validation as read_sync's gate (d).
            // The explicit remove is redundant on the success path below (the
            // put_if re-stamps the entry anyway), but the disk read can still
            // fail into a retry, and leaving a known-stale entry behind for
            // that retry to find is exactly the bug.
            uint32_t stamp = 0;
            auto ram_data = _ram_cache->get(key, selected_alt_id,
                                            ram_coherence ? &stamp : nullptr);
            if (ram_data && ram_coherence &&
                stamp != stripe->bucket_version(key)) {
              _ram_cache->remove(key, selected_alt_id);
              _ram_coherence_rejections.fetch_add(1, std::memory_order_relaxed);
              ram_data.reset();
            }
            if (ram_data) {
              auto impl = std::make_shared<VolumeReadHandleImpl>();
              impl->ram_buffer = std::move(*ram_data);
              DocumentReader ram_reader(impl->ram_buffer);
              if (ram_reader.is_servable()) {
                bump_reads();
                should_record_hit = true;
                hit_alt_id = selected_alt_id;
                impl->is_ram_hit = true;
                impl->doc = ram_reader.document();
                impl->header_data = ram_reader.header();
                impl->content_data = ram_reader.content();
                result = ReadHandle(impl);
                _mapped_file->unmap_region(*mapped);
                return false;
              }
            }
          }

          // Read the selected alternate from disk
          uint64_t selected_offset = alternate_offsets[*selected_idx];

          // Check for integer overflow in map size calculation
          uint64_t content_len = alternates[*selected_idx].content_length;
          constexpr uint64_t kMapOverhead =
              Document::kHeaderSize + static_cast<size_t>(64 * 1024);
          if (content_len >
              std::numeric_limits<uint64_t>::max() - kMapOverhead) {
            result = make_unexpected(CacheError::Corrupted);
            _mapped_file->unmap_region(*mapped);
            return false;
          }
          uint64_t map_size = map_length_within(*stripe, selected_offset,
                                                content_len + kMapOverhead);

          auto selected_mapped = _mapped_file->map_region(
              selected_offset, map_size, MappedFile::MapMode::ReadOnly);
          if (!selected_mapped) {
            result = make_unexpected(CacheError::IoError);
            _mapped_file->unmap_region(*mapped);
            return false;
          }

          DocumentReader selected_reader(kSharedMapping, *selected_mapped);
          if (!selected_reader.is_valid()) {
            _mapped_file->unmap_region(*selected_mapped);
            _mapped_file->unmap_region(*mapped);
            result = make_unexpected(CacheError::Corrupted);
            return false;
          }
          // The allowance above covers the fixed header and up to 64 KiB of
          // header bytes; a document with more is longer than the mapping.
          // Map it again at its own length, as read_sync does, bounded by
          // the stripe.  Without this the payload is clamped to the short
          // mapping: the checksum fails on every attempt, or, unverified,
          // the header and content come back truncated.
          if (selected_reader.document().len > map_size) {
            const uint64_t doc_len = selected_reader.document().len;
            _mapped_file->unmap_region(*selected_mapped);
            if (doc_len > stripe->size) {
              _mapped_file->unmap_region(*mapped);
              result = make_unexpected(CacheError::Corrupted);
              return false;
            }
            map_size = doc_len;
            selected_mapped = _mapped_file->map_region(
                selected_offset, map_size, MappedFile::MapMode::ReadOnly);
            if (!selected_mapped) {
              result = make_unexpected(CacheError::IoError);
              _mapped_file->unmap_region(*mapped);
              return false;
            }
            selected_reader = DocumentReader(*selected_mapped);
            if (!selected_reader.is_valid()) {
              _mapped_file->unmap_region(*selected_mapped);
              _mapped_file->unmap_region(*mapped);
              result = make_unexpected(CacheError::Corrupted);
              return false;
            }
          }
          // Length or type fields that disagree: a miss, exactly as the chain
          // walk above and read_sync treat the same document.
          if (!selected_reader.is_servable()) {
            _mapped_file->unmap_region(*selected_mapped);
            _mapped_file->unmap_region(*mapped);
            result = make_unexpected(CacheError::NotFound);
            return false;
          }

          // Cross-key escape guard: the selected offset came from the
          // lock-free chain walk above, which a concurrent chain repoint may
          // have raced — never SERVE a document that does not belong to this
          // key.  Retry the whole attempt (the chain has changed under us).
          if (selected_reader.first_key() != key ||
              selected_reader.document().fill_serial !=
                  alternate_serials[*selected_idx]) {
            _mapped_file->unmap_region(*selected_mapped);
            _mapped_file->unmap_region(*mapped);
            checksum_failed = true;
            return false;
          }

          // Large-document readahead for the selected alternate — same
          // placement rule as read_sync(): the key has been re-verified, the
          // byte range is known, and the CRC pass below is the first content
          // touch.  See maybe_advise_readahead().
          const std::span<std::byte> selected_span =
              selected_mapped->first(std::min<size_t>(
                  selected_mapped->size(), selected_reader.document().len));
          maybe_advise_readahead(selected_offset, selected_span);

          // Verify checksum of selected alternate.  Skip it only if this
          // exact incarnation -- the token of the header just read and
          // key-verified above -- already passed in this process.
          // A cached verdict is still re-checked now and then, as in
          // read_sync.
          uint64_t token = 0;
          bool cached = false;
          bool crc_pending = false;
          // A stored zero is verified like any other value (see read_sync).
          if (_config.verify_checksum_on_read) {
            token = checksum_token(selected_offset, selected_reader.document());
            cached = is_checksum_validated(selected_offset, token);
            crc_pending = !cached || checksum_revalidation_due();
          }
          if (crc_pending) {
            // Same cold-read placement as read_sync().
            if (!cached) {
              advise_cold_read(stripe, snap.cursor_rel, selected_offset,
                               selected_span);
            }
#ifdef CYCLONE_TEST_SEAMS
            reader_seam(ReaderSeam::kCrcVerify);
#endif
            if (!selected_reader.document().verify_checksum(
                    selected_reader.payload())) {
              forget_checksum_validated(selected_offset, token);
              _mapped_file->unmap_region(*selected_mapped);
              _mapped_file->unmap_region(*mapped);
              checksum_failed = true;
              return false;
            }
            mark_checksum_validated(selected_offset, token);
          }

          // Lease protocol + register the borrow (count+1) and stamp the
          // read lease (seq_cst CAS-max now + T, with the write-avoidance
          // guard) BEFORE the borrow escapes, then revalidate: wrap-intent
          // flag clear AND wrap epoch (captured at probe start) unchanged
          // (Dekker closure — see allocate_write_slot).  A failure means a
          // wrap raced (or is racing) this read — release, discard and
          // retry/miss.  Runs before the RAM-cache put below so possibly-
          // overwritten bytes are never cached, and is deliberately
          // independent of the checksum-validation cache above.  The borrow
          // counts against the chunk of the SERVED node (not the head), and
          // revalidates against that node's own exposure threshold.
          const uint64_t selected_rel = selected_offset - stripe->offset;
          const AdmitClass selected_cls = alternate_classes[*selected_idx];
          const std::optional<BorrowEpoch> admitted =
              admit_document(stripe, snap, selected_cls, selected_rel,
                             selected_reader.document());
          if (!admitted) {
            // Exposed (or restamped) since the walk: the chain moved under us.
            _mapped_file->unmap_region(*selected_mapped);
            _mapped_file->unmap_region(*mapped);
            epoch_changed = true;
            return false;
          }
          const BorrowEpoch epoch_start = *admitted;
#ifdef CYCLONE_TEST_SEAMS
          reader_seam(ReaderSeam::kBeforeBorrow);
#endif
          BorrowToken borrow =
              acquire_borrow(stripe, stripe->chunk_of(selected_rel));
          stamp_read_lease(stripe);
#ifdef CYCLONE_TEST_SEAMS
          reader_seam(ReaderSeam::kAfterBorrow);
#endif
          // Read-side acquire fence (see renew_read_lease): the chain walk
          // above copied header bytes into owned AlternateInfo with plain
          // loads (checksum skipped during enumeration), and the checksum
          // pass read the selected payload.  Do NOT rely on the RMWs just
          // above to order them — the stamp can degrade to a pure load via
          // the write-avoidance skip guard, and with leases disabled both
          // degrade to nothing.  Pin all preceding reads ahead of the epoch
          // verdict below.
          std::atomic_thread_fence(std::memory_order_acquire);
          if (!borrow_still_valid(stripe, epoch_start, borrow)) {
            release_borrow(stripe, borrow);
            _mapped_file->unmap_region(*selected_mapped);
            _mapped_file->unmap_region(*mapped);
            epoch_changed = true;
            return false;  // Stop iteration; retry the whole attempt
          }

          // Cache the selected alternate in RAM for future reads —
          // conditionally.  The predicate re-checks, while the RAM cache
          // holds the write lock that also serializes the invalidation's
          // eviction:
          //  - the stripe's remove generation, so the insert is atomic with
          //    respect to the invalidation's bump+evict: a predicate
          //    evaluated after the eviction critical section happens-after
          //    the bump (sequenced before that section) and must observe it,
          //    so a put made against a superseded generation is dropped at
          //    insert time and NEVER becomes visible to another reader; one
          //    evaluated before it inserts an entry that stays visible until
          //    the eviction itself removes it.  Either way no superseded copy
          //    OUTLIVES the invalidation — closing the put-then-undo window
          //    where the older bytes were briefly served before the re-check
          //    below withdrew them;
          //  - the key's directory bucket version, which moves at the PUBLISH
          //    rather than at the bump, so a put whose chain walk predates a
          //    same-key publish is dropped even when it lands inside the
          //    committer's publish→bump window — where the generation alone
          //    would admit it, and the put would replace a newer copy another
          //    reader admitted after the publish (a served version going
          //    backwards until the eviction).  This is what makes a served
          //    version monotone per reader, not just eventually right.
          //
          // Two races no insert-time predicate can exclude:
          //  - a wrap racing the copy (possible with leases disabled, or via a
          //    ceiling-forced wrap): a wrap takes NO RAM-cache lock, so it can
          //    tear the copied bytes after the predicate passed -- RAM hits are
          //    served WITHOUT checksum verification, so a torn entry would be
          //    served as authoritative until evicted.  So the copy is taken
          //    into a private buffer and revalidated BEFORE it is published:
          //    an entry another reader can hit never holds bytes that were not
          //    revalidated after the copy completed;
          //  - a remove whose generation bump lands inside the put's own
          //    critical section, after the predicate passed -- the
          //    invalidation's eviction would get the entry anyway; the undo
          //    after the put just gets it first.
          // Only the RAM copy is ever discarded: the handle's own borrow was
          // revalidated above and remains lease-protected (and removes never
          // overwrite document bytes).
          if (use_ram_cache) {
            size_t doc_len = selected_reader.document().len;
            std::vector<std::byte> ram_copy;
            bool copy_intact = false;
            if (doc_len <= selected_mapped->size()) {
#ifdef CYCLONE_TEST_SEAMS
              reader_seam(ReaderSeam::kRamCopy);
#endif
              const std::span<const std::byte> doc_bytes =
                  selected_mapped->subspan(0, doc_len);
              copy_document_bytes(doc_bytes, ram_copy);
#ifdef CYCLONE_TEST_SEAMS
              reader_seam(ReaderSeam::kRamCopied);
#endif
              // Read-side acquire fence (see renew_read_lease): the copy above
              // reads the mmap bytes with plain loads, and NO seq_cst RMW
              // interposes between that copy and this verdict -- the
              // acquire_borrow/stamp RMWs ran BEFORE the copy.  Pin the
              // copy's loads ahead of the epoch and remove-epoch loads: RAM
              // hits are served WITHOUT checksum verification, so this
              // revalidation is the only guard against caching (and then
              // serving) torn bytes.
              std::atomic_thread_fence(std::memory_order_acquire);
              copy_intact =
                  borrow_still_valid(stripe, epoch_start) &&
                  stripe->remove_epoch.load(std::memory_order_acquire) ==
                      remove_epoch_start;
            }
            if (copy_intact) {
              const bool inserted = _ram_cache->put_if(
                  key, selected_alt_id, ram_copy,
                  [&] {
                    if (stripe->remove_epoch.load(std::memory_order_acquire) !=
                        remove_epoch_start) {
                      return false;
                    }
                    // Publish guard (and, in multi-process mode, RAM-coherence
                    // gate (b)): the key's bucket moved since the pre-probe
                    // sample, so the chain this read walked is no longer the
                    // published one — a same-key commit landed, in this
                    // process or a peer.  Rejecting the put here, under the
                    // same RAM-cache write lock the committer's eviction
                    // takes, is what keeps a copy of the superseded version
                    // from replacing a newer one already admitted (see the
                    // sample's comment).  An ODD sample means a writer held
                    // the bucket when we sampled; the probe then waited it
                    // out and walked the post-publish chain, so the version
                    // is guaranteed to mismatch here (and, cross-process, on
                    // the entry's very first hit) -- skip the doomed insert.
                    // That branch is load-bearing only cross-process: the
                    // bucket is even whenever no writer is inside it, so an
                    // odd start can never equal the even value read at put
                    // time single-process, and the inequality alone already
                    // rejects it.  A rejection is a saving when the copy is
                    // stale (publish after the probe) and a one-read
                    // deferral when it is fresh (publish between the sample
                    // and the probe): the next read repopulates from disk.
                    if ((bucket_version_start & 1U) != 0U ||
                        stripe->bucket_version(key) != bucket_version_start) {
                      _ram_coherence_put_rejections.fetch_add(
                          1, std::memory_order_relaxed);
                      return false;
                    }
                    return true;
                  },
                  /*stamp=*/bucket_version_start);
              if (inserted &&
                  stripe->remove_epoch.load(std::memory_order_acquire) !=
                      remove_epoch_start) {
                _ram_cache->remove(key, selected_alt_id);
              }
            }
          }

          if (selected_cls == AdmitClass::kRetained) {
            _retained_hits.fetch_add(1, std::memory_order_relaxed);
          }
          bump_reads();
          should_record_hit = true;
          hit_alt_id = selected_alt_id;

          auto impl = std::make_shared<VolumeReadHandleImpl>();
          // same thread-shard anchor pin as read_sync.
          impl->anchor = read_anchor();
          if (!impl->anchor) {
            impl->mapped_file = _mapped_file;
            impl->volume_weak = weak_from_this();  // pin for lease renew
            impl->stripe_generation = stripe_generation();
          }
          impl->mapping = *selected_mapped;
          impl->doc = selected_reader.document();
          impl->header_data = selected_reader.header();
          impl->content_data = selected_reader.content();
          impl->stripe = stripe;
          impl->epoch_start = epoch_start;  // checked-renew snapshot
          impl->borrow = borrow;            // released on handle destruction

          result = ReadHandle(impl);
          _mapped_file->unmap_region(*mapped);
          return false;
        },
        &rejects);

    if (_hit_tracker && should_record_hit && stripe->owned) {
      _hit_tracker->record_hit(key, hit_alt_id);
    }

    // Bucket held past the seqlock wait budget: unknown, not a miss (see
    // read_sync).
    if (!found_head && !probe_complete) {
      return directory_busy();
    }

    // Publish-after-snapshot: the head moved under the probe (see
    // probe_raced_publish).  Not a miss -- try again with a fresh snapshot.
    if (!found_head && probe_raced_publish(stripe, rejects)) {
      extend_for_publish_race(max_attempts, publish_race_retries);
      continue;
    }

    if (found_head && !checksum_failed && !epoch_changed) {
      return result;
    }
    if (!checksum_failed && !epoch_changed) {
      return result;  // NotFound or other error, don't retry
    }
    if (checksum_failed) {
      saw_checksum_failure = true;
    }
    // Checksum failed or a wrap raced the read (wrap epoch
    // revalidation) — retry if we have attempts left
  }

  // All retries exhausted.  Checksum failures indicate corruption; pure
  // epoch churn means the entry kept being evicted mid-read — a miss.
  return make_unexpected(saw_checksum_failure ? CacheError::Corrupted
                                              : CacheError::NotFound);
}

std::expected<void, CacheError> Volume::commit_header_rmw(
    Stripe* stripe, std::byte* header, uint64_t target_rel,
    const CacheKey& expected_key, AlternateId expected_alt,
    const StripeSnapshot& snap_start, bool blocking,
    const std::function<void()>& apply) {
  // Cross-process-safe in-place mutation of a LIVE published document's fixed
  // header.  The two RMW sites -- the hit-count bump and the middle/tail chain
  // repoint -- are the only writers that mutate a published document's fixed
  // header in place, and that header sits OUTSIDE the document checksum, so a
  // stray store into bytes a peer has since wrapped over is not CRC-detectable
  // and the checksum-validation cache turns it into a silent wrong-serve.
  //
  // One fenced attempt.  The caller samples `epoch_start` BEFORE it resolves
  // the target offset, maps `header` read-write BEFORE calling (so the
  // critical section is pure atomics -- never a map/unmap syscall under the
  // write lock), and unmaps AFTER.  We take the stripe write lock (blocking
  // for the control path, try-once for the hit path), then require:
  //   (a) revalidate -- no force-release took the lock over since we acquired;
  //   (b) the wrap epoch is unchanged since `epoch_start` -- a wrap is the
  //       ONLY way behind-cursor bytes are reused, and every wrap bumps the
  //       epoch under this same lock BEFORE its fill, so an unchanged epoch
  //       proves the target's bytes were not recycled;
  //   (c) the header still carries our key + alternate.  This is NOT
  //       redundant with (b): (b) fences a wrap of behind-cursor bytes, but a
  //       forward fill's dark-node overwrite, or a peer recycling the offset
  //       in the resolve->acquire window, is caught here (backed by the
  //       positional-guard positional guard that keeps a resolved offset behind
  //       the cursor).
  // Only then does `apply` run.  On any failure we release and report Busy;
  // the hit path drops the delta (best-effort by contract), the control path
  // re-resolves and retries.
  //
  // RESIDUAL (not closed here -- honest): a peer completing a last-resort
  // escalated write-lock takeover in the few instructions between our checks
  // and `apply` could wrap and let `apply` store into a freshly-recycled
  // foreign document; only a same-key+same-alternate collision at that offset
  // makes it undetectable (~2^-16 via the checksum-validation cache).  This is
  // the same bounded residual acquire_write_lock documents for the write path;
  // closing it fully means keying the checksum-validation cache by wrap epoch
  // (filed separately).  This fix reduces the header-RMW silent channel from
  // deterministic-on-any-wrap-racing-a-resolve down to that residual.
  // Identity + re-admission: the header still carries our key and
  // alternate, AND the node is still admissible under a snapshot taken now
  // (wrap retention: an advance over the target since its resolution --
  // advances run under these same locks -- makes it inadmissible).
  auto identity_ok = [&]() {
    DocumentReader reader(
        std::span<const std::byte>(header, Document::kHeaderSize));
    return reader.is_valid() && reader.first_key() == expected_key &&
           static_cast<AlternateId>(reader.document().alternate_id) ==
               expected_alt &&
           node_admissible_now(stripe, target_rel, reader.document());
  };

  // Fail closed if `header` is not 8-aligned: `apply` stores through
  // std::atomic_ref, which is UB (SIGBUS on ARM64) on an unaligned address.
  // Every legitimately-resolved document starts 8-aligned (v6 slot padding),
  // so this only trips on a corrupt/misaligned resolved offset -- report Busy
  // rather than crash.
  if (reinterpret_cast<std::uintptr_t>(header) % 8 != 0) {
    return make_unexpected(CacheError::Busy);
  }

  if (!(stripe->use_mmap_directory && stripe->mmap_directory)) {
    // In-memory directory => single process; the caller's stripe->mutex
    // already serializes every writer, so no cross-process lock exists or is
    // needed.  Honor the fence + identity for symmetry with the mmap path.
    if (wrapped_since(stripe, snap_start) || !identity_ok()) {
      return make_unexpected(CacheError::Busy);
    }
    apply();
    return {};
  }

  MmapDirectory& dir = *stripe->mmap_directory;
  auto token =
      blocking ? dir.acquire_write_lock() : dir.try_acquire_write_lock();
  if (!token.acquired) {
    // try-once mode only: a peer holds the lock mid-allocation.  Never wait.
    return make_unexpected(CacheError::Busy);
  }
  if (dir.revalidate_write_lock(token)) {
    repair_after_forced_release(stripe, token);  // see allocate_write_slot
  }
  const bool ok = dir.revalidate_write_lock(token) &&
                  !wrapped_since(stripe, snap_start) && identity_ok();
  if (ok) {
    apply();  // pure std::atomic_ref stores -- no syscalls under the lock
  }
  dir.release_write_lock(token);  // release BEFORE the caller unmaps (M1)
  if (!ok) {
    return make_unexpected(CacheError::Busy);
  }
  return {};
}

std::expected<void, CacheError> Volume::repoint_chain_link(
    Stripe* stripe, uint64_t pred_absolute_offset,
    AlternateId pred_alternate_id, const CacheKey& key,
    uint64_t new_next_offset, const StripeSnapshot& snap_start, bool blocking) {
  // The fixed header is outside the document checksum, so this store must run
  // under the write lock + the wrap-epoch fence (commit_header_rmw) or a
  // peer's wrap could turn it into a silent chain corruption / wrong-variant
  // serve.  Map read-write BEFORE the lock and unmap AFTER (no map/unmap
  // syscall under the lock).  The multi-store ordering invariant that binds
  // every caller is on the declaration in volume.hpp.
  auto region =
      _mapped_file->map_region(pred_absolute_offset, Document::kHeaderSize,
                               MappedFile::MapMode::ReadWrite);
  if (!region) {
    return make_unexpected(CacheError::IoError);
  }
  std::byte* header = region->data();
  auto apply = [&]() {
    auto& next_ref = *reinterpret_cast<uint64_t*>(
        header + Document::kNextAlternateOffsetPos);
    std::atomic_ref<uint64_t>(next_ref).store(new_next_offset,
                                              std::memory_order_release);
  };

  auto res =
      commit_header_rmw(stripe, header, pred_absolute_offset - stripe->offset,
                        key, pred_alternate_id, snap_start, blocking, apply);
  if (res.has_value() && _config.sync_on_write) {
    _mapped_file->sync(*region, MappedFile::SyncMode::Sync);
  }
  _mapped_file->unmap_region(*region);  // AFTER the lock is released (M1)
  return res;
}

std::expected<void, CacheError> Volume::remove_alternate_sync(
    const CacheKey& key, AlternateId alternate_id) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  std::unique_lock lock(stripe->mutex);

  // A middle/tail removal repoints a LIVE predecessor's next_alternate_offset
  // in place, which is only safe under the write lock + wrap-epoch fence
  // (commit_header_rmw).  A peer's wrap between our resolve and our store
  // invalidates the resolved predecessor offset, so on a fenced-out attempt
  // we re-resolve and retry a bounded number of times, then report Busy --
  // never a silent drop, which would RESURRECT the removed alternate.
  constexpr int kMaxRepointRetries = 8;
  for (int attempt = 0; attempt < kMaxRepointRetries; ++attempt) {
    // Snapshot BEFORE resolving (the fence needs its epoch unchanged).
    const StripeSnapshot snap = snapshot(stripe);

    // Find the head document
    uint64_t head_relative_offset = 0;
    bool found_head = false;
    AdmitClass head_cls = AdmitClass::kReject;
    // Every same-tag entry this probe is handed, for the conditional
    // publish of a head removal below (PublishView).  The probe therefore
    // runs over the whole bucket instead of stopping at the head.
    std::array<uint64_t, Directory::kEntriesPerBucket> seen_offsets{};
    size_t seen_count = 0;

    const bool probe_complete = writer_probe(
        stripe, key, snap,
        [&] {
          found_head = false;
          seen_count = 0;
        },
        [&](const DirEntry& dir_entry, AdmitClass cls) {
          bool already_seen = false;
          for (size_t i = 0; i < seen_count; ++i) {
            if (seen_offsets[i] == dir_entry.offset()) {
              already_seen = true;
              break;
            }
          }
          if (!already_seen && seen_count < seen_offsets.size()) {
            seen_offsets[seen_count++] = dir_entry.offset();
          }
          if (found_head) {
            return true;  // only recording the rest of the bucket now
          }

          uint64_t doc_offset = stripe->offset + dir_entry.offset();

          auto mapped = _mapped_file->map_region(
              doc_offset, Document::kHeaderSize, MappedFile::MapMode::ReadOnly);
          if (!mapped) {
            return true;
          }

          DocumentReader reader(kSharedMapping, *mapped);
          if (!reader.is_valid()) {
            _mapped_file->unmap_region(*mapped);
            return true;
          }

          CacheKey stored_key = reader.first_key();
          if (stored_key != key ||
              !stamp_admits(stripe, snap, cls, reader.document()) ||
              !entry_binds(dir_entry, reader.document())) {
            _mapped_file->unmap_region(*mapped);
            return true;
          }

          head_relative_offset = dir_entry.offset();
          head_cls = cls;
          found_head = true;
          _mapped_file->unmap_region(*mapped);
          return true;
        });

    if (!found_head && !probe_complete) {
      return make_unexpected(CacheError::Busy);  // unknown, not NotFound
    }
    if (!found_head) {
      return make_unexpected(CacheError::NotFound);
    }

    // Traverse chain to find target alternate and its predecessor
    uint64_t prev_absolute_offset = 0;
    AlternateId prev_alternate_id = static_cast<AlternateId>(0);
    uint64_t target_absolute_offset = 0;
    uint64_t target_next_offset = 0;
    size_t chain_depth = 0;
    bool target_is_head = false;

    uint64_t current_offset = stripe->offset + head_relative_offset;
    AdmitClass node_cls = head_cls;  // each hop re-derives it
    // The link followed to the current node (the head is bound by its
    // entry, checked above).
    std::optional<uint64_t> followed_link;

    while (current_offset != 0 &&
           chain_depth < Document::kMaxChainTraversalDepth) {
      auto mdoc = map_document(*_mapped_file, current_offset,
                               Document::kHeaderSize, stripe->size, false);
      if (!mdoc) break;
      if (!stamp_admits(stripe, snap, node_cls, mdoc->reader.document()) ||
          (followed_link &&
           !mdoc->reader.document().bound_by_link(*followed_link))) {
        _mapped_file->unmap_region(mdoc->region);
        break;  // a stale or unbound node ends the visible chain
      }

      const Document& doc = mdoc->reader.document();
      auto current_id = static_cast<AlternateId>(doc.alternate_id);

      if (current_id == alternate_id) {
        target_absolute_offset = current_offset;
        // The whole link (offset and serial): a middle removal copies it
        // into the predecessor unchanged, a head removal checks the
        // successor against its serial.
        target_next_offset = doc.next_alternate_offset;
        target_is_head = (chain_depth == 0);
        _mapped_file->unmap_region(mdoc->region);
        break;
      }

      prev_absolute_offset = current_offset;
      prev_alternate_id = current_id;
      const uint64_t next_link = doc.next_alternate_offset;
      const uint64_t next_offset = Document::link_offset(next_link);
      _mapped_file->unmap_region(mdoc->region);

      if (next_offset == 0) {
        break;
      }
      followed_link = next_link;

      // Validate offset before following (security)
      node_cls = stripe->admit_hop(next_offset, current_offset - stripe->offset,
                                   node_cls, snap);
      if (node_cls == AdmitClass::kReject) {
        return make_unexpected(CacheError::ChainCorrupted);
      }

      current_offset = stripe->offset + next_offset;
      ++chain_depth;
    }

    if (target_absolute_offset == 0) {
      return make_unexpected(CacheError::AlternateNotFound);
    }

    // S7: removal on a RETAINED chain removes the whole entry.  A retained
    // chain belongs to the previous pass: splicing it would store into a
    // document the frontier is about to hand to the forward fill, and its
    // head cannot be repointed at a successor without re-publishing retained
    // bytes as fresh.  Dropping the key costs only the other alternates of
    // an entry that is on its way out anyway.
    if (head_cls == AdmitClass::kRetained) {
      bool busy = false;
      stripe->remove_entry_at(key, head_relative_offset, &busy);
      if (busy) {
        return make_unexpected(CacheError::Busy);  // Nothing removed
      }
      if (_ram_cache) {
        stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
        _ram_cache->remove_all(key);
      }
      return {};
    }

    if (target_is_head) {
      // Removing the head - update directory (protected by the directory's own
      // writer/phase locks; no in-place document mutation, so no fence).
      const uint64_t successor_rel = Document::link_offset(target_next_offset);
      bool successor_bound = successor_rel != 0;
      size_t next_doc_size = 0;
      if (successor_bound) {
        // Validate the successor's offset before following (security)
        if (stripe->admit_hop(successor_rel, head_relative_offset, head_cls,
                              snap) == AdmitClass::kReject) {
          return make_unexpected(CacheError::ChainCorrupted);
        }
        // Size of the next document, and whether it is the one the link
        // was made to: a successor the link does not bind (another fill's
        // bytes at that offset) is not republished -- it would become the
        // key's head -- and the removal drops the entry as for a last
        // alternate.
        auto next_mapped = _mapped_file->map_region(
            stripe->offset + successor_rel, Document::kHeaderSize,
            MappedFile::MapMode::ReadOnly);
        if (!next_mapped) {
          return make_unexpected(CacheError::IoError);
        }
        DocumentReader next_reader(kSharedMapping, *next_mapped);
        if (!next_reader.is_valid()) {
          _mapped_file->unmap_region(*next_mapped);
          return make_unexpected(CacheError::Corrupted);
        }
        next_doc_size = next_reader.document().len;
        successor_bound =
            next_reader.document().bound_by_link(target_next_offset);
        _mapped_file->unmap_region(*next_mapped);
      }
      if (!successor_bound) {
        // Only alternate - remove from directory entirely.
        // Use remove_entry_at for precise offset-based removal
        // (collision-safe).
        bool busy = false;
        stripe->remove_entry_at(key, head_relative_offset, &busy);
        if (busy) {
          return make_unexpected(CacheError::Busy);  // Nothing removed
        }
      } else {
        // The republished entry carries the serial of the link, which the
        // successor was just checked against: it binds the document the
        // link was made to, never bytes that landed there since.
        const uint16_t next_fill_serial =
            Document::link_serial(target_next_offset);

#ifdef CYCLONE_TEST_SEAMS
        // TEST SEAM: the head and its successor are resolved, nothing is
        // published yet (see s_remove_republish_gate_for_test).
        if (s_remove_republish_gate_for_test) {
          s_remove_republish_gate_for_test();
        }
#endif

        // A wrap by another process since this attempt's snapshot hands the
        // successor's bytes to the new pass: an entry of the new pass naming
        // them would point ahead of its cursor and, later, at its bytes.
        // Publish nothing and resolve again under a fresh snapshot.
        if (wrapped_since(stripe, snap)) {
          _alternate_publish_retries.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        // head_relative_offset was verified by full first_key comparison
        // above — repoint exactly that entry, never a same-tag collider.
        //
        // CONDITIONAL, like an alternate write's publish: if another process
        // published or removed this key since the probe above, the head
        // resolved there is no longer the key's entry, and republishing its
        // successor would add a second head beside the real one.  Publish
        // nothing and resolve again -- this loop's next attempt.
        StripeAdmission admission(*this, *stripe);
        bool busy = false;
        bool stale = false;
        const PublishView publish_view{
            std::span<const uint64_t>(seen_offsets.data(), seen_count)};
        stripe->insert(key, successor_rel, next_doc_size, head_relative_offset,
                       nullptr, nullptr, &admission, {}, &busy, &publish_view,
                       &stale, next_fill_serial);
        if (stale) {
          _alternate_publish_retries.fetch_add(1, std::memory_order_relaxed);
          continue;  // Nothing repointed: the head moved under us
        }
        if (busy) {
          return make_unexpected(CacheError::Busy);  // Nothing repointed
        }
      }

      // Head was removed or changed - invalidate RAM cache.
      // Remove the specific alternate that was removed, and do it in the
      // load-bearing post-removal order: bump the stripe's remove generation
      // THEN evict, BOTH after the directory mutation above (entry removal or
      // head repoint).  Bumping at the top of the operation instead — where
      // this function's bump used to sit — left a permanent resurrection
      // hole: a lock-free reader sampling the generation between that
      // bump and the mutation still walked the LIVE chain, and neither our
      // eviction (already run) nor its own re-check (no second bump) ever
      // withdrew its put.  For a removed Original head that is not merely
      // unreachable: read_sync serves a RAM hit for (key, Original) without
      // consulting the directory, so the removed head kept being served
      // indefinitely.  See remove_sync for the full two-sided argument.
      if (_ram_cache) {
        stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
        _ram_cache->remove(key, alternate_id);
      }
      return {};
    }

    // Removing from middle or tail: repoint the predecessor's
    // next_alternate_offset in place (shared helper; see repoint_chain_link).
    auto res =
        repoint_chain_link(stripe, prev_absolute_offset, prev_alternate_id, key,
                           target_next_offset, snap, /*blocking=*/true);

    if (res.has_value()) {
      if (_config.sync_on_write) {
        fsync_fd();
      }
      // RAM coherence: publish the unlink to PEER PROCESSES.  Every other
      // invalidating path mutates a DirEntry and so advances the bucket's
      // seqlock version for free; this one rewrites the PREDECESSOR DOCUMENT's
      // next_alternate_offset in place under the global directory write lock,
      // leaving the head entry -- and the bucket version -- untouched.  A peer
      // validating its RAM tier against that version would keep serving the
      // alternate we just unlinked.  touch_bucket() closes that with an empty
      // seqlock writer bracket (+2, fenced, parity preserved).
      //
      // UNCONDITIONAL, on purpose, and OUTSIDE the RAM-cache block below.
      // Gating the PUBLISH on this process's own coherence setting would make
      // a coherent reader depend on every peer WRITER also opting in -- the
      // cross-process configuration coupling this design exists to avoid.
      // Gating it on _ram_cache would be worse still: the "one writer, many
      // readers" deployment this protects is precisely the one whose writer
      // runs with no RAM tier of its own, so the bump would never fire where
      // it matters most.  Ordering is already correct: repoint_chain_link has
      // released the directory write lock, and its release store is ordered
      // before acquire_writer's seq_cst fence.  Cost lands on a cold path.
      //
      // UNCAPPED: the repoint above is already committed, so this signal
      // must not be dropped; a relaying peer on this one bucket can delay
      // it (issue #27), which this rare control path accepts.
      if (stripe->use_mmap_directory && stripe->mmap_directory) {
        (void)stripe->mmap_directory->touch_bucket(key, /*capped=*/false);
      }
      // Same post-mutation invalidation as the head-removal path above, in
      // the same order: the repoint just unlinked the target from the
      // live chain, so bump the remove generation THEN drop its RAM entry,
      // both after the mutation.  Without this a reader racing the repoint
      // could leave the removed alternate's copy in RAM with nothing ever
      // withdrawing it.
      if (_ram_cache) {
        stripe->remove_epoch.fetch_add(1, std::memory_order_acq_rel);
        _ram_cache->remove(key, alternate_id);
      }
      return {};
    }
    // Busy: a wrap raced our resolve (or a rare lock takeover).  Re-resolve
    // and retry; a bounded exhaustion returns Busy rather than dropping.
  }

  return make_unexpected(CacheError::Busy);
}

std::expected<void, CacheError> Volume::update_hit_count_sync(
    const CacheKey& key, AlternateId alternate_id, uint32_t hit_delta,
    int64_t last_access_ms) {
  Stripe* stripe = select_stripe(key);
  if (stripe == nullptr) {
    return make_unexpected(CacheError::NotInitialized);
  }

  // Multi-process: reject writes to non-owned stripes
  if (!stripe->owned) {
    return make_unexpected(CacheError::NotOwned);
  }

  std::unique_lock<std::shared_mutex> lock(stripe->mutex);

  // Sample the wrap epoch BEFORE resolving the target offset -- the fence in
  // commit_header_rmw requires it unchanged at store time (see there).
  const StripeSnapshot snap = snapshot(stripe);

  // Find the document with the matching alternate_id
  uint64_t target_offset = 0;

  const bool probe_complete = writer_probe(
      stripe, key, snap, [&] { target_offset = 0; },
      [&](const DirEntry& dir_entry, AdmitClass cls) {
        uint64_t doc_offset = stripe->offset + dir_entry.offset();

        auto mapped = _mapped_file->map_region(
            doc_offset,
            map_length_within(*stripe, doc_offset, dir_entry.approx_size()),
            MappedFile::MapMode::ReadOnly);
        if (!mapped) {
          return true;  // Continue to next candidate
        }

        DocumentReader reader(kSharedMapping, *mapped);
        if (!reader.is_valid()) {
          _mapped_file->unmap_region(*mapped);
          return true;  // Continue to next candidate
        }

        CacheKey stored_key = reader.first_key();
        if (stored_key != key ||
            !stamp_admits(stripe, snap, cls, reader.document()) ||
            !entry_binds(dir_entry, reader.document())) {
          _mapped_file->unmap_region(*mapped);
          return true;  // Continue to next candidate
        }

        _mapped_file->unmap_region(*mapped);

        // Found head - traverse chain to find the right alternate
        uint64_t current_offset = doc_offset;
        size_t chain_depth = 0;
        AdmitClass node_cls = cls;  // each hop re-derives it
        // The link followed to the current node (the head: its entry).
        std::optional<uint64_t> followed_link;

        while (current_offset != 0 &&
               chain_depth < Document::kMaxChainTraversalDepth) {
          auto mdoc = map_document(*_mapped_file, current_offset,
                                   Document::kHeaderSize, stripe->size, false);
          if (!mdoc) break;
          if (!stamp_admits(stripe, snap, node_cls, mdoc->reader.document()) ||
              (followed_link &&
               !mdoc->reader.document().bound_by_link(*followed_link))) {
            _mapped_file->unmap_region(mdoc->region);
            break;  // a stale or unbound node ends the visible chain
          }

          const Document& doc = mdoc->reader.document();
          auto current_id = static_cast<AlternateId>(doc.alternate_id);

          if (current_id == alternate_id) {
            target_offset = current_offset;
            _mapped_file->unmap_region(mdoc->region);
            break;
          }

          const uint64_t next_link = doc.next_alternate_offset;
          const uint64_t next_offset = Document::link_offset(next_link);
          _mapped_file->unmap_region(mdoc->region);

          if (next_offset == 0) break;
          followed_link = next_link;
          node_cls = stripe->admit_hop(
              next_offset, current_offset - stripe->offset, node_cls, snap);
          if (node_cls == AdmitClass::kReject) break;
          current_offset = stripe->offset + next_offset;
          ++chain_depth;
        }

        return false;  // Stop iteration
      });

  if (target_offset == 0 && !probe_complete) {
    // Busy is how this path already reports a dropped delta (the caller
    // counts it as contention and does not try other volumes).
    return make_unexpected(CacheError::Busy);
  }
  if (target_offset == 0) {
    return make_unexpected(CacheError::AlternateNotFound);
  }

  // Map the target header read-write BEFORE taking the write lock, and store
  // hit_count + last_access via std::atomic_ref under it (v6 lays both out
  // naturally aligned; the store races only a reader's atomic load in
  // Document::deserialize, never a torn read).  Hit counts are best-effort by
  // contract, so this is the try-once path: on contention or a raced wrap the
  // delta is DROPPED (reported as Busy) rather than blocking the flush thread
  // on the cross-process write lock behind a peer's pwrite, and never risking
  // a stray write into wrapped bytes.  (A concurrent remove_alternate_sync on
  // the same stripe can still park the flush thread on stripe->mutex, but
  // removes are rare.)
  auto region = _mapped_file->map_region(target_offset, Document::kHeaderSize,
                                         MappedFile::MapMode::ReadWrite);
  if (!region) {
    return make_unexpected(CacheError::IoError);
  }
  std::byte* header = region->data();

  auto apply = [&]() {
    auto& hit_ref =
        *reinterpret_cast<uint32_t*>(header + Document::kHitCountOffset);
    const uint32_t current =
        std::atomic_ref<uint32_t>(hit_ref).load(std::memory_order_relaxed);
    uint32_t updated = current;
    if (hit_delta <= std::numeric_limits<uint32_t>::max() - current) {
      updated = current + hit_delta;
    } else {
      updated = std::numeric_limits<uint32_t>::max();
    }
    std::atomic_ref<uint32_t>(hit_ref).store(updated,
                                             std::memory_order_release);
    auto& access_ref =
        *reinterpret_cast<int64_t*>(header + Document::kLastAccessOffset);
    std::atomic_ref<int64_t>(access_ref)
        .store(last_access_ms, std::memory_order_release);
  };

  auto result = commit_header_rmw(
      stripe, header, target_offset - stripe->offset, key, alternate_id, snap,
      /*blocking=*/false, apply);
  _mapped_file->unmap_region(*region);  // AFTER the lock is released (M1)

  // Note: no fsync here (write amplification).  Hit counts are best-effort and
  // reach peers through the shared mapping as soon as they are stored; a
  // dropped delta (Busy) is surfaced to the caller for the contention counter.
  return result;
}

int Volume::fsync_fd() const {
#ifdef CYCLONE_TEST_SEAMS
  const uint32_t pause_us =
      s_fsync_pause_us_for_test.load(std::memory_order_relaxed);
  if (pause_us != 0) {
    std::this_thread::sleep_for(std::chrono::microseconds(pause_us));
  }
  if (const auto* hook =
          s_fsync_hook_for_test.load(std::memory_order_acquire)) {
    (*hook)();
  }
#endif
  _fsyncs.fetch_add(1, std::memory_order_relaxed);
#ifdef CYCLONE_TEST_SEAMS
  if (const int error = s_fsync_errno_for_test.load(std::memory_order_relaxed);
      error != 0) {
    errno = error;
    return -1;
  }
#endif
  return CYCLONE_FSYNC(_fd);
}

bool Volume::flush_data() const {
  return fsync_fd() == 0 || !is_flush_failure(errno);
}

std::expected<void, CacheError> Volume::fsync_volume() const {
  if (_fd < 0) {
    return make_unexpected(CacheError::NotInitialized);
  }
  if (fsync_fd() != 0) {
    return make_unexpected(CacheError::IoError);
  }
  return {};
}

// Durability contract for the persistent (mmap'd) directory
// ----------------------------------------------------------
// A volume file holds, per stripe, [mmap'd directory][pad][data region], and
// is reached through two handles onto the same file: _fd (pwrite/fsync of
// document data) and _mapped_file (MAP_SHARED mapping through which DirEntry
// stores land).
//
// Ordering invariant: document data is made durable BEFORE the directory
// entries that point at it.  In multi-process mode this is the job of THIS
// periodic sync — it fsync's the data fd first, then msync's the directory
// regions (see the ordered body below) — because per-write fsync is
// deliberately disabled to avoid an fsync convoy on the shared inode
//.  A caller may still opt into per-write fsync via
// VolumeConfig::sync_on_write, which makes each commit's data durable at
// commit time.  Otherwise neither the data nor its entry is synchronously
// durable on return from a write; both reach disk via this periodic sync (or
// OS writeback).
//
// Worst case after power loss, bounded by one sync interval:
//   * A fresh append published since the last sync may be MISSING, or its
//     entry may momentarily point at a not-yet-durable / torn offset — the
//     read gauntlet (magic → bounds → key → CRC32, verify_checksum_on_read
//     forced on in persistent mode) degrades that to a cache MISS.  The
//     fsync-before-msync order below guarantees the entry cannot outrace its
//     own data on the periodic path, so this stays miss-only rather than a
//     dangling entry.
//   * An in-place OVERWRITE of an existing key (commit_write / _alternate
//     reuse the prior offset) whose new data was not yet synced degrades to a
//     STALE HIT: the offset still holds the previous, fully-durable value,
//     which passes magic+key+CRC, so the pre-overwrite value is served.  This
//     is acknowledged-write loss bounded by one sync interval, NOT a miss.
//     Acceptable here because the cache is non-authoritative and
//     reconstructible (a stale metadata decision is revalidated / re-derived
//     upstream).  A caller needing overwrite durability must set
//     sync_on_write.
//
// Platform notes:
// - POSIX: the data fd is fsync'd FIRST, then each directory region gets an
//   explicit msync(MS_SYNC) (data-before-directory; see the ordering
//   invariant above).  On Linux the fsync alone would already cover the
//   mmap'd pages (unified dirty tracking of the inode; msync(MS_ASYNC) is
//   documented as a no-op) — but that is Linux behavior, NOT a POSIX
//   guarantee, so the msync makes the directory guarantee explicit on every
//   POSIX system instead of re-inferring it for macOS/BSD.
// - macOS: fsync()/msync() do not flush the drive's volatile write cache
//   (F_FULLFSYNC would).  We accept the weaker guarantee: the bounded-loss
//   window widens by whatever the drive cache holds.
// - Windows: FlushFileBuffers on the file handle alone does NOT flush dirty
//   mapped-view pages, and documents are stored through a view too.  So the
//   data areas get FlushViewOfFile, then one FlushFileBuffers makes them
//   durable, and only then each directory view gets FlushViewOfFile followed
//   by FlushFileBuffers (MappedFile::sync(SyncMode::Sync) does both).
std::expected<void, CacheError> Volume::sync_directory() const {
  if (_fd < 0) {
    return make_unexpected(CacheError::NotInitialized);
  }

  bool failed = false;

#ifdef _WIN32
  // Documents are stored through the mapped view here, and FlushFileBuffers
  // does not write a view's dirty pages: hand those to the file first.
  for (const auto& stripe : _stripes) {
    auto region = _mapped_file->map_region(
        stripe->data_offset,
        stripe->offset + stripe->size - stripe->data_offset,
        MappedFile::MapMode::ReadWrite);
    if (!region) {
      failed = true;
      continue;
    }
    if (_mapped_file->sync(*region, MappedFile::SyncMode::Async)) {
      failed = true;
    }
    _mapped_file->unmap_region(*region);
  }
#endif
  // Data-before-directory: fsync the data fd FIRST so pwrite'd document data
  // (and, on Linux, any mmap-dirtied inode pages) is durable before we publish
  // the directory entries that point at it below.  With per-write fsync gone
  // this ordering is what keeps a crash-surviving append entry
  // pointing at durable data, so a torn/unsynced append degrades to a miss
  // rather than a dangling entry.
  if (!fsync_volume().has_value()) {
    failed = true;
  }
  if (failed) {
    // The data may not be on disk, so do not push the entries that point at
    // it there either.  The next interval tries again, but a success then does
    // not prove that this data arrived: the system can have dropped the pages
    // it failed to write.  The checksum turns such a document into a miss.
    note_directory_sync_failure();
    return make_unexpected(CacheError::IoError);
  }

  // Best-effort across stripes: attempt every region each cycle, remember
  // the first failure, report it at the end.  The next interval retries.
  for (const auto& stripe : _stripes) {
    if (!stripe->use_mmap_directory || !stripe->mmap_directory) {
      continue;
    }
    auto region = stripe->mmap_directory->region();
    if (region.empty()) {
      continue;
    }
    // POSIX: msync(MS_SYNC); Windows: FlushViewOfFile + FlushFileBuffers.
    if (!_mapped_file ||
        _mapped_file->sync(region, MappedFile::SyncMode::Sync)) {
      failed = true;
    }
  }

  if (failed) {
    note_directory_sync_failure();
    return make_unexpected(CacheError::IoError);
  }
  _directory_syncs.fetch_add(1, std::memory_order_relaxed);
  return {};
}

void Volume::note_directory_sync_failure() const {
  _directory_sync_failures.fetch_add(1, std::memory_order_relaxed);
  // One line per volume and hour: a failing disk fails every interval.
  constexpr uint64_t kQuietNs = uint64_t{3600} * 1'000'000'000;
  const uint64_t now = steady_now_ns();
  uint64_t last = _sync_failure_logged_ns.load(std::memory_order_relaxed);
  if ((last == 0 || now - last >= kQuietNs) &&
      _sync_failure_logged_ns.compare_exchange_strong(
          last, now, std::memory_order_relaxed)) {
    std::fprintf(stderr,
                 "cyclone: could not flush volume %s to disk; a crash can lose "
                 "recently cached entries\n",
                 _config.path.c_str());
  }
}

}  // namespace cyclone
