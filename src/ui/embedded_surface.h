#pragma once
#include "FluentTokens.h"
#include <d2d1_1.h>
#include <wrl/client.h>
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

namespace pulse::ui {
// The host window's own glass under an embedded panel's place, captured directly on the GPU
// (device-shared ID2D1Bitmap1 on the UI thread's shared ID2D1Device): DWM shows a child window
// opaque over its parent, so on glass the panel draws the glass that lies there itself instead
// of letting it show through.
struct EmbeddedBackdrop {
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;    // GPU-only shared bitmap (same ID2D1Device)
    Microsoft::WRL::ComPtr<ID2D1Device> d2d_device; // owning ID2D1Device of `bitmap`
    std::vector<uint32_t> pixels;                   // optional CPU fallback (premultiplied BGRA)
    RECT area{};                                    // in the host's client pixels
    uint64_t generation = 0;

    bool HasContent() const noexcept {
        return bitmap != nullptr || !pixels.empty();
    }
    bool CanDrawOn(ID2D1Device* device) const noexcept {
        return bitmap != nullptr && d2d_device != nullptr && device == d2d_device.Get();
    }
};

// What an embedded panel (docked, content-only: a plugin's settings page) paints on: the wash the
// host page laid under it, the host's glass there when it has one, and, on liquid glass, the host
// page's own theme there (cards, controls and ink fitted to the glass) in place of the panel's own.
struct EmbeddedSurface {
    D2D1_COLOR_F wash{0, 0, 0, 0};
    std::optional<Theme> theme;
    std::shared_ptr<const EmbeddedBackdrop> backdrop;
};

// Perceptually equal Theme comparison (tolerates sub-1-LSB 8-bit float drift & +/-0.0f).
inline bool SameTheme(const std::optional<Theme>& a, const std::optional<Theme>& b) noexcept {
    static_assert(std::is_trivially_copyable_v<Theme>);
    static_assert(sizeof(Theme) % sizeof(float) == 0);
    if (a.has_value() != b.has_value()) return false;
    if (!a) return true;
    constexpr size_t kFloatCount = sizeof(Theme) / sizeof(float);
    constexpr float kEps = 1.0f / 255.0f;
    float fa[kFloatCount];
    float fb[kFloatCount];
    std::memcpy(fa, &*a, sizeof(Theme));
    std::memcpy(fb, &*b, sizeof(Theme));
    for (size_t i = 0; i < kFloatCount; ++i) {
        if (!(std::fabs(fa[i] - fb[i]) <= kEps)) return false;
    }
    return true;
}

inline bool SameSurface(const EmbeddedSurface& a, const EmbeddedSurface& b) noexcept {
    constexpr float kEps = 1.0f / 255.0f;
    const bool same_wash =
        std::fabs(a.wash.r - b.wash.r) <= kEps &&
        std::fabs(a.wash.g - b.wash.g) <= kEps &&
        std::fabs(a.wash.b - b.wash.b) <= kEps &&
        std::fabs(a.wash.a - b.wash.a) <= kEps;
    return same_wash && SameTheme(a.theme, b.theme) && a.backdrop == b.backdrop;
}
} // namespace pulse::ui
