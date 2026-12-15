#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace pulse::ui {

// A centered square sampled from the already-decoded, premultiplied frame.
// Fixed work and storage irrespective of source size; never reopens the file.
struct PreviewAmbientSample {
    static constexpr unsigned kSide = 12;
    std::array<uint8_t, kSide * kSide * 4> bgra{};
    bool Set(std::span<const uint8_t> pixels, unsigned w, unsigned h, unsigned stride) {
        if (!w || !h || static_cast<uint64_t>(w) * 4 > stride ||
            static_cast<uint64_t>(stride) * h > pixels.size()) return false;
        const unsigned side = (std::min)(w, h), left = (w - side) / 2, top = (h - side) / 2;
        constexpr unsigned taps = 4, grid = taps * kSide;
        std::array<unsigned, grid> offsets{};
        for (unsigned i = 0; i < grid; ++i)
            offsets[i] = static_cast<unsigned>((2 * i + 1) * static_cast<uint64_t>(side) / (2 * grid));
        for (unsigned y = 0; y < kSide; ++y) for (unsigned x = 0; x < kSide; ++x) {
            unsigned sum[4]{};
            for (unsigned j = 0; j < taps; ++j) {
                const auto* row = pixels.data() + static_cast<size_t>(top + offsets[y * taps + j]) * stride;
                for (unsigned i = 0; i < taps; ++i) {
                    const auto* pixel = row + static_cast<size_t>(left + offsets[x * taps + i]) * 4;
                    for (unsigned c = 0; c < 4; ++c) sum[c] += pixel[c];
                }
            }
            for (unsigned c = 0; c < 4; ++c)
                bgra[(y * kSide + x) * 4 + c] = static_cast<uint8_t>((sum[c] + taps * taps / 2) / (taps * taps));
        }
        return true;
    }
};

} // namespace pulse::ui
