#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace action75 {
struct PreviewPixels {
  static constexpr unsigned Width = 768, Height = 288;
  std::uint32_t rgba[Height][Width];

  void sample(const BYTE *src, UINT pitch, UINT width, UINT height) {
    // Average four samples in the original RGBA target, including alpha.
    for (unsigned y = 0; y < Height; ++y) {
      auto row = [&](unsigned n) {
        return reinterpret_cast<const std::uint32_t *>(src + size_t((y * 4 + n) * height / (Height * 4)) * pitch);
      };
      const auto a = row(1), b = row(3);
      for (unsigned x = 0; x < Width; ++x) {
        const unsigned i = (x * 4 + 1) * width / (Width * 4), j = (x * 4 + 3) * width / (Width * 4);
        const auto average = [&](unsigned shift) {
          constexpr unsigned mask = 0x00ff00ff;
          return (((((a[i] >> shift) & mask) + ((a[j] >> shift) & mask) +
                    ((b[i] >> shift) & mask) + ((b[j] >> shift) & mask)) >> 2) & mask) << shift;
        };
        rgba[y][x] = average(0) | average(8);
      }
    }
  }
};
} // namespace action75
