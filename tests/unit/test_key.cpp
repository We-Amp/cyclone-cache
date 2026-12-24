// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2024-2026 We-Amp B.V.

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "../../src/core/sha256.hpp"
#include "cyclone/key.hpp"

using namespace cyclone;

namespace {

// Deterministic message of `size` bytes for the fixed digests below.
std::string pattern_message(size_t size) {
  std::string message(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    message[i] = static_cast<char>((i * 7 + 1) & 0xFF);
  }
  return message;
}

}  // namespace

TEST_CASE("CacheKey from string", "[key]") {
  CacheKey key("test-url");

  REQUIRE_FALSE(key.is_zero());
  REQUIRE(key.to_hex().size() == 64);
}

TEST_CASE("CacheKey from URL", "[key]") {
  CacheKey key1 = CacheKey::from_url("http://example.com/path");
  CacheKey key2 = CacheKey::from_url("http://example.com/path");
  CacheKey key3 = CacheKey::from_url("http://example.com/other");

  REQUIRE(key1 == key2);
  REQUIRE(key1 != key3);
}

TEST_CASE("CacheKey from URL with hostname", "[key]") {
  CacheKey key1 = CacheKey::from_url("/path", "example.com");
  CacheKey key2 = CacheKey::from_url("/path", "example.com");
  CacheKey key3 = CacheKey::from_url("/path", "other.com");

  REQUIRE(key1 == key2);
  REQUIRE(key1 != key3);
}

TEST_CASE("CacheKey hex round-trip", "[key]") {
  CacheKey original("test-data-for-hex-conversion");
  std::string hex = original.to_hex();

  CacheKey restored = CacheKey::from_hex(hex);

  REQUIRE(original == restored);
}

TEST_CASE("CacheKey hash functions", "[key]") {
  CacheKey key("test-key");

  uint32_t segment = key.segment_hash();
  uint32_t bucket = key.bucket_hash();
  uint16_t tag = key.tag();

  REQUIRE(segment != 0);
  REQUIRE(bucket != 0);
  REQUIRE(tag <= 0x0FFF);
}

TEST_CASE("CacheKey zero detection", "[key]") {
  CacheKey empty;
  CacheKey filled("data");

  REQUIRE(empty.is_zero());
  REQUIRE_FALSE(filled.is_zero());
}

TEST_CASE("CacheKey std::hash", "[key]") {
  CacheKey key1("test");
  CacheKey key2("test");
  CacheKey key3("other");

  std::hash<CacheKey> hasher;

  REQUIRE(hasher(key1) == hasher(key2));
  REQUIRE(hasher(key1) != hasher(key3));
}

TEST_CASE("SHA256 finalize leaves the context reusable and in bounds",
          "[key][sha256]") {
  auto hex = [](const std::array<std::byte, 32> &d) {
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (auto b : d) {
      out.push_back(digits[static_cast<unsigned>(b) >> 4]);
      out.push_back(digits[static_cast<unsigned>(b) & 0xf]);
    }
    return out;
  };
  const char abc[] = {'a', 'b', 'c'};
  cyclone::crypto::SHA256 ctx;
  ctx.update(std::as_bytes(std::span(abc)));
  CHECK(hex(ctx.finalize()) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // A second finalize without new input must not write past the block buffer;
  // the context is back in its initial state, so it yields the empty digest.
  CHECK(hex(ctx.finalize()) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

// Checked through CacheKey, so a build with either key hash backend runs them:
// a cache file is valid across both only while the digests agree.
TEST_CASE("CacheKey digests match the published SHA-256 test vectors",
          "[key][sha256]") {
  CHECK(CacheKey(std::string_view("abc")).to_hex() ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // 56 bytes: the length no longer fits behind the padding of block one.
  CHECK(
      CacheKey(std::string_view(
                   "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))
          .to_hex() ==
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // 112 bytes: the same, one block further.
  CHECK(
      CacheKey(std::string_view(
                   "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                   "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"))
          .to_hex() ==
      "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  CHECK(CacheKey(std::string(1000000, 'a')).to_hex() ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("CacheKey digests are right at every padding boundary",
          "[key][sha256]") {
  // Computed with an independent SHA-256 implementation.
  const std::pair<size_t, const char *> digests[] = {
      {55, "16fa57a0a3423a715d594516339f36189d6b5f93754a9714fef202616a9fabfe"},
      {56, "c37b44e5f1b18554b36966f4f8e08bfbf3164c4b6c10374d12d89850892073c5"},
      {63, "bbba992d2c85af960fb2987a1fd05e0aa82a3db3c740dd8982a9e273b75e36a3"},
      {64, "66bd4633ed6f71c4ecfa4763bf7ba1c8ec7612de9aa6c0578a7b675207c71e0b"},
      {65, "9f7dc47107b750a1f3d35db5d9547f24ef40da5b731b9540d4f43710a154f6c9"},
      {119, "a3ed307b730fa77c07531300c6e4a282330011d4d4caf6bb7b63ae05950f4b66"},
      {120, "8e3b15d9fea7472655aa069620b7f8c2e55ee1499f763200a7515fe826e99d20"},
      {1000,
       "095ecb62e30793ab4b954cd6a0586d0cc91f7ea5b1332694d8da780e98676d78"},
  };
  for (const auto &[size, digest] : digests) {
    CAPTURE(size);
    CHECK(CacheKey(pattern_message(size)).to_hex() == digest);
  }
}

TEST_CASE("SHA256 fed in pieces equals the one-shot hash", "[key][sha256]") {
  const std::string message = pattern_message(300);
  const auto bytes = std::as_bytes(std::span(message));
  const auto whole = crypto::SHA256::hash(bytes);

  // Two pieces, split at every position: before, on and across the block
  // boundaries.
  for (size_t split = 0; split <= bytes.size(); ++split) {
    crypto::SHA256 ctx;
    ctx.update(bytes.first(split));
    ctx.update(bytes.subspan(split));
    if (ctx.finalize() != whole) {
      FAIL("split at " << split);
    }
  }
  // Equal pieces of every size up to past one block.
  for (size_t piece = 1; piece <= 130; ++piece) {
    crypto::SHA256 ctx;
    for (size_t at = 0; at < bytes.size(); at += piece) {
      ctx.update(bytes.subspan(at, std::min(piece, bytes.size() - at)));
    }
    if (ctx.finalize() != whole) {
      FAIL("pieces of " << piece);
    }
  }
}
