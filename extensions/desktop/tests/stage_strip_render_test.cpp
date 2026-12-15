// stage_strip_render_test.cpp - 台前调度 card layout (pure) and card drawing, rendered offscreen to PNG.
#include "host/stage/stage_strip_render.h"
#include "host/stage/stage_manager.h"
#include "host/render/dock_snapshot_cache.h"
#include "host/render/desktop_text_renderer.h"
#include "host/render/tile_liquid_glass.h"

#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>

namespace pulse::desktop::stage {
struct StageManagerTestAccess {
    static void Add(StageManager& m, WinId id, const std::shared_ptr<StageImage>& image, uint64_t tick) {
        m.shots_[id] = image;
        m.shot_time_[id] = tick;
    }
    static void Age(StageManager& m, uint64_t tick) { m.CompactPictures(tick); }
};
}  // namespace pulse::desktop::stage

using namespace pulse::desktop::stage;
using Microsoft::WRL::ComPtr;

namespace {
int g_fail = 0, g_cases = 0;
void Check(bool ok, const char* name) {
    ++g_cases;
    g_fail += ok ? 0 : 1;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

// A fake window: title bar, a sidebar and some content lines, in an app colour.
std::shared_ptr<StageImage> FakeWindow(int w, int h, uint32_t accent, bool dark_app) {
    auto img = std::make_shared<StageImage>();
    img->width = w;
    img->height = h;
    img->bgra.resize(static_cast<size_t>(w) * h);
    const uint32_t bg = dark_app ? 0xFF1E1F24u : 0xFFFBFBFDu, bar = dark_app ? 0xFF18191Du : 0xFFEFF1F5u;
    const uint32_t line = dark_app ? 0xFF3A3D46u : 0xFFDDE1E8u;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t c = bg;
            if (y < h / 12) c = bar;
            else if (x < w / 5) c = dark_app ? 0xFF1B1C20u : 0xFFF3F4F8u;
            else if ((y - h / 12) % (h / 10) < h / 40 && x > w / 4 && x < w * 9 / 10) c = line;
            if (y > h / 6 && y < h / 3 && x > w / 4 && x < w * 9 / 10) c = accent;
            img->bgra[static_cast<size_t>(y) * w + x] = c;
        }
    return img;
}
std::shared_ptr<StageImage> FakeIcon(uint32_t c) {
    auto img = std::make_shared<StageImage>();
    img->width = img->height = 64;
    img->bgra.assign(64 * 64, c);
    return img;
}

bool SavePng(IWICImagingFactory* wic, IWICBitmap* bmp, const std::filesystem::path& path) {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    UINT w = 0, h = 0;
    bmp->GetSize(&w, &h);
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA;
    frame->SetPixelFormat(&pf);
    return SUCCEEDED(frame->WriteSource(bmp, nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}
// A D2D 1.1 device on WARP drawing into a GPU bitmap, the same path as the live strip (perspective
// DrawBitmap and target bitmaps need a real device; a WIC render target supports neither).
struct Canvas {
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> target, readback;
    UINT w = 0, h = 0;
    bool Create(ID2D1Factory1* f, UINT width, UINT height, float scale) {
        ComPtr<ID3D11Device> d3d;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &d3d, nullptr, nullptr)))
            return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<ID2D1Device> dev;
        if (FAILED(d3d.As(&dxgi)) || FAILED(f->CreateDevice(dxgi.Get(), &dev)) ||
            FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)))
            return false;
        w = width; h = height;
        const auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0,
                                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf, 96.0f * scale, 96.0f * scale), &target)) ||
            FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0,
                                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf,
                                                            96.0f * scale, 96.0f * scale), &readback)))
            return false;
        dc->SetTarget(target.Get());
        dc->SetDpi(96.0f * scale, 96.0f * scale);
        return true;
    }
    // Copies the drawing into a WIC bitmap (for the PNG and the pixel checks).
    ComPtr<IWICBitmap> Read(IWICImagingFactory* wic) {
        ComPtr<IWICBitmap> out;
        if (FAILED(readback->CopyFromBitmap(nullptr, target.Get(), nullptr))) return out;
        D2D1_MAPPED_RECT m{};
        if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &m))) return out;
        wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppPBGRA, m.pitch, m.pitch * h, m.bits, &out);
        readback->Unmap();
        return out;
    }
};

// Alpha of one pixel of the rendered sheet (to compare the tilted card's near and far edges).
uint32_t PixelAt(IWICBitmap* bmp, UINT x, UINT y) {
    WICRect r{static_cast<INT>(x), static_cast<INT>(y), 1, 1};
    uint32_t px = 0;
    bmp->CopyPixels(&r, 4, 4, reinterpret_cast<BYTE*>(&px));
    return px;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const std::filesystem::path out = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::temp_directory_path() / L"pulse-stage-strip";
    std::filesystem::create_directories(out);

    {
        StageManager m({});
        auto a = FakeWindow(640, 400, 0xff553322u, false);
        auto b = FakeWindow(640, 400, 0xff662233u, true);
        StageManagerTestAccess::Add(m, 1, a, 1200);
        StageManagerTestAccess::Add(m, 2, b, 1200);
        StageManagerTestAccess::Age(m, 3199);
        Check(!a->bgra.empty() && !b->bgra.empty(), "picture aging: keep recent shots directly accessible");
        StageManagerTestAccess::Age(m, 3200);
        Check(a->bgra.empty() != b->bgra.empty(), "picture aging: submit one cold picture per sync");
        const auto start = GetTickCount64();
        while ((a->Packing() || b->Packing()) && GetTickCount64() - start < 3000) Sleep(1);
        StageManagerTestAccess::Age(m, 4200);
        Check(a->bgra.empty() && b->bgra.empty(), "picture aging: continue with the next idle picture");
    }

    {
        using namespace pulse::desktop::render;
        auto picture = FakeWindow(641, 399, 0xff2158d7u, false);
        const auto original = picture->bgra;
        CachedDockSnapshot dock(DockWindowSnapshot{641, 399, {}, std::move(picture->bgra)});
        StageImage fallback;
        Check(fallback.UseWindowSnapshot(dock) && fallback.Valid() && fallback.bgra.empty() &&
                  fallback.width == 641 && fallback.height == 399,
              "fallback: Stage borrows an unexpanded Dock frame at its original dimensions");
        Check(fallback.StoreWindowPixels() && !dock.CompactAsync(),
              "fallback: Stage and Dock schedule only one compression for the same frame");
        const auto start = GetTickCount64();
        while (fallback.Packing() && GetTickCount64() - start < 3000) Sleep(1);
        Check(!fallback.Packing() && dock.Bytes() < original.size() * sizeof(uint32_t) && dock.Restore().pixels == original,
              "fallback: Stage compression releases the original Dock allocation");
        StageImage cold;
        Check(cold.UseWindowSnapshot(dock) && cold.bgra.empty() && !cold.StoreWindowPixels(),
              "fallback: a compressed frame stays compressed during handoff");
        dock = CachedDockSnapshot(DockWindowSnapshot{129, 129, {}, std::vector<uint32_t>(129 * 129, 0xff334455)});
        std::vector<uint32_t> scratch;
        const auto newer = dock.Restore();
        Check(fallback.Pixels(scratch) && scratch == original && newer.Valid() && newer.pixels.front() == 0xff334455,
              "fallback: replacing a Dock entry preserves the previous Stage picture");
        StageImage last_owner;
        Check(last_owner.UseWindowSnapshot(dock), "fallback: hand off a new frame before its first idle tick");
        dock = {};
        Check(last_owner.StoreWindowPixels() && cold.Pixels(scratch) && scratch == original,
              "fallback: evicting a Dock entry leaves Stage able to compact or read its own frame");
    }

    // ---- Layout --------------------------------------------------------------------------------
    {
        const auto one = LayoutStack({16.0 / 10.0}, false);
        Check(one.size() == 1 && std::fabs(one[0].w - kCardW) < 0.5f && one[0].h <= kCardH + 0.01f,
              "stack: a single window fills the box width, keeps its aspect");
        const auto three = LayoutStack({1.6, 1.3, 1.6}, false);
        Check(three.size() == 3 && three[0].w < three[2].w && three[0].x > three[2].x && three[0].y < three[2].y,
              "stack: windows behind are smaller and step up towards the stage");
        const auto mirrored = LayoutStack({1.6, 1.6}, true);
        Check(mirrored[0].x < mirrored[1].x, "stack: on the right edge they step the other way");
        Check(LayoutStack({1.6, 1.6, 1.6, 1.6, 1.6}, false).size() == 3, "stack: at most three windows");
        const RECT work{0, 0, 2560, 1380};
        const auto lay = LayoutStrip(work, 1.5f, 4, false);
        Check(lay.band.left == 0 && lay.band.right == 300 && lay.cards.size() == 4 && lay.shelf.empty() && IsRectEmpty(&lay.bar),
              "strip: a 200 DIP band at the left edge");
        const int mid = (lay.cards.front().top + lay.cards.back().bottom) / 2;
        Check(std::abs(mid - 690) <= 2 && lay.cards[1].top - lay.cards[0].bottom == static_cast<LONG>(std::lround(kCardGap * 1.5f)),
              "strip: cards centred vertically with even gaps");
        const auto nine = LayoutStrip(work, 1.5f, 9, false);
        Check(nine.cards.size() == kStripMaxCards && nine.shelf.size() == 3 && nine.shelf_icon == kShelfIconDip &&
                  nine.divider_y > nine.cards.back().bottom && nine.shelf.front().top > nine.divider_y,
              "strip: at most six big cards, the rest as icons in the shelf below a divider");
        // 1080p at 150 % (taskbar 48 px): ~690 DIP. Nothing scrolls: everything is on the screen at once.
        const RECT short_work{0, 0, 1920, 1032};
        const LONG label_px = static_cast<LONG>(std::lround(kLabelH * 1.5f));
        auto inside = [&](const StripLayout& l) {
            const LONG last = l.shelf.empty() ? (l.cards.empty() ? 0 : l.cards.back().bottom) : l.shelf.back().bottom;
            const LONG first = l.cards.empty() ? (l.shelf.empty() ? short_work.top : l.shelf.front().top) : l.cards.front().top;
            return first >= short_work.top && last + label_px <= short_work.bottom;
        };
        const auto five = LayoutStrip(short_work, 1.5f, 5, false);
        Check(five.cards.size() == 5 && five.shelf.empty() && inside(five), "strip: on a short screen five cards fit, the last label inside");
        const auto twelve = LayoutStrip(short_work, 1.5f, 12, false);
        Check(twelve.cards.size() == 3 && twelve.shelf.size() == 9 && twelve.shelf_icon == kShelfIconDip && inside(twelve),
              "strip: a dozen apps on 1080p at 150 %: three cards and three rows of icons, all on the screen");
        const auto twenty = LayoutStrip(short_work, 1.5f, 20, false);
        Check(twenty.cards.size() == 3 && twenty.shelf.size() == 17 && twenty.shelf_icon == kShelfIconDenseDip && inside(twenty),
              "strip: twenty apps: the shelf goes four to a row to keep three cards");
        {
            bool overlap = false;
            for (size_t i = 0; i < twenty.shelf.size(); ++i)
                for (size_t j = i + 1; j < twenty.shelf.size(); ++j) {
                    RECT x{};
                    if (IntersectRect(&x, &twenty.shelf[i], &twenty.shelf[j])) overlap = true;
                }
            const LONG right_edge = static_cast<LONG>(std::lround((kStripBandDip - kCardInset) * 1.5f));
            Check(!overlap && twenty.shelf[3].right <= right_edge + 1 && twenty.shelf[4].top > twenty.shelf[0].bottom,
                  "strip: shelf icons in rows inside the band, none overlapping");
        }
        const auto barred = LayoutStrip(short_work, 1.5f, 12, false, 75.0f);
        Check(!IsRectEmpty(&barred.bar) && barred.bar.top == static_cast<LONG>(std::lround(kBarInset * 1.5f)) &&
                  barred.cards.size() == 3 && barred.cards.front().top > barred.bar.bottom && inside(barred),
              "strip: with the stage bar on top, the cards and the shelf still fit under it");
        // A short screen with dozens of groups: only the shelf rows that fit (nothing runs off the screen).
        const auto crowded = LayoutStrip(RECT{0, 0, 1280, 300}, 1.0f, 40, false);
        Check(crowded.cards.empty() && crowded.shelf.size() == 20 && crowded.shelf.back().bottom + static_cast<LONG>(kLabelH) <= 300,
              "strip: a tiny screen with forty groups: as many dense rows as fit");
        Check(LayoutStrip(RECT{0, 0, 1920, 1032}, 1.0f, 6, false).cards.size() == 6 && LayoutStrip(RECT{0, 0, 1280, 300}, 1.0f, 2, false).cards.size() == 2,
              "strip: six cards on a 1080p screen at 100 %, two on a 300 px one");
        const auto right = LayoutStrip(work, 1.0f, 2, true);
        Check(right.band.right == 2560 && right.cards[0].right == 2560 - static_cast<LONG>(kCardInset), "strip: mirrored on the right edge");
        const auto right_shelf = LayoutStrip(work, 1.0f, 9, true);
        Check(right_shelf.shelf.size() == 3 && right_shelf.shelf[0].right == 2560 - static_cast<LONG>(kCardInset) &&
                  right_shelf.shelf[1].right < right_shelf.shelf[0].left,
              "strip: on the right edge the shelf starts at the screen edge too");

        // The stage bar: one row for a few apps, wrapping when a merged group's capsule does not fit.
        StageBar bar;
        bar.items = {StageBarItem{1, {nullptr}}, StageBarItem{2, {nullptr}}, StageBarItem{3, {nullptr}}};
        const BarLayout one_row = LayoutStageBar(bar);
        Check(one_row.items.size() == 3 && one_row.items[2].top == one_row.items[0].top && one_row.w == kStripBandDip - 2 * kBarInset,
              "bar: three apps in one row");
        bar.items.push_back(StageBarItem{4, {nullptr, nullptr, nullptr}});
        const BarLayout two_rows = LayoutStageBar(bar);
        Check(two_rows.items[3].top > two_rows.items[0].top && two_rows.h > one_row.h && two_rows.items[3].right <= two_rows.w,
              "bar: a merged group's capsule wraps onto a second row");
        const D2D1_RECT_F it = one_row.items[1];
        const D2D1_POINT_2F centre = D2D1::Point2F((it.left + it.right) / 2, (it.top + it.bottom) / 2);
        Check(BarItemAt(one_row, centre) == 1 && BarItemAt(one_row, D2D1::Point2F(2.0f, 2.0f)) == -1 &&
                  BarCloseAt(it, D2D1::Point2F(it.right - 3.0f, it.top + 3.0f)) && !BarCloseAt(it, centre),
              "bar: hit testing finds the item and its ×");
    }

    // ---- Drawing -------------------------------------------------------------------------------
    ComPtr<ID2D1Factory1> d2d;
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IDWriteFactory> dw;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), reinterpret_cast<void**>(d2d.GetAddressOf()));
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
    if (!d2d || !wic || !dw) { Check(false, "graphics factories"); return 1; }

    for (const bool dark : {false, true}) {
        const float scale = 1.5f;
        const UINT sheet_w = static_cast<UINT>((kStripBandDip + 380.0f) * scale), sheet_h = static_cast<UINT>(560.0f * scale);
        Canvas canvas;
        pulse::desktop::render::DesktopTextRenderer text;   // LumaText, as the live strip
        if (!canvas.Create(d2d.Get(), sheet_w, sheet_h, scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ID2D1DeviceContext* const dc_raw = canvas.dc.Get();
        ComPtr<ID2D1DeviceContext> dc = dc_raw;
        StripCard pulse_card{1, L"Pulse · 2 个窗口", 2, false, L"",
                             {FakeWindow(600, 410, 0xFF2F6DF0u, dark), FakeWindow(660, 440, 0xFF2F6DF0u, dark)}, {}, FakeIcon(0xFF2F6DF0u)};
        StripCard chat_card{2, L"微信", 1, false, L"", {FakeWindow(620, 480, 0xFF12A150u, false)}, {}, FakeIcon(0xFF12A150u)};
        StripCard code_card{3, L"VS Code", 1, false, L"", {FakeWindow(820, 560, 0xFF4FA3FFu, true)}, {}, FakeIcon(0xFF1756C9u)};
        StripCard cad_card{4, L"AutoCAD", 1, true, L"全屏", {nullptr}, {16.0 / 10.0}, FakeIcon(0xFFB3201Au)};
        dc->BeginDraw();
        dc->Clear(dark ? D2D1::ColorF(0.07f, 0.09f, 0.16f) : D2D1::ColorF(0.85f, 0.89f, 0.98f));
        DrawStripPanel(dc.Get(), kStripBandDip, 560.0f, dark, D2D1::RectF(10.0f, 12.0f, kStripBandDip - 10.0f, 548.0f));
        const StripCard* cards[] = {&pulse_card, &chat_card, &code_card, &cad_card};
        for (int i = 0; i < 4; ++i) {
            const float y = 20.0f + static_cast<float>(i) * (kCardH + kCardGap);
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kCardInset - kCardPad, y));
            DrawCard(dc.Get(), *cards[i], CardStyle{dark, false, true, &text}, dw.Get());
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kCardInset - 10.0f, y + kCardPad + kCardH - 16.0f));
            DrawCardIcon(dc.Get(), *cards[i], dark);
            // Beside the strip: the same card hovered (flat) with its label.
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kStripBandDip + 30.0f, y));
            DrawCard(dc.Get(), *cards[i], CardStyle{dark, false, false, &text}, dw.Get());
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kStripBandDip + 30.0f + kCardSurfaceW + 10.0f, y + 50.0f));
            DrawCardLabel(dc.Get(), *cards[i], dark, dw.Get(), false, &text);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        const bool drawn = SUCCEEDED(dc->EndDraw());
        const auto file = out / (dark ? L"stage-strip-dark.png" : L"stage-strip-light.png");
        ComPtr<IWICBitmap> bmp = canvas.Read(wic.Get());
        Check(drawn && bmp && SavePng(wic.Get(), bmp.Get(), file), dark ? "draw: dark strip sheet" : "draw: light strip sheet");
    }

    // The stage bar (a hovered item with its ×, the seat count full), the shelf and the labels: for a look,
    // and a few pixels that must be there.
    {
        const float scale = 2.0f;
        const float cw = kStripBandDip + 200.0f, ch = 300.0f;
        Canvas canvas;
        pulse::desktop::render::DesktopTextRenderer text;   // LumaText, as the live strip
        if (!canvas.Create(d2d.Get(), static_cast<UINT>(cw * scale), static_cast<UINT>(ch * 2 * scale), scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ID2D1DeviceContext* dc = canvas.dc.Get();
        StageBar bar;
        bar.title = L"舞台";
        bar.count = L"3/3 席";
        bar.full = true;
        bar.items = {StageBarItem{1, {FakeIcon(0xFF2F6DF0u)}, true, false}, StageBarItem{2, {FakeIcon(0xFF12A150u)}, false, false},
                     StageBarItem{3, {FakeIcon(0xFFF2B01Eu), FakeIcon(0xFFB3201Au)}, false, true}};
        const BarLayout bl = LayoutStageBar(bar);
        StripCard single{5, L"Outlook", 1, false, L"", {}, {}, FakeIcon(0xFF0F6CBDu)};
        StripCard merged{6, L"Excel + Word", 3, false, L"", {}, {}, FakeIcon(0xFF127A43u)};
        merged.icon2 = FakeIcon(0xFF1F5FBFu);
        StripCard named{7, L"Figma", 1, false, L"", {}, {}, FakeIcon(0xFF8B5CF6u)};
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.40f, 0.52f, 0.62f));
        for (const bool dark : {false, true}) {
            const float oy = dark ? ch : 0.0f;
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kBarInset, oy + kBarInset));
            DrawStageBar(dc, bar, bl, dark, 1, dark, dw.Get(), &text);   // dark: the pointer is on the ×
            for (int i = 0; i < 2; ++i) {
                dc->SetTransform(D2D1::Matrix3x2F::Translation(kCardInset + i * 60.0f - kShelfPad, oy + 130.0f - kShelfPad));
                DrawShelfIcon(dc, i ? merged : single, kShelfIconDip, dark, dw.Get(), &text);
            }
            dc->SetTransform(D2D1::Matrix3x2F::Translation(14.0f, oy + 200.0f));
            DrawCardLabel(dc, named, dark, dw.Get(), true, &text);
            dc->SetTransform(D2D1::Matrix3x2F::Translation(kStripBandDip + 10.0f, oy + 200.0f));
            DrawCardLabel(dc, single, dark, dw.Get(), false, &text);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        const bool drawn = SUCCEEDED(dc->EndDraw());
        ComPtr<IWICBitmap> bmp = canvas.Read(wic.Get());
        Check(drawn && bmp && SavePng(wic.Get(), bmp.Get(), out / L"stage-bar-shelf.png"), "draw: the stage bar, the shelf and the labels");
        std::printf("       text: %llu draws, %llu DirectWrite fallbacks\n", static_cast<unsigned long long>(text.CacheStats().requests),
                    static_cast<unsigned long long>(text.CacheStats().fallback_draws));
        Check(text.CacheStats().requests >= 10 && text.CacheStats().fallback_draws == 0,
              "text: the bar's title and seats, the badges and the labels all go through LumaText");
        if (bmp) {
            auto at = [&](float x, float y) { return PixelAt(bmp.Get(), static_cast<UINT>(x * scale), static_cast<UINT>(y * scale)); };
            auto red = [](uint32_t p) { return static_cast<int>((p >> 16) & 0xFF); };
            auto green = [](uint32_t p) { return static_cast<int>((p >> 8) & 0xFF); };
            auto blue = [](uint32_t p) { return static_cast<int>(p & 0xFF); };
            const D2D1_RECT_F hot = bl.items[1];
            const uint32_t close_light = at(kBarInset + hot.right - 3.0f, kBarInset + hot.top + 3.0f - 4.5f);
            const uint32_t close_dark = at(kBarInset + hot.right - 3.0f, ch + kBarInset + hot.top + 3.0f - 4.5f);
            Check(red(close_dark) > green(close_dark) + 60 && !(red(close_light) > green(close_light) + 60),
                  "bar: the hovered item shows its ×, red under the pointer");
            const D2D1_RECT_F nx = bl.items[2];
            const uint32_t dot = at(kBarInset + nx.right - 1.0f, kBarInset + nx.bottom - 1.0f);
            Check(red(dot) > 200 && green(dot) > 140 && blue(dot) < 120, "bar: the next to go back carries an orange dot");
            const D2D1_RECT_F fc = bl.items[0];
            const uint32_t under = at(kBarInset + (fc.left + fc.right) / 2, kBarInset + fc.bottom + 4.5f);
            Check(blue(under) > 200 && red(under) < 140, "bar: the app with the focus is underlined");
        }
    }

    // The stage bar on the desktop's Liquid Glass, as StageView draws it: the wallpaper behind it (a sea-and-cliff
    // gradient here) through TileLiquidGlassRenderer with the default glass settings, then its items on top.
    {
        const float scale = 1.5f;
        constexpr uint32_t kWallW = 480, kWallH = 270;   // a quarter of a 1920 x 1080 screen, as the renderer keeps it
        StageImage wall;
        wall.width = kWallW;
        wall.height = kWallH;
        wall.bgra.resize(static_cast<size_t>(kWallW) * kWallH);
        for (uint32_t y = 0; y < kWallH; ++y)
            for (uint32_t x = 0; x < kWallW; ++x) {
                const float u = static_cast<float>(x) / kWallW, v = static_cast<float>(y) / kWallH;
                const bool cliff = u > 0.30f + 0.10f * std::sin(v * 9.0f);
                const auto c = [](float f) { return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f); };
                const float r = cliff ? 0.20f + 0.15f * v : 0.05f, g = cliff ? 0.42f + 0.10f * std::sin(u * 40.0f) : 0.35f + 0.25f * v,
                            b = cliff ? 0.18f : 0.55f + 0.20f * std::sin((u + v) * 30.0f);
                wall.bgra[static_cast<size_t>(y) * kWallW + x] = 0xFF000000u | (c(r) << 16) | (c(g) << 8) | c(b);
            }
        StageBar bar;
        bar.title = L"舞台";
        bar.count = L"3/3 席";
        bar.full = true;
        bar.items = {StageBarItem{1, {FakeIcon(0xFF8B5CF6u)}, true, false}, StageBarItem{2, {FakeIcon(0xFF1677FFu)}, false, false},
                     StageBarItem{3, {FakeIcon(0xFF5F6470u)}, false, true}};
        const BarLayout bl = LayoutStageBar(bar);
        const float pad = kBarGlassPad;
        const float cw = (bl.w + 2 * pad) * 2 + 30.0f, ch = bl.h + 2 * pad + 20.0f;
        Canvas canvas;
        pulse::desktop::render::DesktopTextRenderer text;
        pulse::desktop::render::TileLiquidGlassRenderer glass;
        if (!canvas.Create(d2d.Get(), static_cast<UINT>(cw * scale), static_cast<UINT>(ch * scale), scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ID2D1DeviceContext* dc = canvas.dc.Get();
        ComPtr<ID2D1Bitmap1> wall_bmp;
        dc->CreateBitmap(D2D1::SizeU(kWallW, kWallH), wall.bgra.data(), kWallW * 4,
                         D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &wall_bmp);
        bool glass_drawn[2] = {false, false};
        dc->BeginDraw();
        // The wallpaper itself under the canvas, so the glass can be judged against what it bends.
        dc->DrawBitmap(wall_bmp.Get(), D2D1::RectF(0, 0, 1920.0f / scale, 1080.0f / scale));
        for (int k = 0; k < 2; ++k) {
            const bool dark = k == 1;
            pulse::desktop::model::BeautifySettings settings{};
            settings.dark_mode = dark;
            auto cfg = pulse::desktop::render::MakeTileGlassConfig(settings, 14.0f);
            cfg.shadow_blur_dip = std::min(cfg.shadow_blur_dip, 10.0f);
            cfg.shadow_offset_y_dip = std::min(cfg.shadow_offset_y_dip, 4.0f);
            cfg.shadow_opacity = std::min(cfg.shadow_opacity, 0.30f);
            const float x0 = 10.0f + static_cast<float>(k) * (bl.w + 2 * pad + 10.0f), y0 = 10.0f;
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x0, y0));
            glass.BeginFrame();
            // The canvas stands for the screen from its top-left: the surface's (0, 0) is (x0, y0) DIP on it.
            glass_drawn[k] = glass.DrawTile(d2d.Get(), dc, wall_bmp.Get(), kWallW, kWallH, 1920, 1080, x0 * scale, y0 * scale, scale,
                                            D2D1::RectF(pad, pad, pad + bl.w, pad + bl.h), cfg, 1.0f, true);
            glass.EndFrame();
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x0 + pad, y0 + pad));
            DrawStageBar(dc, bar, bl, dark, 1, false, dw.Get(), &text, glass_drawn[k]);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        const bool drawn = SUCCEEDED(dc->EndDraw());
        ComPtr<IWICBitmap> bmp = canvas.Read(wic.Get());
        Check(drawn && bmp && SavePng(wic.Get(), bmp.Get(), out / L"stage-bar-glass.png") && glass_drawn[0] && glass_drawn[1],
              "glass: the stage bar on the desktop's Liquid Glass, light and dark");
    }

    // The whole strip as the view puts it together on 1080p at 150 %: the stage bar, the cards, the divider and the
    // shelf with one icon hovered (its label). Nothing may leave the band.
    {
        const float scale = 1.5f;
        const RECT work{0, 0, 1920, 1032};
        StageBar bar;
        bar.title = L"舞台";
        bar.count = L"3/3 席";
        bar.full = true;
        bar.items = {StageBarItem{1, {FakeIcon(0xFF2F6DF0u)}, true, false}, StageBarItem{2, {FakeIcon(0xFF109E9Au)}, false, false},
                     StageBarItem{3, {FakeIcon(0xFF18B95Au)}, false, true}};
        const BarLayout bl = LayoutStageBar(bar);
        const StripLayout lay = LayoutStrip(work, scale, 12, false, bl.h);
        const float bw = kStripBandDip, bh = static_cast<float>(work.bottom) / scale;
        Canvas canvas;
        pulse::desktop::render::DesktopTextRenderer text;   // LumaText, as the live strip
        if (!canvas.Create(d2d.Get(), static_cast<UINT>((bw + 120.0f) * scale), static_cast<UINT>(work.bottom), scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ID2D1DeviceContext* dc = canvas.dc.Get();
        const uint32_t colours[] = {0xFF127A43u, 0xFF45454Fu, 0xFF8B5CF6u, 0xFFD9434Bu, 0xFFF2405Au, 0xFFE39A2Du,
                                    0xFF0F6CBDu, 0xFF5B5FC7u, 0xFF3D3A33u, 0xFF1677FFu, 0xFF1473E6u, 0xFF5F6470u};
        const wchar_t* names[] = {L"Excel", L"终端", L"Figma", L"PDF 阅读", L"音乐", L"Pulse 文件", L"Outlook", L"Teams", L"Notion", L"钉钉", L"Photoshop", L"计算器"};
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.10f, 0.14f, 0.26f));
        dc->SetTransform(D2D1::Matrix3x2F::Translation(static_cast<float>(lay.bar.left) / scale, static_cast<float>(lay.bar.top) / scale));
        DrawStageBar(dc, bar, bl, true, -1, false, dw.Get(), &text);
        for (size_t i = 0; i < lay.cards.size(); ++i) {
            StripCard c{static_cast<uint32_t>(10 + i), names[i], 1, false, L"", {FakeWindow(760, 520, colours[i], i % 2 == 1)}, {}, FakeIcon(colours[i])};
            const float x = static_cast<float>(lay.cards[i].left) / scale, y = static_cast<float>(lay.cards[i].top) / scale;
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x - kCardPad, y - kCardPad));
            DrawCard(dc, c, CardStyle{true, false, true, &text}, dw.Get());
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x - 10.0f, y + kCardH - 16.0f));
            DrawCardIcon(dc, c, true);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        if (lay.divider_y) {
            ComPtr<ID2D1SolidColorBrush> b;
            dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.22f), &b);
            const float y = static_cast<float>(lay.divider_y) / scale;
            if (b) dc->FillRectangle(D2D1::RectF(kCardInset, y + 0.4f, bw - kCardInset, y + 1.4f), b.Get());
        }
        bool inside = true;
        const size_t hovered = 4;
        D2D1_POINT_2F label_at{};
        StripCard hovered_card;
        for (size_t j = 0; j < lay.shelf.size(); ++j) {
            const size_t k = lay.cards.size() + j;
            StripCard c{static_cast<uint32_t>(30 + j), names[k], j == 1 ? 2 : 1, false, L"", {}, {}, FakeIcon(colours[k])};
            const float x = static_cast<float>(lay.shelf[j].left) / scale, y = static_cast<float>(lay.shelf[j].top) / scale;
            inside = inside && lay.shelf[j].right <= lay.band.right && lay.shelf[j].bottom <= work.bottom;
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x - kShelfPad, y - kShelfPad));
            DrawShelfIcon(dc, c, lay.shelf_icon, true, dw.Get(), &text);
            if (j == hovered) {   // where the view puts a shelf label: centred under the icon, kept in the band
                label_at = D2D1::Point2F(std::clamp(x + lay.shelf_icon * 0.5f - kLabelW * 0.5f, 2.0f, bw - kLabelW - 2.0f), y + lay.shelf_icon + 6.0f);
                inside = inside && label_at.y + kLabelH <= bh;
                hovered_card = c;
            }
        }
        // The hovered one is raised in front of its neighbours (SetHovered), its label over the next row.
        dc->SetTransform(D2D1::Matrix3x2F::Translation(label_at.x, label_at.y));
        DrawCardLabel(dc, hovered_card, true, dw.Get(), true, &text);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        const bool drawn = SUCCEEDED(dc->EndDraw());
        ComPtr<IWICBitmap> bmp = canvas.Read(wic.Get());
        Check(drawn && bmp && SavePng(wic.Get(), bmp.Get(), out / L"stage-strip-full.png") && inside && lay.cards.size() == 3 &&
                  lay.shelf.size() == 9 && lay.cards.front().top > lay.bar.bottom,
              "draw: the whole strip on 1080p at 150 %: bar, three cards, nine icons, a hovered label, all inside");
        Check(text.CacheStats().requests > 0 && text.CacheStats().fallback_draws == 0, "text: the whole strip's text through LumaText");
    }

    // The tilt, measured on one card alone over transparency: the edge nearer the stage is the shorter one.
    {
        const float scale = 1.5f;
        const UINT w = static_cast<UINT>(kCardSurfaceW * scale), h = static_cast<UINT>(kCardSurfaceH * scale);
        Canvas canvas;
        if (!canvas.Create(d2d.Get(), w, h, scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ID2D1DeviceContext* dc = canvas.dc.Get();
        auto shot = FakeWindow(640, 400, 0xFF2F6DF0u, false);
        StripCard one{9, L"x", 1, false, L"", {shot}, {}, nullptr};
        const auto read_card = [&]() {
            std::vector<uint32_t> pixels(w * h);
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            DrawCard(dc, one, CardStyle{false, false, true}, dw.Get());
            if (FAILED(dc->EndDraw())) return std::vector<uint32_t>{};
            const auto bmp = canvas.Read(wic.Get());
            if (!bmp || FAILED(bmp->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(pixels.data()))))
                pixels.clear();
            return pixels;
        };
        const auto before = read_card();
        const auto original = shot->bgra;
        Check(shot->StoreWindowPixels() && shot->Valid() && !shot->StoreWindowPixels(),
              "cold picture: storage changes once, the card retains the same valid image");
        const auto start = GetTickCount64();
        while (shot->Packing() && GetTickCount64() - start < 3000) Sleep(1);
        std::vector<uint32_t> scratch;
        Check(!shot->Packing() && shot->bgra.empty() && shot->Pixels(scratch) && scratch == original,
              "cold picture: restore exact pixels on demand after the raw frame has been moved");
        Check(!before.empty() && read_card() == before, "cold picture: tilted D2D card draws pixel-for-pixel identically");
        auto icon = FakeIcon(0xff332211u);
        Check(!icon->StoreWindowPixels() && icon->Pixels(scratch) == icon->bgra.data(),
              "cold picture: an icon keeps direct access to its pixels");
        // Height of the opaque card 6 px inside its own left and right edges.
        auto edges = [&](bool tilted, bool right_side, int& left_h, int& right_h) {
            left_h = right_h = 0;
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            DrawCard(dc, one, CardStyle{false, right_side, tilted}, dw.Get());
            dc->EndDraw();
            ComPtr<IWICBitmap> bmp = canvas.Read(wic.Get());
            if (!bmp) return;
            auto column = [&](UINT x) {
                int top = -1, bottom = -1;
                for (UINT y = 0; y < h; ++y)
                    if ((PixelAt(bmp.Get(), x, y) >> 24) > 200) { if (top < 0) top = static_cast<int>(y); bottom = static_cast<int>(y); }
                return top < 0 ? 0 : bottom - top;
            };
            int x0 = -1, x1 = -1;
            for (UINT x = 0; x < w; ++x) if (column(x) > 20) { if (x0 < 0) x0 = static_cast<int>(x); x1 = static_cast<int>(x); }
            if (x0 < 0) return;
            left_h = column(static_cast<UINT>(x0 + 6));
            right_h = column(static_cast<UINT>(x1 - 6));
        };
        int flat_l = 0, flat_r = 0, tilt_l = 0, tilt_r = 0, mirror_l = 0, mirror_r = 0;
        edges(false, false, flat_l, flat_r);
        edges(true, false, tilt_l, tilt_r);
        edges(true, true, mirror_l, mirror_r);
        std::printf("       flat %d/%d px, tilted %d/%d px, mirrored %d/%d px (left/right edge)\n",
                    flat_l, flat_r, tilt_l, tilt_r, mirror_l, mirror_r);
        Check(std::abs(flat_l - flat_r) <= 2 && flat_l > 0, "draw: a hovered (flat) card is square on");
        Check(tilt_r > 0 && tilt_r < tilt_l - 4, "draw: left strip: the edge nearer the stage (right) recedes");
        Check(mirror_l > 0 && mirror_l < mirror_r - 4, "draw: right strip: the edge nearer the stage (left) recedes");
    }

    // The sheet over a fullscreen app (an AutoCAD-like screen: dark drawing area with a grid, a column of coloured
    // tool icons down the left, a menu bar, the crosshair): around the cards only, frosted from what is under it.
    for (const bool dark : {false, true}) {
        const float scale = 1.5f;
        const float w_dip = kStripBandDip + 220.0f, h_dip = 760.0f;
        const UINT w = static_cast<UINT>(w_dip * scale), h = static_cast<UINT>(h_dip * scale);
        StageImage screen;
        screen.width = static_cast<int>(w);
        screen.height = static_cast<int>(h);
        screen.bgra.assign(static_cast<size_t>(w) * h, 0xFF212730u);
        const uint32_t tools[] = {0xFF2F6DF0u, 0xFFE0274Fu, 0xFF12A150u, 0xFFF2B01Eu, 0xFF8C5BD6u, 0xFF4FA3FFu};
        for (UINT y = 0; y < h; ++y) {
            for (UINT x = 0; x < w; ++x) {
                uint32_t& p = screen.bgra[static_cast<size_t>(y) * w + x];
                if (x % 45 == 0 || y % 45 == 0) p = 0xFF2C3440u;                       // the drawing grid
                if (y < 54) p = (x / 70 % 2 && y > 18 && y < 36 && x % 70 < 50) ? 0xFFD8DCE2u : 0xFF3A3F47u;   // menu bar
                if (x < 46 && y > 70 && (y - 70) % 44 < 32 && x > 8 && x < 40) p = tools[(y - 70) / 44 % 6];   // tools
                if (y == h * 55 / 100 || x == w * 3 / 4) p = 0xFFF0F0F0u;            // the crosshair
            }
        }
        Canvas canvas;
        pulse::desktop::render::DesktopTextRenderer text;   // LumaText, as the live strip
        if (!canvas.Create(d2d.Get(), w, h, scale)) { Check(false, "a D2D device on WARP"); return 1; }
        ComPtr<ID2D1DeviceContext> dc = canvas.dc;
        const RECT screen_px{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        const StripLayout lay = LayoutStrip(screen_px, scale, 3, false);
        const D2D1_RECT_F sheet = StripSheetRect(lay, scale);
        const auto frosted = FrostBehindBand(screen, screen_px, lay.band);
        StripCard cards[] = {
            {1, L"Pulse · 2 个窗口", 2, false, L"", {FakeWindow(600, 410, 0xFF2F6DF0u, dark), FakeWindow(660, 440, 0xFF2F6DF0u, dark)}, {}, FakeIcon(0xFF2F6DF0u)},
            {2, L"QQ", 1, false, L"", {FakeWindow(620, 480, 0xFF12A150u, false)}, {}, FakeIcon(0xFF12A150u)},
            {3, L"Dia", 1, false, L"", {FakeWindow(820, 560, 0xFFF2B01Eu, false)}, {}, FakeIcon(0xFFF2B01Eu)}};
        auto draw = [&](const StageImage* behind) {
            dc->BeginDraw();
            ComPtr<ID2D1Bitmap1> bg;
            const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                        96.0f * scale, 96.0f * scale);
            dc->CreateBitmap(D2D1::SizeU(w, h), screen.bgra.data(), w * 4, props, &bg);
            if (bg) dc->DrawBitmap(bg.Get(), D2D1::RectF(0, 0, w_dip, h_dip));
            DrawStripPanel(dc.Get(), kStripBandDip, h_dip, dark, sheet, behind);
            for (size_t i = 0; i < 3; ++i) {
                const float x = static_cast<float>(lay.cards[i].left) / scale, y = static_cast<float>(lay.cards[i].top) / scale;
                dc->SetTransform(D2D1::Matrix3x2F::Translation(x - kCardPad, y - kCardPad));
                DrawCard(dc.Get(), cards[i], CardStyle{dark, false, i != 1, &text}, dw.Get());   // the second one hovered (flat)
                dc->SetTransform(D2D1::Matrix3x2F::Translation(x - 10.0f, y + kCardH - 16.0f));
                DrawCardIcon(dc.Get(), cards[i], dark);
                if (i == 1) {
                    dc->SetTransform(D2D1::Matrix3x2F::Translation(x + 26.0f, y + kCardH + 2.0f));
                    DrawCardLabel(dc.Get(), cards[i], dark, dw.Get(), false, &text);
                }
            }
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            return SUCCEEDED(dc->EndDraw()) ? canvas.Read(wic.Get()) : nullptr;
        };
        const ComPtr<IWICBitmap> plain = draw(nullptr);
        const ComPtr<IWICBitmap> glass = draw(frosted.get());
        const std::wstring theme = dark ? L"dark" : L"light";
        Check(glass && SavePng(wic.Get(), glass.Get(), out / (L"stage-sheet-glass-" + theme + L".png")) && plain &&
                  SavePng(wic.Get(), plain.Get(), out / (L"stage-sheet-plain-" + theme + L".png")),
              dark ? "draw: dark sheet over a fullscreen app" : "draw: light sheet over a fullscreen app");
        const float first = static_cast<float>(lay.cards.front().top) / scale, last = static_cast<float>(lay.cards.back().bottom) / scale;
        Check(sheet.top > first - 30.0f && sheet.top < first && sheet.bottom > last + kLabelH && sheet.bottom < last + kLabelH + 30.0f &&
                  sheet.top > 100.0f && sheet.bottom < h_dip - 100.0f,
              "sheet: around the cards and their labels, not the band's whole height");
        Check(frosted && frosted->width <= 48 && frosted->height > frosted->width, "frost: the band's slice, small (blurred wide in screen terms)");
        if (glass && plain) {
            // Well above the sheet (clear of its shadow) the app is as it was; inside, the glass carries its colours.
            const UINT ax = static_cast<UINT>(30.0f * scale), ay = static_cast<UINT>((sheet.top - 40.0f) * scale);
            Check(PixelAt(glass.Get(), ax, ay) == (screen.bgra[static_cast<size_t>(ay) * w + ax] | 0xFF000000u),
                  "sheet: the band above the sheet is the app's, untouched");
            int differ = 0;
            for (float y = sheet.top + 6.0f; y < sheet.bottom - 6.0f; y += 9.0f) {
                const UINT px = static_cast<UINT>((sheet.left + 5.0f) * scale), py = static_cast<UINT>(y * scale);
                differ += PixelAt(glass.Get(), px, py) != PixelAt(plain.Get(), px, py) ? 1 : 0;
            }
            Check(differ > 10, "sheet: with what is behind it, the glass is not the plain tint");
        }
    }
    std::printf("Stage strip render: %d cases, %d failures -> %ls\n", g_cases, g_fail, out.c_str());
    return g_fail ? 1 : 0;
}
