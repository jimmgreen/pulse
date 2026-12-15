#pragma once
#include <cstddef>
#include <cstdint>

namespace pulse::desktop::video {

// Sample across work the importer already performs. Never delay a frame to
// measure load. Favor DXVA if the CPU is busy or the counters are unavailable.
struct PosterCpuTimes {
    uint64_t idle = 0;
    uint64_t total = 0;

    constexpr bool HasHeadroomSince(PosterCpuTimes start) const noexcept {
        if (!start.total || total <= start.total || idle < start.idle) return false;
        const uint64_t elapsed = total - start.total;
        const uint64_t free = idle - start.idle;
        return free <= elapsed && static_cast<double>(free) / elapsed >= 0.40;
    }
};

// The reference-pool savings matter on large sources. Keep the device
// decoder for HD (including AVC macroblock padding) and for clips above 4K.
constexpr bool UseSingleFrameForSize(uint32_t width, uint32_t height) noexcept {
    const auto pixels = static_cast<uint64_t>(width) * height;
    return pixels > 1920u * 1088u && pixels <= 4096u * 2304u;
}

// Only these AVC profiles are known to be 8-bit. Unknown/High10/High422/High444
// retain the existing P010-first negotiation rather than silently discarding precision.
constexpr bool IsKnownEightBitAvcProfile(uint32_t profile) noexcept {
    return profile == 66 || profile == 77 || profile == 88 || profile == 100;
}

// VP9 uncompressed header: marker 10, profile 00, no existing frame,
// keyframe, then the sync code. Unknown and high-bit-depth inputs stay P010-first.
constexpr bool IsVp9ProfileZeroKeyframe(const uint8_t* data, size_t length) noexcept {
    return data && length >= 4 && (data[0] & 0xfcu) == 0x80u &&
           data[1] == 0x49 && data[2] == 0x83 && data[3] == 0x42;
}

} // namespace pulse::desktop::video
