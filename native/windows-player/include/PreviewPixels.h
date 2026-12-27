#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace action75 {
struct PreviewPixels {
  static constexpr unsigned Width = 768, Height = 288;
  std::uint32_t rgba[Height][Width];

  void sample(const BYTE *src, UINT pitch, UINT width, UINT height) {
    if (width == Width && height == Height) {
      for (unsigned y = 0; y < Height; ++y)
        std::memcpy(rgba[y], src + size_t(y) * pitch, sizeof(rgba[y]));
      return;
    }
    // Average four samples in the original RGBA target, including alpha.
    for (unsigned y = 0; y < Height; ++y) {
      auto row = [&](unsigned n) {
        return reinterpret_cast<const std::uint32_t *>(src + size_t((y * 4 + n) * height / (Height * 4)) * pitch);
      };
      const auto a = row(1), b = row(3);
#if defined(_M_X64) || defined(__SSE2__)
      // At the keyboard's 1920 -> 768 ratio each five-pixel group
      // contributes pairs (0,1) and (3,4). Widen before summing so all
      // four channels retain the scalar path's single truncating divide.
      if (width == Width * 5 / 2) {
        static_assert(Width % 4 == 0);
        const auto sums = [](const std::uint32_t *p) {
          const auto first = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p));
          const auto last = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p + 3));
          const auto grouped = _mm_unpacklo_epi32(first, last);
          return _mm_add_epi16(_mm_unpacklo_epi8(grouped, _mm_setzero_si128()),
                               _mm_unpackhi_epi8(grouped, _mm_setzero_si128()));
        };
        const auto pair = [&](unsigned i) {
          return _mm_srli_epi16(_mm_add_epi16(sums(a + i), sums(b + i)), 2);
        };
        for (unsigned x = 0, i = 0; x < Width; x += 4, i += 10)
          _mm_storeu_si128(reinterpret_cast<__m128i *>(rgba[y] + x),
                           _mm_packus_epi16(pair(i), pair(i + 5)));
        continue;
      }
#endif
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
