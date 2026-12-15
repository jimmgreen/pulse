// stage_reveal.h - when the 台前调度 strip shows (pure, unit tested). The same gates as the design mock:
// over ordinary windows the strip simply shows, or comes out after a short rest at the edge when a window
// covers its band; over a fullscreen app (AutoCAD) it takes a rest *and* a push past the edge, never while
// a mouse button is held (drawing, box-selecting, panning) and not just after one is released; over an
// exclusive fullscreen game or a presentation it never shows at all.
#pragma once
#include <cstdint>

namespace pulse::desktop::stage {

// Covering: maximised (with the taskbar hidden a maximised window is as big as the screen) - the strip needs a
// deliberate rest at the edge, never with a button held, but no push. Fullscreen: a borderless window over the
// whole monitor (AutoCAD, a video player, a game in a window) - rest and push.
enum class ForegroundKind : uint8_t { Normal = 0, Fullscreen = 1, Exclusive = 2, Covering = 3 };
enum class FullscreenReveal : uint8_t { Push = 0, HotkeyOnly = 1, Off = 2 };

inline constexpr double kDwellNormalMs = 250.0;     // rest at the edge when a window covers the strip
inline constexpr double kDwellFullscreenMs = 420.0; // same as the Dock's edge reveal
inline constexpr double kPushDip = 60.0;            // raw movement past the edge after the cursor stopped there
inline constexpr double kReleaseGraceMs = 300.0;    // a pan that ends at the edge does not open it
inline constexpr double kLeaveMs = 320.0;           // a revealed strip closes this long after the pointer left

enum class SideHit : uint8_t { Away, Near, Edge };

// Monitor-relative x, work-area-relative y. Keep the title/menu rows out of both
// the dwell timer and the fast pointer ticks, even where they meet the side.
constexpr SideHit HitSide(int x, int y, int width, int height, bool right, float scale) noexcept {
    if (x < 0 || x >= width || y < 0 || y >= height) return SideHit::Away;
    const int menu = static_cast<int>(96.0f * scale + 0.5f);
    if (y < menu && y < height / 4) return SideHit::Away;
    const int distance = right ? width - 1 - x : x;
    if (distance < 2) return SideHit::Edge;
    return distance < 32 ? SideHit::Near : SideHit::Away;
}

struct RevealInput {
    ForegroundKind foreground = ForegroundKind::Normal;
    bool strip_covered = false;      // a stage window overlaps the strip's band, or 最近使用 is set to auto-hide
    bool at_edge = false;            // the cursor rests on the strip's screen edge
    double dwell_ms = 0.0;           // for how long, continuously
    double push_dip = 0.0;           // outward raw movement since it got there
    bool button_held = false;        // left, right or middle button, or a pen tip
    bool moving_window = false;      // a window is being dragged (EVENT_SYSTEM_MOVESIZESTART)
    double ms_since_release = 1e9;   // since the last button went up
    FullscreenReveal fullscreen_mode = FullscreenReveal::Push;
    bool app_rule_off = false;       // the foreground app's own rule turns the strip off
};

enum class Reveal : uint8_t {
    Shown,       // nothing covers the band: the strip is simply there
    Hidden,      // covered (or fullscreen) and the pointer is elsewhere
    Waiting,     // at the edge, the rest or the push is not complete yet
    Reveal,      // come out now, over whatever is there
    Suppressed,  // at the edge but a button is held or was just released
    Disabled,    // exclusive fullscreen, or turned off for this app / for fullscreen apps
};

constexpr Reveal DecideReveal(const RevealInput& in) noexcept {
    if (in.foreground == ForegroundKind::Exclusive) return Reveal::Disabled;
    if (in.foreground == ForegroundKind::Fullscreen) {
        if (in.fullscreen_mode == FullscreenReveal::Off || in.app_rule_off) return Reveal::Disabled;
        if (in.fullscreen_mode == FullscreenReveal::HotkeyOnly || !in.at_edge) return Reveal::Hidden;
        if ((in.button_held && !in.moving_window) || in.ms_since_release < kReleaseGraceMs) return Reveal::Suppressed;
        return (in.dwell_ms >= kDwellFullscreenMs && in.push_dip >= kPushDip) ? Reveal::Reveal : Reveal::Waiting;
    }
    // Dragging a window towards the strip: show it as the drop target.
    if (in.moving_window && in.at_edge) return Reveal::Reveal;
    if (in.foreground == ForegroundKind::Covering) {
        if (!in.at_edge) return Reveal::Hidden;
        if (in.button_held || in.ms_since_release < kReleaseGraceMs) return Reveal::Suppressed;
        return in.dwell_ms >= kDwellFullscreenMs ? Reveal::Reveal : Reveal::Waiting;
    }
    if (!in.strip_covered) return Reveal::Shown;
    if (!in.at_edge) return Reveal::Hidden;
    if (in.button_held) return Reveal::Suppressed;
    return in.dwell_ms >= kDwellNormalMs ? Reveal::Reveal : Reveal::Waiting;
}

// Whether the 台前调度 shortcut may bring the strip out over this foreground.
constexpr bool HotkeyMayReveal(ForegroundKind fg, FullscreenReveal mode, bool app_rule_off) noexcept {
    if (fg == ForegroundKind::Exclusive) return false;
    if (fg == ForegroundKind::Fullscreen && (mode == FullscreenReveal::Off || app_rule_off)) return false;
    return true;
}

}  // namespace pulse::desktop::stage
