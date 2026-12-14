// stage_strip_render.h - 台前调度 strip: where its cards go (pure, tested) and how one card is drawn
// (Direct2D, the same code for the live strip and for offscreen snapshots in tests). A card is a stack of
// up to three window pictures, tilted towards the stage as on the Mac; the hovered card straightens.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "host/render/window_snapshot_pixels.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pulse::desktop::render {
class CachedDockSnapshot;
class DesktopTextRenderer;
}

namespace pulse::desktop::stage {

// A picture of a window or an icon: premultiplied BGRA, top-down.
struct StageImage {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> bgra;

    bool Valid() const noexcept {
        const auto count = bgra.empty() ? stored_.Size() : bgra.size();
        return width > 0 && height > 0 && count == static_cast<size_t>(width) * static_cast<size_t>(height);
    }
    bool Packing() const noexcept { return stored_.Packing(); }
    bool UseWindowSnapshot(const render::CachedDockSnapshot& snapshot);
    bool StoreWindowPixels();
    const uint32_t* Pixels(std::vector<uint32_t>& scratch) const;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> Bitmap(ID2D1DeviceContext* dc) const;

private:
    render::WindowSnapshotPixels stored_;
};

struct StripCard {
    uint32_t group = 0;
    std::wstring label;                                    // the app's name (or names, for a merged group)
    int windows = 1;                                       // how many windows the group holds
    bool fullscreen = false;                               // a fullscreen app waiting behind the stage
    std::wstring tag;                                      // shown on the front window ("全屏"), may be empty
    std::vector<std::shared_ptr<const StageImage>> stack;  // back to front, up to three; null = no picture yet
    std::vector<double> aspects;                           // width / height of each stacked window
    std::shared_ptr<const StageImage> icon;                // the app icon, may be null
    std::shared_ptr<const StageImage> icon2;               // a merged group's second app, may be null
};

// The stage bar, above the cards while the stage holds more than one app: who is up, who goes back next.
struct StageBarItem {
    uint32_t group = 0;
    std::vector<std::shared_ptr<const StageImage>> icons;  // its apps, up to three; null = no icon yet
    bool focus = false;                                    // has the foreground window
    bool next_out = false;                                 // the next pick sends it back
};
struct StageBar {
    std::vector<StageBarItem> items;   // most recently used first
    std::wstring title;                // "舞台"
    std::wstring count;                // "2/3 席"
    bool full = false;                 // every seat taken
};

// ---- Geometry (DIP unless noted) ---------------------------------------------------------------
inline constexpr float kStripBandDip = 200.0f;     // the band along the screen edge
// A flight's pictures rest where they start for this long before moving. A composition animation's clock starts
// at the commit, but the compositor shows a new visual a frame or two later: without the rest, a window's
// picture first appeared a quarter of the way along (seen at 57 fps: the first ~40 ms skipped), after the
// window itself had already gone.
inline constexpr double kFlightStartHoldS = 0.034;
inline constexpr float kCardW = 150.0f;            // the window stack's box
inline constexpr float kCardH = 96.0f;
inline constexpr float kCardGap = 34.0f;           // between cards (the icon and label hang into it)
inline constexpr float kCardInset = 24.0f;         // from the screen edge
inline constexpr float kCardPad = 18.0f;           // room around the box for shadow, tilt and the hover lift
inline constexpr float kTiltDeg = 22.0f;           // towards the stage; straightens on hover
inline constexpr size_t kStripMaxCards = 6;        // big cards at most; the groups after them wait in the shelf
// The shelf: the groups after the big cards, as icons. Three to a row; four smaller ones when three would leave
// fewer than three big cards (1080p at 150 % with a dozen apps).
inline constexpr float kShelfIconDip = 40.0f;
inline constexpr float kShelfIconDenseDip = 32.0f;
inline constexpr float kShelfRowGap = 14.0f;
inline constexpr float kShelfTop = 18.0f;          // between the last card's label and the first row: the divider
inline constexpr float kShelfPad = 6.0f;           // around an icon's surface: its shadow, badge and hover lift
inline constexpr float kBarInset = 12.0f;          // the stage bar from the band's sides and top
inline constexpr float kBarIconDip = 28.0f;
inline constexpr float kBarGlassPad = 14.0f;   // around the bar's glass: its shadow

struct MiniRect { float x = 0, y = 0, w = 0, h = 0; };

// Where each stacked window sits inside the card box (back to front): the front one fills the box
// keeping its aspect, each one behind is 10 % smaller and steps up and towards the stage.
std::vector<MiniRect> LayoutStack(const std::vector<double>& aspects, bool right_side);

// The stage bar's items (DIP from the bar's top-left), wrapping onto more rows, and its size.
struct BarLayout {
    float w = 0, h = 0;
    std::vector<D2D1_RECT_F> items;
};
BarLayout LayoutStageBar(const StageBar& bar);
int BarItemAt(const BarLayout& lay, D2D1_POINT_2F p);                // -1: none
bool BarCloseAt(const D2D1_RECT_F& item, D2D1_POINT_2F p);           // on the hovered item's ×
inline constexpr float kBarCloseR = 8.0f;

// The band, the stage bar and where each waiting group goes (screen px). Everything fits at once, nothing
// scrolls: big cards first (as many as the shelf leaves room for, at most kStripMaxCards), then the shelf.
struct StripLayout {
    RECT band{};                 // the strip window
    RECT bar{};                  // the stage bar, empty when there is none
    std::vector<RECT> cards;     // big cards (kCardW × kCardH DIP): groups 0 .. cards.size()
    std::vector<RECT> shelf;     // shelf icons: the groups after them
    float shelf_icon = kShelfIconDip;
    LONG divider_y = 0;          // the line above the shelf, 0 when there is no shelf
};
// `groups` wait in the strip; `bar_h` (DIP): the stage bar's height, 0 for none.
StripLayout LayoutStrip(const RECT& work_px, float scale, size_t groups, bool right_side, float bar_h = 0.0f);

// ---- Drawing ------------------------------------------------------------------------------------
// The card's surface is (kCardW + 2·kCardPad) × (kCardH + 2·kCardPad) DIP; the box starts at (kCardPad, kCardPad).
inline constexpr float kCardSurfaceW = kCardW + 2.0f * kCardPad;
inline constexpr float kCardSurfaceH = kCardH + 2.0f * kCardPad;

struct CardStyle {
    bool dark = true;
    bool right_side = false;
    bool tilted = true;
    render::DesktopTextRenderer* text = nullptr;   // the badge and tag text (see DrawCardLabel)
};
// Draws `card` into `dc`'s current target with its top-left at (0, 0) in DIP. `dwrite` may be null (no badge text).
bool DrawCard(ID2D1DeviceContext* dc, const StripCard& card, const CardStyle& style, IDWriteFactory* dwrite);
// The app icon (30 DIP, a white ring around it) and the name tag shown under a hovered card.
inline constexpr float kIconDip = 30.0f;
void DrawCardIcon(ID2D1DeviceContext* dc, const StripCard& card, bool dark);
inline constexpr float kLabelW = 170.0f;
inline constexpr float kLabelH = 24.0f;
// The pill starts at the surface's left edge, or is centred in kLabelW (under a shelf icon).
// Text everywhere in the strip goes through `text` (DirectWrite shaping, LumaText glyphs, as the rest of the
// desktop); without one it is plain DirectWrite.
void DrawCardLabel(ID2D1DeviceContext* dc, const StripCard& card, bool dark, IDWriteFactory* dwrite, bool centred = false,
                   render::DesktopTextRenderer* text = nullptr);
// A group in the shelf: its icon (`size` DIP; a merged group's two apps overlap) with the window count, on a
// surface of size + 2 · kShelfPad.
void DrawShelfIcon(ID2D1DeviceContext* dc, const StripCard& card, float size, bool dark, IDWriteFactory* dwrite,
                   render::DesktopTextRenderer* text = nullptr);
// The stage bar on its own surface (lay.w × lay.h DIP). `hot`: the hovered item, which shows its ×.
// `on_glass`: its Liquid Glass is already drawn under it: only the header and the items. Else its own plain body.
void DrawStageBar(ID2D1DeviceContext* dc, const StageBar& bar, const BarLayout& lay, bool dark, int hot, bool hot_close,
                  IDWriteFactory* dwrite, render::DesktopTextRenderer* text = nullptr, bool on_glass = false);

// The sheet the cards sit on when the strip comes out over a window, in band DIP: around the cards with their
// icons and labels, not the band's whole height (the rest of the band stays the window's, clicks included).
D2D1_RECT_F StripSheetRect(const StripLayout& lay, float scale);
// What lies under the band, for the sheet's glass: from a picture of the band's monitor (`monitor_pic` covers
// `monitor`, screen px), the band's slice (`band`, screen px), made small and frosted (blurred, a little more
// saturated). The sheet stretches it back over the band. Null when the band is not on that picture.
std::shared_ptr<StageImage> FrostBehindBand(const StageImage& monitor_pic, const RECT& monitor, const RECT& band);
// The sheet: frosted glass over `behind` (the band's size, any resolution: FrostBehindBand's) with a soft
// shadow, light from above and fine grain; without `behind`, the same glass with a denser tint. `band_w/h`:
// the surface (band) in DIP; `sheet`: StripSheetRect.
// `live_backdrop`: DWM's live blur is already under the sheet (StageView): only the glass's light, grain and
// edges are drawn, with a faint tint, never an opaque body.
inline constexpr float kSheetRadiusDip = 22.0f;
void DrawStripPanel(ID2D1DeviceContext* dc, float band_w, float band_h, bool dark, const D2D1_RECT_F& sheet,
                    const StageImage* behind = nullptr, bool shadow = true, bool live_backdrop = false);

}  // namespace pulse::desktop::stage
