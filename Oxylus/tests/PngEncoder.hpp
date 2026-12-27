#pragma once

#include <algorithm>
#include <span>
#include <string_view>
#include <vector>

#include "Core/Types.hpp"

namespace ox {
inline auto crc32(std::span<const u8> bytes, u32 crc = 0xFFFFFFFF) -> u32 {
  for (const auto byte : bytes) {
    crc ^= byte;
    for (auto bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
    }
  }

  return crc;
}

inline auto push_u32_be(std::vector<u8>& out, u32 value) -> void {
  for (auto shift = 24; shift >= 0; shift -= 8) {
    out.push_back(static_cast<u8>(value >> shift));
  }
}

inline auto push_chunk(std::vector<u8>& out, std::string_view type, std::span<const u8> data) -> void {
  push_u32_be(out, static_cast<u32>(data.size()));
  auto body = std::vector<u8>(type.begin(), type.end());
  body.insert(body.end(), data.begin(), data.end());
  out.insert(out.end(), body.begin(), body.end());
  push_u32_be(out, ~crc32(body));
}

// stored deflate blocks, so no compressor is needed
inline auto encode_png(u32 width, u32 height, std::span<const u8> rgba) -> std::vector<u8> {
  auto raw = std::vector<u8>();
  for (auto y = 0_u32; y < height; y++) {
    raw.push_back(0);
    const auto* row = rgba.data() + static_cast<usize>(y) * width * 4;
    raw.insert(raw.end(), row, row + static_cast<usize>(width) * 4);
  }

  auto zlib = std::vector<u8>{0x78, 0x01};
  for (auto pos = 0_sz; pos < raw.size();) {
    const auto len = std::min<usize>(raw.size() - pos, 65535);
    const auto is_last = pos + len == raw.size();
    zlib.push_back(is_last ? 1 : 0);
    zlib.push_back(static_cast<u8>(len));
    zlib.push_back(static_cast<u8>(len >> 8));
    zlib.push_back(static_cast<u8>(~len));
    zlib.push_back(static_cast<u8>(~len >> 8));
    zlib.insert(
      zlib.end(),
      raw.begin() + static_cast<std::ptrdiff_t>(pos),
      raw.begin() + static_cast<std::ptrdiff_t>(pos + len)
    );
    pos += len;
  }

  auto a = 1_u32;
  auto b = 0_u32;
  for (const auto byte : raw) {
    a = (a + byte) % 65521;
    b = (b + a) % 65521;
  }

  push_u32_be(zlib, (b << 16) | a);

  auto png = std::vector<u8>{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  auto header = std::vector<u8>();
  push_u32_be(header, width);
  push_u32_be(header, height);
  header.insert(header.end(), {8, 6, 0, 0, 0});
  push_chunk(png, "IHDR", header);
  push_chunk(png, "IDAT", zlib);
  push_chunk(png, "IEND", {});

  return png;
}
} // namespace ox
