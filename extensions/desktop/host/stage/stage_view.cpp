// stage_view.cpp - see stage_view.h.
#include "host/stage/stage_view.h"
#include "host/render/desktop_text_renderer.h"
#include "host/render/tile_liquid_glass.h"

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <functional>

namespace pulse::desktop::stage {
namespace {
using Microsoft::WRL::ComPtr;

constexpr wchar_t kStripClass[] = L"PulseStageStrip";
constexpr wchar_t kFlightClass[] = L"PulseStageFlights";
constexpr int kHotkeyId = 0x5354;
constexpr double kHoverS = 0.22;   // straighten / tilt back
constexpr double kSlideS = 0.30;   // the strip in and out
constexpr double kFadeS = 0.16;    // flights handing over to the real window or the card
constexpr double kMoveS = 0.36;    // cards making room
// A window flying out of its card: its picture rests on the real window this long after landing before it
// fades, so the app has repainted after coming back (restored as the picture lands, see stage_manager.cpp).
constexpr double kLandHoldS = 0.12;
constexpr double kLandFadeS = 0.20;

// Windows animates a top-level window that is shown (a fade and a zoom): the strip and the flight layer come
// and go with every switch, and their own composition animations must start the moment they are shown.
void NoShowTransition(HWND w) noexcept {
    const BOOL off = TRUE;
    DwmSetWindowAttribute(w, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
}

double NowS() {
    static const double freq = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / freq;
}

// A value the compositor animates; Value() is where it is now on this side, so a new animation (a hover
// cut short) starts from where the old one had got to instead of jumping.
struct Eased {
    float from = 0, to = 0;
    double start = 0, dur = 0;
    float Value(double now) const {
        if (dur <= 0 || now >= start + dur) return to;
        if (now <= start) return from;
        const double u = (now - start) / dur;
        return from + (to - from) * static_cast<float>(1.0 - (1.0 - u) * (1.0 - u) * (1.0 - u));
    }
    bool Moving(double now) const { return dur > 0 && now < start + dur; }
};

// from → to over `dur` seconds after `delay`, ease-out cubic: v(t) = a + Δ(3u - 3u² + u³), u = t / dur.
ComPtr<IDCompositionAnimation> EaseAnim(IDCompositionDevice* dev, float from, float to, double dur, double delay = 0.0) {
    ComPtr<IDCompositionAnimation> a;
    if (!dev || FAILED(dev->CreateAnimation(&a))) return a;
    const double t = std::max(dur, 1e-3), d = static_cast<double>(to) - from;
    if (delay > 0) a->AddCubic(0.0, from, 0, 0, 0);
    a->AddCubic(delay, from, static_cast<float>(3.0 * d / t), static_cast<float>(-3.0 * d / (t * t)), static_cast<float>(d / (t * t * t)));
    a->End(delay + t, to);
    return a;
}

struct Gfx {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Factory1> d2df;
    ComPtr<ID2D1Device> d2d;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<IDCompositionDevice> dcomp;
    ComPtr<IDWriteFactory> dw;
    render::DesktopTextRenderer text;   // DirectWrite shaping, LumaText glyphs, as the rest of the desktop
    render::TileLiquidGlassRenderer glass;   // the desktop's Liquid Glass, for the stage bar

    bool Ready() const noexcept { return dcomp && dc; }
    bool Create() {
        if (Ready()) return true;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) &&
            FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)))
            return false;
        if (FAILED(d3d.As(&dxgi)) ||
            FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), reinterpret_cast<void**>(d2df.GetAddressOf()))) ||
            FAILED(d2df->CreateDevice(dxgi.Get(), &d2d)) || FAILED(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)) ||
            FAILED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&dcomp))) ||
            FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) {
            Release();
            return false;
        }
        return true;
    }
    void Release() noexcept { glass.Reset(); text.Reset(); dw.Reset(); dcomp.Reset(); dc.Reset(); d2d.Reset(); d2df.Reset(); dxgi.Reset(); d3d.Reset(); }

    // A composition surface of w × h px drawn in DIP (`scale` px per DIP).
    ComPtr<IDCompositionSurface> Surface(UINT w, UINT h, float scale, const std::function<void(ID2D1DeviceContext*)>& draw) {
        ComPtr<IDCompositionSurface> s;
        if (!Ready() || !w || !h ||
            FAILED(dcomp->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &s)))
            return nullptr;
        POINT off{};
        ComPtr<IDXGISurface> ds;
        if (FAILED(s->BeginDraw(nullptr, IID_PPV_ARGS(&ds), &off))) return nullptr;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                    96.0f * scale, 96.0f * scale);
        ComPtr<ID2D1Bitmap1> bmp;
        if (SUCCEEDED(dc->CreateBitmapFromDxgiSurface(ds.Get(), &props, &bmp))) {
            dc->SetTarget(bmp.Get());
            dc->SetDpi(96.0f * scale, 96.0f * scale);
            dc->BeginDraw();
            const float ox = static_cast<float>(off.x) / scale, oy = static_cast<float>(off.y) / scale;
            dc->PushAxisAlignedClip(D2D1::RectF(ox, oy, ox + static_cast<float>(w) / scale, oy + static_cast<float>(h) / scale),
                                    D2D1_ANTIALIAS_MODE_ALIASED);
            dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            dc->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));
            draw(dc.Get());
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->PopAxisAlignedClip();
            dc->EndDraw();
            dc->SetTarget(nullptr);
        }
        s->EndDraw();
        return s;
    }
};

uint64_t CardKey(const StripCard& c, bool dark, bool right, float scale) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (const auto& s : c.stack) mix(reinterpret_cast<uintptr_t>(s.get()));
    for (const wchar_t ch : c.tag) mix(ch);
    mix(reinterpret_cast<uintptr_t>(c.icon.get()));
    mix(reinterpret_cast<uintptr_t>(c.icon2.get()));
    mix(static_cast<uint64_t>(c.windows));
    mix((dark ? 1u : 0u) | (right ? 2u : 0u));
    mix(static_cast<uint64_t>(scale * 1000.0f));
    return h;
}

uint64_t BarKey(const StageBar& b, bool dark, float scale, int hot, bool hot_close) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (const auto& it : b.items) {
        mix(it.group);
        for (const auto& i : it.icons) mix(reinterpret_cast<uintptr_t>(i.get()));
        mix((it.focus ? 1u : 0u) | (it.next_out ? 2u : 0u));
    }
    for (const wchar_t ch : b.title) mix(ch);
    for (const wchar_t ch : b.count) mix(ch);
    mix((b.full ? 1u : 0u) | (dark ? 2u : 0u) | (hot_close ? 4u : 0u));
    mix(static_cast<uint64_t>(hot + 1));
    mix(static_cast<uint64_t>(scale * 1000.0f));
    return h;
}

// The label's own key: a renamed window must redraw only its label, not the card's pictures.
uint64_t LabelKey(const StripCard& c, bool dark, float scale, bool centred) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (const wchar_t ch : c.label) mix(ch);
    mix(0xFFFF);
    mix((dark ? 1u : 0u) | (centred ? 2u : 0u));
    mix(static_cast<uint64_t>(scale * 1000.0f));
    return h;
}

// The mean luminance (0..1) of `img` (which covers the screen px `covers`) under the screen px `at`: whether text on
// the glass there wants dark or light ink. -1 when `at` is not on the picture.
float MeanLuma(const StageImage& img, const RECT& covers, const RECT& at) {
    const LONG cw = covers.right - covers.left, ch = covers.bottom - covers.top;
    if (!img.Valid() || cw <= 0 || ch <= 0) return -1.0f;
    double sum = 0;
    int n = 0;
    for (int j = 0; j < 5; ++j)
        for (int i = 0; i < 9; ++i) {
            const LONG sx = at.left + (at.right - at.left) * (2 * i + 1) / 18, sy = at.top + (at.bottom - at.top) * (2 * j + 1) / 10;
            const int x = static_cast<int>((sx - covers.left) * img.width / cw), y = static_cast<int>((sy - covers.top) * img.height / ch);
            if (x < 0 || y < 0 || x >= img.width || y >= img.height) continue;
            const uint32_t p = img.bgra[static_cast<size_t>(y) * img.width + x];
            sum += (0.2126 * ((p >> 16) & 0xFF) + 0.7152 * ((p >> 8) & 0xFF) + 0.0722 * (p & 0xFF)) / 255.0;
            ++n;
        }
    return n ? static_cast<float>(sum / n) : -1.0f;
}

LONG Px(float dip, float scale) { return static_cast<LONG>(std::lround(dip * scale)); }

}  // namespace

struct StageView::Impl {
    StageView* owner = nullptr;
    Gfx gfx;
    HWND strip = nullptr, flights = nullptr;
    ComPtr<IDCompositionTarget> strip_target, flight_target;
    ComPtr<IDCompositionVisual> strip_root, sheet, cards_root, flight_root;
    ComPtr<IDCompositionEffectGroup> sheet_fx;
    Eased slide, sheet_alpha;
    double hide_at = 0;
    RECT band{};
    RECT work{};
    float scale = 1.0f;
    bool right = false, dark = true;
    uint64_t sheet_key = 0;
    // The sheet sits around the cards (StripSheetRect); over a window only that much of the band is ours.
    D2D1_RECT_F sheet_dip{};
    RECT sheet_px{};                       // band client px
    bool region_on = false;
    ComPtr<IDCompositionVisual> sheet_glass;   // the frosted picture of what is behind, over the plain sheet
    ComPtr<IDCompositionEffectGroup> sheet_glass_fx;
    std::shared_ptr<const StageImage> behind;
    uint64_t glass_key = 0;
    Eased glass_alpha;

    struct Card {
        uint32_t group = 0;
        uint64_t key = 0, label_key = 0;
        StripCard data;
        bool shelf = false;   // an icon in the shelf (its picture in `flat`, no tilt), not a big card
        float icon_dip = 0;   // a shelf icon's size
        ComPtr<IDCompositionVisual> root, tilted, flat, icon, label;
        ComPtr<IDCompositionEffectGroup> root_fx, tilted_fx, flat_fx, label_fx;
        ComPtr<IDCompositionScaleTransform> lift;
        ComPtr<IDCompositionSurface> flat_surface;   // also the drag ghost's picture
        Eased hover, y, xpos;
        RECT box{};   // the card box (a shelf icon's box), strip-window px
    };
    std::vector<Card> cards;   // every card shown: the big ones, then the shelf
    std::vector<StripCard> all;   // every card in strip order
    StripLayout lay;
    // The stage bar: one surface, drawn again when what it shows or the item under the pointer changes.
    ComPtr<IDCompositionVisual> bar_v, divider_v;
    // The bar's glass on its own visual under the bar: it depends only on where the bar is and what is behind it,
    // not on the apps in it, so a switch redraws the bar's items and leaves the glass alone.
    ComPtr<IDCompositionVisual> bar_glass_v;
    uint64_t bar_glass_key = 0;
    bool bar_on_glass = false;
    ComPtr<IDCompositionEffectGroup> bar_fx, divider_fx;
    StageBar bar_data;
    bool bar_shown = false;
    BarLayout bar_lay;
    RECT bar_px{};             // strip-window px
    uint64_t bar_key = 0, divider_key = 0;
    int bar_hot = -1, bar_pressed = -1;
    bool bar_hot_close = false, bar_press_close = false;
    void Layout(const std::vector<uint32_t>& appear, double appear_delay_s);
    void RedrawBar();
    // The stage bar item under `client` (-1: none) and whether it is on that item's × (drawn on the hovered item).
    int BarAt(POINT client, bool* on_close = nullptr) const {
        if (on_close) *on_close = false;
        if (!bar_shown || IsRectEmpty(&bar_px) || !PtInRect(&bar_px, client)) return -1;
        const D2D1_POINT_2F p = D2D1::Point2F(static_cast<float>(client.x - bar_px.left) / scale, static_cast<float>(client.y - bar_px.top) / scale);
        const int i = BarItemAt(bar_lay, p);
        if (on_close && i >= 0) *on_close = BarCloseAt(bar_lay.items[static_cast<size_t>(i)], p);
        return i;
    }
    bool InBar(POINT client) const { return bar_shown && PtInRect(&bar_px, client) != FALSE; }
    int hovered = -1, pressed = -1;
    bool tracking_leave = false;
    // Dragging a card onto the stage joins it to the stage: a ghost of the card follows the pointer on the
    // flight layer (the strip window cannot draw outside itself).
    bool dragging = false;
    POINT press_screen{};
    POINT drag_delta{};        // pointer offset since the press, screen px
    RECT drag_monitor{};
    ComPtr<IDCompositionVisual> ghost;
    float ghost_x = 0, ghost_y = 0;
    bool push_on = false;
    // The stage bar's Liquid Glass, the desktop's own (TileLiquidGlassRenderer, the user's glass settings): over the
    // desktop it bends the wallpaper behind it; out over a window, the picture of the band (`behind`).
    render::TileGlassConfig glass_cfg;
    bool glass_on = false;
    std::shared_ptr<const StageImage> wallpaper;   // the wallpaper as the screen shows it, any resolution
    RECT wallpaper_covers{};                       // the screen px it covers
    ComPtr<ID2D1Bitmap1> glass_bmp;
    const StageImage* glass_bmp_of = nullptr;
    uint64_t glass_serial = 0;                     // the source or the settings changed: the bar is drawn again
    double push = 0;
    double flights_until = 0;
    // Flight pictures on the GPU, kept by the picture they were made from: switching back and forth flies the same
    // few pictures again and again, and each upload of a window picture costs the click a few milliseconds.
    struct FlyPicture {
        std::weak_ptr<const StageImage> image;
        const StageImage* raw = nullptr;
        int radius_q = 0;
        ComPtr<IDCompositionSurface> surface;
        uint64_t used = 0;
    };
    std::vector<FlyPicture> fly_cache;
    uint64_t fly_clock = 0;
    int fly_cache_hits = 0, fly_cache_misses = 0;

    bool EnsureStrip() {
        if (strip) return true;
        if (!gfx.Create()) return false;
        WNDCLASSW wc{};
        wc.lpfnWndProc = &Impl::StripProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kStripClass;
        RegisterClassW(&wc);
        strip = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, kStripClass, L"",
                                WS_POPUP, band.left, band.top, std::max<LONG>(1, band.right - band.left),
                                std::max<LONG>(1, band.bottom - band.top), nullptr, nullptr, wc.hInstance, this);
        if (!strip) return false;
        NoShowTransition(strip);
        auto& d = gfx.dcomp;
        if (FAILED(d->CreateTargetForHwnd(strip, TRUE, &strip_target)) || FAILED(d->CreateVisual(&strip_root)) ||
            FAILED(d->CreateVisual(&sheet)) || FAILED(d->CreateVisual(&cards_root)) || FAILED(d->CreateEffectGroup(&sheet_fx)))
            return false;
        sheet->SetEffect(sheet_fx.Get());
        sheet_fx->SetOpacity(0.0f);
        if (SUCCEEDED(d->CreateVisual(&sheet_glass)) && SUCCEEDED(d->CreateEffectGroup(&sheet_glass_fx))) {
            sheet_glass->SetEffect(sheet_glass_fx.Get());
            sheet_glass->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
            sheet_glass_fx->SetOpacity(0.0f);
            sheet->AddVisual(sheet_glass.Get(), FALSE, nullptr);   // a child: over the sheet's own content
        }
        strip_root->AddVisual(sheet.Get(), FALSE, nullptr);
        strip_root->AddVisual(cards_root.Get(), TRUE, sheet.Get());
        if (SUCCEEDED(d->CreateVisual(&bar_v)) && SUCCEEDED(d->CreateEffectGroup(&bar_fx)) && SUCCEEDED(d->CreateVisual(&divider_v)) &&
            SUCCEEDED(d->CreateEffectGroup(&divider_fx))) {
            bar_v->SetEffect(bar_fx.Get());
            divider_v->SetEffect(divider_fx.Get());
            bar_fx->SetOpacity(0.0f);
            divider_fx->SetOpacity(0.0f);
            strip_root->AddVisual(divider_v.Get(), TRUE, cards_root.Get());   // under the cards' labels
            strip_root->AddVisual(bar_v.Get(), FALSE, nullptr);             // NULL reference + FALSE: in front
            if (SUCCEEDED(d->CreateVisual(&bar_glass_v))) strip_root->AddVisual(bar_glass_v.Get(), FALSE, bar_v.Get());   // behind it
        }
        strip_target->SetRoot(strip_root.Get());
        const float off = right ? static_cast<float>(band.right - band.left) : -static_cast<float>(band.right - band.left);
        slide = Eased{off, off, 0, 0};
        strip_root->SetOffsetX(off);
        return true;
    }

    // The flight layer: the monitor of `around` less its bottom pixel (Windows takes a topmost window that covers a
    // whole monitor for a fullscreen app). Layered and transparent, so it is out of hit testing altogether:
    // clicks reach whatever is under it, in any process (HTTRANSPARENT only passes them on in our own thread).
    RECT flight_area{};
    bool layer_ready = false;
    bool EnsureFlights(const RECT& around) {
        if (!gfx.Create()) return false;
        RECT area = around;
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromRect(&around, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            area = mi.rcMonitor;
            area.bottom -= 1;
        }
        const RECT& monitor = area;
        if (!flights) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = &Impl::FlightProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kFlightClass;
            RegisterClassW(&wc);
            flights = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                                          WS_EX_LAYERED,
                                      kFlightClass, L"", WS_POPUP, monitor.left, monitor.top, monitor.right - monitor.left,
                                      monitor.bottom - monitor.top, nullptr, nullptr, wc.hInstance, this);
            if (!flights) return false;
            SetLayeredWindowAttributes(flights, 0, 255, LWA_ALPHA);   // the content is DirectComposition's
            NoShowTransition(flights);
            if (FAILED(gfx.dcomp->CreateTargetForHwnd(flights, TRUE, &flight_target))) return false;
        }
        if (!EqualRect(&flight_area, &area) || !IsWindowVisible(flights))
            SetWindowPos(flights, HWND_TOPMOST, area.left, area.top, area.right - area.left, area.bottom - area.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        flight_area = area;
        return true;
    }

    void Commit() { if (gfx.dcomp) gfx.dcomp->Commit(); }

    void ApplyHover(Card& c, float target, double now) {
        const float h0 = c.hover.Value(now);
        c.hover = Eased{h0, target, now, kHoverS};
        auto* d = gfx.dcomp.Get();
        c.label_fx->SetOpacity(EaseAnim(d, h0, target, kHoverS).Get());
        // A card straightens and lifts a little; a shelf icon (no tilt) grows a little more.
        const float grow = c.shelf ? 0.12f : 0.06f;
        auto s = EaseAnim(d, 1.0f + grow * h0, 1.0f + grow * target, kHoverS);
        c.lift->SetScaleX(s.Get());
        c.lift->SetScaleY(s.Get());
        if (c.shelf) return;
        c.tilted_fx->SetOpacity(EaseAnim(d, 1.0f - h0, 1.0f - target, kHoverS).Get());
        c.flat_fx->SetOpacity(EaseAnim(d, h0, target, kHoverS).Get());
    }

    void SetHovered(int idx) {
        if (idx == hovered) return;
        const double now = NowS();
        if (hovered >= 0 && hovered < static_cast<int>(cards.size())) ApplyHover(cards[static_cast<size_t>(hovered)], 0.0f, now);
        hovered = idx;
        if (hovered >= 0) {
            Card& c = cards[static_cast<size_t>(hovered)];
            // In front of its neighbours, so its label (which hangs over the next card or the next row) is not under them.
            if (cards_root && c.root) {
                cards_root->RemoveVisual(c.root.Get());
                cards_root->AddVisual(c.root.Get(), FALSE, nullptr);
            }
            ApplyHover(c, 1.0f, now);
        }
        Commit();
    }

    int CardAt(POINT client) const {
        for (size_t i = 0; i < cards.size(); ++i) {
            RECT r = cards[i].box;
            const LONG grow = Px(cards[i].shelf ? 6.0f : 8.0f, scale);
            InflateRect(&r, grow, grow);
            if (PtInRect(&r, client)) return static_cast<int>(i);
        }
        return -1;
    }

    bool SheetAt(POINT client) const {
        if (owner->mode_ == Mode::Hidden) return false;
        return PtInRect(&sheet_px, client) != FALSE;
    }

    // Over a window, the strip's window is only the sheet (and its shadow): the rest of the band is the window's,
    // its clicks included (HTTRANSPARENT passes them on only within our own thread).
    void ApplyRegion(bool on) {
        if (!strip) return;
        if (!on) {
            if (region_on) SetWindowRgn(strip, nullptr, TRUE);
            region_on = false;
            return;
        }
        const LONG m = Px(10.0f, scale), radius = Px(2.0f * 22.0f, scale);
        HRGN rgn = CreateRoundRectRgn(sheet_px.left - m, sheet_px.top - m, sheet_px.right + m + 1, sheet_px.bottom + m + 1, radius + 2 * m,
                                      radius + 2 * m);
        if (rgn && bar_shown && !IsRectEmpty(&bar_px)) {
            const LONG g = Px(kBarGlassPad, scale), br = Px(2.0f * 14.0f, scale);
            if (HRGN bar_rgn = CreateRoundRectRgn(bar_px.left - g, bar_px.top - g, bar_px.right + g + 1, bar_px.bottom + g + 1, br + 2 * g, br + 2 * g)) {
                CombineRgn(rgn, rgn, bar_rgn, RGN_OR);
                DeleteObject(bar_rgn);
            }
        }
        if (rgn && SetWindowRgn(strip, rgn, TRUE)) region_on = true;   // the system owns the region now
        else if (rgn) DeleteObject(rgn);
    }

    // The frosted sheet over the plain one, for `behind`; fades in when the sheet is out, else just is there.
    void RedrawGlass() {
        if (!sheet_glass || !strip) return;
        const double now = NowS();
        const float a0 = glass_alpha.Value(now);
        if (!behind || !behind->Valid()) {
            glass_key = 0;
            glass_alpha = Eased{a0, 0.0f, now, 0};
            sheet_glass_fx->SetOpacity(0.0f);
            return;
        }
        const uint64_t key = reinterpret_cast<uintptr_t>(behind.get()) ^ (static_cast<uint64_t>(sheet_px.top) << 40) ^
                             (static_cast<uint64_t>(sheet_px.bottom) << 20) ^ (dark ? 0x5u : 0x0u) ^
                             (static_cast<uint64_t>(band.bottom - band.top) << 52);
        if (key != glass_key) {
            glass_key = key;
            const float bw = static_cast<float>(band.right - band.left) / scale, bh = static_cast<float>(band.bottom - band.top) / scale;
            const D2D1_RECT_F sheet_r = sheet_dip;
            const StageImage* pic = behind.get();
            const bool is_dark = dark;
            if (auto s = gfx.Surface(static_cast<UINT>(band.right - band.left), static_cast<UINT>(band.bottom - band.top), scale,
                                     [&](ID2D1DeviceContext* dc) { DrawStripPanel(dc, bw, bh, is_dark, sheet_r, pic, false); }))
                sheet_glass->SetContent(s.Get());
        }
        if (owner->mode_ != Mode::Hidden && a0 < 0.99f) {
            glass_alpha = Eased{a0, 1.0f, now, kHoverS};
            sheet_glass_fx->SetOpacity(EaseAnim(gfx.dcomp.Get(), a0, 1.0f, kHoverS).Get());
        } else {
            glass_alpha = Eased{1.0f, 1.0f, now, 0};
            sheet_glass_fx->SetOpacity(1.0f);
        }
    }

    RECT MonitorOfBand() const {
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromRect(&band, MONITOR_DEFAULTTOPRIMARY), &mi);
        return mi.rcMonitor;
    }

    // Beyond the band, away from the edge: a drop there joins the stage.
    bool OverStage(POINT screen) const {
        const LONG margin = Px(24.0f, scale);
        return right ? screen.x < band.left - margin : screen.x > band.right + margin;
    }

    void StartDrag() {
        if (pressed < 0 || pressed >= static_cast<int>(cards.size())) return;
        Card& c = cards[static_cast<size_t>(pressed)];
        if (!c.flat_surface) return;
        drag_monitor = MonitorOfBand();
        if (!EnsureFlights(drag_monitor)) return;
        auto& d = gfx.dcomp;
        if (!flight_root) {
            if (FAILED(d->CreateVisual(&flight_root))) return;
            flight_target->SetRoot(flight_root.Get());
        }
        if (!ghost && FAILED(d->CreateVisual(&ghost))) return;
        ghost->SetContent(c.flat_surface.Get());
        ghost->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        const float pad = (c.shelf ? kShelfPad : kCardPad) * scale;
        ghost_x = static_cast<float>(band.left + c.box.left - drag_monitor.left) - pad;
        ghost_y = static_cast<float>(band.top + c.box.top - drag_monitor.top) - pad;
        ghost->SetOffsetX(ghost_x + static_cast<float>(drag_delta.x));
        ghost->SetOffsetY(ghost_y + static_cast<float>(drag_delta.y));
        flight_root->AddVisual(ghost.Get(), FALSE, nullptr);   // NULL reference + FALSE: in front of everything
        c.root_fx->SetOpacity(EaseAnim(d.Get(), 1.0f, 0.35f, kFadeS).Get());
        dragging = true;
        SetHovered(-1);
        Commit();
    }

    void MoveDrag(POINT screen) {
        drag_delta = POINT{screen.x - press_screen.x, screen.y - press_screen.y};
        if (!dragging || !ghost) return;
        ghost->SetOffsetX(ghost_x + static_cast<float>(drag_delta.x));
        ghost->SetOffsetY(ghost_y + static_cast<float>(drag_delta.y));
        Commit();
    }

    // Ends a drag; true when it was dropped on the stage (the caller then joins the card to it).
    bool EndDrag(POINT screen, bool cancel) {
        if (!dragging) return false;
        dragging = false;
        const bool join = !cancel && OverStage(screen);
        if (!join && pressed >= 0 && pressed < static_cast<int>(cards.size()))
            cards[static_cast<size_t>(pressed)].root_fx->SetOpacity(EaseAnim(gfx.dcomp.Get(), 0.35f, 1.0f, kFadeS).Get());
        if (ghost && flight_root) flight_root->RemoveVisual(ghost.Get());
        if (!join && flights && flights_until <= 0 && !layer_ready) ShowWindow(flights, SW_HIDE);
        Commit();
        return join;
    }

    static LRESULT CALLBACK StripProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (!self) return DefWindowProcW(w, m, wp, lp);
        switch (m) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST: {
            if (self->owner->mode_ == Mode::Hidden) return HTTRANSPARENT;
            POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ScreenToClient(w, &p);
            // Only the cards, the stage bar (and the sheet when it is out) take the pointer; the rest of the band is the desktop's.
            return (self->CardAt(p) >= 0 || self->InBar(p) || self->SheetAt(p)) ? HTCLIENT : HTTRANSPARENT;
        }
        case WM_MOUSEMOVE: {
            const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            if (self->pressed >= 0 && GetCapture() == w) {
                POINT s = p;
                ClientToScreen(w, &s);
                self->drag_delta = POINT{s.x - self->press_screen.x, s.y - self->press_screen.y};
                if (!self->dragging && (std::abs(self->drag_delta.x) > GetSystemMetrics(SM_CXDRAG) * 2 ||
                                        std::abs(self->drag_delta.y) > GetSystemMetrics(SM_CYDRAG) * 2))
                    self->StartDrag();
                if (self->dragging) {
                    self->MoveDrag(s);
                    return 0;
                }
            }
            if (!self->tracking_leave) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, w, 0};
                self->tracking_leave = TrackMouseEvent(&tme) != FALSE;
            }
            self->SetHovered(self->CardAt(p));
            bool on_close = false;
            const int hot = self->BarAt(p, &on_close);
            if (hot != self->bar_hot || on_close != self->bar_hot_close) {
                self->bar_hot = hot;
                self->bar_hot_close = on_close;
                self->RedrawBar();
                self->Commit();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            self->tracking_leave = false;
            if (GetCapture() != w) self->SetHovered(-1);
            if (self->bar_hot >= 0) {
                self->bar_hot = -1;
                self->bar_hot_close = false;
                self->RedrawBar();
                self->Commit();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            self->pressed = self->CardAt(p);
            self->bar_pressed = self->pressed < 0 ? self->BarAt(p, &self->bar_press_close) : -1;
            self->press_screen = p;
            ClientToScreen(w, &self->press_screen);
            self->drag_delta = POINT{};
            if (self->pressed >= 0) SetCapture(w);
            return 0;
        }
        case WM_LBUTTONUP: {
            const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const int at = self->CardAt(p);
            const int pressed = self->pressed;
            if (self->dragging) {
                POINT s = p;
                ClientToScreen(w, &s);
                const bool join = self->EndDrag(s, false);
                const uint32_t group = pressed >= 0 && pressed < static_cast<int>(self->cards.size())
                                           ? self->cards[static_cast<size_t>(pressed)].group : 0;
                if (join && group && self->owner->callbacks_.pick) {
                    // The windows fly out from where the ghost was let go (CardMinis adds drag_delta meanwhile).
                    auto pick = self->owner->callbacks_.pick;
                    pick(group, PickMode::Keep);
                }
                self->drag_delta = POINT{};
                self->pressed = -1;
                if (GetCapture() == w) ReleaseCapture();
                return 0;
            }
            self->pressed = -1;
            if (GetCapture() == w) ReleaseCapture();
            if (self->bar_pressed >= 0) {   // a stage bar item: focus it, or its ×: back to the strip
                bool on_close = false;
                const int item = self->BarAt(p, &on_close);
                const int was = self->bar_pressed;
                const bool close = self->bar_press_close && on_close;
                self->bar_pressed = -1;
                if (item == was && item < static_cast<int>(self->bar_data.items.size()) && self->owner->callbacks_.bar) {
                    auto bar = self->owner->callbacks_.bar;
                    bar(self->bar_data.items[static_cast<size_t>(item)].group, close);
                }
                return 0;
            }
            if (pressed >= 0 && at == pressed && self->owner->callbacks_.pick) {
                const uint32_t group = self->cards[static_cast<size_t>(at)].group;
                const PickMode mode = (wp & MK_CONTROL) ? PickMode::Solo : (wp & MK_SHIFT) ? PickMode::Keep : PickMode::Join;
                auto pick = self->owner->callbacks_.pick;
                pick(group, mode);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (self->dragging) self->EndDrag(POINT{}, true);
            self->pressed = -1;
            self->drag_delta = POINT{};
            return 0;
        case WM_RBUTTONUP: {
            const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const int at = self->CardAt(p);
            const int item = at < 0 ? self->BarAt(p) : -1;
            uint32_t group = 0;
            if (at >= 0) group = self->cards[static_cast<size_t>(at)].group;
            else if (item >= 0 && item < static_cast<int>(self->bar_data.items.size())) group = self->bar_data.items[static_cast<size_t>(item)].group;
            if (group && self->owner->callbacks_.menu) {
                POINT s = p;
                ClientToScreen(w, &s);
                auto menu = self->owner->callbacks_.menu;
                menu(group, s);
            }
            return 0;
        }
        case WM_INPUT: {
            if (!self->push_on) break;
            RAWINPUT ri{};
            UINT size = sizeof(ri);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
                ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                const LONG outward = self->right ? ri.data.mouse.lLastX : -ri.data.mouse.lLastX;
                if (outward > 0) self->push += static_cast<double>(outward);
            }
            break;
        }
        case WM_HOTKEY:
            if (wp == kHotkeyId && self->owner->callbacks_.hotkey) {
                auto hk = self->owner->callbacks_.hotkey;
                hk();
            }
            return 0;
        default:
            break;
        }
        return DefWindowProcW(w, m, wp, lp);
    }

    static LRESULT CALLBACK FlightProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCHITTEST) return HTTRANSPARENT;
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(w, m, wp, lp);
    }
};

StageView::StageView() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }
StageView::~StageView() { Shutdown(); }

HWND StageView::StripHwnd() const noexcept { return impl_->strip; }

void StageView::SetBarGlass(bool on, const render::TileGlassConfig& cfg, std::shared_ptr<const StageImage> wallpaper, const RECT& covers) {
    Impl& im = *impl_;
    im.glass_on = on;
    im.glass_cfg = cfg;
    // A small bar: the desktop cards' corner, a short shadow that stays inside the strip's window.
    im.glass_cfg.corner_radius_dip = 14.0f;
    im.glass_cfg.shadow_blur_dip = std::min(im.glass_cfg.shadow_blur_dip, 10.0f);
    im.glass_cfg.shadow_offset_y_dip = std::min(im.glass_cfg.shadow_offset_y_dip, 4.0f);
    im.glass_cfg.shadow_opacity = std::min(im.glass_cfg.shadow_opacity, 0.30f);
    im.wallpaper = std::move(wallpaper);
    im.wallpaper_covers = covers;
    ++im.glass_serial;
    if (!im.strip) return;
    im.RedrawBar();
    im.Commit();
}

void StageView::SetCards(const std::vector<StripCard>& cards, const StageBar& bar, bool show_bar, const RECT& work_px, float scale,
                         bool right_side, bool dark, const std::vector<uint32_t>& appear, double appear_delay_s) {
    Impl& im = *impl_;
    im.all = cards;
    im.bar_data = bar;
    im.bar_shown = show_bar;
    im.work = work_px;
    im.scale = scale;
    im.right = right_side;
    im.dark = dark;
    if (im.bar_hot >= static_cast<int>(bar.items.size()) || !show_bar) {
        im.bar_hot = -1;
        im.bar_hot_close = false;
    }
    im.Layout(appear, appear_delay_s);
}

void StageView::Impl::RedrawBar() {
    if (!bar_v || !bar_fx) return;
    auto drop_glass = [&] {
        if (bar_glass_v && bar_glass_key) bar_glass_v->SetContent(nullptr);
        bar_glass_key = 0;
        bar_on_glass = false;
    };
    if (!bar_shown || IsRectEmpty(&bar_px)) {
        bar_fx->SetOpacity(0.0f);
        bar_key = 0;
        drop_glass();
        return;
    }
    // What is behind the bar, for its glass: out over a window, the picture of the band; on the desktop, the wallpaper.
    const bool over_window = owner->mode_ == Mode::Overlay && behind && behind->Valid();
    const StageImage* src = !glass_on ? nullptr : over_window ? behind.get() : (wallpaper && wallpaper->Valid() ? wallpaper.get() : nullptr);
    const RECT covers = over_window ? band : wallpaper_covers;
    const float pad = kBarGlassPad;
    const BarLayout& bl = bar_lay;
    const UINT sw = static_cast<UINT>(std::ceil((bl.w + 2.0f * pad) * scale)), sh = static_cast<UINT>(std::ceil((bl.h + 2.0f * pad) * scale));
    // The surface's (0, 0) on the screen, from the picture's origin: the glass bends what is really behind it.
    const float ox = static_cast<float>(band.left + bar_px.left - covers.left) - pad * scale;
    const float oy = static_cast<float>(band.top + bar_px.top - covers.top) - pad * scale;
    // 1. The glass, only when where the bar is or what is behind it changed.
    if (!src || !bar_glass_v || gfx.glass.Unavailable()) {
        drop_glass();
    } else {
        const uint64_t gkey = (reinterpret_cast<uintptr_t>(src) * 0x9E3779B97F4A7C15ull) ^ (glass_serial << 40) ^
                              (static_cast<uint64_t>(sw) << 20) ^ static_cast<uint64_t>(sh) ^
                              (static_cast<uint64_t>(static_cast<uint32_t>(ox) & 0xFFFF) << 44) ^
                              (static_cast<uint64_t>(static_cast<uint32_t>(oy) & 0xFFFF) << 28) ^ (scale >= 1.0f ? static_cast<uint64_t>(scale * 64.0f) : 0);
        if (gkey != bar_glass_key) {
            bar_glass_key = gkey;
            if (src != glass_bmp_of) {
                glass_bmp.Reset();
                glass_bmp_of = nullptr;
                const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(gfx.dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(src->width), static_cast<UINT32>(src->height)), src->bgra.data(),
                                                   static_cast<UINT32>(src->width) * 4u, props, &glass_bmp)))
                    glass_bmp_of = src;
            }
            bool drew = false;
            if (glass_bmp) {
                if (auto sf = gfx.Surface(sw, sh, scale, [&](ID2D1DeviceContext* dc) {
                        gfx.glass.BeginFrame();
                        drew = gfx.glass.DrawTile(gfx.d2df.Get(), dc, glass_bmp.Get(), static_cast<uint32_t>(src->width),
                                                  static_cast<uint32_t>(src->height), static_cast<uint32_t>(covers.right - covers.left),
                                                  static_cast<uint32_t>(covers.bottom - covers.top), ox, oy, scale,
                                                  D2D1::RectF(pad, pad, pad + bl.w, pad + bl.h), glass_cfg, 1.0f, true);
                        gfx.glass.EndFrame();
                    }))
                    bar_glass_v->SetContent(drew ? sf.Get() : nullptr);
            }
            bar_on_glass = drew;
        }
    }
    // 2. The bar's items. On the glass the ink follows what is behind it (a dark sea under a light theme still wants
    // light text), as the desktop's glass cards do; without glass, the theme's, on the bar's own plain body.
    bool is_dark = dark;
    if (bar_on_glass && src) {
        const RECT at{band.left + bar_px.left, band.top + bar_px.top, band.left + bar_px.right, band.top + bar_px.bottom};
        if (const float luma = MeanLuma(*src, covers, at); luma >= 0.0f) is_dark = luma < 0.52f;
    }
    const uint64_t key = BarKey(bar_data, is_dark, scale, bar_hot, bar_hot_close) ^ static_cast<uint64_t>(bar_px.bottom - bar_px.top) ^
                         (bar_on_glass ? 0x5A5A0000ull : 0ull);
    if (key != bar_key) {
        bar_key = key;
        const StageBar& data = bar_data;
        const int hot = bar_hot;
        const bool hot_close = bar_hot_close, on_glass = bar_on_glass;
        auto* dw = gfx.dw.Get();
        auto* tr = &gfx.text;
        if (auto sf = gfx.Surface(sw, sh, scale, [&](ID2D1DeviceContext* dc) {
                D2D1_MATRIX_3X2_F m{};
                dc->GetTransform(&m);
                dc->SetTransform(D2D1::Matrix3x2F::Translation(pad, pad) * m);
                DrawStageBar(dc, data, bl, is_dark, hot, hot_close, dw, tr, on_glass);
                dc->SetTransform(m);
            }))
            bar_v->SetContent(sf.Get());
    }
    const float vx = static_cast<float>(bar_px.left) - pad * scale, vy = static_cast<float>(bar_px.top) - pad * scale;
    bar_v->SetOffsetX(vx);
    bar_v->SetOffsetY(vy);
    if (bar_glass_v) {
        bar_glass_v->SetOffsetX(vx);
        bar_glass_v->SetOffsetY(vy);
    }
    bar_fx->SetOpacity(1.0f);
}

// The stage bar, the big cards and the shelf, all at once (nothing scrolls). Cards that stay slide to their new
// place; a group that moves between a card and the shelf comes in afresh.
void StageView::Impl::Layout(const std::vector<uint32_t>& appear, double appear_delay_s) {
    bar_lay = LayoutStageBar(bar_data);
    const StripLayout next_lay = LayoutStrip(work, scale, all.size(), right, bar_shown ? bar_lay.h : 0.0f);
    const bool geometry_changed = !EqualRect(&next_lay.band, &band) || lay.band.right == 0;
    band = next_lay.band;
    lay = next_lay;
    if (!EnsureStrip()) return;
    if (geometry_changed)
        SetWindowPos(strip, nullptr, band.left, band.top, band.right - band.left, band.bottom - band.top, SWP_NOACTIVATE | SWP_NOZORDER);
    auto& d = gfx.dcomp;
    const double now = NowS();
    const float bw = static_cast<float>(band.right - band.left) / scale, bh = static_cast<float>(band.bottom - band.top) / scale;

    // The sheet behind the cards (only seen when the strip comes out over a window), around the cards.
    const D2D1_RECT_F sheet_r = StripSheetRect(lay, scale);
    const RECT sheet_rc{Px(sheet_r.left, scale), Px(sheet_r.top, scale), Px(sheet_r.right, scale), Px(sheet_r.bottom, scale)};
    const bool sheet_moved = !EqualRect(&sheet_rc, &sheet_px);
    sheet_dip = sheet_r;
    sheet_px = sheet_rc;
    const uint64_t skey = (static_cast<uint64_t>(band.right - band.left) << 32) ^ static_cast<uint64_t>(band.bottom - band.top) ^
                          (static_cast<uint64_t>(sheet_rc.top) << 44) ^ (static_cast<uint64_t>(sheet_rc.bottom) << 20) ^ (dark ? 0x9u : 0x0u);
    if (skey != sheet_key) {
        sheet_key = skey;
        const bool is_dark = dark;
        if (auto sf = gfx.Surface(static_cast<UINT>(band.right - band.left), static_cast<UINT>(band.bottom - band.top), scale,
                                  [&](ID2D1DeviceContext* dc) { DrawStripPanel(dc, bw, bh, is_dark, sheet_r); }))
            sheet->SetContent(sf.Get());
        RedrawGlass();
    }
    if (sheet_moved && owner->mode_ != Mode::Hidden) ApplyRegion(true);

    // The stage bar, and the divider above the shelf.
    bar_px = bar_shown && !IsRectEmpty(&lay.bar)
                 ? RECT{lay.bar.left - band.left, lay.bar.top - band.top, lay.bar.right - band.left, lay.bar.bottom - band.top}
                 : RECT{};
    RedrawBar();
    if (divider_v && divider_fx) {
        if (lay.divider_y) {
            const float line_w = kStripBandDip - 2.0f * kCardInset;
            const uint64_t k = (dark ? 1u : 0u) ^ (static_cast<uint64_t>(scale * 1000.0f) << 4);
            if (k != divider_key) {
                divider_key = k;
                const bool is_dark = dark;
                if (auto sf = gfx.Surface(static_cast<UINT>(std::ceil(line_w * scale)), static_cast<UINT>(std::ceil(2.0f * scale)), scale,
                                          [&](ID2D1DeviceContext* dc) {
                                              ComPtr<ID2D1SolidColorBrush> b;
                                              if (SUCCEEDED(dc->CreateSolidColorBrush(is_dark ? D2D1::ColorF(1, 1, 1, 0.22f) : D2D1::ColorF(0, 0, 0, 0.16f), &b)))
                                                  dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0.4f, line_w, 1.4f), 0.5f, 0.5f), b.Get());
                                          }))
                    divider_v->SetContent(sf.Get());
            }
            divider_v->SetOffsetX(static_cast<float>(right ? Px(kStripBandDip - kCardInset - line_w, scale) : Px(kCardInset, scale)));
            divider_v->SetOffsetY(static_cast<float>(lay.divider_y - band.top));
            divider_fx->SetOpacity(1.0f);
        } else {
            divider_fx->SetOpacity(0.0f);
        }
    }

    // Reuse cards by group and kind; build new ones; drop the ones that left. The hovered one stays hovered.
    const uint32_t hovered_group = hovered >= 0 && hovered < static_cast<int>(cards.size()) ? cards[static_cast<size_t>(hovered)].group : 0;
    const bool hovered_shelf = hovered >= 0 && hovered < static_cast<int>(cards.size()) && cards[static_cast<size_t>(hovered)].shelf;
    const size_t big = lay.cards.size();
    const size_t shown = std::min(all.size(), big + lay.shelf.size());
    std::vector<Card> next;
    next.reserve(shown);
    const UINT sw = static_cast<UINT>(std::ceil(kCardSurfaceW * scale)), sh = static_cast<UINT>(std::ceil(kCardSurfaceH * scale));
    for (size_t i = 0; i < shown; ++i) {
        const StripCard& data = all[i];
        const bool shelf = i >= big;
        auto it = std::find_if(cards.begin(), cards.end(), [&](const Card& c) { return c.group == data.group && c.shelf == shelf && c.root; });
        Card c;
        const bool fresh = it == cards.end();
        if (!fresh) {
            c = std::move(*it);
        } else {
            c.group = data.group;
            c.shelf = shelf;
            if (FAILED(d->CreateVisual(&c.root)) || FAILED(d->CreateVisual(&c.tilted)) || FAILED(d->CreateVisual(&c.flat)) ||
                FAILED(d->CreateVisual(&c.icon)) || FAILED(d->CreateVisual(&c.label)) || FAILED(d->CreateEffectGroup(&c.root_fx)) ||
                FAILED(d->CreateEffectGroup(&c.tilted_fx)) || FAILED(d->CreateEffectGroup(&c.flat_fx)) ||
                FAILED(d->CreateEffectGroup(&c.label_fx)) || FAILED(d->CreateScaleTransform(&c.lift)))
                continue;
            for (auto* v : {c.tilted.Get(), c.flat.Get(), c.icon.Get(), c.label.Get()})
                v->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
            c.root->SetEffect(c.root_fx.Get());
            c.tilted->SetEffect(c.tilted_fx.Get());
            c.flat->SetEffect(c.flat_fx.Get());
            c.label->SetEffect(c.label_fx.Get());
            c.flat_fx->SetOpacity(shelf ? 1.0f : 0.0f);   // a shelf icon has no tilted face: its picture always shows
            c.label_fx->SetOpacity(0.0f);
            c.root->SetTransform(c.lift.Get());
            c.root->AddVisual(c.tilted.Get(), FALSE, nullptr);
            c.root->AddVisual(c.flat.Get(), TRUE, c.tilted.Get());
            c.root->AddVisual(c.icon.Get(), TRUE, c.flat.Get());
            c.root->AddVisual(c.label.Get(), TRUE, c.icon.Get());
            cards_root->AddVisual(c.root.Get(), TRUE, nullptr);   // behind the ones before it: their labels hang over it
        }
        const RECT box = shelf ? lay.shelf[i - big] : lay.cards[i];
        c.box = RECT{box.left - band.left, box.top - band.top, box.right - band.left, box.bottom - band.top};
        const float icon = shelf ? lay.shelf_icon : 0.0f;
        const float pad = (shelf ? kShelfPad : kCardPad) * scale;
        const float x = static_cast<float>(c.box.left) - pad, y = static_cast<float>(c.box.top) - pad;
        auto place = [&](Eased& e, float to, auto set) {
            if (fresh || (!e.Moving(now) && std::fabs(e.to - to) < 0.5f)) {
                e = Eased{to, to, now, 0};
                set(to, nullptr);
            } else if (std::fabs(e.to - to) >= 0.5f) {
                const float from = e.Value(now);
                e = Eased{from, to, now, kMoveS};
                set(to, EaseAnim(d.Get(), from, to, kMoveS).Get());
            }
        };
        place(c.y, y, [&](float v, IDCompositionAnimation* a) { a ? c.root->SetOffsetY(a) : c.root->SetOffsetY(v); });
        place(c.xpos, x, [&](float v, IDCompositionAnimation* a) { a ? c.root->SetOffsetX(a) : c.root->SetOffsetX(v); });
        const float surf_w = shelf ? icon + 2.0f * kShelfPad : kCardSurfaceW, surf_h = shelf ? icon + 2.0f * kShelfPad : kCardSurfaceH;
        c.lift->SetCenterX(surf_w * scale * 0.5f);
        c.lift->SetCenterY(surf_h * scale * 0.5f);
        const uint64_t key = CardKey(data, dark, right, scale) ^ (shelf ? (static_cast<uint64_t>(icon * 16.0f) << 56) : 0);
        const float label_h = kLabelH;
        c.data = data;
        auto* dw = gfx.dw.Get();
        auto* tr = &gfx.text;
        const bool is_dark = dark;
        if (key != c.key) {
            c.key = key;
            if (!shelf) {
                const CardStyle tilted{dark, right, true, tr}, flat{dark, right, false, tr};
                if (auto sf = gfx.Surface(sw, sh, scale, [&](ID2D1DeviceContext* dc) { DrawCard(dc, data, tilted, dw); })) c.tilted->SetContent(sf.Get());
                if (auto sf = gfx.Surface(sw, sh, scale, [&](ID2D1DeviceContext* dc) { DrawCard(dc, data, flat, dw); })) {
                    c.flat->SetContent(sf.Get());
                    c.flat_surface = sf;
                }
                const UINT is = static_cast<UINT>(std::ceil((kIconDip + 4.0f) * scale));
                if (auto sf = gfx.Surface(is, is, scale, [&](ID2D1DeviceContext* dc) { DrawCardIcon(dc, data, is_dark); })) c.icon->SetContent(sf.Get());
            } else {
                c.icon_dip = icon;
                const UINT ss = static_cast<UINT>(std::ceil(surf_w * scale));
                if (auto sf = gfx.Surface(ss, ss, scale, [&](ID2D1DeviceContext* dc) { DrawShelfIcon(dc, data, icon, is_dark, dw, tr); })) {
                    c.flat->SetContent(sf.Get());
                    c.flat_surface = sf;
                }
            }
        }
        if (const uint64_t lkey = LabelKey(data, dark, scale, shelf); lkey != c.label_key) {
            c.label_key = lkey;
            if (auto sf = gfx.Surface(static_cast<UINT>(std::ceil(kLabelW * scale)), static_cast<UINT>(std::ceil(label_h * scale)), scale,
                                      [&](ID2D1DeviceContext* dc) { DrawCardLabel(dc, data, is_dark, dw, shelf, tr); }))
                c.label->SetContent(sf.Get());
        }
        if (!shelf) {
            const float icon_x = right ? kCardPad + kCardW - kIconDip + 10.0f : kCardPad - 10.0f;
            c.icon->SetOffsetX(icon_x * scale);
            c.icon->SetOffsetY((kCardPad + kCardH - 16.0f) * scale);
            c.label->SetOffsetX((right ? kCardPad + kCardW - kLabelW : kCardPad + 26.0f) * scale);
            c.label->SetOffsetY((kCardPad + kCardH + 2.0f) * scale);
        } else {
            // Centred under the icon, kept inside the band; above it when the bottom of the screen is too near.
            const float lw = kLabelW * scale;
            const float centre = static_cast<float>(c.box.left) + icon * scale * 0.5f;
            const float lx = std::clamp(centre - lw * 0.5f, 2.0f * scale, static_cast<float>(band.right - band.left) - lw - 2.0f * scale);
            const bool above = static_cast<float>(c.box.bottom) + (6.0f + label_h + 4.0f) * scale > static_cast<float>(band.bottom - band.top);
            c.label->SetOffsetX(lx - static_cast<float>(c.box.left) + pad);
            c.label->SetOffsetY(above ? (kShelfPad - 6.0f - label_h) * scale : (kShelfPad + icon + 6.0f) * scale);
        }
        if (fresh) {
            const bool delayed = std::find(appear.begin(), appear.end(), data.group) != appear.end();
            c.root_fx->SetOpacity(EaseAnim(d.Get(), 0.0f, 1.0f, kFadeS + 0.06, delayed ? appear_delay_s : 0.0).Get());
        }
        next.push_back(std::move(c));
    }
    for (auto& old : cards)
        if (old.root) cards_root->RemoveVisual(old.root.Get());   // the ones kept were moved out (root now null)
    cards = std::move(next);
    hovered = -1;
    if (hovered_group)
        for (size_t i = 0; i < cards.size(); ++i)
            if (cards[i].group == hovered_group && cards[i].shelf == hovered_shelf) hovered = static_cast<int>(i);
    Commit();
}

void StageView::SetMode(Mode mode) {
    Impl& im = *impl_;
    if (mode != Mode::Hidden && im.cards.empty()) mode = Mode::Hidden;
    if (mode == mode_) return;
    const Mode was = mode_;
    mode_ = mode;
    if (!im.strip) return;
    auto& d = im.gfx.dcomp;
    const double now = NowS();
    const float w = static_cast<float>(im.band.right - im.band.left);
    const float away = im.right ? w : -w;
    im.ApplyRegion(mode != Mode::Hidden);
    if (was == Mode::Hidden) {
        SetWindowPos(im.strip, HWND_TOPMOST, im.band.left, im.band.top, im.band.right - im.band.left, im.band.bottom - im.band.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        im.hide_at = 0;
    }
    const float x0 = im.slide.Value(now), x1 = mode == Mode::Hidden ? away : 0.0f;
    if (std::fabs(x1 - x0) > 0.5f) {
        im.slide = Eased{x0, x1, now, kSlideS};
        im.strip_root->SetOffsetX(EaseAnim(d.Get(), x0, x1, kSlideS).Get());
    }
    const float a0 = im.sheet_alpha.Value(now), a1 = 0.0f;   // one look in both modes: the cards alone, the bar on its glass
    if (std::fabs(a1 - a0) > 0.01f) {
        im.sheet_alpha = Eased{a0, a1, now, kFadeS};
        im.sheet_fx->SetOpacity(EaseAnim(d.Get(), a0, a1, kFadeS).Get());
    }
    if (mode == Mode::Hidden) {
        im.hide_at = now + kSlideS + 0.02;
        im.SetHovered(-1);
    } else {
        im.RedrawBar();   // over a window or on the desktop: what is behind the bar's glass changed
    }
    im.Commit();
}

void StageView::SetSheetBackdrop(std::shared_ptr<const StageImage> behind) {
    Impl& im = *impl_;
    if (behind == im.behind) return;
    im.behind = std::move(behind);
    if (!im.strip) return;
    im.RedrawGlass();
    im.RedrawBar();   // over a window, the bar's glass bends this picture
    im.Commit();
}

bool StageView::CardMinis(uint32_t group, std::vector<RECT>& out) const {
    out.clear();
    const Impl& im = *impl_;
    for (const auto& c : im.cards) {
        if (c.group != group) continue;
        // While a dropped ghost hands over, the pictures start from where it was let go.
        const LONG ox = im.band.left + c.box.left + im.drag_delta.x, oy = im.band.top + c.box.top + im.drag_delta.y;
        if (c.shelf) {   // a shelf icon: every window flies into (or out of) the icon itself
            const RECT r{ox, oy, ox + (c.box.right - c.box.left), oy + (c.box.bottom - c.box.top)};
            out.assign(std::clamp<size_t>(c.data.stack.size(), 1, 3), r);
            return true;
        }
        std::vector<double> aspects;
        for (size_t i = 0; i < std::max<size_t>(1, c.data.stack.size()); ++i) {
            double a = i < c.data.aspects.size() ? c.data.aspects[i] : 1.6;
            if (i < c.data.stack.size() && c.data.stack[i] && c.data.stack[i]->Valid())
                a = static_cast<double>(c.data.stack[i]->width) / c.data.stack[i]->height;
            aspects.push_back(a);
        }
        const auto minis = LayoutStack(aspects, im.right);
        // Where the strip sits now (it may be slid out): flights aim at where the card will be when it is in.
        for (const auto& m : minis)
            out.push_back(RECT{ox + Px(m.x, im.scale), oy + Px(m.y, im.scale), ox + Px(m.x + m.w, im.scale), oy + Px(m.y + m.h, im.scale)});
        return true;
    }
    return false;
}

void StageView::Fly(const std::vector<Flight>& list, double seconds) {
    Impl& im = *impl_;
    if (list.empty()) return;
    const double t0 = NowS();
    if (!im.EnsureFlights(list.front().from)) return;
    const RECT mon = im.flight_area;   // the layer's origin: offsets below are relative to it
    auto& d = im.gfx.dcomp;
    if (im.flight_root) im.flight_root->RemoveAllVisuals();
    else if (FAILED(d->CreateVisual(&im.flight_root))) return;
    im.flight_target->SetRoot(im.flight_root.Get());
    for (const auto& f : list) {
        if (!f.image || !f.image->Valid()) continue;
        const auto& img = *f.image;
        ComPtr<IDCompositionVisual> v;
        ComPtr<IDCompositionScaleTransform> st;
        ComPtr<IDCompositionEffectGroup> fx;
        if (FAILED(d->CreateVisual(&v)) || FAILED(d->CreateScaleTransform(&st)) || FAILED(d->CreateEffectGroup(&fx))) continue;
        const float corner = std::clamp(8.0f * static_cast<float>(img.width) / std::max<float>(1.0f, static_cast<float>(f.from.right - f.from.left)), 2.0f, 24.0f);
        const int radius_q = static_cast<int>(std::lround(corner * 2.0f));
        ComPtr<IDCompositionSurface> surface;
        im.fly_cache.erase(std::remove_if(im.fly_cache.begin(), im.fly_cache.end(), [](const Impl::FlyPicture& e) { return e.image.expired(); }),
                           im.fly_cache.end());
        for (auto& e : im.fly_cache)
            if (e.raw == f.image.get() && e.radius_q == radius_q) {
                surface = e.surface;
                e.used = ++im.fly_clock;
                ++im.fly_cache_hits;
            }
        if (!surface) surface = im.gfx.Surface(static_cast<UINT>(img.width), static_cast<UINT>(img.height), 1.0f, [&](ID2D1DeviceContext* dc) {
            ComPtr<ID2D1Bitmap1> bmp;
            const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (FAILED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(img.width), static_cast<UINT32>(img.height)), img.bgra.data(),
                                        static_cast<UINT32>(img.width) * 4u, props, &bmp)))
                return;
            ComPtr<ID2D1BitmapBrush1> brush;
            if (FAILED(dc->CreateBitmapBrush(bmp.Get(), &brush))) return;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, static_cast<float>(img.width), static_cast<float>(img.height)),
                                                       corner, corner), brush.Get());
        });
        if (!surface) continue;
        if (!std::any_of(im.fly_cache.begin(), im.fly_cache.end(), [&](const Impl::FlyPicture& e) { return e.surface == surface; })) {
            ++im.fly_cache_misses;
            constexpr size_t kFlyCacheMax = 12;
            if (im.fly_cache.size() >= kFlyCacheMax)
                im.fly_cache.erase(std::min_element(im.fly_cache.begin(), im.fly_cache.end(),
                                                    [](const auto& a, const auto& b) { return a.used < b.used; }));
            im.fly_cache.push_back(Impl::FlyPicture{f.image, f.image.get(), radius_q, surface, ++im.fly_clock});
        }
        v->SetContent(surface.Get());
        v->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        v->SetTransform(st.Get());
        v->SetEffect(fx.Get());
        auto fit = [&](const RECT& r, float& k, float& x, float& y) {
            k = static_cast<float>(r.bottom - r.top) / static_cast<float>(img.height);
            x = static_cast<float>(r.left + r.right) * 0.5f - k * static_cast<float>(img.width) * 0.5f - static_cast<float>(mon.left);
            y = static_cast<float>(r.top - mon.top);
        };
        float k0, x0, y0, k1, x1, y1;
        fit(f.from, k0, x0, y0);
        fit(f.to, k1, x1, y1);
        auto ks = EaseAnim(d.Get(), k0, k1, seconds, kFlightStartHoldS);
        st->SetScaleX(ks.Get());
        st->SetScaleY(ks.Get());
        v->SetOffsetX(EaseAnim(d.Get(), x0, x1, seconds, kFlightStartHoldS).Get());
        v->SetOffsetY(EaseAnim(d.Get(), y0, y1, seconds, kFlightStartHoldS).Get());
        if (f.fade_at_end) fx->SetOpacity(EaseAnim(d.Get(), 1.0f, 0.0f, kLandFadeS, kFlightStartHoldS + seconds + kLandHoldS).Get());
        else fx->SetOpacity(EaseAnim(d.Get(), 1.0f, 0.0f, kFadeS, kFlightStartHoldS + seconds * 0.8).Get());   // the card fades in under it
        // NULL reference + FALSE: in front of every flight so far. The list goes back to front.
        im.flight_root->AddVisual(v.Get(), FALSE, nullptr);
    }
    im.flights_until = NowS() + kFlightStartHoldS + seconds + std::max(kLandHoldS + kLandFadeS, kFadeS) + 0.05;
    // The windows go down right after this. The commit is with the compositor before they are even asked to,
    // so their pictures are over them by the frame they go; waiting for it to be taken in would hold the
    // host's thread a frame (on a virtual display adapter, 100-130 ms) for nothing.
    im.Commit();
    fly_build_ms_ = (NowS() - t0) * 1000.0;
}

void StageView::SetFlightLayerReady(bool ready) {
    Impl& im = *impl_;
    if (ready == im.layer_ready && (!ready || (im.flights && IsWindowVisible(im.flights)))) return;
    im.layer_ready = ready;
    if (ready) {
        if (!im.EnsureFlights(im.band)) return;
        if (!im.flight_root && SUCCEEDED(im.gfx.dcomp->CreateVisual(&im.flight_root))) im.flight_target->SetRoot(im.flight_root.Get());
        im.Commit();
    } else if (im.flights && im.flights_until <= 0 && !im.dragging) {
        ShowWindow(im.flights, SW_HIDE);
    }
}

void StageView::Tick(uint64_t) {
    Impl& im = *impl_;
    const double now = NowS();
    if (im.hide_at > 0 && now >= im.hide_at) {
        im.hide_at = 0;
        if (mode_ == Mode::Hidden && im.strip) ShowWindow(im.strip, SW_HIDE);
    }
    if (im.flights_until > 0 && now >= im.flights_until) {
        im.flights_until = 0;
        if (im.flight_root) im.flight_root->RemoveAllVisuals();
        im.Commit();
        if (im.flights && !im.layer_ready && !im.dragging) ShowWindow(im.flights, SW_HIDE);
    }
}

bool StageView::Animating(uint64_t) const noexcept {
    const Impl& im = *impl_;
    return im.hide_at > 0 || im.flights_until > 0;
}

bool StageView::Contains(POINT screen) const noexcept {
    const Impl& im = *impl_;
    if (!im.strip || mode_ == Mode::Hidden) return false;
    POINT p{screen.x - im.band.left, screen.y - im.band.top};
    return im.CardAt(p) >= 0 || im.InBar(p) || im.SheetAt(p);
}

void StageView::TrackPush(bool on) noexcept {
    Impl& im = *impl_;
    if (on == im.push_on) return;
    if (on && !im.EnsureStrip()) return;
    RAWINPUTDEVICE rid{0x01, 0x02, on ? static_cast<DWORD>(RIDEV_INPUTSINK) : static_cast<DWORD>(RIDEV_REMOVE), on ? im.strip : nullptr};
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) im.push_on = on;
    im.push = 0;
}

double StageView::TakePush() noexcept {
    Impl& im = *impl_;
    // Raw counts, not pixels: halved so that the 60 of the reveal gate is about a finger's push on an ordinary mouse.
    const double v = im.push * 0.5;
    im.push = 0;
    return v;
}

void StageView::SimulateHover(int index) { impl_->SetHovered(index >= 0 && index < static_cast<int>(impl_->cards.size()) ? index : -1); }

bool StageView::Dragging() const noexcept { return impl_->dragging; }

bool StageView::RegisterHotkey(UINT mods, UINT vk) noexcept {
    Impl& im = *impl_;
    if (!im.EnsureStrip()) return false;
    UnregisterHotKey(im.strip, kHotkeyId);
    return RegisterHotKey(im.strip, kHotkeyId, mods | MOD_NOREPEAT, vk) != FALSE;
}

void StageView::Shutdown() noexcept {
    Impl& im = *impl_;
    if (im.push_on) TrackPush(false);
    if (im.strip) UnregisterHotKey(im.strip, kHotkeyId);
    im.cards.clear();
    im.strip_target.Reset();
    im.flight_target.Reset();
    im.strip_root.Reset();
    im.sheet.Reset();
    im.sheet_fx.Reset();
    im.cards_root.Reset();
    im.flight_root.Reset();
    im.ghost.Reset();
    im.dragging = false;
    im.layer_ready = false;
    im.flights_until = 0;
    im.sheet_glass.Reset();
    im.sheet_glass_fx.Reset();
    im.bar_v.Reset();
    im.bar_glass_v.Reset();
    im.bar_glass_key = 0;
    im.bar_on_glass = false;
    im.bar_fx.Reset();
    im.divider_v.Reset();
    im.divider_fx.Reset();
    im.bar_key = im.divider_key = 0;
    im.bar_hot = im.bar_pressed = -1;
    im.bar_hot_close = im.bar_press_close = false;
    im.bar_px = RECT{};
    im.all.clear();
    im.lay = StripLayout{};
    im.glass_key = 0;
    im.glass_alpha = Eased{};
    im.region_on = false;
    im.sheet_px = RECT{};
    im.flight_area = RECT{};
    if (im.strip) DestroyWindow(im.strip);
    if (im.flights) DestroyWindow(im.flights);
    im.strip = im.flights = nullptr;
    im.fly_cache.clear();
    im.glass_bmp.Reset();
    im.glass_bmp_of = nullptr;
    im.gfx.Release();
    im.sheet_key = 0;
    im.band = RECT{};
    im.hovered = im.pressed = -1;
    mode_ = Mode::Hidden;
}

}  // namespace pulse::desktop::stage
