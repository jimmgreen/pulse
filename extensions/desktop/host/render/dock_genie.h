// dock_genie.h - Hardware-accelerated D3D11 + DirectComposition Genie & Scale
// window minimize (collapse into Dock icon) and restore (expand from Dock icon) animator.
// Allocates its overlay swap chain strictly to the animation union rect during playback (~0.42s)
// and releases GPU resources immediately when idle (0 MB idle VRAM).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace pulse::desktop::render {

// Returns true when GUITHREADINFO::flags indicates a modal menu or move/size loop.
bool IsGuiThreadInModalMenuOrMoveSize(DWORD gui_flags) noexcept;

// Returns true for transient Win32 popup menu classes (e.g. "#32768", "DropDown")
// whose presence over a window must never trigger synchronous PrintWindow fallback.
bool IsPopupMenuWindowClass(std::wstring_view class_name) noexcept;

enum class DockMinimizeEffect : uint8_t {
    Off = 0,
    Genie = 1, // Authentic macOS curved S-funnel warp into/out of the Dock icon
    Scale = 2, // Smooth macOS cubic scale & slide into/out of the Dock icon
};

// CPU-side premultiplied BGRA window snapshot used by Genie/Scale minimize & restore animations.
struct DockWindowSnapshot {
    int width = 0;
    int height = 0;
    RECT screen_rect{};
    std::vector<uint32_t> pixels; // Premultiplied BGRA (width * height)

    bool Valid() const noexcept {
        return width > 4 && height > 4 &&
               pixels.size() == static_cast<size_t>(width) * static_cast<size_t>(height);
    }
};

// Controls whether window capture may send PrintWindow(PW_RENDERFULLCONTENT) to the target window.
// PassiveScreenOnly NEVER sends WM_PRINT / PrintWindow to foreground apps (preventing GDI/MFC/DirectX
// toolbar flicker in apps such as AutoCAD).
enum class WindowCaptureMode : uint8_t {
    PassiveScreenOnly = 0,
    PreferScreenFallbackPrint = 1,
};

// Captures a crisp window frame cropped to DWMWA_EXTENDED_FRAME_BOUNDS.
// Uses passive composed-screen BitBlt first when unobstructed (zero WM_PRINT / zero flicker),
// falling back to PrintWindow(PW_RENDERFULLCONTENT) only when mode == PreferScreenFallbackPrint
// and the window is occluded or screen copy cannot capture it.
bool CaptureWindowSnapshotForDock(HWND hwnd,
                                  DockWindowSnapshot& out_snap,
                                  int max_long_edge = 1400,
                                  WindowCaptureMode mode = WindowCaptureMode::PreferScreenFallbackPrint,
                                  HWND ignore_above_hwnd = nullptr);

// Supported native refresh-rate pacing range for Genie/Scale animations (30 Hz power-saving panels up to 480 Hz).
inline constexpr double kGenieMinRefreshHz = 30.0;
inline constexpr double kGenieMaxRefreshHz = 480.0;
inline constexpr double kGenieMinFramePeriodMs = 1000.0 / kGenieMaxRefreshHz;
inline constexpr double kGenieMaxFramePeriodMs = 1000.0 / kGenieMinRefreshHz;

// Resolves the target frame period (ms) from per-monitor EnumDisplaySettingsW Hz (`mon_hz`) and
// DwmGetCompositionTimingInfo period (`dwm_period_ms`). Prefers exact fractional DWM timing when it
// matches the hosting monitor, preserves per-monitor Hz on mixed-refresh multi-monitor setups, and
// clamps cleanly to [30 Hz, 480 Hz] (falling back to 60 Hz when neither source is valid).
double ResolveGenieFramePeriodMs(double mon_hz, double dwm_period_ms) noexcept;

// Advances the animation worker's next target timestamp after a frame completes Present at `present_done_ms`.
// Preserves exact phase lock on steady frames, and re-anchors to `present_done_ms + period_ms` whenever
// a cold GPU Present hiccup or wake stall leaves less than half a frame period before the next beat.
double AdvanceGenieNextTickMs(double prev_target_ms, double present_done_ms, double period_ms) noexcept;

// Lightweight per-animation presentation telemetry recorded by DockGenieAnimator for diagnostics & benchmarks.
struct DockGenieTelemetry {
    double anim_duration_ms = 0.0;
    double frame_period_ms = 0.0;
    std::vector<double> present_timestamps_ms;
    std::vector<double> draw_present_ms;
};

#define PULSE_GENIE_HAS_TELEMETRY 1

// Hardware-accelerated D3D11 + DirectComposition Genie / Scale minimize & restore warp overlay.
class DockGenieAnimator {
public:
    DockGenieAnimator();
    ~DockGenieAnimator();

    DockGenieAnimator(const DockGenieAnimator&) = delete;
    DockGenieAnimator& operator=(const DockGenieAnimator&) = delete;

    bool Initialize(HINSTANCE hinst);
    void Shutdown();

    // Starts a minimize (reverse=false: window -> dock icon) or restore (reverse=true: dock icon -> window) warp.
    // `dock_edge`: 0=Bottom, 1=Left, 2=Right. `on_complete` runs on the UI thread immediately upon completion.
    bool Start(const DockWindowSnapshot& snap,
               RECT window_screen_rect,
               RECT dock_slot_screen_rect,
               bool reverse,
               DockMinimizeEffect style,
               std::function<void()> on_complete = nullptr,
               uint8_t dock_edge = 0);

    // Non-blocking UI-thread state check / completion handoff. Frames are paced by the dedicated VSync thread.
    bool Tick(double now_ms);
    void ForceComplete() noexcept;
    bool IsActive() const noexcept;
    HWND OverlayHandle() const noexcept;
    DockGenieTelemetry LastTelemetry() const;
    // Optional test/diagnostic override for frame pacing period (ms); pass <= 0.0 for native monitor detection.
    void SetFramePeriodOverrideMsForTest(double period_ms) noexcept;

    // Offscreen D3D11 mesh warp preview renderer for headless regression tests & visual snapshots.
    bool RenderPreviewFrame(const DockWindowSnapshot& snap,
                            int canvas_w,
                            int canvas_h,
                            RECT win_rect,
                            RECT dock_rect,
                            float progress,
                            DockMinimizeEffect style,
                            std::vector<uint32_t>& out_bgra,
                            uint8_t dock_edge = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::desktop::render
