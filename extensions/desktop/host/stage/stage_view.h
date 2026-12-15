// stage_view.h - the 台前调度 windows: the strip of cards along the screen edge and the full-screen layer the
// windows fly in during a switch. Both are DirectComposition trees: hover, the strip sliding in and out and
// the flights are composition animations the compositor runs at the display's rate, so the host's thread
// does no per-frame work and nothing is drawn while idle. The strip never takes the focus: clicking a card
// leaves the fullscreen app (AutoCAD) focused until the switch itself.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/stage/stage_strip_render.h"
#include "host/render/tile_liquid_glass.h"

#include <functional>
#include <memory>
#include <vector>

namespace pulse::desktop::stage {

class StageView {
public:
    enum class Mode : uint8_t { Hidden, Shown, Overlay };   // Overlay: over a window, on its own sheet
    // What a click on a card asks for: up on the stage (the stalest group back when full), only this group
    // (Ctrl), or joining without sending anyone back (Shift, or dragged onto the stage).
    enum class PickMode : uint8_t { Join, Solo, Keep };
    struct Callbacks {
        std::function<void(uint32_t group, PickMode mode)> pick; // a card clicked
        std::function<void(uint32_t group, POINT screen)> menu; // a card or a stage bar item right-clicked
        std::function<void(uint32_t group, bool close)> bar;    // a stage bar item clicked (focus it), or its × (back)
        std::function<void()> hotkey;                           // the 台前调度 shortcut
    };
    struct Flight {
        std::shared_ptr<const StageImage> image;
        RECT from{}, to{};       // screen px; the picture keeps its aspect, fitted to `to`'s height
        bool fade_at_end = true; // arriving windows: the real window is underneath when it lands
    };

    StageView();
    ~StageView();
    StageView(const StageView&) = delete;
    StageView& operator=(const StageView&) = delete;

    void SetCallbacks(Callbacks cb) { callbacks_ = std::move(cb); }
    // Cards in strip order (big cards first, then the shelf); unchanged cards keep their surfaces. `appear` cards
    // fade in after `appear_delay_s`. `bar`: the stage bar, drawn only when `show_bar`.
    void SetCards(const std::vector<StripCard>& cards, const StageBar& bar, bool show_bar, const RECT& work_px, float scale,
                  bool right_side, bool dark, const std::vector<uint32_t>& appear = {}, double appear_delay_s = 0.0);
    void SetMode(Mode mode);
    // What lies under the band (FrostBehindBand), for the sheet's glass; null: the sheet's plain tint. A
    // picture that arrives while the sheet is out fades in over it.
    void SetSheetBackdrop(std::shared_ptr<const StageImage> behind);
    Mode GetMode() const noexcept { return mode_; }
    // Screen px of each stacked picture of a card (back to front), for flights from / to it.
    bool CardMinis(uint32_t group, std::vector<RECT>& out) const;
    // The pictures rest where they start for kFlightStartHoldS, then move for `seconds`.
    void Fly(const std::vector<Flight>& flights, double seconds);
    // The flight layer stays up, empty and click-through, while `ready`: showing a window takes the compositor
    // a frame or more (on a virtual display adapter ~190 ms), and a switch must not wait for it. Off while a
    // fullscreen app is in front, so nothing of ours lies over it.
    void SetFlightLayerReady(bool ready);
    double LastFlyBuildMs() const noexcept { return fly_build_ms_; }   // diagnostics: pictures onto the layer
    void Tick(uint64_t now_ms);
    bool Animating(uint64_t now_ms) const noexcept;
    bool Contains(POINT screen) const noexcept;   // over the strip's sheet or a card
    // Raw mouse motion away from the screen edge while the cursor rests on it (DIP since the last take).
    void TrackPush(bool on) noexcept;
    double TakePush() noexcept;
    bool RegisterHotkey(UINT mods, UINT vk) noexcept;
    // Diagnostics (the live check): hover a card as if the pointer rested on it (-1: none).
    void SimulateHover(int index);
    bool Dragging() const noexcept;
    void Shutdown() noexcept;   // windows and GPU objects go; the next use builds them again
    HWND StripHwnd() const noexcept;
    // The stage bar's Liquid Glass (the desktop's TileLiquidGlassRenderer with the user's settings `cfg`): on the desktop
    // it bends `wallpaper` (the screen px `covers`); over a window, the band's picture (SetSheetBackdrop). Off, or
    // when the glass cannot be drawn: the bar's plain body.
    void SetBarGlass(bool on, const render::TileGlassConfig& cfg, std::shared_ptr<const StageImage> wallpaper, const RECT& covers);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Callbacks callbacks_;
    Mode mode_ = Mode::Hidden;
    double fly_build_ms_ = 0;
};

}  // namespace pulse::desktop::stage
