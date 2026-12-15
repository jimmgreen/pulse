// Renders every self-drawn Dock icon on light and dark backdrops and writes PNG contact sheets,
// so icon artwork can be reviewed (and regressions spotted) without launching the desktop host.
// Also sanity-checks that each icon paints its slot and nothing outside it.
//
// Deliberately COM-free (D2D DC render target on a GDI DIB + a tiny stored-deflate PNG writer),
// so it runs in locked-down environments where CoInitialize/WIC are unavailable.
#include "host/render/liquid_dock_bar.h"

#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace render = pulse::desktop::render;

namespace {

struct IconCase {
    const wchar_t* name;
    std::function<void(ID2D1DeviceContext*, const D2D1_RECT_F&)> draw;
};

uint32_t Crc32(const uint8_t* data, size_t n, uint32_t crc = 0) {
    static uint32_t table[256] = {};
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

void PutBE(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void Chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& body) {
    PutBE(out, static_cast<uint32_t>(body.size()));
    std::vector<uint8_t> tb(type, type + 4);
    tb.insert(tb.end(), body.begin(), body.end());
    out.insert(out.end(), tb.begin(), tb.end());
    PutBE(out, Crc32(tb.data(), tb.size()));
}

// Opaque RGB PNG from a top-down BGRA buffer (zlib stream with stored deflate blocks).
bool WritePng(const std::filesystem::path& path, int w, int h, const uint8_t* bgra, int stride) {
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (static_cast<size_t>(w) * 3 + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        const uint8_t* row = bgra + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int x = 0; x < w; ++x) {
            raw.push_back(row[x * 4 + 2]);
            raw.push_back(row[x * 4 + 1]);
            raw.push_back(row[x * 4 + 0]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    size_t pos = 0;
    while (pos < raw.size() || raw.empty()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        const bool last = pos + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(static_cast<uint8_t>(n & 0xFF));
        z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n & 0xFF));
        z.push_back(static_cast<uint8_t>((~n >> 8) & 0xFF));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521u;
        b = (b + a) % 65521u;
    }
    PutBE(z, (b << 16) | a);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    PutBE(ihdr, static_cast<uint32_t>(w));
    PutBE(ihdr, static_cast<uint32_t>(h));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    Chunk(png, "IHDR", ihdr);
    Chunk(png, "IDAT", z);
    Chunk(png, "IEND", {});
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return f.good();
}

struct Placement {
    size_t icon;
    float size;
    float x;
    float y;
};

struct Sheet {
    const wchar_t* file;
    bool dark;
    int width;
    int height;
    std::vector<Placement> cells;
};

// Draws one sheet into a DIB through a D2D DC render target, checks coverage, writes the PNG.
int RenderSheet(ID2D1Factory1* d2d, const std::vector<IconCase>& icons, const Sheet& sheet,
                const std::filesystem::path& out_dir) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = sheet.width;
    bi.bmiHeader.biHeight = -sheet.height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(nullptr);
    HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !dib || !bits) {
        std::fwprintf(stderr, L"DIB creation failed\n");
        return 1;
    }
    HGDIOBJ old = SelectObject(mem, dib);

    int failures = 0;
    {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ComPtr<ID2D1DCRenderTarget> rt;
        ComPtr<ID2D1DeviceContext> dc;
        RECT rc{0, 0, sheet.width, sheet.height};
        if (FAILED(d2d->CreateDCRenderTarget(&props, &rt)) || !rt || FAILED(rt->BindDC(mem, &rc)) ||
            FAILED(rt.As(&dc)) || !dc) {
            std::fwprintf(stderr, L"DC render target creation failed\n");
            return 1;
        }
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        dc->BeginDraw();
        dc->Clear(sheet.dark ? D2D1::ColorF(0.11f, 0.12f, 0.15f, 1.0f) : D2D1::ColorF(0.93f, 0.94f, 0.96f, 1.0f));
        for (const Placement& p : sheet.cells) {
            icons[p.icon].draw(dc.Get(), D2D1::RectF(p.x, p.y, p.x + p.size, p.y + p.size));
        }
        if (FAILED(dc->EndDraw())) {
            std::fwprintf(stderr, L"EndDraw failed\n");
            return 1;
        }
    }
    GdiFlush();

    const auto* px = static_cast<const uint8_t*>(bits);
    const int stride = sheet.width * 4;
    const uint8_t* bg = px + 2 * stride + 2 * 4;
    for (const Placement& p : sheet.cells) {
        if (p.size < 128.0f) continue;
        const int l = static_cast<int>(p.x), t = static_cast<int>(p.y), s = static_cast<int>(p.size);
        int changed = 0, outside = 0;
        for (int yy = t - 8; yy < t + s + 8; ++yy) {
            for (int xx = l - 8; xx < l + s + 8; ++xx) {
                if (yy < 0 || xx < 0 || yy >= sheet.height || xx >= sheet.width) continue;
                const uint8_t* q = px + static_cast<size_t>(yy) * static_cast<size_t>(stride) + static_cast<size_t>(xx) * 4;
                if (std::abs(q[0] - bg[0]) + std::abs(q[1] - bg[1]) + std::abs(q[2] - bg[2]) <= 6) continue;
                if (yy >= t - 1 && yy <= t + s && xx >= l - 1 && xx <= l + s) ++changed; else ++outside;
            }
        }
        const double coverage = static_cast<double>(changed) / (static_cast<double>(s) * s);
        const bool ok = coverage > 0.25 && outside < 32;
        std::wprintf(L"%-11ls %-5ls %3dpx coverage=%.2f outside=%d %ls\n", icons[p.icon].name,
                     sheet.dark ? L"dark" : L"light", s, coverage, outside, ok ? L"ok" : L"FAIL");
        if (!ok) ++failures;
    }

    const std::filesystem::path file = out_dir / sheet.file;
    if (!WritePng(file, sheet.width, sheet.height, px, stride)) {
        std::fwprintf(stderr, L"failed to write %ls\n", file.c_str());
        ++failures;
    } else {
        std::wprintf(L"wrote %ls (%dx%d)\n", file.c_str(), sheet.width, sheet.height);
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    return failures;
}

// --- Attention: a whole Dock bar through the production draw path --------------------------------
// The flashing app's Dock icon gets a ring and a red dot, a tray icon a red dot (plus a glow while
// it breathes), the overflow chevron a red dot for a hidden app; nothing else changes.

struct AttentionScene {
    render::LiquidDockBarState dock;
    int width = 0;
    int height = 0;
};

AttentionScene MakeAttentionScene(double now_ms, double since_ms, bool marks = true) {
    AttentionScene sc;
    sc.width = 1100;
    sc.height = 150;
    auto app = [](const wchar_t* key, const wchar_t* title) {
        render::DockBarItem it;
        it.kind = render::DockBarItemKind::App;
        it.key = key;
        it.title = title;
        it.pinned = true;
        it.running = true;
        return it;
    };
    auto& d = sc.dock;
    d.items = {app(L"demo:notes", L"Notes"), app(L"demo:wechat", L"WeChat"), app(L"demo:code", L"Code"),
               app(L"demo:mail", L"Mail")};
    d.items[3].badge_count = 12;
    auto tray = [](const wchar_t* key, uint32_t argb, bool pinned) {
        pulse::desktop::live::DockTrayApp t;
        t.key = key;
        t.title = key;
        t.accent_argb = argb;
        t.pinned = pinned;
        return t;
    };
    d.sys_snap.tray_apps = {tray(L"demo:qq", 0xFF12B7F5u, true), tray(L"demo:ding", 0xFF1677FFu, true),
                            tray(L"demo:hidden", 0xFF2471F0u, false)};
    d.sys_snap.time_text = L"9:41";
    if (marks) {
        d.item_attention = {{L"demo:wechat", since_ms, false}};
        d.sys_attention = {{L"demo:qq", since_ms, false}, {L"demo:hidden", since_ms, false}};
        d.mic_item_keys = {L"demo:notes"}; // a meeting on Notes: microphone and camera in use
        d.cam_item_keys = {L"demo:notes"};
    }
    pulse::desktop::model::BeautifySettings settings;
    settings.dock_enabled = true;
    settings.dock_system_area = true;
    settings.dock_magnification = false;
    d.ComputeGeometry(pulse::desktop::model::RectI{0, 0, sc.width, sc.height}, settings, -1.0f, 0.0f, now_ms);
    return sc;
}

struct Pixels {
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
    const uint8_t* At(int x, int y) const {
        x = std::clamp(x, 0, width - 1);
        y = std::clamp(y, 0, height - 1);
        return bgra.data() + (static_cast<size_t>(y) * width + x) * 4;
    }
    bool IsRed(int x, int y) const {
        const uint8_t* q = At(x, y);
        return q[2] > 200 && q[1] < 110 && q[0] < 110;
    }
};

bool RenderDockScene(ID2D1Factory1* d2d, const AttentionScene& sc, bool dark, double now_ms, Pixels& out) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = sc.width;
    bi.bmiHeader.biHeight = -sc.height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(nullptr);
    HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !dib || !bits) return false;
    HGDIOBJ old = SelectObject(mem, dib);
    bool ok = false;
    {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ComPtr<ID2D1DCRenderTarget> rt;
        ComPtr<ID2D1DeviceContext> dc;
        RECT rc{0, 0, sc.width, sc.height};
        if (SUCCEEDED(d2d->CreateDCRenderTarget(&props, &rt)) && rt && SUCCEEDED(rt->BindDC(mem, &rc)) &&
            SUCCEEDED(rt.As(&dc)) && dc) {
            render::DockBarIconCache icons; // COM-free here: app icons fall back to the vector tiles
            dc->BeginDraw();
            dc->Clear(dark ? D2D1::ColorF(0.10f, 0.11f, 0.16f, 1.0f) : D2D1::ColorF(0.78f, 0.84f, 0.95f, 1.0f));
            ComPtr<ID2D1SolidColorBrush> pill;
            dc->CreateSolidColorBrush(dark ? D2D1::ColorF(0.22f, 0.22f, 0.27f, 0.92f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f), &pill);
            dc->FillRoundedRectangle(D2D1::RoundedRect(sc.dock.pill_rect, sc.dock.pill_radius, sc.dock.pill_radius), pill.Get());
            render::DrawLiquidDockBarContents(d2d, dc.Get(), icons, sc.dock, -1, -1, 0.0f, 0, !dark,
                                              static_cast<float>(sc.width), {}, {}, nullptr, now_ms,
                                              static_cast<float>(sc.height));
            ok = SUCCEEDED(dc->EndDraw());
        }
    }
    GdiFlush();
    if (ok) {
        out.width = sc.width;
        out.height = sc.height;
        const auto* px = static_cast<const uint8_t*>(bits);
        out.bgra.assign(px, px + static_cast<size_t>(sc.width) * sc.height * 4);
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    return ok;
}

int Diff(const Pixels& a, const Pixels& b, int x, int y) {
    const uint8_t* p = a.At(x, y);
    const uint8_t* q = b.At(x, y);
    return std::abs(p[0] - q[0]) + std::abs(p[1] - q[1]) + std::abs(p[2] - q[2]);
}

// Pixels around a Dock icon (a band up to 8 DIP outside it) that the attention marks changed.
int RingPixels(const Pixels& px, const Pixels& base, const render::DockBarItem& it) {
    const float half = it.draw_size * 0.5f;
    const int l = static_cast<int>(it.draw_cx - half), r = static_cast<int>(it.draw_cx + half);
    const int t = static_cast<int>(it.draw_cy - half), b = static_cast<int>(it.draw_cy + half);
    int n = 0;
    for (int y = t - 8; y <= b + 8; ++y) {
        for (int x = l - 8; x <= r + 8; ++x) {
            if (x > l + 1 && x < r - 1 && y > t + 1 && y < b - 1) continue;
            if (Diff(px, base, x, y) > 30) ++n;
        }
    }
    return n;
}

// Pixels of the glow ring around a tray icon, outside the swollen icon (the red dot excluded).
int GlowPixels(const Pixels& px, const Pixels& base, const render::DockSysSlotRect& slot, bool right_half_only = false) {
    const float cx = (slot.rect.left + slot.rect.right) * 0.5f, cy = (slot.rect.top + slot.rect.bottom) * 0.5f;
    int n = 0;
    for (int y = static_cast<int>(cy) - 19; y <= static_cast<int>(cy) + 19; ++y) {
        for (int x = static_cast<int>(cx) - 19; x <= static_cast<int>(cx) + 19; ++x) {
            const float dx = x - cx, dy = y - cy, rr = std::sqrt(dx * dx + dy * dy);
            if (rr < 13.5f || rr > 18.0f || (dx > 4.0f && dy < -4.0f) || (right_half_only && dx < 2.0f)) continue;
            if (Diff(px, base, x, y) > 6) ++n;
        }
    }
    return n;
}

int RenderAttentionSheets(ID2D1Factory1* d2d, const std::filesystem::path& out_dir) {
    int failures = 0;
    auto check = [&](bool ok, const wchar_t* what) {
        std::wprintf(L"attention: %ls %ls\n", what, ok ? L"ok" : L"FAIL");
        if (!ok) ++failures;
    };
    const double now = 100000.0;
    const double peak_since = now - render::kDockAttentionPulsePeriodMs * 0.5; // pulse = 1
    const double settled_since = now - render::kDockAttentionPulsePeriodMs * (render::kDockAttentionPulseCount + 2);
    for (bool dark : {false, true}) {
        Pixels base;
        if (!RenderDockScene(d2d, MakeAttentionScene(now, 0.0, false), dark, now, base)) {
            check(false, L"render the Dock scene without attention");
            continue;
        }
        for (bool peak : {true, false}) {
            AttentionScene sc = MakeAttentionScene(now, peak ? peak_since : settled_since);
            Pixels px;
            if (!RenderDockScene(d2d, sc, dark, now, px)) {
                check(false, L"render the Dock scene");
                continue;
            }
            const auto& d = sc.dock;
            // demo:mail is two icons away from the flashing one, so its band cannot catch that ring's glow.
            const int wi = d.FindItemIndexByKey(L"demo:wechat"), ni = d.FindItemIndexByKey(L"demo:mail");
            const auto* qq = d.FindSysSlotByKey(L"tray:demo:qq");
            const auto* ding = d.FindSysSlotByKey(L"tray:demo:ding");
            const auto* ovf = d.FindSysSlotByKey(L"overflow");
            if (wi < 0 || ni < 0 || !qq || !ding || !ovf) {
                check(false, L"scene has the Dock icons and tray slots");
                continue;
            }
            const auto& we = d.items[static_cast<size_t>(wi)];
            const auto& no = d.items[static_cast<size_t>(ni)];
            const int ring = RingPixels(px, base, we), plain = RingPixels(px, base, no);
            // The quiet icon is measured on its far side only: its near side sits in the neighbour's glow.
            const int qq_glow = GlowPixels(px, base, *qq), ding_glow = GlowPixels(px, base, *ding, true);
            std::wprintf(L"  %ls %ls ring=%d plain=%d qq_glow=%d ding_glow=%d\n", dark ? L"dark" : L"light",
                         peak ? L"peak" : L"settled", ring, plain, qq_glow, ding_glow);
            check(ring > 120 && plain == 0, L"the flashing app's Dock icon has a ring, the others none");
            const float half = we.draw_size * 0.5f;
            const float dr = std::clamp(we.draw_size * 0.12f, 3.4f, 6.5f);
            check(px.IsRed(static_cast<int>(we.draw_cx + half - dr * 0.35f), static_cast<int>(we.draw_cy - half + dr * 0.35f)),
                  L"red dot on the Dock icon (no count from the app)");
            const float qx = (qq->rect.left + qq->rect.right) * 0.5f, qy = (qq->rect.top + qq->rect.bottom) * 0.5f;
            check(px.IsRed(static_cast<int>(qx + 10.5f - 1.2f), static_cast<int>(qy - 10.5f + 1.2f)),
                  L"red dot on the tray icon asking for attention");
            const float dx = (ding->rect.left + ding->rect.right) * 0.5f, dy = (ding->rect.top + ding->rect.bottom) * 0.5f;
            check(!px.IsRed(static_cast<int>(dx + 10.5f - 1.2f), static_cast<int>(dy - 10.5f + 1.2f)),
                  L"no dot on a quiet tray icon");
            check(px.IsRed(static_cast<int>(ovf->rect.right - 4.5f), static_cast<int>(ovf->rect.top + 6.5f)),
                  L"red dot on the overflow chevron for a hidden app");
            {
                const int ni2 = d.FindItemIndexByKey(L"demo:notes");
                const auto& nt = d.items[static_cast<size_t>(ni2 >= 0 ? ni2 : 0)];
                const float half_n = nt.draw_size * 0.5f;
                const float r = std::clamp(nt.draw_size * 0.085f, 3.0f, 5.5f);
                const int mx = static_cast<int>(nt.draw_cx - half_n + r * 0.35f), my = static_cast<int>(nt.draw_cy - half_n + r * 0.35f);
                const int cx2 = static_cast<int>(nt.draw_cx - half_n + r * 0.35f + r * 2.0f + 2.6f);
                const uint8_t* mo = px.At(mx, my);
                const uint8_t* cg = px.At(cx2, my);
                check(ni2 >= 0 && mo[2] > 220 && mo[1] > 120 && mo[1] < 190 && mo[0] < 60,
                      L"orange microphone dot on the app using the microphone");
                check(ni2 >= 0 && cg[1] > 170 && cg[2] < 90 && cg[0] < 130, L"green camera dot beside it");
            }
            if (peak) {
                check(qq_glow > 40 && ding_glow == 0, L"the tray icon glows while it breathes");
            } else {
                check(qq_glow == 0 && ding_glow == 0, L"no glow once the pulse has settled");
            }
            const wchar_t* file = dark ? (peak ? L"dock_attention_peak_dark.png" : L"dock_attention_settled_dark.png")
                                       : (peak ? L"dock_attention_peak_light.png" : L"dock_attention_settled_light.png");
            if (!WritePng(out_dir / file, px.width, px.height, px.bgra.data(), px.width * 4)) ++failures;
            else std::wprintf(L"wrote %ls\n", (out_dir / file).c_str());
        }
    }
    return failures;
}

// --- 专注模式 and downloads --------------------------------------------------------------------
// The attention scene plus a 下载 folder; focus mode at the pulse peak must show no ring, no glow and
// no red anywhere, only still grey dots. The 下载 icon shows a bar and a count of new files.
AttentionScene MakeFocusDownloadsScene(double now_ms, double since_ms, bool focus, uint64_t total, uint32_t step) {
    AttentionScene sc = MakeAttentionScene(now_ms, since_ms);
    auto& d = sc.dock;
    render::DockBarItem dl;
    dl.kind = render::DockBarItemKind::Folder;
    dl.key = L"special:downloads";
    dl.title = L"下载";
    dl.pinned = true;
    d.items.push_back(dl);
    d.focus_mode = focus;
    d.downloads.active = 1;
    d.downloads.bytes = 600;
    d.downloads.total_bytes = total;
    d.downloads.pulse_step = step;
    d.downloads.unseen_finished = 2;
    pulse::desktop::model::BeautifySettings settings;
    settings.dock_enabled = true;
    settings.dock_system_area = true;
    settings.dock_magnification = false;
    d.ComputeGeometry(pulse::desktop::model::RectI{0, 0, sc.width, sc.height}, settings, -1.0f, 0.0f, now_ms);
    return sc;
}

int RenderFocusDownloadsSheets(ID2D1Factory1* d2d, const std::filesystem::path& out_dir) {
    int failures = 0;
    auto check = [&](bool ok, const wchar_t* what) {
        std::wprintf(L"focus/downloads: %ls %ls\n", what, ok ? L"ok" : L"FAIL");
        if (!ok) ++failures;
    };
    const double now = 100000.0;
    const double peak_since = now - render::kDockAttentionPulsePeriodMs * 0.5;
    auto is_grey = [](const uint8_t* q) {
        return std::abs(q[2] - q[1]) < 18 && std::abs(q[1] - q[0]) < 22 && q[2] > 110 && q[2] < 200;
    };
    // White pixels across the bar's row inside the 下载 icon: how far along x the fill reaches.
    auto bar_white = [](const Pixels& px, const render::DockBarItem& it, int& first, int& last) {
        const float sz = it.draw_size, half = sz * 0.5f;
        const float h = std::clamp(sz * 0.10f, 4.0f, 7.0f);
        const int y = static_cast<int>(it.draw_cy + half - sz * 0.16f - h * 0.5f);
        first = -1;
        last = -1;
        int n = 0;
        for (int x = static_cast<int>(it.draw_cx - half); x <= static_cast<int>(it.draw_cx + half); ++x) {
            const uint8_t* q = px.At(x, y);
            if (q[0] > 235 && q[1] > 235 && q[2] > 235) {
                if (first < 0) first = x;
                last = x;
                ++n;
            }
        }
        return n;
    };
    for (bool dark : {false, true}) {
        Pixels base, focus_px, normal_px, motion_a, motion_b;
        AttentionScene fsc = MakeFocusDownloadsScene(now, peak_since, true, 1000, 0);
        AttentionScene nsc = MakeFocusDownloadsScene(now, peak_since, false, 1000, 0);
        AttentionScene ma = MakeFocusDownloadsScene(now, peak_since, false, 0, 0);
        AttentionScene mb = MakeFocusDownloadsScene(now, peak_since, false, 0, 7);
        // Baseline for the ring / glow bands: the same focus scene with nobody asking.
        AttentionScene bsc = MakeFocusDownloadsScene(now, peak_since, true, 1000, 0);
        bsc.dock.item_attention.clear();
        bsc.dock.sys_attention.clear();
        bsc.dock.items[3].badge_count = 0;
        if (!RenderDockScene(d2d, bsc, dark, now, base) || !RenderDockScene(d2d, fsc, dark, now, focus_px) ||
            !RenderDockScene(d2d, nsc, dark, now, normal_px) || !RenderDockScene(d2d, ma, dark, now, motion_a) ||
            !RenderDockScene(d2d, mb, dark, now, motion_b)) {
            check(false, L"render the focus / downloads scenes");
            continue;
        }
        const auto& d = fsc.dock;
        const int wi = d.FindItemIndexByKey(L"demo:wechat"), mi = d.FindItemIndexByKey(L"demo:mail");
        const int di = d.FindItemIndexByKey(L"special:downloads");
        const auto* qq = d.FindSysSlotByKey(L"tray:demo:qq");
        const auto* moon = d.FindSysSlotByKey(L"focus");
        if (wi < 0 || mi < 0 || di < 0 || !qq || !moon) {
            check(false, L"scene has 微信, Mail, 下载, the QQ tray slot and the moon");
            continue;
        }
        const auto& we = d.items[static_cast<size_t>(wi)];
        const auto& ma_it = d.items[static_cast<size_t>(mi)];
        const auto& dl = d.items[static_cast<size_t>(di)];
        // Red the marks add: compared with the same scene with nobody asking, so the icons' own reds
        // (an orange tile's warm bottom, a disconnected Wi-Fi's slash) do not count.
        auto count_red = [&](const Pixels& p) {
            int n = 0;
            for (int y = 0; y < p.height; ++y) {
                for (int x = 0; x < p.width; ++x) {
                    const uint8_t* q = p.At(x, y);
                    if (q[2] > 200 && q[1] < 110 && q[0] < 110) ++n;
                }
            }
            return n;
        };
        const int red_base = count_red(base);
        const int red = count_red(focus_px) - red_base;
        const int red_normal = count_red(normal_px) - red_base;
        check(red_normal > 100, L"outside focus the same scene does show red marks (the check can see them)");
        const int ring = RingPixels(focus_px, base, we);
        const int qq_glow = GlowPixels(focus_px, base, *qq);
        std::wprintf(L"  %ls focus: red_added=%d normal_red_added=%d ring=%d qq_glow=%d\n", dark ? L"dark" : L"light", red, red_normal, ring, qq_glow);
        check(red <= 0, L"专注模式 at the pulse peak: the marks add no red (dots, badges, chevron are grey)");
        check(qq_glow == 0, L"专注模式: the tray icon does not glow");
        auto dot_at = [](const render::DockBarItem& it) {
            const float half = it.draw_size * 0.5f;
            const float dr = std::clamp(it.draw_size * 0.12f, 3.4f, 6.5f);
            return std::pair<int, int>{static_cast<int>(it.draw_cx + half - dr * 0.35f),
                                       static_cast<int>(it.draw_cy - half + dr * 0.35f)};
        };
        const auto [wx, wy] = dot_at(we);
        const auto [mx, my] = dot_at(ma_it);
        const auto [dx, dy] = dot_at(dl);
        check(is_grey(focus_px.At(wx, wy)) && is_grey(focus_px.At(mx, my)) && is_grey(focus_px.At(dx, dy)),
              L"专注模式: 微信's mark, Mail's 12 and 下载's 2 are grey dots");
        check(normal_px.IsRed(dx - 2, dy + 2), L"outside focus 下载 shows its count in a red badge");
        int f0 = 0, l0 = 0, fa = 0, la = 0, fb = 0, lb = 0;
        const int fill = bar_white(normal_px, nsc.dock.items[static_cast<size_t>(di)], f0, l0);
        const float sz = dl.draw_size, track_w = sz - 2.0f * sz * 0.14f;
        const float want = track_w * 0.6f;
        std::wprintf(L"  %ls bar: fill=%d want~%.0f\n", dark ? L"dark" : L"light", fill, want);
        check(fill > want - 4.0f && fill < want + 4.0f, L"a known size fills 60% of the bar");
        const int na = bar_white(motion_a, ma.dock.items[static_cast<size_t>(di)], fa, la);
        const int nb = bar_white(motion_b, mb.dock.items[static_cast<size_t>(di)], fb, lb);
        std::wprintf(L"  %ls motion: a=[%d,%d] b=[%d,%d]\n", dark ? L"dark" : L"light", fa, la, fb, lb);
        check(na > 0 && nb > 0 && na < track_w * 0.45f && fb > la,
              L"an unknown size shows a short segment that moves along the bar between updates");
        const wchar_t* ff = dark ? L"dock_focus_dark.png" : L"dock_focus_light.png";
        const wchar_t* nf = dark ? L"dock_downloads_dark.png" : L"dock_downloads_light.png";
        if (!WritePng(out_dir / ff, focus_px.width, focus_px.height, focus_px.bgra.data(), focus_px.width * 4)) ++failures;
        if (!WritePng(out_dir / nf, normal_px.width, normal_px.height, normal_px.bgra.data(), normal_px.width * 4)) ++failures;
    }
    return failures;
}

// --- 日历 dynamic icon ---------------------------------------------------------------------------
// Drawn with real DirectWrite text for a fixed day: the weekday in red in the top band, the date dark.
int RenderCalendarSheet(ID2D1Factory1* d2d, const std::filesystem::path& out_dir) {
    int failures = 0;
    auto check = [&](bool ok, const wchar_t* what) {
        std::wprintf(L"calendar: %ls %ls\n", what, ok ? L"ok" : L"FAIL");
        if (!ok) ++failures;
    };
    render::DockBarItem cal;
    cal.kind = render::DockBarItemKind::App;
    cal.aumid = L"microsoft.windowscommunicationsapps_8wekyb3d8bbwe!microsoft.windowslive.calendar";
    render::DockBarItem outlook_cal = cal;
    outlook_cal.aumid.clear();
    outlook_cal.launch_path = L"outlookcal:";
    render::DockBarItem mail = cal;
    mail.aumid = L"microsoft.windowscommunicationsapps_8wekyb3d8bbwe!microsoft.windowslive.mail";
    check(render::IsDockCalendarApp(cal) && render::IsDockCalendarApp(outlook_cal) && !render::IsDockCalendarApp(mail),
          L"the Windows Calendar app (AUMID or outlookcal:) gets the date icon, Mail does not");

    ComPtr<IDWriteFactory> dw;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) {
        check(false, L"DirectWrite");
        return failures;
    }
    constexpr int kW = 160, kH = 160;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -kH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(nullptr);
    HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !dib || !bits) {
        check(false, L"DIB");
        return failures;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    const D2D1_RECT_F icon{16.0f, 16.0f, 144.0f, 144.0f};
    bool drawn = false;
    {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ComPtr<ID2D1DCRenderTarget> rt;
        ComPtr<ID2D1DeviceContext> dc;
        RECT rc{0, 0, kW, kH};
        if (SUCCEEDED(d2d->CreateDCRenderTarget(&props, &rt)) && SUCCEEDED(rt->BindDC(mem, &rc)) && SUCCEEDED(rt.As(&dc))) {
            const render::DockBarTextFn text = [&](const std::wstring& s, const D2D1_RECT_F& r, float size, bool bold,
                                                   uint32_t argb, float opacity) {
                ComPtr<IDWriteTextFormat> fmt;
                if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                                bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &fmt))) {
                    return;
                }
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<ID2D1SolidColorBrush> b;
                dc->CreateSolidColorBrush(D2D1::ColorF(((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
                                                       (argb & 0xFF) / 255.0f, ((argb >> 24) / 255.0f) * opacity), &b);
                dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt.Get(), r, b.Get());
            };
            SYSTEMTIME day{};
            day.wYear = 2026;
            day.wMonth = 12;
            day.wDay = 4;
            day.wDayOfWeek = 5; // 周五
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0.78f, 0.84f, 0.95f, 1.0f));
            render::DrawDockCalendarVectorIcon(dc.Get(), icon, day, 1.0f, text);
            drawn = SUCCEEDED(dc->EndDraw());
        }
    }
    GdiFlush();
    if (drawn) {
        const auto* px = static_cast<const uint8_t*>(bits);
        auto at = [&](int x, int y) { return px + (static_cast<size_t>(y) * kW + x) * 4; };
        int red_top = 0, red_body = 0, dark_body = 0, dark_top = 0;
        for (int y = 16; y < 144; ++y) {
            for (int x = 16; x < 144; ++x) {
                const uint8_t* q = at(x, y);
                const bool red = q[2] > 200 && q[1] < 120 && q[0] < 110;
                const bool dark = q[0] < 80 && q[1] < 80 && q[2] < 80;
                const bool top = y < 16 + 128 * 0.36f;
                (top ? red_top : red_body) += red;
                (top ? dark_top : dark_body) += dark;
            }
        }
        std::wprintf(L"  red_top=%d red_body=%d dark_top=%d dark_body=%d\n", red_top, red_body, dark_top, dark_body);
        check(red_top > 60 && red_body == 0, L"the weekday is red, in the top band only");
        check(dark_body > 150 && dark_top == 0, L"the day of the month is dark, below the weekday");
        if (!WritePng(out_dir / L"dock_calendar_icon.png", kW, kH, px, kW * 4)) ++failures;
    } else {
        check(false, L"draw the calendar icon");
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    return failures;
}

// --- Icon shadows: the contact shadow under each icon, at rest and lifted by magnification -------
// Writes before/after-comparable sheets and prints how hard the shadow's edge is: the largest
// brightness step between neighbouring pixels in the band under an icon (a solid ellipse gives a
// big step; a soft shadow ramps down).
int RenderShadowSheets(ID2D1Factory1* d2d, const std::filesystem::path& out_dir) {
    int failures = 0;
    const double now = 100000.0;
    for (bool dark : {false, true}) {
        for (bool lifted : {false, true}) {
            AttentionScene sc = MakeAttentionScene(now, 0.0, false);
            auto& d = sc.dock;
            if (lifted) {
                pulse::desktop::model::BeautifySettings settings;
                settings.dock_enabled = true;
                settings.dock_system_area = true;
                settings.dock_magnification = true;
                const float cx = d.items[1].rest_cx;
                for (int i = 0; i < 40; ++i) {
                    d.ComputeGeometry(pulse::desktop::model::RectI{0, 0, sc.width, sc.height}, settings, cx, 1.0f,
                                      now + i * 16.0, nullptr, 0.016f, 1.0f);
                }
            }
            Pixels px;
            if (!RenderDockScene(d2d, sc, dark, now, px)) {
                ++failures;
                continue;
            }
            auto lum = [&](int x, int y) {
                const uint8_t* q = px.At(x, y);
                return (q[0] * 114 + q[1] * 587 + q[2] * 299) / 1000;
            };
            int worst = 0;
            for (const auto& it : d.items) {
                const float half = it.draw_size * 0.5f;
                const int bottom = static_cast<int>(std::ceil(it.draw_cy + half)) + 1;
                // two columns off the running dot, from just under the icon down to the capsule's edge
                for (const float fx : {-0.45f, 0.45f}) {
                    const int x = static_cast<int>(it.draw_cx + half * fx);
                    for (int y = bottom; y < static_cast<int>(d.pill_rect.bottom) - 2; ++y) {
                        worst = std::max(worst, std::abs(lum(x, y + 1) - lum(x, y)));
                    }
                }
                // along the band under the icon, across the shadow's ends
                const int y = bottom + 1;
                for (int x = static_cast<int>(it.draw_cx - half * 1.1f); x < static_cast<int>(it.draw_cx + half * 1.1f); ++x) {
                    if (std::fabs(x - it.draw_cx) < 5.0f) continue; // the running dot
                    worst = std::max(worst, std::abs(lum(x + 1, y) - lum(x, y)));
                }
            }
            std::wprintf(L"shadow: %ls %ls  hardest edge step = %d\n", dark ? L"dark" : L"light",
                         lifted ? L"lifted" : L"rest", worst);
            const std::wstring file = std::wstring(L"dock_shadow_") + (lifted ? L"lifted_" : L"rest_") +
                                      (dark ? L"dark.png" : L"light.png");
            if (!WritePng(out_dir / file, px.width, px.height, px.bgra.data(), px.width * 4)) ++failures;
        }
    }
    return failures;
}

// --- Now playing: the player's Dock icon shows the cover, a progress ring and an equaliser mark -----
// Cover art is decoded with WIC, so this part needs COM; without it the sheet is reported skipped.

std::vector<uint8_t> MakeCoverPng(const std::filesystem::path& dir) {
    const int n = 96;
    std::vector<uint8_t> px(static_cast<size_t>(n) * n * 4);
    for (int i = 0; i < n * n; ++i) {
        px[static_cast<size_t>(i) * 4 + 0] = 0x9A; // B
        px[static_cast<size_t>(i) * 4 + 1] = 0x38; // G
        px[static_cast<size_t>(i) * 4 + 2] = 0xD0; // R
        px[static_cast<size_t>(i) * 4 + 3] = 0xFF;
    }
    const auto file = dir / L"now_playing_cover_src.png";
    if (!WritePng(file, n, n, px.data(), n * 4)) return {};
    std::ifstream f(file, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

int CoverPixel(const Pixels& px, const render::DockBarItem& it) {
    const float q = it.draw_size * 0.22f; // upper-left quarter: clear of the player badge
    const uint8_t* p = px.At(static_cast<int>(it.draw_cx - q), static_cast<int>(it.draw_cy - q));
    return std::abs(p[2] - 0xD0) + std::abs(p[1] - 0x38) + std::abs(p[0] - 0x9A);
}

int RenderNowPlayingSheets(ID2D1Factory1* d2d, const std::filesystem::path& out_dir) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(co)) {
        std::wprintf(L"now playing: skipped (COM unavailable, cover art needs WIC)\n");
        return 0;
    }
    int failures = 0;
    auto check = [&](bool ok, const wchar_t* what) {
        std::wprintf(L"now playing: %ls %ls\n", what, ok ? L"ok" : L"FAIL");
        if (!ok) ++failures;
    };
    const auto cover = std::make_shared<const std::vector<uint8_t>>(MakeCoverPng(out_dir));
    check(!cover->empty(), L"cover fixture written");
    const double now = 100000.0;
    auto scene = [&](bool playing, double progress) {
        AttentionScene sc = MakeAttentionScene(now, 0.0, false);
        auto& np = sc.dock.now_playing;
        np.item_key = L"demo:code";
        np.playing = playing;
        np.duration_s = 200.0;
        np.position_s = 200.0 * progress;
        np.sampled_ms = now;
        np.cover_hash = 0xC0FFEEull;
        np.cover = cover;
        return sc;
    };
    for (bool dark : {false, true}) {
        Pixels base, play, early, late, paused;
        const AttentionScene plain = MakeAttentionScene(now, 0.0, false);
        const bool rendered = RenderDockScene(d2d, plain, dark, now, base) &&
                              RenderDockScene(d2d, scene(true, 0.5), dark, now, play) &&
                              RenderDockScene(d2d, scene(true, 0.15), dark, now, early) &&
                              RenderDockScene(d2d, scene(true, 0.9), dark, now, late) &&
                              RenderDockScene(d2d, scene(false, 0.5), dark, now, paused);
        if (!rendered) {
            check(false, L"render the Dock scenes");
            continue;
        }
        const int ci = plain.dock.FindItemIndexByKey(L"demo:code");
        if (ci < 0) {
            check(false, L"scene has the player icon");
            continue;
        }
        const auto& it = plain.dock.items[static_cast<size_t>(ci)];
        const int c_play = CoverPixel(play, it), c_base = CoverPixel(base, it), c_paused = CoverPixel(paused, it);
        // Same cover and badge in both frames, so the band only differs where the ring moved on.
        const int ring_early = RingPixels(early, play, it), ring_late = RingPixels(late, play, it);
        const float half = it.draw_size * 0.5f;
        const uint8_t* badge = play.At(static_cast<int>(it.draw_cx + half * 0.72f), static_cast<int>(it.draw_cy + half * 0.72f));
        const int badge_off_cover = std::abs(badge[2] - 0xD0) + std::abs(badge[1] - 0x38) + std::abs(badge[0] - 0x9A);
        // The running indicator sits on the pill's lower edge under the icon.
        const auto& pill = plain.dock.pill_rect;
        int mark_diff = 0;
        for (int y = static_cast<int>(pill.bottom - 14.0f); y <= static_cast<int>(pill.bottom - 1.0f); ++y) {
            for (int x = static_cast<int>(it.draw_cx - 7.0f); x <= static_cast<int>(it.draw_cx + 7.0f); ++x) {
                if (Diff(play, paused, x, y) > 40) ++mark_diff;
            }
        }
        std::wprintf(L"  %ls cover_play=%d cover_base=%d cover_paused=%d ring15=%d ring90=%d badge=%d mark=%d\n",
                     dark ? L"dark" : L"light", c_play, c_base, c_paused, ring_early, ring_late, badge_off_cover, mark_diff);
        check(c_play < 30 && c_base > 120, L"the player's icon shows the cover art");
        check(c_paused > c_play + 20, L"the cover fades while paused");
        check(badge_off_cover > 120, L"the player's own icon stays as a badge on the cover");
        check(ring_early > 40 && ring_late > 40, L"the progress ring moves with the track (15% and 90% differ from 50%)");
        check(mark_diff > 6, L"an equaliser mark replaces the running dot while playing");
        const wchar_t* file = dark ? L"dock_now_playing_dark.png" : L"dock_now_playing_light.png";
        if (!WritePng(out_dir / file, play.width, play.height, play.bgra.data(), play.width * 4)) ++failures;
        else std::wprintf(L"wrote %ls\n", (out_dir / file).c_str());
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return failures;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    const std::filesystem::path out_dir = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path(L"dock_icon_gallery");
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);

    ComPtr<ID2D1Factory1> d2d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr,
                                 reinterpret_cast<void**>(d2d.GetAddressOf())))) {
        std::fwprintf(stderr, L"D2D1CreateFactory failed\n");
        return 3;
    }

    const render::DockBarTextFn no_text; // monogram needs DirectWrite; the tile itself is still drawn
    const std::vector<IconCase> icons = {
        {L"widgets", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockWidgetsVectorIcon(dc, r); }},
        {L"apps", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockAppsVectorIcon(dc, r); }},
        {L"settings", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockSettingsVectorIcon(dc, r); }},
        {L"terminal", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockTerminalVectorIcon(dc, r); }},
        {L"calculator", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockCalculatorVectorIcon(dc, r); }},
        {L"explorer", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockExplorerVectorIcon(dc, r); }},
        {L"generic", [&](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockGenericAppVectorIcon(dc, r, L"Notes", no_text); }},
        {L"downloads", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockFolderVectorIcon(dc, r, true); }},
        {L"folder", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockFolderVectorIcon(dc, r, false); }},
        {L"trash", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockTrashVectorIcon(dc, r, false); }},
        {L"trash_full", [](ID2D1DeviceContext* dc, const D2D1_RECT_F& r) { render::DrawDockTrashVectorIcon(dc, r, true); }},
    };
    const size_t n = icons.size();

    // Overview sheets: a 64px Dock row, a 48px Dock row, then every icon at 160px (6 per row).
    const auto overview = [&](const wchar_t* file, bool dark) {
        Sheet s{file, dark, 0, 0, {}};
        const float pad = 20.0f, big = 160.0f, gap_big = 20.0f;
        float y = pad;
        for (float sz : {64.0f, 48.0f}) {
            float x = pad;
            for (size_t i = 0; i < n; ++i) {
                s.cells.push_back({i, sz, x, y});
                x += sz + 14.0f;
            }
            y += sz + pad;
        }
        for (size_t i = 0; i < n; ++i) {
            const float x = pad + static_cast<float>(i % 6) * (big + gap_big);
            const float yy = y + static_cast<float>(i / 6) * (big + gap_big);
            s.cells.push_back({i, big, x, yy});
        }
        s.width = static_cast<int>(pad + 6 * (big + gap_big));
        s.height = static_cast<int>(y + 2 * (big + gap_big) + pad - gap_big);
        return s;
    };
    // Detail sheet: the four always-visible forced icons + Settings reference at 220px.
    Sheet detail{L"dock_icons_detail.png", false, 0, 0, {}};
    {
        const size_t pick[5] = {0, 1, 2, 3, 4};
        float x = 20.0f;
        for (size_t i : pick) {
            detail.cells.push_back({i, 220.0f, x, 20.0f});
            x += 240.0f;
        }
        detail.width = static_cast<int>(x);
        detail.height = 260;
    }

    int failures = 0;
    failures += RenderSheet(d2d.Get(), icons, overview(L"dock_icons_light.png", false), out_dir);
    failures += RenderSheet(d2d.Get(), icons, overview(L"dock_icons_dark.png", true), out_dir);
    failures += RenderSheet(d2d.Get(), icons, detail, out_dir);
    failures += RenderAttentionSheets(d2d.Get(), out_dir);
    failures += RenderFocusDownloadsSheets(d2d.Get(), out_dir);
    failures += RenderCalendarSheet(d2d.Get(), out_dir);
    failures += RenderShadowSheets(d2d.Get(), out_dir);
    failures += RenderNowPlayingSheets(d2d.Get(), out_dir);

    std::wprintf(failures == 0 ? L"dock_icon_gallery_render_test: PASS\n" : L"dock_icon_gallery_render_test: FAIL\n");
    return failures == 0 ? 0 : 1;
}
