// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

// The fill of a slot through the mapped volume, as Windows does it
// (src/io/mapped_fill.hpp).  The layout is checked everywhere; the guard
// against a page that cannot be read exists only with the MSVC compilers.

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <vector>

#include "io/mapped_fill.hpp"

#ifdef _MSC_VER
#include "core/volume.hpp"
#include "cyclone/key.hpp"
#include "support/temp_cache.hpp"
#endif

using namespace cyclone;

TEST_CASE("A mapped fill writes head, tail and zeros in place", "[io][fill]") {
  const std::vector<std::byte> head(5, std::byte{0x11});
  const std::vector<std::byte> tail(7, std::byte{0x22});
  for (const bool with_tail : {false, true}) {
    CAPTURE(with_tail);
    std::vector<std::byte> want(head);
    if (with_tail) {
      want.insert(want.end(), tail.begin(), tail.end());
    }
    want.insert(want.end(), 3, std::byte{0});
    want.push_back(std::byte{0xFF});  // behind the fill: untouched

    std::vector<std::byte> area(want.size(), std::byte{0xFF});
    MappedFill fill;
    fill.to = area.data();
    fill.head = head;
    if (with_tail) {
      fill.tail = tail;
    }
    fill.zeros = 3;
    CHECK(fill_mapped(fill));
    CHECK(std::ranges::equal(area, want));
  }
}

#ifdef _MSC_VER
TEST_CASE("A page that cannot be read is reported, not raised",
          "[io][fill][windows]") {
  CHECK(run_guarding_page_errors(+[](void*) {}, nullptr));
  CHECK_FALSE(run_guarding_page_errors(
      +[](void*) { RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 0, nullptr); },
      nullptr));
}

TEST_CASE("A fill over a page that cannot be read fails the write only",
          "[io][fill][windows]") {
  TempCacheDir tmp("fill_fault");
  VolumeConfig config;
  config.path = tmp.path();
  config.size = size_t{16} << 20;
  MultiProcessConfig mp;
  mp.set_enabled(true).set_process_index(0).set_total_processes(1);
  Volume volume(config, mp);
  REQUIRE(volume.open().has_value());

  const std::vector<std::byte> body(4096, std::byte{0x5A});
  const auto write = [&](bool alternate) {
    const CacheKey key("page");
    auto handle = alternate ? volume.write_alternate_sync(
                                  key, AlternateId::AVIF, body.size())
                            : volume.write_sync(key, body.size());
    REQUIRE(handle.has_value());
    REQUIRE(handle->write_sync(body).has_value());
    return handle->close_sync();
  };
  for (const bool alternate : {false, true}) {
    CAPTURE(alternate);
    g_mapped_fill_fault_for_test.store(true);
    const auto failed = write(alternate);
    g_mapped_fill_fault_for_test.store(false);
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error() == CacheError::IoError);
    // The write lock and the slot were given back.
    CHECK(write(alternate).has_value());
  }
  CHECK(volume.stats().write_lock_escalation_takeovers == 0);
  volume.close();
}
#endif  // _MSC_VER
