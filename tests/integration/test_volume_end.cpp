// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// The last stripe ends where the file ends, and a document may end exactly
// there.  Reads map a document before they know its length, with some slack;
// that slack must not reach past the end of the file.  The last case damages
// the shared write cursor, which decides where documents start.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "core/document.hpp"
#include "core/volume.hpp"
#include "cyclone/alternate.hpp"
#include "cyclone/config.hpp"
#include "cyclone/error.hpp"
#include "cyclone/key.hpp"
#include "support/temp_cache.hpp"

using namespace cyclone;

namespace {

constexpr size_t kVolumeBytes = size_t{4} << 20;

std::shared_ptr<Volume> open_volume(const std::string &path) {
  VolumeConfig config;
  config.path = path;
  config.size = kVolumeBytes;
  config.verify_checksum_on_read = true;
  MultiProcessConfig multi_process;
  multi_process.set_enabled(true).set_process_index(0).set_total_processes(1);
  auto volume = std::make_shared<Volume>(config, multi_process);
  REQUIRE(volume->open().has_value());
  REQUIRE(volume->stats().stripe_count == 1);
  return volume;
}

std::vector<std::byte> bytes_of(size_t size, int seed) {
  std::vector<std::byte> bytes(size, static_cast<std::byte>(seed));
  return bytes;
}

void finish(std::expected<WriteHandle, CacheError> handle,
            std::span<const std::byte> content) {
  REQUIRE(handle.has_value());
  REQUIRE(handle->write_sync(content).has_value());
  REQUIRE(handle->close_sync().has_value());
}

void put(Volume &volume, const std::string &name, size_t size, int seed) {
  finish(volume.write_sync(CacheKey(name), size), bytes_of(size, seed));
}

uint64_t cursor(const Volume &volume) {
  return VolumeHeader::kSize + volume.bytes_used();
}

// Leaves exactly `room` bytes between the write cursor and the end.
void fill_up_to(Volume &volume, uint64_t room) {
  constexpr uint64_t kStep = uint64_t{64} * 1024;
  int i = 0;
  while (kVolumeBytes - cursor(volume) != room) {
    const uint64_t left = kVolumeBytes - cursor(volume) - room;
    // The last two steps share what is left, so none is below a header.
    const uint64_t step =
        left >= 2 * kStep ? kStep : (left > kStep ? (left / 16 * 8) : left);
    put(volume, "fill-" + std::to_string(i++), step - Document::kHeaderSize, 1);
  }
}

class First : public StorageAlternateSelector {
 public:
  explicit First(AlternateId id) : _id(id) {}
  [[nodiscard]] std::optional<size_t> select(
      std::span<const AlternateInfo> alternates,
      const AlternateSelectionContext & /*ctx*/) const override {
    for (size_t i = 0; i < alternates.size(); ++i) {
      if (alternates[i].id == _id) {
        return i;
      }
    }
    return std::nullopt;
  }

 private:
  AlternateId _id;
};

}  // namespace

TEST_CASE("A document that ends at the end of the volume can be used",
          "[volume][volume_end]") {
  TempCacheDir dir("volume_end");
  auto volume = open_volume(dir.path());
  // Rounded up to the directory's 512-byte size steps, it would end past
  // the file.
  constexpr uint64_t kSlot = 1000;
  constexpr size_t kSize = kSlot - Document::kHeaderSize;
  const CacheKey key("last");
  fill_up_to(*volume, kSlot);
  put(*volume, "last", kSize, 7);
  REQUIRE(cursor(*volume) == kVolumeBytes);
  REQUIRE(volume->stats().wrap_count == 0);

  SECTION("read") {
    auto handle = volume->read_sync(key);
    REQUIRE(handle.has_value());
    CHECK(handle->content().size() == kSize);
    CHECK(handle->content().back() == std::byte{7});
  }
  SECTION("list") {
    auto alternates = volume->list_alternates_sync(key);
    REQUIRE(alternates.has_value());
    CHECK(alternates->size() == 1);
  }
  SECTION("read an alternate") {
    AlternateSelectionContext ctx;
    auto handle =
        volume->read_alternate_sync(key, First(AlternateId::Original), ctx);
    REQUIRE(handle.has_value());
    CHECK(handle->content().size() == kSize);
  }
  SECTION("count a hit") {
    CHECK(volume->update_hit_count_sync(key, AlternateId::Original, 1, 1)
              .has_value());
  }
  SECTION("remove") {
    CHECK(volume->remove_sync(key).has_value());
    CHECK_FALSE(volume->read_sync(key).has_value());
  }
}

TEST_CASE("An alternate chain near the end of the volume is read whole",
          "[volume][volume_end][alternate]") {
  TempCacheDir dir("volume_end_chain");
  auto volume = open_volume(dir.path());
  const CacheKey key("chain");
  fill_up_to(*volume, 8000);
  const auto first = bytes_of(1000, 3);
  const auto second = bytes_of(2000, 4);
  finish(volume->write_alternate_sync(key, AlternateId::Gzip, first.size()),
         first);
  finish(volume->write_alternate_sync(key, AlternateId::Brotli, second.size()),
         second);
  REQUIRE(volume->stats().wrap_count == 0);

  auto alternates = volume->list_alternates_sync(key);
  REQUIRE(alternates.has_value());
  CHECK(alternates->size() == 2);
  AlternateSelectionContext ctx;
  auto gzip = volume->read_alternate_sync(key, First(AlternateId::Gzip), ctx);
  REQUIRE(gzip.has_value());
  CHECK(gzip->content().size() == first.size());
  auto brotli =
      volume->read_alternate_sync(key, First(AlternateId::Brotli), ctx);
  REQUIRE(brotli.has_value());
  CHECK(brotli->content().size() == second.size());
}

TEST_CASE("A misaligned shared write cursor does not make writes unreadable",
          "[volume][volume_end][multiprocess]") {
  TempCacheDir dir("cursor");
  auto volume = open_volume(dir.path());
  auto peer = open_volume(dir.path());
  put(*volume, "before", 500, 1);
  const uint64_t good = cursor(*volume);
  REQUIRE(good % 8 == 0);
  MmapDirectory *shared = peer->mmap_directory_for_test(CacheKey("before"));
  REQUIRE(shared != nullptr);

  SECTION("in the middle") {
    shared->set_shared_write_pos(good + 3);
    put(*volume, "after", 500, 2);
    // Rounded up: what a peer may have reserved below it stays untouched.
    CHECK(cursor(*volume) == good + 8 + 632);
  }
  SECTION("just before the end") {
    shared->set_shared_write_pos(kVolumeBytes - 3);
    put(*volume, "after", 500, 2);
    CHECK(volume->stats().wrap_count == 1);
  }
  CHECK(shared->get_shared_write_pos() % 8 == 0);
  auto handle = volume->read_sync(CacheKey("after"));
  REQUIRE(handle.has_value());
  CHECK(handle->content().front() == std::byte{2});
}
