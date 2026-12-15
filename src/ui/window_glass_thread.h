#pragma once
// window_glass_thread.h — Dedicated-thread DirectComposition backdrop swapchain for Liquid Glass.
// Runs on its own D3D11/D2D1 device and IDXGISwapChain1 positioned strictly beneath the UI
// swapchain in Compositor's DirectComposition visual tree, achieving true DWM Mica/Acrylic parity:
//   - UI thread hover/scroll/typing/click pays 0 ms glass HLSL / WGC / video cost.
//   - 60-144 Hz live video/WGC behind Pulse keeps the UI thread at 0 FPS / 0.000 ms.
//   - Pure-translation WM_MOVE / WM_MOVING drag never repaints or blocks the UI thread.

#include "window_glass_backdrop.h"
#include "window_glass_settings.h"
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace pulse::ui {

struct WindowGlassScene {
    static constexpr size_t kMaxPanels = 8;

    int width = 0;
    int height = 0;
    float scale = 1.0f;
    float shell_radius_dip = 8.0f;
    bool dark = false;
    bool is_settings = false;
    bool battery_static = false;
    WindowGlassSettings settings{};
    std::array<GlassPanelSpec, kMaxPanels> panels{};
    size_t panel_count = 0;
    std::wstring background_image;  // empty -> system / desktop organizer wallpaper
    uint64_t material_generation = 0;
    uint64_t tint_key = 0;
    // Optional client-pixel capture rect for WS_CHILD native extension settings (empty elsewhere -> 0 VRAM).
    RECT embedded_capture_rect{};

    bool operator==(const WindowGlassScene& o) const noexcept {
        if (width != o.width || height != o.height || scale != o.scale ||
            shell_radius_dip != o.shell_radius_dip || dark != o.dark ||
            is_settings != o.is_settings || battery_static != o.battery_static ||
            !(settings == o.settings) || panel_count != o.panel_count ||
            material_generation != o.material_generation || tint_key != o.tint_key ||
            embedded_capture_rect.left != o.embedded_capture_rect.left ||
            embedded_capture_rect.top != o.embedded_capture_rect.top ||
            embedded_capture_rect.right != o.embedded_capture_rect.right ||
            embedded_capture_rect.bottom != o.embedded_capture_rect.bottom ||
            background_image != o.background_image) {
            return false;
        }
        const size_t n = (std::min)(panel_count, kMaxPanels);
        for (size_t i = 0; i < n; ++i) {
            if (!(panels[i] == o.panels[i])) return false;
        }
        return true;
    }

    uint64_t ComputeHash() const noexcept {
        auto mix = [](uint64_t h, uint64_t v) noexcept {
            return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
        };
        auto fbits = [](float f) noexcept -> uint64_t {
            uint32_t u = 0;
            std::memcpy(&u, &f, sizeof(u));
            return u;
        };
        uint64_t h = 0xcbf29ce484222325ULL;
        h = mix(h, (uint64_t(uint32_t(width)) << 32) | uint32_t(height));
        h = mix(h, (fbits(scale) << 32) | fbits(shell_radius_dip));
        h = mix(h, (dark ? 1ULL : 0ULL) | (is_settings ? 2ULL : 0ULL) | (battery_static ? 4ULL : 0ULL));
        h = mix(h, (uint64_t(uint32_t(settings.preset)) << 32) | uint32_t(settings.rate));
        h = mix(h, (uint64_t(uint32_t(settings.opacity)) << 32) | uint32_t(settings.thickness));
        h = mix(h, (uint64_t(uint32_t(settings.dispersion)) << 32) | uint32_t(settings.glare));
        h = mix(h, (uint64_t(uint32_t(settings.angle)) << 32) | uint32_t(settings.frost));
        h = mix(h, (settings.menus ? 1ULL : 0ULL) | (settings.pointer ? 2ULL : 0ULL) |
                   (settings.battery ? 4ULL : 0ULL) | (settings.sync ? 8ULL : 0ULL) |
                   (settings.custom ? 16ULL : 0ULL));
        h = mix(h, uint64_t(std::llround(settings.ior * 100.0)));
        h = mix(h, material_generation);
        h = mix(h, tint_key);
        h = mix(h, (uint64_t(uint32_t(embedded_capture_rect.left)) << 32) | uint32_t(embedded_capture_rect.top));
        h = mix(h, (uint64_t(uint32_t(embedded_capture_rect.right)) << 32) | uint32_t(embedded_capture_rect.bottom));
        const size_t n = (std::min)(panel_count, kMaxPanels);
        h = mix(h, n);
        for (size_t i = 0; i < n; ++i) {
            const auto& p = panels[i];
            h = mix(h, (fbits(p.rect_dip.left) << 32) | fbits(p.rect_dip.top));
            h = mix(h, (fbits(p.rect_dip.right) << 32) | fbits(p.rect_dip.bottom));
            h = mix(h, (fbits(p.radius_dip) << 32) | fbits(p.bezel_scale));
            h = mix(h, (fbits(p.extra_blur_dip) << 32) | fbits(p.min_veil_alpha));
            h = mix(h, (fbits(p.max_veil_alpha) << 32) | uint32_t(p.zone_id));
            h = mix(h, (p.elevated ? 1ULL : 0ULL) | (p.draw_rim ? 2ULL : 0ULL));
        }
        for (wchar_t ch : background_image) h = mix(h, static_cast<uint64_t>(ch));
        return h;
    }
};

class WindowGlassThread {
public:
    WindowGlassThread();
    ~WindowGlassThread();
    WindowGlassThread(const WindowGlassThread&) = delete;
    WindowGlassThread& operator=(const WindowGlassThread&) = delete;

    // Starts the dedicated render thread for `hwnd`.
    // Posts `msg_swapchain_ready` to `hwnd` when the backdrop IDXGISwapChain1 is ready
    // (and again if recreated after device loss or unpause).
    // Posts `msg_luma_ready` to `hwnd` ONLY on Frame 1 or when the 16x16 luma grid
    // changes ink polarity/veils (never on steady 60 Hz frames).
    bool Start(HWND hwnd, int w, int h, float scale,
               UINT msg_swapchain_ready, UINT msg_luma_ready);

    // Publishes a new scene snapshot (< 1 us). When `sync_wait` is true, waits up to
    // `sync_timeout_ms` (default 8 ms) for the glass thread to present this scene generation
    // (intended only for rare structural changes like opening Settings or DetailsPanel).
    void PublishScene(const WindowGlassScene& scene, bool sync_wait = false, uint32_t sync_timeout_ms = 8);

    // Lock-free < 1 us UI-thread notifications (zero UI GPU/Wait/Paint work):
    // `(client_origin_x, client_origin_y)` is the client-area top-left in screen pixels.
    void NotifyWindowMoved(int client_origin_x, int client_origin_y) noexcept;
    // `(screen_x, screen_y)` is cursor position in screen pixels.
    void NotifyPointerMoved(int screen_x, int screen_y) noexcept;
    // Suppresses Rim-Only pointer glare wakes during active UI mouse-button drags
    // (marquee, scrollbar, splitter, sidebar/column resize, sliders) to avoid dual-swapchain
    // DWM contention; snaps glare to exact release cursor when cleared.
    void SetInteractiveDrag(bool active) noexcept;
    void NotifyResize(int w, int h, float scale) noexcept;

    // Pauses rendering and releases swapchain/VRAM to ~0 MB (minimize or leaving LiquidGlass).
    // Calling SetPaused(false) rebuilds resources and re-posts `msg_swapchain_ready`.
    void SetPaused(bool paused);
    void InvalidateWallpaper() noexcept;
    void Stop();

    bool Running() const noexcept;
    bool Paused() const noexcept;
    // True once the backdrop swapchain has presented at least one valid glass frame.
    bool Active() const noexcept;
    // Waits up to `timeout_ms` for `Active()` to become true (returns immediately when already
    // active, stopped, or paused). Used on cold start / post-minimize initial bind without
    // forcing a redundant scene generation when pre-warmed Frame 1 is already in flight.
    bool WaitForActive(uint32_t timeout_ms) noexcept;
    // Waits up to `timeout_ms` for the glass thread to present a swapchain frame matching (w, h)
    // for the latest NotifyResize(), keeping MainWindow DComp backdrop clip synchronized with
    // foreground Present() during live drag-resize.
    bool WaitForResizePresented(int w, int h, uint32_t timeout_ms) noexcept;

    // Returns the active backdrop IDXGISwapChain1 for `Compositor::SetBackdropSwapChain`.
    // `CopySwapChain` is preferred because it holds a COM reference across concurrent device resets.
    IDXGISwapChain1* SwapChain() const noexcept;
    bool CopySwapChain(Microsoft::WRL::ComPtr<IDXGISwapChain1>& out) const noexcept;

    static constexpr size_t kPopupSampleSlots = 3;
    static constexpr size_t kPopupGridSide = 16;
    static constexpr size_t kPopupGridPixels = kPopupGridSide * kPopupGridSide;

    // Lock-free double-buffered read of the latest 32x32 premultiplied BGRA luma grid.
    bool CopyLatestLumaGrid(uint32_t (&out_pbgra)[WindowGlassLumaGrid::kGridPixels], uint64_t& out_gen) const noexcept;

    // Lock-free screen-space 16x16 popup luma sampler (slot 0 = root menu, slot 1 = active submenu, slot 2 = dialog/popup).
    // Empty rect disables that slot; ClearPopupSampleRects() releases popup GPU resources immediately.
    void SetPopupSampleRect(size_t slot, const RECT& screen_rect, HWND target_hwnd = nullptr) noexcept;
    void ClearPopupSampleRects() noexcept;
    bool CopyPopupLumaGrid(size_t slot, uint32_t (&out_pbgra)[kPopupGridPixels], RECT& out_rect, uint64_t& out_gen) const noexcept;
    uint64_t PopupLumaGeneration() const noexcept;

    // On-demand DXGI legacy shared texture handle for `scene.embedded_capture_rect` (WS_CHILD
    // native extension settings). Open on UI thread via ID3D11Device::OpenSharedResource ->
    // CreateBitmapFromDxgiSurface. Returns false when capture rect is empty or not yet rendered.
    bool CopyEmbeddedBackdropHandle(HANDLE& out_shared_handle, RECT& out_area, uint64_t& out_gen) const noexcept;

    // Diagnostics / property-test counters:
    uint64_t FramesPresented() const noexcept;
    uint64_t RimOnlyFramesPresented() const noexcept;
    uint64_t RimCacheBytes() const noexcept;
    uint64_t DeviceRecoveries() const noexcept;
    uint64_t SkippedStillDrawingFrames() const noexcept;
    DXGI_SWAP_EFFECT ActiveSwapEffect() const noexcept;
    DXGI_ALPHA_MODE ActiveAlphaMode() const noexcept;
    UINT ActiveSwapChainFlags() const noexcept;
    // Cumulative microseconds full frames spent in the underlay update, drawing, and Present.
    void PhaseMicros(uint64_t out[3]) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::ui
