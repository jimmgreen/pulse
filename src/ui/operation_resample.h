#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace pulse::ui {

// CPU fallback only. Keep the original bilinear filter on premultiplied
// BGRA, sharing column weights across rows and scratch space across frames.
class OperationResampler {
    struct Column { int left, right; float fraction; };
    std::vector<Column> columns_;

public:
    void Scale(const uint8_t* src, int sw, int sh, uint8_t* dst, int w, int h) {
        if (sw == w && sh == h) {
            std::memcpy(dst, src, static_cast<size_t>(w) * h * 4);
            return;
        }
        columns_.resize(w);
        for (int x = 0; x < w; ++x) {
            const float sx = std::clamp((x + .5f) * sw / w - .5f, 0.0f, float(sw - 1));
            const int lo = static_cast<int>(sx);
            columns_[x] = {lo * 4, (std::min)(lo + 1, sw - 1) * 4, sx - lo};
        }
        for (int y = 0; y < h; ++y) {
            const float sy = std::clamp((y + .5f) * sh / h - .5f, 0.0f, float(sh - 1));
            const int lo = static_cast<int>(sy);
            const auto* a = src + static_cast<size_t>(lo) * sw * 4;
            const auto* b = src + static_cast<size_t>((std::min)(lo + 1, sh - 1)) * sw * 4;
            const float fy = sy - lo;
            for (const auto& col : columns_) {
                const float fx = col.fraction;
#if defined(_M_X64) || defined(__SSE2__)
                // Four channels per pixel. No reads beyond the last column.
                const auto pixel = [](const uint8_t* p) {
                    int bits;
                    std::memcpy(&bits, p, 4);
                    const auto zero = _mm_setzero_si128();
                    const auto words = _mm_unpacklo_epi8(_mm_cvtsi32_si128(bits), zero);
                    return _mm_cvtepi32_ps(_mm_unpacklo_epi16(words, zero));
                };
                const auto blend = [](__m128 l, __m128 r, float f) {
                    return _mm_add_ps(_mm_mul_ps(l, _mm_set1_ps(1 - f)), _mm_mul_ps(r, _mm_set1_ps(f)));
                };
                const auto top = blend(pixel(a + col.left), pixel(a + col.right), fx);
                const auto bottom = blend(pixel(b + col.left), pixel(b + col.right), fx);
                const auto value = blend(top, bottom, fy);
                const auto rounded = _mm_cvttps_epi32(_mm_add_ps(value, _mm_set1_ps(.5f)));
                const auto words = _mm_packs_epi32(rounded, rounded);
                const int bits = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
                std::memcpy(dst, &bits, 4);
#else
                for (int c = 0; c < 4; ++c) {
                    const float top = a[col.left+c]*(1-fx) + a[col.right+c]*fx;
                    const float bottom = b[col.left+c]*(1-fx) + b[col.right+c]*fx;
                    dst[c] = static_cast<uint8_t>(std::lround(top*(1-fy) + bottom*fy));
                }
#endif
                dst += 4;
            }
        }
    }
};

} // namespace pulse::ui
