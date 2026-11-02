// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
#pragma once
// CRC-32 (the reflected 0xEDB88320 one zip, RAR and PNG use), and the CRC of two runs of bytes joined, from theirs:
// a download in pieces checks its whole file without reading it back. The joining multiplies by x^(8*length) modulo
// the polynomial, the way zlib's crc32_combine does since 1.2.12.
#include <array>
#include <cstddef>
#include <cstdint>

namespace crc {
namespace detail {
constexpr std::uint32_t kPoly = 0xEDB88320u;

constexpr std::array<std::uint32_t, 256> table() {
  std::array<std::uint32_t, 256> out{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = c & 1 ? (c >> 1) ^ kPoly : c >> 1;
    out[i] = c;
  }
  return out;
}
inline constexpr auto kTable = table();

// a * b modulo the polynomial, both reflected.
constexpr std::uint32_t multiply(std::uint32_t a, std::uint32_t b) {
  std::uint32_t m = 1u << 31, p = 0;
  for (;;) {
    if (a & m) {
      p ^= b;
      if ((a & (m - 1)) == 0) break;
    }
    m >>= 1;
    b = b & 1 ? (b >> 1) ^ kPoly : b >> 1;
  }
  return p;
}

// x^(2^k) modulo the polynomial, k = 0..63.
constexpr std::array<std::uint32_t, 64> powers() {
  std::array<std::uint32_t, 64> out{};
  std::uint32_t p = 1u << 30; // x^1
  for (auto& power : out) {
    power = p;
    p = multiply(p, p);
  }
  return out;
}
inline constexpr auto kPowers = powers();
} // namespace detail

// The CRC of `size` more bytes after `crc` (0 to start).
inline std::uint32_t update(std::uint32_t crc, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  crc = ~crc;
  while (size--) crc = detail::kTable[(crc ^ *bytes++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

// The CRC of a run of bytes (CRC `first`) followed by `second_size` bytes (CRC `second`).
inline std::uint32_t combine(std::uint32_t first, std::uint32_t second, std::uint64_t second_size) {
  // x^(8 * second_size): the length in bits, its binary digits picking powers x^(2^k).
  std::uint32_t shift = 1u << 31; // x^0
  for (unsigned k = 3; second_size; second_size >>= 1, ++k)
    if (second_size & 1) shift = detail::multiply(detail::kPowers[k & 63], shift);
  return detail::multiply(shift, first) ^ second;
}
} // namespace crc
