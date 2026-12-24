// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include "mapped_file.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>

#include "cyclone/detail/expected_compat.hpp"
#include "win_path.hpp"

#if defined(CYCLONE_PLATFORM_WINDOWS) || defined(_WIN32)
#define CYCLONE_USE_WIN32_MMAP
#include <windows.h>
#else
#define CYCLONE_USE_POSIX_MMAP
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace cyclone {

#ifdef CYCLONE_TEST_SEAMS
namespace {
std::atomic<bool> g_fail_whole_file_map{false};
}  // namespace
#endif

#ifdef CYCLONE_USE_POSIX_MMAP

#if defined(__linux__)
namespace {
// Whether every page of [addr, addr + length) is in the page cache, by
// mincore() in windows so the vector stays on the stack.  addr is
// page-aligned.  The first window is small, so a cold range -- the common
// case when the hint is issued -- answers after one short call.  An error
// reads as "not resident": the caller then issues the hint, which is always
// safe.  Where the kernel restricts mincore() to the caller's own page
// tables (a file it cannot write), a page cached only by another process
// reads as not resident, which again only costs the hint.  mincore() never
// reports a missing page as resident.
bool pages_resident(uintptr_t addr, size_t length, size_t page_size) {
  constexpr size_t kFirstWindowPages = 16;
  constexpr size_t kWindowPages = 256;
  unsigned char vec[kWindowPages];
  size_t window = kFirstWindowPages * page_size;
  while (length > 0) {
    const size_t span = length < window ? length : window;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    if (mincore(reinterpret_cast<void *>(addr), span, vec) != 0) {
      return false;
    }
    const size_t pages = (span + page_size - 1) / page_size;
    for (size_t i = 0; i < pages; ++i) {
      if ((vec[i] & 1U) == 0) {
        return false;
      }
    }
    addr += span;
    length -= span;
    window = kWindowPages * page_size;
  }
  return true;
}
}  // namespace
#endif

class PosixMappedFile : public MappedFile {
 public:
  PosixMappedFile() = default;
  // The destructor releases through a non-virtual helper: no virtual
  // dispatch during destruction, and the same code path as close().
  ~PosixMappedFile() override { release_resources(); }

  std::expected<void, std::error_code> open(const std::string &path,
                                            OpenMode mode) override {
    if (_fd >= 0) {
      return make_unexpected(
          std::make_error_code(std::errc::device_or_resource_busy));
    }

    int flags = O_RDONLY;
    int perms = 0;

    switch (mode) {
      case OpenMode::ReadOnly:
        flags = O_RDONLY;
        break;
      case OpenMode::ReadWrite:
        flags = O_RDWR;
        break;
      case OpenMode::Create:
        flags = O_RDWR | O_CREAT;
        perms = 0644;
        break;
    }

    // Close-on-exec: an exec'd child must not inherit the mapping's fd.
    // O_NOFOLLOW: the volume must be a plain file owned by the configured
    // user.
    _fd = ::open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW, perms);
    if (_fd < 0) {
      return make_unexpected(
          std::make_error_code(static_cast<std::errc>(errno)));
    }

    struct stat st;
    if (fstat(_fd, &st) < 0) {
      const int saved_errno = errno;
      ::close(_fd);
      _fd = -1;
      return make_unexpected(
          std::make_error_code(static_cast<std::errc>(saved_errno)));
    }

    _file_size = st.st_size;
    _mode = mode;
    return {};
  }

  void close() override { release_resources(); }

  void release_resources() {
    if (_persistent_base != nullptr) {
      munmap(_persistent_base, _persistent_size);
      _persistent_base = nullptr;
      _persistent_size = 0;
    }
    if (_fd >= 0) {
      ::close(_fd);
      _fd = -1;
    }
    _file_size = 0;
  }

  [[nodiscard]] bool is_open() const override { return _fd >= 0; }

  std::expected<void, std::error_code> map_whole_file(MapMode mode) override {
#ifdef CYCLONE_TEST_SEAMS
    if (g_fail_whole_file_map.load(std::memory_order_relaxed)) {
      return make_unexpected(
          std::make_error_code(std::errc::not_enough_memory));
    }
#endif
    if (_fd < 0) {
      return make_unexpected(
          std::make_error_code(std::errc::bad_file_descriptor));
    }
    if (_persistent_base != nullptr) {
      return {};  // Already mapped
    }
    if (_file_size == 0) {
      return {};  // Nothing to map
    }

    int prot = PROT_READ;
    if (mode == MapMode::ReadWrite) {
      prot |= PROT_WRITE;
    }

    void *addr = mmap(nullptr, _file_size, prot, MAP_SHARED, _fd, 0);
    if (addr == MAP_FAILED) {
      return make_unexpected(
          std::make_error_code(static_cast<std::errc>(errno)));
    }

    _persistent_base = static_cast<std::byte *>(addr);
    _persistent_size = static_cast<size_t>(_file_size);

#ifdef MADV_RANDOM
    (void)madvise(_persistent_base, _persistent_size, MADV_RANDOM);
#endif
    // No MADV_HUGEPAGE here, deliberately.  This mapping is MAP_SHARED and
    // is written by small scattered stores (directory entries, document
    // header fields such as hit counts).  Where the filesystem supports
    // large page-cache folios (xfs, and ext4 on recent kernels), the hint
    // makes faults allocate PMD-sized (2 MiB) folios, and dirty tracking is
    // per folio: an 8-byte store then dirties 2 MiB, and the next fsync,
    // msync or writeback writes all of it.  Do not add it back.
    return {};
  }

  std::expected<std::span<std::byte>, std::error_code> map_region(
      uint64_t offset, size_t length, MapMode mode) override {
    if (_fd < 0) {
      return make_unexpected(
          std::make_error_code(std::errc::bad_file_descriptor));
    }

    // Fast path: return sub-span of persistent mapping
    if (_persistent_base != nullptr) {
      if (offset > _persistent_size || length > _persistent_size - offset) {
        return make_unexpected(
            std::make_error_code(std::errc::invalid_argument));
      }
      return std::span<std::byte>(_persistent_base + offset, length);
    }

    // Slow path: the same bounds as the fast path, against the file size.
    // Mapping a range past the end of the file succeeds, but the first touch
    // of a page wholly beyond the end raises a bus error, so refuse it here.
    if (offset > _file_size || length > _file_size - offset) {
      return make_unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    int prot = PROT_READ;
    int flags = MAP_SHARED;

    if (mode == MapMode::ReadWrite) {
      prot |= PROT_WRITE;
    }

    // mmap requires page-aligned offset
    long page_size = sysconf(_SC_PAGESIZE);
    uint64_t page_offset =
        offset & ~(page_size - 1);  // Round down to page boundary
    size_t offset_adjust =
        offset - page_offset;  // Bytes to skip in mapped region
    size_t map_length = length + offset_adjust;  // Total bytes to map

    void *addr = mmap(nullptr, map_length, prot, flags, _fd, page_offset);
    if (addr == MAP_FAILED) {
      return make_unexpected(
          std::make_error_code(static_cast<std::errc>(errno)));
    }

    // Return span starting at the actual requested offset
    std::byte *data = static_cast<std::byte *>(addr) + offset_adjust;
    return std::span<std::byte>(data, length);
  }

  std::error_code unmap_region(std::span<std::byte> region) override {
    // No-op when persistent mapping is active — the whole file stays mapped
    if (_persistent_base != nullptr) {
      return {};
    }

    // The region might start in the middle of a page-aligned mapping
    // We need to find the actual mapping start (page-aligned)
    long page_size = sysconf(_SC_PAGESIZE);
    auto addr = reinterpret_cast<uintptr_t>(region.data());
    uintptr_t page_addr = addr & ~(page_size - 1);
    size_t offset_adjust = addr - page_addr;
    size_t map_length = region.size() + offset_adjust;

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    if (munmap(reinterpret_cast<void *>(page_addr), map_length) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
    return {};
  }

  std::error_code sync(std::span<std::byte> region, SyncMode mode) override {
    int flags = (mode == SyncMode::Sync) ? MS_SYNC : MS_ASYNC;

    // msync() requires a page-aligned address.  Regions handed out by
    // map_region() may start mid-page (e.g. a directory region at file
    // offset 64), so round the start down to the page boundary — this
    // stays within the enclosing mapping, mirroring unmap_region().
    long page_size = sysconf(_SC_PAGESIZE);
    auto addr = reinterpret_cast<uintptr_t>(region.data());
    uintptr_t page_addr = addr & ~(page_size - 1);
    size_t sync_length = region.size() + (addr - page_addr);

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    if (msync(reinterpret_cast<void *>(page_addr), sync_length, flags) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
    return {};
  }

  std::error_code advise_sequential(std::span<std::byte> region) override {
#ifdef MADV_SEQUENTIAL
    if (madvise(region.data(), region.size(), MADV_SEQUENTIAL) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
#else
    (void)region;
#endif
    return {};
  }

  std::error_code advise_random(std::span<std::byte> region) override {
#ifdef MADV_RANDOM
    if (madvise(region.data(), region.size(), MADV_RANDOM) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
#else
    (void)region;
#endif
    return {};
  }

  std::error_code advise_willneed(std::span<std::byte> region) override {
    return willneed(region, /*check_resident=*/true);
  }

  std::error_code advise_willneed_unchecked(
      std::span<std::byte> region) override {
    return willneed(region, /*check_resident=*/false);
  }

  std::error_code willneed(std::span<std::byte> region, bool check_resident) {
#ifdef MADV_WILLNEED
    // madvise() requires a page-aligned start address.  Regions handed out
    // by map_region() may start mid-page (a document begins at an arbitrary
    // file offset), so round the start down to the page boundary and extend
    // the length to match — this stays within the enclosing mapping,
    // mirroring sync() and unmap_region().  Without this the call fails with
    // EINVAL and the readahead silently never happens.
    long page_size = sysconf(_SC_PAGESIZE);
    auto addr = reinterpret_cast<uintptr_t>(region.data());
    uintptr_t page_addr = addr & ~(page_size - 1);
    size_t advise_length = region.size() + (addr - page_addr);

#if defined(__linux__)
    // Skip the hint only when EVERY page of the range is already resident.
    // On resident pages MADV_WILLNEED queues no I/O but still walks every
    // page, once per chunk call below, and the caller's re-advise filter
    // lets a warm document through again after 2 s or on a slot collision:
    // with 64 KiB chunks that walk cost 7 % of warm 512 KiB view reads.  The
    // check must be exhaustive: a partly resident document is common (pages
    // survive reclaim, and drop_caches, one by one), and skipping its hint
    // costs one serial 4 KiB fault per missing page -- ~10 ms for a 512 KiB
    // document, measured when a one-page probe was tried.
    if (check_resident && pages_resident(page_addr, advise_length,
                                         static_cast<size_t>(page_size))) {
      return {};
    }
#else
    (void)check_resident;
#endif

    // Issue the advice in bounded chunks, for two reasons.
    //
    // Coverage: Linux clamps ONE MADV_WILLNEED to max(bdi->io_pages,
    // ra_pages) pages (force_page_cache_ra()), so a single call over a
    // multi-megabyte range reads ahead only the first ~1 MB of it and the
    // rest still faults in one page at a time.  Each call gets its own
    // budget, so chunking is what covers the whole document.
    //
    // Latency: the call is not free.  Before it submits any I/O the kernel
    // allocates, zeroes and inserts into the page cache every page of the
    // chunk, and the pages of one read unlock together when the whole bio
    // completes.  One 512 KiB call therefore leaves the device idle for
    // ~150 us of page setup, then hands it one large request that the CRC
    // pass must wait out in full (measured: a cold 512 KiB document took
    // ~160 us in madvise plus ~410 us waiting, 0.84 GB/s).  64 KiB chunks
    // put the first request on the device after a fraction of that setup,
    // keep several requests in flight while the rest is set up, and never
    // leave the CRC pass stalled on one large request (512 KiB documents:
    // 1.70 GB/s).  A 512 KiB chunk anywhere in a document of up to 2 MiB
    // costs 10-20 %; 32 KiB and 16 KiB chunks were slower.  Past a few MiB
    // the device is the bottleneck and the syscall count is what is left
    // (uniform 64 KiB chunks cost a 32 MiB document ~1.3 ms, -5 %), so the
    // first 4 MiB of a document goes out in 64 KiB chunks and the rest in
    // 512 KiB chunks.  Numbers: doc/kv-cache-benchmark.md, "Readahead
    // chunking".  The caller advises a given document once
    // (Volume::maybe_advise_readahead).
    constexpr size_t kHeadChunkBytes = size_t{64} * 1024;
    constexpr size_t kHeadBytes = size_t{4} * 1024 * 1024;
    constexpr size_t kTailChunkBytes = size_t{512} * 1024;
    size_t advised = 0;
    while (advise_length > 0) {
      const size_t limit =
          advised < kHeadBytes ? kHeadChunkBytes : kTailChunkBytes;
      const size_t chunk = advise_length < limit ? advise_length : limit;
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      if (madvise(reinterpret_cast<void *>(page_addr), chunk, MADV_WILLNEED) <
          0) {
        return std::make_error_code(static_cast<std::errc>(errno));
      }
      page_addr += chunk;
      advise_length -= chunk;
      advised += chunk;
    }
#else
    (void)region;
    (void)check_resident;
#endif
    return {};
  }

  [[nodiscard]] bool range_resident(
      std::span<const std::byte> region) const override {
#if defined(__linux__)
    if (region.empty()) {
      return true;
    }
    const auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto addr = reinterpret_cast<uintptr_t>(region.data());
    const uintptr_t page_addr = addr & ~(page_size - 1);
    return pages_resident(page_addr, region.size() + (addr - page_addr),
                          page_size);
#else
    (void)region;
    return false;
#endif
  }

  std::error_code advise_dontneed(std::span<std::byte> region) override {
#ifdef MADV_DONTNEED
    if (madvise(region.data(), region.size(), MADV_DONTNEED) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
#else
    (void)region;
#endif
    return {};
  }

  std::error_code advise_readahead(uint64_t file_offset,
                                   size_t length) override {
#if defined(F_RDADVISE)
    if (_fd < 0) {
      return std::make_error_code(std::errc::bad_file_descriptor);
    }
    if (length == 0) {
      return {};
    }
    // Darwin's asynchronous readahead: it queues a clustered read of the
    // range into the unified buffer cache and returns immediately, so a
    // subsequent fault on the shared mapping is a minor fault instead of a
    // serial 4 KiB major fault.  ra_count is an int, so a range larger than
    // INT_MAX is clamped; that only shortens the hint.
    struct radvisory ra;
    ra.ra_offset = static_cast<off_t>(file_offset);
    ra.ra_count = length > static_cast<size_t>(INT_MAX)
                      ? INT_MAX
                      : static_cast<int>(length);
    if (fcntl(_fd, F_RDADVISE, &ra) < 0) {
      return std::make_error_code(static_cast<std::errc>(errno));
    }
    return {};
#else
    (void)file_offset;
    (void)length;
    return std::make_error_code(std::errc::not_supported);
#endif
  }

  [[nodiscard]] bool supports_advise_readahead() const noexcept override {
#if defined(F_RDADVISE)
    return true;
#else
    return false;
#endif
  }

  [[nodiscard]] uint64_t file_size() const override { return _file_size; }

  [[nodiscard]] const std::byte *persistent_base() const override {
    return _persistent_base;
  }
  [[nodiscard]] intptr_t native_fd() const override { return _fd; }

 private:
  int _fd = -1;
  uint64_t _file_size = 0;
  OpenMode _mode = OpenMode::ReadOnly;
  std::byte *_persistent_base = nullptr;
  size_t _persistent_size = 0;
};

#endif  // CYCLONE_USE_POSIX_MMAP

#ifdef CYCLONE_USE_WIN32_MMAP

// Cached allocation granularity (constant for process lifetime).
static DWORD win32_allocation_granularity() {
  static DWORD granularity = [] {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwAllocationGranularity;
  }();
  return granularity;
}

class Win32MappedFile : public MappedFile {
 public:
  Win32MappedFile() = default;
  // The destructor releases through a non-virtual helper: no virtual
  // dispatch during destruction, and the same code path as close().
  ~Win32MappedFile() override { release_resources(); }

  std::expected<void, std::error_code> open(const std::string &path,
                                            OpenMode mode) override {
    if (_file_handle != INVALID_HANDLE_VALUE) {
      return make_unexpected(
          std::make_error_code(std::errc::device_or_resource_busy));
    }

    // Every open allows FILE_SHARE_DELETE, read-only ones included, so no
    // reader blocks another process from removing or renaming the file while
    // it stays open and mapped (POSIX-like unlink-while-mapped). A cache
    // purge by another process relies on this; the descriptor Volume holds
    // for the same file uses the same share mode. Where POSIX delete
    // semantics are unavailable (Windows older than 10 1709 / Server 2019, or
    // a non-NTFS filesystem), a deleted name stays reserved until the last
    // handle closes; callers that need the name back rename the file aside
    // first.
    DWORD access = GENERIC_READ;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_DELETE;
    DWORD creation = OPEN_EXISTING;

    switch (mode) {
      case OpenMode::ReadOnly:
        access = GENERIC_READ;
        share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        creation = OPEN_EXISTING;
        break;
      case OpenMode::ReadWrite:
        access = GENERIC_READ | GENERIC_WRITE;
        share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        creation = OPEN_EXISTING;
        break;
      case OpenMode::Create:
        access = GENERIC_READ | GENERIC_WRITE;
        share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        creation = OPEN_ALWAYS;
        break;
    }

    _file_handle =
        create_file_utf8(path, access, share, creation, FILE_ATTRIBUTE_NORMAL);

    if (_file_handle == INVALID_HANDLE_VALUE) {
      return make_unexpected(
          std::error_code(GetLastError(), std::system_category()));
    }

    LARGE_INTEGER size;
    if (!GetFileSizeEx(_file_handle, &size)) {
      const DWORD saved_error = GetLastError();
      CloseHandle(_file_handle);
      _file_handle = INVALID_HANDLE_VALUE;
      return make_unexpected(
          std::error_code(saved_error, std::system_category()));
    }

    _file_size = size.QuadPart;
    _mode = mode;
    return {};
  }

  void close() override { release_resources(); }

  void release_resources() {
    if (_persistent_base != nullptr) {
      UnmapViewOfFile(_persistent_base);
      _persistent_base = nullptr;
      _persistent_size = 0;
    }
    if (_persistent_mapping != INVALID_HANDLE_VALUE) {
      CloseHandle(_persistent_mapping);
      _persistent_mapping = INVALID_HANDLE_VALUE;
    }
    if (_file_handle != INVALID_HANDLE_VALUE) {
      CloseHandle(_file_handle);
      _file_handle = INVALID_HANDLE_VALUE;
    }
    _file_size = 0;
  }

  bool is_open() const override { return _file_handle != INVALID_HANDLE_VALUE; }

  std::expected<void, std::error_code> map_whole_file(MapMode mode) override {
#ifdef CYCLONE_TEST_SEAMS
    if (g_fail_whole_file_map.load(std::memory_order_relaxed)) {
      return make_unexpected(
          std::make_error_code(std::errc::not_enough_memory));
    }
#endif
    if (_file_handle == INVALID_HANDLE_VALUE) {
      return make_unexpected(
          std::make_error_code(std::errc::bad_file_descriptor));
    }
    if (_persistent_base != nullptr) {
      return {};  // Already mapped
    }
    if (_file_size == 0) {
      return {};  // Nothing to map
    }

    DWORD protect =
        (mode == MapMode::ReadWrite) ? PAGE_READWRITE : PAGE_READONLY;
    DWORD map_access =
        (mode == MapMode::ReadWrite) ? FILE_MAP_WRITE : FILE_MAP_READ;

    HANDLE mapping =
        CreateFileMappingA(_file_handle, nullptr, protect, 0, 0, nullptr);
    if (mapping == nullptr) {
      return make_unexpected(
          std::error_code(GetLastError(), std::system_category()));
    }

    void *addr = MapViewOfFile(mapping, map_access, 0, 0, 0);
    if (addr == nullptr) {
      DWORD err = GetLastError();
      CloseHandle(mapping);
      return make_unexpected(std::error_code(err, std::system_category()));
    }

    _persistent_base = static_cast<std::byte *>(addr);
    _persistent_size = static_cast<size_t>(_file_size);
    _persistent_mapping = mapping;
    return {};
  }

  std::expected<std::span<std::byte>, std::error_code> map_region(
      uint64_t offset, size_t length, MapMode mode) override {
    if (_file_handle == INVALID_HANDLE_VALUE) {
      return make_unexpected(
          std::make_error_code(std::errc::bad_file_descriptor));
    }

    // Fast path: return sub-span of persistent mapping
    if (_persistent_base != nullptr) {
      if (offset > _persistent_size || length > _persistent_size - offset) {
        return make_unexpected(
            std::make_error_code(std::errc::invalid_argument));
      }
      return std::span<std::byte>(_persistent_base + offset, length);
    }

    // Slow path: the same bounds as the fast path, against the file size.
    // Keeps both platforms refusing the same ranges.
    if (offset > _file_size || length > _file_size - offset) {
      return make_unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    DWORD protect =
        (mode == MapMode::ReadWrite) ? PAGE_READWRITE : PAGE_READONLY;
    DWORD map_access =
        (mode == MapMode::ReadWrite) ? FILE_MAP_WRITE : FILE_MAP_READ;

    HANDLE mapping =
        CreateFileMappingA(_file_handle, nullptr, protect, 0, 0, nullptr);
    if (mapping == nullptr) {
      return make_unexpected(
          std::error_code(GetLastError(), std::system_category()));
    }

    // MapViewOfFile requires offset aligned to allocation granularity
    uint64_t granularity = win32_allocation_granularity();
    uint64_t aligned_offset = offset & ~(granularity - 1);
    size_t offset_adjust = static_cast<size_t>(offset - aligned_offset);
    size_t map_length = length + offset_adjust;

    DWORD offset_high = static_cast<DWORD>(aligned_offset >> 32);
    DWORD offset_low = static_cast<DWORD>(aligned_offset & 0xFFFFFFFF);

    void *addr =
        MapViewOfFile(mapping, map_access, offset_high, offset_low, map_length);
    if (addr == nullptr) {
      DWORD err = GetLastError();
      CloseHandle(mapping);
      return make_unexpected(std::error_code(err, std::system_category()));
    }
    CloseHandle(mapping);

    // Return span starting at the actual requested offset
    std::byte *data = static_cast<std::byte *>(addr) + offset_adjust;
    return std::span<std::byte>(data, length);
  }

  std::error_code unmap_region(std::span<std::byte> region) override {
    // No-op when persistent mapping is active — the whole file stays mapped
    if (_persistent_base != nullptr) {
      return {};
    }

    // The region pointer may be offset from the MapViewOfFile base due to
    // alignment adjustment.  MapViewOfFile returns addresses aligned to the
    // allocation granularity, so round down to find the original base.
    uintptr_t addr = reinterpret_cast<uintptr_t>(region.data());
    uintptr_t base_addr =
        addr & ~(static_cast<uintptr_t>(win32_allocation_granularity()) - 1);

    if (!UnmapViewOfFile(reinterpret_cast<void *>(base_addr))) {
      return std::error_code(GetLastError(), std::system_category());
    }
    return {};
  }

  std::error_code sync(std::span<std::byte> region, SyncMode mode) override {
    // FlushViewOfFile initiates a write to the filesystem cache (async).  It
    // can fail with ERROR_LOCK_VIOLATION for a moment while others store into
    // the view, so that error alone is tried again: 8 more times, after 127 ms
    // of sleep in total (callers can hold a stripe's locks here).
    constexpr int kFlushRetries = 8;
    for (int retry = 0; !FlushViewOfFile(region.data(), region.size());
         ++retry) {
      const DWORD error = GetLastError();
      if (error != ERROR_LOCK_VIOLATION || retry == kFlushRetries) {
        return std::error_code(static_cast<int>(error), std::system_category());
      }
      Sleep(std::min<DWORD>(DWORD{1} << retry, 32));
    }
    // For synchronous mode, also call FlushFileBuffers to ensure data
    // reaches stable storage.  Skip for async to avoid blocking.
    if (mode == SyncMode::Sync && _file_handle != INVALID_HANDLE_VALUE) {
      if (!FlushFileBuffers(_file_handle)) {
        return std::error_code(GetLastError(), std::system_category());
      }
    }
    return {};
  }

  std::error_code advise_sequential(std::span<std::byte> region) override {
    (void)region;
    return {};
  }

  std::error_code advise_random(std::span<std::byte> region) override {
    (void)region;
    return {};
  }

  std::error_code advise_willneed(std::span<std::byte> region) override {
    // Windows equivalent of MADV_WILLNEED: ask the memory manager to fetch
    // the range in as few large I/Os as it can.  PrefetchVirtualMemory has
    // been available since Windows 8 / Server 2012 -- the version guard is
    // for toolchains whose headers still default to an older target, where
    // this degrades to the no-op it was before.  Like the POSIX side this
    // is a pure hint, so a failure is not an error for the caller.
#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0602
    if (region.empty()) {
      return {};
    }
    WIN32_MEMORY_RANGE_ENTRY entry;
    entry.VirtualAddress = region.data();
    entry.NumberOfBytes = region.size();
    if (PrefetchVirtualMemory(GetCurrentProcess(), 1, &entry, 0) == 0) {
      return std::error_code(static_cast<int>(GetLastError()),
                             std::system_category());
    }
#else
    (void)region;
#endif
    return {};
  }

  std::error_code advise_dontneed(std::span<std::byte> region) override {
    (void)region;
    return {};
  }

  // Windows has no file-offset readahead call that beats
  // PrefetchVirtualMemory, so the readahead hint stays on
  // advise_willneed(); see Volume::maybe_advise_readahead.
  std::error_code advise_readahead(uint64_t file_offset,
                                   size_t length) override {
    (void)file_offset;
    (void)length;
    return std::make_error_code(std::errc::not_supported);
  }

  bool supports_advise_readahead() const noexcept override { return false; }

  uint64_t file_size() const override { return _file_size; }

  const std::byte *persistent_base() const override { return _persistent_base; }
  intptr_t native_fd() const override {
    return reinterpret_cast<intptr_t>(_file_handle);
  }

 private:
  HANDLE _file_handle = INVALID_HANDLE_VALUE;
  uint64_t _file_size = 0;
  OpenMode _mode = OpenMode::ReadOnly;
  std::byte *_persistent_base = nullptr;
  size_t _persistent_size = 0;
  HANDLE _persistent_mapping = INVALID_HANDLE_VALUE;
};

#endif  // CYCLONE_USE_WIN32_MMAP

#ifdef CYCLONE_TEST_SEAMS
void MappedFile::set_whole_file_map_failure_for_testing(bool fail) noexcept {
  g_fail_whole_file_map.store(fail, std::memory_order_relaxed);
}
#endif

std::unique_ptr<MappedFile> MappedFile::create() {
#ifdef CYCLONE_USE_WIN32_MMAP
  return std::make_unique<Win32MappedFile>();
#else
  return std::make_unique<PosixMappedFile>();
#endif
}

}  // namespace cyclone
