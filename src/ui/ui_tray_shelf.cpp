// ui_tray_shelf.cpp — staging tray shelf.
//
// Sidebar v3 ("一个暂存区，两种形态"): the sidebar holds the compact form of
// the shelf, the Floating Shelf the full one; both read the same tray. The
// panel (5 dip padding) shows one widget, cross-faded while its height springs:
//   hidden (0)       empty tray, the default; a drag or a Ctrl+C offer shows it
//   strip  (32 dip)  "拖到这里暂存  Ctrl Shift S" (setting: keep the hint strip)
//   drop   (~98)     files dragged over the window: 复制暂存 | 移动暂存, then
//                    the other shelves and ＋ 新架 as chips
//   card   (88 dip)  stack + count + sources + ✕, the release button + ▾;
//                    expand / tear off show on hover
//   floated (32 dip) "{shelf} · 正在桌面上浮动" + dock; also the dock target
// Geometry lives in TrayShelfGeometry (ui_renderer_internal.h), shared with
// the hit test.
#include "ui_renderer.h"
#include "ui_renderer_internal.h"
#include "shelf_shared.h"
#include "glass_segments.h"
#include "window_glass_theme.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "typography.h"
#include <algorithm>
#include <cmath>

namespace pulse::ui {

namespace {

using pulse::l10n::StringId;

std::wstring Fill(std::wstring text, const wchar_t* key, const std::wstring& value) {
    const size_t at = text.find(key);
    if (at != std::wstring::npos) text.replace(at, wcslen(key), value);
    return text;
}

D2D1_COLOR_F Rgba(uint32_t rgb, float a = 1.0f) { return D2D1::ColorF(rgb, a); }

D2D1_COLOR_F Mix(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t,
                        a.a + (b.a - a.a) * t);
}

D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) {
    c.a *= a;
    return c;
}

float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }
float EaseOutCubic(float t) { t = Clamp01(t); const float u = 1.0f - t; return 1.0f - u * u * u; }
// cubic-bezier(.2,1.2,.3,1)-like: a small overshoot that settles.
float EaseOutBack(float t) {
    t = Clamp01(t);
    const float c1 = 1.2f, c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

// popin: scale .5 -> 1 on cubic-bezier(.3,1.6,.5,1), fading in (450 ms).
float PopInScale(float t) {
    t = Clamp01(t);
    const float c1 = 2.2f, c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 0.5f + 0.5f * (1.0f + c3 * u * u * u + c1 * u * u);
}

// LiquidGlassUI 的胶囊：控件半径取短边一半（按钮、Chip、悬停底都按这个）。
float ShelfCap(const D2D1_RECT_F& r) {
    return std::max(0.0f, std::min(r.right - r.left, r.bottom - r.top) * 0.5f);
}

struct ShelfPalette {
    D2D1_COLOR_F tray, edge, strong, text, sub, faint;
    D2D1_COLOR_F chip, chip_hot, ib_hot, kbd;
    D2D1_COLOR_F acc, acc2, move, move2, warn, on_acc;
    D2D1_COLOR_F folder;
};

ShelfPalette MakeShelfPalette(bool dark, const Theme& theme, bool glass = false,
                              bool compact_strip = false) {
    ShelfPalette p{};
    glass = glass;
    p.acc = glass ? GlassPrimaryCtaFill(theme.accent, false, false, true, dark) : theme.accent;
    p.acc.a = 1.0f;
    p.acc2 = glass ? GlassAccentInk(theme.accent, dark) : Mix(p.acc, Rgba(0xFFFFFF), dark ? 0.30f : 0.0f);
    p.move = Rgba(0xD9772F);
    p.move2 = Rgba(0xE08A48);
    p.warn = Rgba(0xF2A93B);
    p.on_acc = glass ? AutoAccentText(p.acc) : Rgba(0xFFFFFF);
    p.folder = Rgba(0xF5B942);
    if (glass) {
        p.tray = compact_strip
            ? (dark ? Rgba(0x0E131D, 0.26f) : Rgba(0xFFFFFF, 0.32f))
            : (dark ? Rgba(0x0E131D, 0.42f) : Rgba(0xFFFFFF, 0.48f));
        p.edge = theme.stroke_card;
        p.strong = theme.text;
        p.text = theme.text;
        p.sub = theme.text_secondary;
        p.faint = theme.text_secondary;
        p.chip = theme.fill_hover;
        p.chip_hot = theme.fill_selected;
        p.ib_hot = theme.fill_hover;
        p.kbd = dark ? Rgba(0xFFFFFF, 0.10f) : Rgba(0x060A12, 0.07f);
        return p;
    }
    if (dark) {
        p.tray = Mix(Rgba(0x0F1521), p.acc, 0.02f);
        p.edge = Alpha(p.acc, 0.32f);
        p.strong = Rgba(0xEEF0FF);
        p.text = Rgba(0xCFD5EA);
        p.sub = Rgba(0x8A93AD);
        p.faint = Rgba(0x6F7891);
        p.chip = Rgba(0xFFFFFF, 0.055f);
        p.chip_hot = Alpha(p.acc, 0.26f);
        p.ib_hot = Rgba(0xFFFFFF, 0.07f);
        p.kbd = Rgba(0xFFFFFF, 0.05f);
    } else {
        p.tray = Mix(Rgba(0xF6F7FB), p.acc, 0.035f);
        p.edge = Alpha(p.acc, 0.30f);
        p.strong = Rgba(0x1B1F2A);
        p.text = Rgba(0x2E3442);
        p.sub = Rgba(0x5B6478);
        p.faint = Rgba(0x7B8396);
        p.chip = Rgba(0x000000, 0.05f);
        p.chip_hot = Alpha(p.acc, 0.16f);
        p.ib_hot = Rgba(0x000000, 0.06f);
        p.kbd = Rgba(0x000000, 0.06f);
    }
    return p;
}

// Small vector icons from the prototype (16x16 viewBox).
enum class ShelfIcon { Tray, Up, Down, Zip, Rename, More, Copy, Move, Clip, Check, Close,
                       DockIn, Popout, List, Into };

void DrawShelfIcon(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ShelfIcon icon,
                   const D2D1_RECT_F& box, float px /* drawn edge in pixels */) {
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory.get()) return;
    const float k = px / 16.0f;
    const float ox = (box.left + box.right - px) * 0.5f;
    const float oy = (box.top + box.bottom - px) * 0.5f;
    auto P = [&](float x, float y) { return D2D1::Point2F(ox + x * k, oy + y * k); };
    ComPtr<ID2D1StrokeStyle> round;
    factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND), nullptr, 0, &round);
    auto line = [&](float x0, float y0, float x1, float y1, float w) {
        dc->DrawLine(P(x0, y0), P(x1, y1), br, w * k, round.get());
    };
    auto rrect = [&](float x, float y, float w, float h, float r, float sw) {
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + x * k, oy + y * k,
            ox + (x + w) * k, oy + (y + h) * k), r * k, r * k), br, sw * k, round.get());
    };
    auto poly = [&](std::initializer_list<D2D1_POINT_2F> pts, bool closed, float sw) {
        ComPtr<ID2D1PathGeometry> path;
        factory->CreatePathGeometry(&path);
        if (!path.get()) return;
        ComPtr<ID2D1GeometrySink> sink;
        path->Open(&sink);
        auto it = pts.begin();
        sink->BeginFigure(P(it->x, it->y), D2D1_FIGURE_BEGIN_HOLLOW);
        for (++it; it != pts.end(); ++it) sink->AddLine(P(it->x, it->y));
        sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        sink->Close();
        dc->DrawGeometry(path.get(), br, sw * k, round.get());
    };
    switch (icon) {
    case ShelfIcon::Tray:
        poly({{2.5f, 9.5f}, {5.5f, 9.5f}, {6.5f, 11.1f}, {9.5f, 11.1f}, {10.5f, 9.5f}, {13.5f, 9.5f}},
             false, 1.5f);
        poly({{2.5f, 9.5f}, {4.1f, 4.3f}, {5.2f, 3.5f}, {10.8f, 3.5f}, {11.9f, 4.3f}, {13.5f, 9.5f},
              {13.5f, 12.5f}, {12.5f, 13.5f}, {3.5f, 13.5f}, {2.5f, 12.5f}}, true, 1.5f);
        break;
    case ShelfIcon::Up:
        poly({{4.0f, 10.0f}, {8.0f, 6.0f}, {12.0f, 10.0f}}, false, 1.7f);
        break;
    case ShelfIcon::Down:
        poly({{4.0f, 6.0f}, {8.0f, 10.0f}, {12.0f, 6.0f}}, false, 1.7f);
        break;
    case ShelfIcon::Zip:
        rrect(3.0f, 1.8f, 10.0f, 12.4f, 1.8f, 1.4f);
        line(8.0f, 2.0f, 8.0f, 3.4f, 1.4f);
        line(8.0f, 4.4f, 8.0f, 5.8f, 1.4f);
        line(8.0f, 6.8f, 8.0f, 8.2f, 1.4f);
        rrect(6.5f, 9.2f, 3.0f, 2.7f, 0.8f, 1.4f);
        break;
    case ShelfIcon::Rename:
        rrect(1.8f, 4.5f, 8.5f, 7.0f, 1.6f, 1.4f);
        line(4.2f, 8.0f, 7.8f, 8.0f, 1.4f);
        line(12.8f, 2.2f, 12.8f, 13.8f, 1.4f);
        line(11.4f, 2.2f, 14.2f, 2.2f, 1.4f);
        line(11.4f, 13.8f, 14.2f, 13.8f, 1.4f);
        break;
    case ShelfIcon::More:
        for (float x : {3.5f, 8.0f, 12.5f})
            dc->FillEllipse(D2D1::Ellipse(P(x, 8.0f), 1.3f * k, 1.3f * k), br);
        break;
    case ShelfIcon::Copy:
        rrect(5.0f, 5.0f, 8.5f, 8.5f, 1.8f, 1.2f);
        poly({{3.0f, 10.5f}, {3.0f, 3.8f}, {3.4f, 2.9f}, {4.3f, 2.5f}, {11.0f, 2.5f}}, false, 1.2f);
        break;
    case ShelfIcon::Move:
        line(2.5f, 8.0f, 11.5f, 8.0f, 1.2f);
        poly({{8.5f, 4.8f}, {11.7f, 8.0f}, {8.5f, 11.2f}}, false, 1.2f);
        line(13.5f, 3.0f, 13.5f, 13.0f, 1.2f);
        break;
    case ShelfIcon::Check:  // M3 8.5l3 3 7-7
        poly({{3.0f, 8.5f}, {6.0f, 11.5f}, {13.0f, 4.5f}}, false, 2.6f);
        break;
    case ShelfIcon::Close:
        line(4.5f, 4.5f, 11.5f, 11.5f, 1.5f);
        line(11.5f, 4.5f, 4.5f, 11.5f, 1.5f);
        break;
    case ShelfIcon::Clip:
        rrect(3.5f, 3.0f, 9.0f, 11.0f, 1.6f, 1.5f);
        poly({{6.0f, 3.0f}, {6.0f, 2.0f}, {10.0f, 2.0f}, {10.0f, 3.0f}}, false, 1.5f);
        break;
    case ShelfIcon::DockIn:  // 收回侧栏
        rrect(2.5f, 2.5f, 11.0f, 11.0f, 1.5f, 1.4f);
        line(6.0f, 2.5f, 6.0f, 13.5f, 1.4f);
        poly({{11.0f, 6.6f}, {8.8f, 8.8f}, {11.0f, 11.0f}}, false, 1.4f);
        line(12.4f, 8.8f, 8.8f, 8.8f, 1.4f);
        break;
    case ShelfIcon::Popout:  // 撕下成浮动架
        poly({{9.0f, 2.5f}, {13.5f, 2.5f}, {13.5f, 7.0f}}, false, 1.4f);
        line(13.5f, 2.5f, 8.0f, 8.0f, 1.4f);
        poly({{12.0f, 9.5f}, {12.0f, 13.5f}, {3.0f, 13.5f}, {3.0f, 4.5f}, {7.0f, 4.5f}}, false, 1.4f);
        break;
    case ShelfIcon::List:  // 展开
        line(5.5f, 4.0f, 13.5f, 4.0f, 1.4f);
        line(5.5f, 8.0f, 13.5f, 8.0f, 1.4f);
        line(5.5f, 12.0f, 13.5f, 12.0f, 1.4f);
        for (float y : {4.0f, 8.0f, 12.0f})
            dc->FillEllipse(D2D1::Ellipse(P(2.8f, y), 0.9f * k, 0.9f * k), br);
        break;
    case ShelfIcon::Into:  // 放进当前文件夹
        line(8.0f, 2.5f, 8.0f, 9.5f, 1.4f);
        poly({{5.0f, 6.8f}, {8.0f, 9.8f}, {11.0f, 6.8f}}, false, 1.4f);
        poly({{2.5f, 10.0f}, {2.5f, 13.5f}, {13.5f, 13.5f}, {13.5f, 10.0f}}, false, 1.4f);
        break;
    }
}

// Text in a box: one line, end ellipsis, centered vertically.
void ShelfText(Compositor* compositor, IDWriteTextFormat* fmt,
               ID2D1SolidColorBrush* br, const std::wstring& text, const D2D1_RECT_F& rc,
               DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
               bool glass = false, float glass_veil = 0.0f, float scale = 1.0f) {
    const float w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (!compositor || !compositor->Dc()) return;
    IDWriteFactory2* factory = compositor->DwriteFactory();
    if (!factory || !fmt || text.empty() || w <= 1.0f || h <= 1.0f) return;
    auto foreground = br->GetColor();
    foreground.a *= br->GetOpacity();
    ComPtr<IDWriteTextLayout> layout;
    if (glass && foreground.a >= 0.35f) {
        const bool light_ink = GlassPerceivedLuma(foreground) > 0.55f;
        const auto prot = MakeGlassTextProtection(light_ink, glass_veil, true);
        if (prot.active) {
            D2D1_COLOR_F sh = prot.color;
            sh.a *= std::clamp(foreground.a, 0.0f, 1.0f);
            if (sh.a >= 0.015f &&
                SUCCEEDED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, w, h,
                                                    &layout)) && layout.get()) {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                layout->SetTextAlignment(align);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ellipsis;
                factory->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
                layout->SetTrimming(&trimming, ellipsis.get());
                ComPtr<ID2D1SolidColorBrush> sh_br;
                if (SUCCEEDED(compositor->Dc()->CreateSolidColorBrush(sh, &sh_br)) && sh_br.get()) {
                    compositor->Dc()->DrawTextLayout(
                        D2D1::Point2F(rc.left, rc.top + prot.offset_y_dip * scale),
                        layout.get(), sh_br.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }
    }
    if (compositor->DrawLumaText(text, fmt, rc, foreground,
            D2D1::ColorF(0, 0.0f), align)) {
        return;
    }
    if (!layout.get()) {
        if (FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), fmt, w, h,
                                             &layout)) || !layout.get())
            return;
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        layout->SetTextAlignment(align);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        factory->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
        layout->SetTrimming(&trimming, ellipsis.get());
    }
    compositor->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), layout.get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

} // namespace

IDWriteTextFormat* MainRenderer::ShelfFormat(int role) const {
    if (!compositor_ || role < 0 || role >= kShelfFormatCount) return nullptr;
    if (shelf_formats_scale_ != scale_) {
        for (auto& f : shelf_formats_) f.reset();
        shelf_formats_scale_ = scale_;
    }
    if (!shelf_formats_[role].get()) {
        struct Spec { float size; DWRITE_FONT_WEIGHT weight; };
        static constexpr Spec kSpecs[kShelfFormatCount] = {
            {13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD},  // 0 title / half label
            {12.0f, DWRITE_FONT_WEIGHT_NORMAL},     // 1 hint, chips
            {12.5f, DWRITE_FONT_WEIGHT_BOLD},       // 2 release label
            {14.0f, DWRITE_FONT_WEIGHT_BOLD},       // 3 meta count
            {11.5f, DWRITE_FONT_WEIGHT_NORMAL},     // 4 sub lines, 送到
            {10.5f, DWRITE_FONT_WEIGHT_BOLD},       // 5 badges
            {10.5f, DWRITE_FONT_WEIGHT_NORMAL},     // 6 kbd
            {11.5f, DWRITE_FONT_WEIGHT_BOLD},       // 7 clip button
            {11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD},  // 8 clip row
            {11.0f, DWRITE_FONT_WEIGHT_BOLD},       // 9 open view source header
            {13.0f, DWRITE_FONT_WEIGHT_NORMAL},     // 10 open view row name
        };
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Text, kSpecs[role].size * scale_, kSpecs[role].weight},
            &shelf_formats_[role]);
        if (shelf_formats_[role].get()) {
            shelf_formats_[role]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            shelf_formats_[role]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return shelf_formats_[role].get() ? shelf_formats_[role].get() : compositor_->SmallFormat();
}

float MainRenderer::ShelfMeasure(const std::wstring& text, bool compact_text) const {
    if (!compositor_) return 0.0f;
    return MeasureTextWidth(compositor_->DwriteFactory(), ShelfFormat(compact_text ? 1 : 0), text);
}

void MainRenderer::DrawTrayShelf(const WindowViewModel& vm, const D2D1_RECT_F& rc,
                                 const Theme& theme) {
    if (!compositor_ || !compositor_->Dc()) return;
    ID2D1DeviceContext* dc = compositor_->Dc();
    const TrayDeckView& d = vm.tray_deck;
    const float s = scale_;
    tray_panel_rc_ = rc;
    const float panel_h = rc.bottom - rc.top;

    // Sidebar v3: no panel card; each widget (strip, drop layer, compact
    // card) draws its own surface inside the 5 dip padding. A hiding empty
    // tray fades out over its last 42 dip; the springing height clips.
    const bool fading = d.hide_empty && panel_h < 42.0f * s;
    if (fading)
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
            D2D1::IdentityMatrix(), Clamp01(panel_h / (42.0f * s))), nullptr);
    dc->PushAxisAlignedClip(rc, D2D1_ANTIALIAS_MODE_ALIASED);

    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    const float swap_ms = Clamp01(d.swap) * 410.0f;
    if (d.prev_stage >= 0 && d.prev_stage != d.stage && swap_ms < 130.0f) {
        const float t = swap_ms / 130.0f;
        const float a = 1.0f - EaseOutCubic(t);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -4.0f * s * t) * old);
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr,
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), a), nullptr);
        DrawTrayShelfLayer(vm, d.prev_stage, rc, theme);
        dc->PopLayer();
        dc->SetTransform(old);
    }
    const float tin = d.prev_stage >= 0 ? Clamp01((swap_ms - 60.0f) / 280.0f) : 1.0f;
    if (tin > 0.0f) {
        const float e = EaseOutBack(tin);
        const float scale = 0.985f + 0.015f * e;
        const D2D1_POINT_2F origin = D2D1::Point2F((rc.left + rc.right) * 0.5f, rc.top);
        const bool layered = tin < 1.0f;
        if (layered) {
            dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, origin) *
                             D2D1::Matrix3x2F::Translation(0.0f, 10.0f * s * (1.0f - e)) * old);
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr,
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), EaseOutCubic(tin)), nullptr);
        }
        DrawTrayShelfLayer(vm, d.stage, rc, theme);
        if (layered) {
            dc->PopLayer();
            dc->SetTransform(old);
        }
    }
    dc->PopAxisAlignedClip();
    if (fading) dc->PopLayer();
}

void MainRenderer::DrawTrayShelfLayer(const WindowViewModel& vm, int stage, const D2D1_RECT_F& rc,
                                      const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* dw = compositor_->DwriteFactory();
    const TrayDeckView& d = vm.tray_deck;
    const bool dark = ThemeIsDark(theme);
    const bool glass = painter_.GlassMode();
    // LiquidGlassUI 控件（拖放盆）只要本帧的玻璃样式在就能画，不跟着侧栏的玻璃面板模式走。
    const bool lg_kit = glass_style_.Active();
    const bool strip_stage = stage == static_cast<int>(TrayStage::Strip);
    const ShelfPalette p = MakeShelfPalette(dark, theme, glass, strip_stage);
    const float s = scale_;
    const TrayShelfGeom g = TrayShelfGeometry(d, rc, s,
        [this](const std::wstring& t, bool compact_text) { return ShelfMeasure(t, compact_text); });

    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(p.text, &br);
    if (!br.get()) return;
    auto B = [&](const D2D1_COLOR_F& c) { br->SetColor(c); return br.get(); };
    auto fill = [&](const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), B(c));
    };
    auto hot = [&](TrayShelfHit h, int sub = -1) {
        return IsHovered(vm, HitTestResult::TrayShelf, static_cast<int>(h), sub);
    };
    auto inset = [](const D2D1_RECT_F& r, float k) {
        return D2D1::RectF(r.left + k, r.top + k, r.right - k, r.bottom - k);
    };
    auto center = [](const D2D1_RECT_F& r) {
        return D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
    };
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);

    // Sidebar v3 palette: every widget sits on the panel colour (glass over a
    // window material, like the sidebar), neutral hairlines, soft tints.
    D2D1_COLOR_F surface = p.tray;
    if (!glass && card_alpha_ < 0.999f) surface.a = std::clamp(card_alpha_ * 0.55f, 0.18f, 0.90f);
    const D2D1_COLOR_F line = (dark ? Rgba(0xFFFFFF, 0.14f) : Rgba(0x000000, 0.14f));
    const D2D1_COLOR_F line2 = (dark ? Rgba(0xFFFFFF, 0.08f) : Rgba(0x000000, 0.08f));
    const D2D1_COLOR_F acc_soft = Alpha(p.acc, dark ? 0.20f : 0.11f);
    const D2D1_COLOR_F mv_soft = Alpha(p.move, dark ? 0.20f : 0.12f);
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    ComPtr<ID2D1StrokeStyle> dash;
    if (factory.get()) {
        const float dashes[] = {3.0f, 2.5f};
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 10.0f,
            D2D1_DASH_STYLE_CUSTOM, 0.0f), dashes, 2, &dash);
    }

    // ------------------------------------------------- floated / dock strip
    if (stage == static_cast<int>(TrayStage::Floated) || stage == static_cast<int>(TrayStage::Dock)) {
        const bool docking = stage == static_cast<int>(TrayStage::Dock);
        const bool button_hot = hot(TrayShelfHit::Dock);
        const D2D1_RECT_F box = g.strip_box;
        const float r = ShelfCap(box);
        // LiquidGlassUI DropZone basin (as the hint strip); docking pours in the accent liquid.
        fill(box, r, docking && !lg_kit ? acc_soft : surface);
        if (lg_kit && DrawShelfBasin(&glass_style_, box, r, s, docking ? 0.15f : 0.0f, docking ? 1.0f : 0.0f, p.acc)) {
        } else if (docking) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(box, 0.5f * s), r, r), B(p.acc2), s);
        } else {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(box, 0.5f * s), r, r), B(line), s, dash.get());
        }
        dc->FillEllipse(D2D1::Ellipse(center(g.float_dot), 3.5f * s, 3.5f * s),
                        B(D2D1::ColorF(d.active_shelf_color)));
        const std::wstring name = d.active_shelf_name.empty() ? l10n::Get(StringId::TrayShelfTitle)
                                                              : d.active_shelf_name;
        ShelfText(compositor_, ShelfFormat(4), B(docking ? p.acc2 : p.sub),
                  Fill(l10n::Get(StringId::ShelfFloatedNameFormat), L"{name}", name), g.float_text);
        if (!docking && !(lg_kit && glass_style_.Widget(GlassWidget::Quiet, g.float_dock, {.hovered = button_hot})) &&
            button_hot)
            fill(g.float_dock, ShelfCap(g.float_dock), p.ib_hot);
        DrawShelfIcon(dc, B(docking || button_hot ? p.acc2 : p.faint), ShelfIcon::DockIn, g.float_dock, 13.0f * s);
        return;
    }

    // ------------------------------------------------------- hint strip
    if (strip_stage) {
        const D2D1_RECT_F box = g.strip_box;
        const float r = ShelfCap(box);
        fill(box, r, surface);
        // LiquidGlassUI DropZone 静止态：浅凹的玻璃盆 + 虚线（拖进来时换成拖放层的液体）。
        if (!(lg_kit && DrawShelfBasin(&glass_style_, box, r, s, 0.0f, 0.0f, p.acc))) {
            if (glass && !vm.tray_drop) DrawGlassCapsuleSpecularRim(dc, box, r, s, dark, true);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(box, 0.5f * s), r, r), B(line), s, dash.get());
        }
        DrawShelfIcon(dc, B(p.faint), ShelfIcon::Tray, g.strip_icon, 15.0f * s);
        ShelfText(compositor_, ShelfFormat(4), B(p.faint), l10n::Get(StringId::TrayStripDropHere),
                  g.strip_hint, DWRITE_TEXT_ALIGNMENT_LEADING, glass, painter_.GlassVeilAlpha(), s);
        if (g.strip_kbd.right > g.strip_kbd.left) {
            const float kr = ShelfCap(g.strip_kbd);
            if (!(lg_kit && glass_style_.Widget(GlassWidget::Key, g.strip_kbd, {}))) {   // lg::Kbd
                fill(g.strip_kbd, kr, p.kbd);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(g.strip_kbd, 0.5f * s), kr - 0.5f * s, kr - 0.5f * s),
                                         B(line2), s);
            }
            ShelfText(compositor_, ShelfFormat(6), B(p.sub), l10n::Get(StringId::TrayStripKbd), g.strip_kbd,
                      DWRITE_TEXT_ALIGNMENT_CENTER, glass, painter_.GlassVeilAlpha(), s);
        }
        if (d.clip_count > 0 && g.strip_clip.right > g.strip_clip.left)
            DrawShelfClip(vm, g.strip_clip, false, theme);
        return;
    }

    // ------------------------------------------------------- drop layer
    if (stage == static_cast<int>(TrayStage::Drop)) {
        const bool on_chip = d.drop_hover_target == 2 || d.drop_hover_target >= 10;
        const float mt = Clamp01(d.mode_t);
        const D2D1_COLOR_F tint = Mix(p.acc2, p.move2, mt);
        const D2D1_RECT_F box = g.drop_box;
        // 卡片 r16，内层两半 r12（同心：外 16 - 内缩 4）。
        const float r = 16.0f * s;
        // 玻璃：外框是一块板，两半各是一只 LiquidGlassUI DropZone 的盆（指着的那半涌上液体）。
        const bool basins = lg_kit;
        fill(box, r, basins ? surface : Mix(acc_soft, mv_soft, mt));
        if (!basins) {
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(box, 0.75f * s), r, r), B(Alpha(tint, 0.58f)),
                                     1.5f * s, dash.get());
            // Halves: left 复制暂存 (默认), right 移动暂存 (或按住 Shift).
            dc->DrawLine(D2D1::Point2F(g.half[1].left, g.half[1].top + 9.0f * s),
                         D2D1::Point2F(g.half[1].left, g.half[1].bottom - 7.0f * s), B(Alpha(tint, 0.40f)), s, dash.get());
        }
        for (int i = 0; i < 2; ++i) {
            const bool mv = i == 1;
            const float on = on_chip ? 0.0f : (mv ? mt : 1.0f - mt);
            const D2D1_RECT_F h = g.half[i];
            const D2D1_RECT_F hb = D2D1::RectF(h.left + 4.0f * s, h.top + 4.0f * s, h.right - 4.0f * s, h.bottom - 3.0f * s);
            if (!(basins && DrawShelfBasin(&glass_style_, hb, 12.0f * s, s, 0.15f * on, on, mv ? p.move : p.acc)) &&
                on > 0.01f)
                fill(hb, 12.0f * s, Alpha(mv ? p.move : p.acc, (dark ? 0.16f : 0.10f) * on));
            const D2D1_COLOR_F ink = Mix(Alpha(tint, 0.72f), tint, on);
            const float cx = (h.left + h.right) * 0.5f, cy = (h.top + h.bottom) * 0.5f;
            const float block = 15.0f * s + 3.0f * s + 16.0f * s + 1.0f * s + 13.0f * s;
            float y = cy - block * 0.5f;
            DrawShelfIcon(dc, B(ink), mv ? ShelfIcon::Move : ShelfIcon::Copy,
                          D2D1::RectF(cx - 8.0f * s, y, cx + 8.0f * s, y + 15.0f * s), 15.0f * s);
            y += 18.0f * s;
            ShelfText(compositor_, ShelfFormat(0), B(ink),
                      l10n::Get(mv ? StringId::TrayDropMoveTitle : StringId::TrayDropCopyTitle),
                      D2D1::RectF(h.left + 3.0f * s, y, h.right - 3.0f * s, y + 16.0f * s),
                      DWRITE_TEXT_ALIGNMENT_CENTER);
            y += 17.0f * s;
            ShelfText(compositor_, ShelfFormat(6), B(p.faint),
                      l10n::Get(mv ? StringId::TrayDropOrShift : StringId::TrayDropDefault),
                      D2D1::RectF(h.left + 3.0f * s, y, h.right - 3.0f * s, y + 13.0f * s),
                      DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        // Shelf chips: drop straight into another shelf, or a new one.
        if (!g.drop_chips.empty()) {
            const float y = g.drop_chip_row.top;
            if (!(lg_kit && glass_style_.Widget(GlassWidget::Divider,
                    D2D1::RectF(box.left + 12.0f * s, y - 1.0f * s, box.right - 12.0f * s, y + 1.0f * s), {})))
                dc->DrawLine(D2D1::Point2F(box.left + 1.5f * s, y), D2D1::Point2F(box.right - 1.5f * s, y),
                             B(Alpha(tint, 0.30f)), s, dash.get());
            for (size_t k = 0; k < g.drop_chips.size(); ++k) {
                const D2D1_RECT_F c = g.drop_chips[k];
                const int target = g.drop_chip_target[k];
                const bool chip_hot = d.drop_hover_target == target;
                const float cr = (c.bottom - c.top) * 0.5f;
                // lg::Button; the chip under the pointer is the accent-tinted list capsule.
                if (!(lg_kit && glass_style_.Widget(chip_hot ? GlassWidget::MenuItem : GlassWidget::Button, c,
                                                    {.hovered = chip_hot, .selected = chip_hot},
                                                    chip_hot ? p.acc : D2D1_COLOR_F{}))) {
                    fill(c, cr, chip_hot ? acc_soft : surface);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(c, 0.5f * s), cr, cr),
                                             B(chip_hot ? p.acc2 : line), s);
                }
                float tx = c.left + 7.0f * s;
                std::wstring label = l10n::Get(StringId::ShelfDropNewChip);
                if (target >= 10 && static_cast<size_t>(target - 10) < d.shelves.size()) {
                    const TrayShelfChipView& shelf = d.shelves[static_cast<size_t>(target - 10)];
                    const float dy = (c.top + c.bottom) * 0.5f;
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c.left + 8.0f * s, dy), 3.0f * s, 3.0f * s),
                                    B(D2D1::ColorF(shelf.color_rgb)));
                    tx = c.left + 15.0f * s;
                    label = shelf.name;
                }
                ShelfText(compositor_, ShelfFormat(6), B(chip_hot ? p.acc2 : p.text), label,
                          D2D1::RectF(tx, c.top, c.right - 6.0f * s, c.bottom));
            }
        }
        return;
    }

    if (stage == static_cast<int>(TrayStage::Open)) {
        // Only without a Floating Shelf (it hosts the expanded view otherwise).
        // LiquidGlassUI 弹出面 r24。
        if (!(lg_kit && glass_style_.Widget(GlassWidget::Menu, rc, {}, {}, 24.0f))) {   // lg::Popup
            fill(rc, 24.0f * s, surface);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(rc, 0.5f), 24.0f * s, 24.0f * s), B(p.edge), 1.0f);
        }
        DrawTrayOpen(vm, rc, theme);
        return;
    }

    // ------------------------------------------------------ compact card
    if (d.clip_count > 0 && g.clip_row.right > g.clip_row.left) DrawShelfClip(vm, g.clip_row, true, theme);
    const D2D1_RECT_F card = g.card;
    // 卡片圆角与里面的胶囊按钮同心：按钮半径 + 按钮到卡边的距离。
    const float cr = std::min(ShelfCap(card), ShelfCap(g.split) + std::max(0.0f, g.split.left - card.left));
    const bool card_hot = IsHovered(vm, HitTestResult::TrayShelf);
    // LiquidGlassUI: the card is the library's card on glass. Otherwise 0 1px 2px + 0 4px 14px -8px.
    if (!(lg_kit && glass_style_.Widget(GlassWidget::Card, card, {.hovered = card_hot}, {}, cr / s))) {
    for (int l = 0; l < 3; ++l) {
        const float k = static_cast<float>(l);
        fill(D2D1::RectF(card.left + (5.0f - 2.0f * k) * s, card.top + (3.0f + k) * s,
                         card.right - (5.0f - 2.0f * k) * s, card.bottom + (1.5f + 1.2f * k) * s),
             cr, Rgba(0x000000, (dark ? 0.12f : 0.035f) * (1.0f - 0.3f * k)));
    }
    fill(card, cr, surface);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(card, 0.5f), cr, cr), B(line2), 1.0f);
    if (glass && !vm.tray_drop)
        DrawGlassCapsuleSpecularRim(dc, card, cr, s, dark, true);
    else if (!glass && !dark)
        dc->DrawLine(D2D1::Point2F(card.left + cr, card.top + 1.0f), D2D1::Point2F(card.right - cr, card.top + 1.0f),
                     B(Rgba(0xFFFFFF, 0.6f)), 1.0f);
    }

    const int live = std::max(0, d.total_count - d.stale_count);
    // Row 1: stack of the newest three (24x30 sheets fanned from the bottom
    // centre, -12 / 0 / +11 degrees, a little wider on hover) + count badge.
    {
        const D2D1_RECT_F f = g.fan;
        const float b = Clamp01(d.bump);
        float bump = 0.0f;
        if (b > 0.0f && b < 1.0f) bump = b < 0.3f ? EaseOutCubic(b / 0.3f) : 1.0f - EaseOutCubic((b - 0.3f) / 0.7f);
        const float bs = 1.0f + 0.12f * bump;
        const D2D1_MATRIX_3X2_F fan_m = D2D1::Matrix3x2F::Scale(bs, bs, center(f)) *
            D2D1::Matrix3x2F::Translation(0.0f, -2.0f * s * bump) * old;
        const int n = static_cast<int>(d.fan.size());
        const float spread = EaseOutBack(d.fan_spread);
        const float dim = d.dragging_out ? 0.4f : 1.0f;
        for (int k = 0; k < n; ++k) {
            const TrayCardView& c = d.fan[static_cast<size_t>(k)];
            float rot = 0.0f, tx = 0.0f, ty = 0.0f;
            if (n == 3 && k == 0) { rot = -12.0f - 5.0f * spread; tx = -7.0f - 3.0f * spread; ty = 1.0f; }
            else if (n == 3 && k == 2) { rot = 11.0f + 5.0f * spread; tx = 7.0f + 3.0f * spread; ty = 1.0f; }
            else if (n == 3) { ty = -2.0f * spread; }
            else if (n == 2) { rot = k == 0 ? -7.0f : 7.0f; tx = k == 0 ? -4.0f : 4.0f; }
            const D2D1_RECT_F doc = D2D1::RectF(f.left + 10.0f * s, f.top + 3.0f * s,
                                                f.left + 34.0f * s, f.top + 33.0f * s);
            const D2D1_POINT_2F pivot = D2D1::Point2F((doc.left + doc.right) * 0.5f, doc.bottom);
            dc->SetTransform(D2D1::Matrix3x2F::Rotation(rot, pivot) *
                             D2D1::Matrix3x2F::Translation(tx * s, ty * s) * fan_m);
            const float rr = 4.0f * s;
            for (int l = 2; l >= 1; --l) {
                const float grow = static_cast<float>(l) * 1.0f * s;
                fill(D2D1::RectF(doc.left - grow, doc.top - grow + 2.0f * s, doc.right + grow,
                                 doc.bottom + grow + 2.0f * s), rr + grow,
                     Rgba(0x000000, (dark ? 0.18f : 0.08f) * dim * (l == 1 ? 1.0f : 0.6f)));
            }
            if (c.is_dir) {
                fill(doc, rr, Alpha(Rgba(0xE0A93B), dim));
                fill(D2D1::RectF(doc.left, doc.top, doc.right, doc.top + 13.0f * s), rr, Alpha(Rgba(0xEDBE5A), dim));
                continue;
            }
            const std::wstring chip = TypeChipLabel(c.name, false);
            bool drew = false;
            if (!c.missing && dim >= 1.0f) {
                fill(doc, rr, Rgba(0xF4F5F7));
                drew = thumbnail_cache_.Draw(dc, inset(doc, 0.5f * s), c.path, c.attrs, 64, 0, 0, 0, 1.0f) ==
                       PreviewDrawResult::Bitmap;
            }
            if (!drew) {
                // .th: the type colour, lighter at the top; a folded corner;
                // the top sheet names its type.
                const D2D1_COLOR_F type_c = Rgba(c.content_kind ? 0x4A6FD0 : TypeChipRgb(chip));
                fill(doc, rr, Alpha(type_c, dim));
                fill(D2D1::RectF(doc.left, doc.top, doc.right, doc.top + 14.0f * s), rr,
                     Alpha(Mix(type_c, Rgba(0xFFFFFF), 0.14f), dim));
                if (k < n - 1) {
                    for (int ln = 0; ln < 3; ++ln) {
                        const float ly = doc.top + (11.0f + 3.6f * static_cast<float>(ln)) * s;
                        fill(D2D1::RectF(doc.left + 5.0f * s, ly, doc.right - 7.0f * s, ly + 1.4f * s), 0.5f * s,
                             Rgba(0xFFFFFF, 0.55f * dim));
                    }
                } else if (!chip.empty() && chip.size() <= 4) {
                    ShelfText(compositor_, ShelfFormat(5), B(Rgba(0xFFFFFF, dim)), chip,
                              D2D1::RectF(doc.left - 3.0f * s, doc.bottom - 14.0f * s, doc.right + 3.0f * s,
                                          doc.bottom - 2.0f * s), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            }
            fill(D2D1::RectF(doc.right - 7.0f * s, doc.top, doc.right, doc.top + 7.0f * s), 2.0f * s,
                 Alpha(dark ? Rgba(0xFFFFFF, 0.55f) : Rgba(0xFFFFFF, 0.75f), dim));
        }
        dc->SetTransform(fan_m);
        // Count badge: min 17 x 17, the text colour, ringed by the card.
        const std::wstring count = std::to_wstring(live);
        const float tw = MeasureTextWidth(dw, ShelfFormat(5), count);
        const float bw = std::max(17.0f * s, tw + 8.0f * s);
        const D2D1_RECT_F badge = D2D1::RectF(f.right + 4.0f * s - bw, f.top - 2.0f * s, f.right + 4.0f * s,
                                              f.top + 15.0f * s);
        const float ring = 2.0f * s;
        D2D1_COLOR_F solid = p.tray;
        solid.a = 1.0f;
        if (!(lg_kit && glass_style_.Widget(GlassWidget::Count, badge, {}, p.strong, 0.0f, 0, count))) {   // lg::Badge
            fill(D2D1::RectF(badge.left - ring, badge.top - ring, badge.right + ring, badge.bottom + ring),
                 8.5f * s + ring, solid);
            fill(badge, 8.5f * s, p.strong);
            ShelfText(compositor_, ShelfFormat(5), B(solid), count, badge, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        dc->SetTransform(old);
    }
    // Row 1: meta. "N 项 [↦ M 移动] · 片段" / sources or "⚠ N 项已被移动或删除".
    {
        const D2D1_RECT_F m = g.meta;
        const float right = card_hot ? g.meta_right_hot : m.right;
        const float y1 = m.top + 1.0f * s;
        const std::wstring count = Fill(l10n::Get(StringId::TrayItemsFormat), L"{n}", std::to_wstring(live));
        const float cw = std::min(right - m.left, MeasureTextWidth(dw, ShelfFormat(0), count) + 1.0f);
        ShelfText(compositor_, ShelfFormat(0), B(p.strong), count, D2D1::RectF(m.left, y1, m.left + cw, y1 + 18.0f * s));
        float x = m.left + cw;
        if (d.staged_move_count > 0) {
            const std::wstring tag = Fill(l10n::Get(StringId::TrayMoveTagFormat), L"{n}",
                                          std::to_wstring(d.staged_move_count));
            const float w = 4.0f * s + 9.0f * s + 3.0f * s + MeasureTextWidth(dw, ShelfFormat(5), tag) + 6.0f * s;
            if (x + 6.0f * s + w <= right) {
                const D2D1_RECT_F t = D2D1::RectF(x + 6.0f * s, y1 + 1.0f * s, x + 6.0f * s + w, y1 + 17.0f * s);
                // The move tag wears the release button's turned accent tone.
                const D2D1_COLOR_F alt = ShelfAccentAlt(p.acc);
                const D2D1_COLOR_F tag_ink = ShelfClampLightness(alt, dark ? 0.78f : 0.0f,
                                                                                 dark ? 1.0f : 0.55f);
                fill(t, 8.0f * s, Alpha(alt, dark ? 0.22f : 0.12f));
                DrawShelfIcon(dc, B(tag_ink), ShelfIcon::Move,
                              D2D1::RectF(t.left + 4.0f * s, t.top, t.left + 13.0f * s, t.bottom), 9.0f * s);
                ShelfText(compositor_, ShelfFormat(5), B(tag_ink), tag,
                          D2D1::RectF(t.left + 16.0f * s, t.top, t.right, t.bottom));
                x = t.right;
            }
        }
        if (d.snippet_count > 0 && x < right) {
            ShelfText(compositor_, ShelfFormat(4), B(p.sub),
                      L" \u00B7 " + l10n::Get(StringId::ShelfFilterSnippets),
                      D2D1::RectF(x + 1.0f * s, y1, right, y1 + 18.0f * s));
        }
        const D2D1_RECT_F l2 = D2D1::RectF(m.left, y1 + 19.0f * s, right, y1 + 35.0f * s);
        if (d.stale_count > 0)
            ShelfText(compositor_, ShelfFormat(4), B(p.warn),
                      Fill(l10n::Get(StringId::TrayStaleFormat), L"{n}", std::to_wstring(d.stale_count)), l2);
        else
            ShelfText(compositor_, ShelfFormat(4), B(p.faint), d.sources_text, l2);
    }
    // Row 1: actions. Expand / tear off show while the card is hovered; ✕ always.
    auto xb = [&](const D2D1_RECT_F& r, ShelfIcon icon, bool is_hot, float px, bool danger) {
        if (!(lg_kit && glass_style_.Widget(GlassWidget::Quiet, r, {.hovered = is_hot})) && is_hot)
            fill(r, ShelfCap(r), p.ib_hot);
        DrawShelfIcon(dc, B(is_hot ? (danger ? Rgba(0xD9534F) : p.strong) : p.faint), icon, r, px);
    };
    if (card_hot) {
        xb(g.expand, ShelfIcon::List, hot(TrayShelfHit::Expand), 12.0f * s, false);
        xb(g.popout, ShelfIcon::Popout, hot(TrayShelfHit::Popout), 13.0f * s, false);
    }
    xb(g.clear, ShelfIcon::Close, hot(TrayShelfHit::Clear), 12.0f * s, true);

    // Row 2: release split button. A soft two-tone accent wash (the Floating
    // Shelf's tones at low opacity: accent -> turned accent, leaning on the
    // turned tone while moving) names its target: 复制到「X」 / 移动到「X」;
    // ▾ is its right segment. Text keeps an accent ink tuned for contrast.
    {
        const D2D1_RECT_F sp = g.split;
        const float r = ShelfCap(sp);
        const bool usable = !d.target.empty();
        const ShelfReleaseTones tones = ShelfReleaseToneFor(p.acc, 0, 0, d.mode_t);
        const D2D1_COLOR_F base = tones.a;
        const D2D1_COLOR_F ink = Alpha(ShelfClampLightness(p.acc, dark ? 0.80f : 0.0f,
                                                                         dark ? 1.0f : 0.52f),
                                       usable ? 1.0f : 0.6f);
        const D2D1_COLOR_F glyph = Alpha(ShelfClampLightness(tones.b, dark ? 0.78f : 0.0f,
                                                                        dark ? 1.0f : 0.55f), ink.a);
        const float wash = usable ? 1.0f : 0.55f;
        const bool split_glass = lg_kit && glass_style_.Widget(GlassWidget::Split, sp, {.enabled = usable}, {},
            hot(TrayShelfHit::ReleaseMenu) ? 1.0f : usable && hot(TrayShelfHit::Release) ? 0.0f : -1.0f);
        if (!split_glass) {
        ComPtr<ID2D1GradientStopCollection> stops;
        ComPtr<ID2D1LinearGradientBrush> grad;
        const D2D1_GRADIENT_STOP gs[2] = {{0.0f, Alpha(tones.a, ((dark ? 0.30f : 0.17f)) * wash)},
                                          {1.0f, Alpha(tones.b, ((dark ? 0.14f : 0.08f)) * wash)}};
        if (SUCCEEDED(dc->CreateGradientStopCollection(gs, 2, &stops)) && stops.get() &&
            SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(sp.left, sp.top), D2D1::Point2F(sp.right, sp.bottom)), stops.get(), &grad)) &&
            grad.get())
            dc->FillRoundedRectangle(D2D1::RoundedRect(sp, r, r), grad.get());
        else
            fill(sp, r, Alpha(base, 0.11f * wash));
        // hairline that keeps the wash defined on glass
            dc->DrawRoundedRectangle(D2D1::RoundedRect(inset(sp, 0.5f * s), r - 0.5f * s, r - 0.5f * s),
                                     B(Alpha(base, (dark ? 0.22f : 0.12f) * wash)), 1.0f * s);
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (factory.get()) factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(sp, r, r), &clip);
        if (clip.get()) dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.get()), nullptr);
        if (usable && hot(TrayShelfHit::Release)) fill(g.go, 0.0f, Alpha(base, 0.10f));
        if (hot(TrayShelfHit::ReleaseMenu)) fill(g.dd, 0.0f, Alpha(tones.b, 0.10f));
        if (clip.get()) dc->PopLayer();
        dc->DrawLine(D2D1::Point2F(g.dd.left, g.dd.top + 9.0f * s), D2D1::Point2F(g.dd.left, g.dd.bottom - 9.0f * s),
                     B(Alpha(ink, 0.22f)), 1.0f);
        DrawShelfIcon(dc, B(ink), ShelfIcon::Down, g.dd, 11.0f * s);
        }
        const D2D1_RECT_F icon = D2D1::RectF(g.go.left + 10.0f * s, sp.top, g.go.left + 23.0f * s, sp.bottom);
        if (d.zipping) {
            const D2D1_POINT_2F c = center(icon);
            dc->DrawEllipse(D2D1::Ellipse(c, 5.5f * s, 5.5f * s), B(Alpha(ink, 0.25f)), 1.6f * s);
            const float prog = Clamp01(d.zip_progress);
            if (prog > 0.005f) {
                const float a = -1.5707963f + 6.2831853f * std::min(prog, 0.999f);
                ComPtr<ID2D1PathGeometry> arc;
                if (factory.get()) factory->CreatePathGeometry(&arc);
                ComPtr<ID2D1GeometrySink> sink;
                if (arc.get() && SUCCEEDED(arc->Open(&sink)) && sink.get()) {
                    sink->BeginFigure(D2D1::Point2F(c.x, c.y - 5.5f * s), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(c.x + 5.5f * s * std::cos(a), c.y + 5.5f * s * std::sin(a)),
                        D2D1::SizeF(5.5f * s, 5.5f * s), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                        prog > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    dc->DrawGeometry(arc.get(), B(ink), 1.6f * s);
                }
            }
        } else {
            DrawShelfIcon(dc, B(glyph), d.move_mode ? ShelfIcon::Move : ShelfIcon::Into, icon, 13.0f * s);
        }
        // "N 同名" pill at the end of the main segment.
        float label_right = g.go.right - 6.0f * s;
        if (d.conflicts > 0 && usable) {
            const std::wstring c = Fill(l10n::Get(StringId::TrayConflictsFormat), L"{n}", std::to_wstring(d.conflicts));
            const float cw = MeasureTextWidth(dw, ShelfFormat(5), c) + 12.0f * s;
            const D2D1_RECT_F cb = D2D1::RectF(g.dd.left - 5.0f * s - cw, sp.top + 7.0f * s, g.dd.left - 5.0f * s,
                                               sp.bottom - 7.0f * s);
            if (!(lg_kit && glass_style_.Widget(GlassWidget::Count, cb, {}, p.warn, 0.0f, 0, c))) {
                fill(cb, ShelfCap(cb), p.warn);
                ShelfText(compositor_, ShelfFormat(5), B(Rgba(0x2A1800)), c, cb, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            label_right = cb.left - 4.0f * s;
        }
        // Label: the verb in the regular weight, the folder name bold.
        const std::wstring label = usable
            ? Fill(l10n::Get(d.move_mode ? StringId::TrayMoveToFormat : StringId::TrayCopyToFormat), L"{name}", d.target)
            : l10n::Get(StringId::TrayNoTarget);
        const float lt = Clamp01(d.label_t);
        const float rise = 5.0f * s * (1.0f - EaseOutBack(lt));
        const D2D1_RECT_F lr = D2D1::RectF(icon.right + 7.0f * s, sp.top + rise, label_right, sp.bottom + rise);
        ComPtr<IDWriteTextLayout> layout;
        if (dw && lr.right - lr.left > 4.0f &&
            SUCCEEDED(dw->CreateTextLayout(label.c_str(), static_cast<UINT32>(label.size()), ShelfFormat(1),
                                           lr.right - lr.left, lr.bottom - lr.top, &layout)) && layout.get()) {
            layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (const size_t at = usable ? label.find(d.target) : std::wstring::npos; at != std::wstring::npos)
                layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                      {static_cast<UINT32>(at), static_cast<UINT32>(d.target.size())});
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            dw->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
            layout->SetTrimming(&trimming, ellipsis.get());
            compositor_->DrawTextLayout(D2D1::Point2F(lr.left, lr.top), layout.get(),
                                        B(Alpha(ink, EaseOutCubic(lt))), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
}

void MainRenderer::DrawShelfClip(const WindowViewModel& vm, const D2D1_RECT_F& rc, bool row,
                                 const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* dw = compositor_->DwriteFactory();
    const TrayDeckView& d = vm.tray_deck;
    const bool dark = ThemeIsDark(theme);
    const ShelfPalette p = MakeShelfPalette(dark, theme, painter_.GlassMode());
    const float s = scale_;
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(p.acc, &br);
    if (!br.get()) return;
    auto B = [&](const D2D1_COLOR_F& c) { br->SetColor(c); return br.get(); };
    const bool hot = IsHovered(vm, HitTestResult::TrayShelf, static_cast<int>(TrayShelfHit::Clip));
    const float cy = (rc.top + rc.bottom) * 0.5f;
    const float t = Clamp01(d.clip_t);
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    const bool layered = t < 1.0f;
    if (layered) {
        // popin: the row grows from its left edge, the button from its centre.
        const float k = PopInScale(t);
        const D2D1_POINT_2F origin = row ? D2D1::Point2F(rc.left, cy)
                                         : D2D1::Point2F((rc.left + rc.right) * 0.5f, cy);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k, origin) * old);
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                            D2D1::IdentityMatrix(), EaseOutCubic(t / 0.6f)), nullptr);
    }
    const float radius = ShelfCap(rc);
    const float a = row ? (hot ? 0.30f : 0.16f) : (hot ? 0.38f : 0.24f);
    if (!(glass_style_.Active() && glass_style_.Widget(GlassWidget::Button, rc, {.hovered = hot})))   // lg::Button
        dc->FillRoundedRectangle(D2D1::RoundedRect(rc, radius, radius), B(Alpha(p.acc, a)));
    const D2D1_COLOR_F ink = dark ? Rgba(0xC6CEFF) : Mix(p.acc, Rgba(0x000000), 0.2f);
    const D2D1_RECT_F ib = D2D1::RectF(rc.left + 10.0f * s, cy - 6.5f * s, rc.left + 23.0f * s, cy + 6.5f * s);
    DrawShelfIcon(dc, B(ink), ShelfIcon::Clip, ib, 13.0f * s);
    const std::wstring n = std::to_wstring(d.clip_count);
    if (!row) {
        ShelfText(compositor_, ShelfFormat(7), B(ink), Fill(l10n::Get(StringId::TrayClipStrip), L"{n}", n),
                  D2D1::RectF(ib.right + 5.0f * s, rc.top, rc.right - 8.0f * s, rc.bottom));
    } else {
        const std::wstring take = l10n::Get(StringId::TrayClipTake);
        const float take_w = MeasureTextWidth(dw, ShelfFormat(8), take) + 1.0f * s;
        const D2D1_RECT_F tr = D2D1::RectF(std::max(ib.right, rc.right - 10.0f * s - take_w), rc.top,
                                           rc.right - 10.0f * s, rc.bottom);
        ShelfText(compositor_, ShelfFormat(8), B(ink), Fill(l10n::Get(StringId::TrayClipRow), L"{n}", n),
                  D2D1::RectF(ib.right + 7.0f * s, rc.top, tr.left - 6.0f * s, rc.bottom));
        ShelfText(compositor_, ShelfFormat(8), B(dark ? Rgba(0xFFFFFF) : p.strong), take, tr,
                  DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    if (layered) {
        dc->PopLayer();
        dc->SetTransform(old);
    }
}

void MainRenderer::DrawTrayOpen(const WindowViewModel& vm, const D2D1_RECT_F& rc, const Theme& theme) {
    ID2D1DeviceContext* dc = compositor_->Dc();
    IDWriteFactory2* dw = compositor_->DwriteFactory();
    const TrayDeckView& d = vm.tray_deck;
    const bool dark = ThemeIsDark(theme);
    const ShelfPalette p = MakeShelfPalette(dark, theme, painter_.GlassMode());
    const float s = scale_;
    const TrayOpenGeom g = TrayOpenGeometry(d, rc, s,
        [this](const std::wstring& t, bool compact_text) { return ShelfMeasure(t, compact_text); });
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(p.text, &br);
    if (!br.get()) return;
    auto B = [&](const D2D1_COLOR_F& c) { br->SetColor(c); return br.get(); };
    auto fill = [&](const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), B(c));
    };
    auto hot = [&](TrayShelfHit h, int sub = -1) {
        return IsHovered(vm, HitTestResult::TrayShelf, static_cast<int>(h), sub);
    };
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);

    // .oh: 暂存区  N 项 · size              ⌄
    ShelfText(compositor_, ShelfFormat(3), B(p.strong), l10n::Get(StringId::TrayShelfTitle), g.title);
    std::wstring count = Fill(l10n::Get(StringId::TrayItemsFormat), L"{n}", std::to_wstring(d.total_count));
    if (d.total_size > 0) count += L" \u00B7 " + format::ByteSize(d.total_size, true);
    ShelfText(compositor_, ShelfFormat(1), B(p.sub), count, g.count);
    const bool lg_kit = glass_style_.Active();
    if (!(lg_kit && glass_style_.Widget(GlassWidget::Quiet, g.collapse, {.hovered = hot(TrayShelfHit::Collapse)})) &&
        hot(TrayShelfHit::Collapse))
        fill(g.collapse, ShelfCap(g.collapse), p.ib_hot);
    DrawShelfIcon(dc, B(hot(TrayShelfHit::Collapse) ? p.strong : p.sub), ShelfIcon::Down, g.collapse, 14.0f * s);

    // .flt chips.
    const StringId names[4] = {StringId::TrayFilterAll, StringId::TrayFilterImages, StringId::TrayFilterDocs,
                               StringId::TrayFilterOther};
    // The filter row is the library's lg::Segmented on the chips' own cells.
    int filter_on = -1;
    for (size_t i = 0; i < g.filters.size(); ++i)
        if (g.filter_id[i] == d.filter) filter_on = static_cast<int>(i);
    const bool filter_glass = lg_kit && !g.filters.empty() &&
        NativeSegments(glass_style_, g.filters.data(), static_cast<int>(g.filters.size()), filter_on, [&](int i) {
            const int f = g.filter_id[static_cast<size_t>(i)];
            return SegmentItem{l10n::Get(names[f]) + L" " + std::to_wstring(d.filter_counts[f])};
        });
    for (size_t i = 0; i < g.filters.size() && !filter_glass; ++i) {
        const int f = g.filter_id[i];
        const bool on = d.filter == f;
        const bool h = hot(TrayShelfHit::Filter, f);
        fill(g.filters[i], ShelfCap(g.filters[i]), on ? Alpha(p.acc, dark ? 0.26f : 0.18f) : (h ? p.ib_hot : p.chip));
        const std::wstring label = l10n::Get(names[f]) + L" " + std::to_wstring(d.filter_counts[f]);
        ShelfText(compositor_, ShelfFormat(on ? 7 : 4), B(on ? (dark ? Rgba(0xE2E6FF) : p.acc) : p.sub), label,
                  g.filters[i], DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // .ol: grouped rows, clipped to the list.
    dc->PushAxisAlignedClip(g.list, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (size_t i = 0; i < g.rows.size(); ++i) {
        const TrayOpenRow& row = d.open_rows[i];
        const D2D1_RECT_F& rr = g.rows[i];
        const D2D1_RECT_F& hr = g.heads[i];
        const float top = row.group_start ? hr.top : rr.top;
        if (rr.bottom < g.list.top || top > g.list.bottom) continue;
        // .oi.in: fade + rise 10; .oi.out: slide left 30 + fade.
        const float in = EaseOutBack(row.in_t);
        const float out = row.out_t > 0.0f ? EaseOutCubic(row.out_t) : 0.0f;
        const float alpha = Clamp01(EaseOutCubic(row.in_t)) * (1.0f - out);
        if (alpha <= 0.01f) continue;
        const bool layered = alpha < 0.999f;
        dc->SetTransform(D2D1::Matrix3x2F::Translation(-30.0f * s * out, 10.0f * s * (1.0f - in)) * old);
        if (layered)
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::IdentityMatrix(), alpha), nullptr);
        if (row.group_start) {
            // .og: folder 12x9, name (11 bold), 打开 › on the right.
            const float cy = hr.top + 8.0f * s + 7.5f * s;
            const D2D1_RECT_F fo = D2D1::RectF(hr.left + 6.0f * s, cy - 4.5f * s, hr.left + 18.0f * s, cy + 4.5f * s);
            fill(fo, 2.0f * s, p.folder);
            fill(D2D1::RectF(fo.left, fo.top - 1.5f * s, fo.left + 5.0f * s, fo.top + 2.0f * s), 1.0f * s, p.folder);
            const D2D1_RECT_F& orc = g.head_open[i];
            ShelfText(compositor_, ShelfFormat(9), B(p.faint), row.group,
                      D2D1::RectF(fo.right + 7.0f * s, hr.top + 8.0f * s, orc.left - 6.0f * s, hr.bottom - 4.0f * s));
            const bool oh = hot(TrayShelfHit::GroupOpen, static_cast<int>(i));
            ShelfText(compositor_, ShelfFormat(6), B(oh ? p.acc2 : p.faint), l10n::Get(StringId::TrayGroupOpen),
                      D2D1::RectF(orc.left, hr.top + 8.0f * s, orc.right, hr.bottom - 4.0f * s),
                      DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        if (rr.bottom - rr.top > 1.0f) {
            const bool h = hot(TrayShelfHit::Row, static_cast<int>(i));
            // LiquidGlassUI 列表行：胶囊 r12。
            const float row_r = std::min(ShelfCap(rr), 12.0f * s);
            // lg::List rows: a hover wash; checked rows are the accent-tinted capsule.
            if (lg_kit && glass_style_.Widget(GlassWidget::MenuItem, rr, {.hovered = h, .selected = row.checked},
                                              row.checked ? p.acc : D2D1_COLOR_F{})) {
            } else if (row.checked) {
                fill(rr, row_r, Alpha(p.acc, dark ? 0.24f : 0.14f));
            } else if (h) {
                fill(rr, row_r, p.ib_hot);
            }
            const float cy = (rr.top + rr.bottom) * 0.5f;
            // .ck 16, r5: inset ring, or filled with a check (scale 1.08).
            const float ck = (row.checked ? 8.64f : 8.0f) * s;
            const D2D1_RECT_F box = D2D1::RectF(rr.left + 16.0f * s - ck, cy - ck, rr.left + 16.0f * s + ck, cy + ck);
            const D2D1_RECT_F check = D2D1::RectF(rr.left + 8.0f * s, cy - 8.0f * s, rr.left + 24.0f * s, cy + 8.0f * s);
            if (lg_kit && glass_style_.Widget(GlassWidget::Check, check, {.hovered = h, .checked = row.checked}, p.acc)) {
                // lg::Checkbox
            } else if (row.checked) {
                fill(box, 5.0f * s, p.acc2);
                DrawShelfIcon(dc, B(Rgba(0xFFFFFF)), ShelfIcon::Check, box, 10.0f * s);
            } else {
                const D2D1_RECT_F in_box = D2D1::RectF(box.left + 0.75f * s, box.top + 0.75f * s,
                                                       box.right - 0.75f * s, box.bottom - 0.75f * s);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(in_box, 4.25f * s, 4.25f * s),
                                         B(dark ? Rgba(0xFFFFFF, 0.2f) : Rgba(0x000000, 0.25f)), 1.5f * s);
            }
            // Icon 16, gap 9.
            const float ix = rr.left + 8.0f * s + 16.0f * s + 9.0f * s;
            const float icon = std::round(16.0f * s);
            if (row.is_dir) {
                DrawFolderIcon(ix, cy - icon * 0.5f, icon, theme, row.exists ? 1.0f : 0.45f);
            } else if (ID2D1Bitmap* bitmap = icon_cache_.BitmapFor(row.exists ? row.path : L"", row.name, false,
                                                                   row.attrs, icon)) {
                const D2D1_RECT_F dest = D2D1::RectF(ix, cy - icon * 0.5f, ix + icon, cy + icon * 0.5f);
                dc->DrawBitmap(bitmap, &dest, row.exists ? 1.0f : 0.45f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                               nullptr, nullptr);
            }
            const float sw = row.size.empty() ? 0.0f : MeasureTextWidth(dw, ShelfFormat(4), row.size) + 2.0f * s;
            const D2D1_RECT_F sr = D2D1::RectF(rr.right - 8.0f * s - sw, rr.top, rr.right - 8.0f * s, rr.bottom);
            ShelfText(compositor_, ShelfFormat(10), B(row.exists ? (dark ? Rgba(0xDFE3F0) : p.text) : p.faint), row.name,
                      D2D1::RectF(ix + icon + 9.0f * s, rr.top, sr.left - 9.0f * s, rr.bottom));
            if (sw > 0.0f) ShelfText(compositor_, ShelfFormat(4), B(p.faint), row.size, sr, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        if (layered) dc->PopLayer();
        dc->SetTransform(old);
    }
    dc->PopAxisAlignedClip();

    // .of: top rule, selection line, split button.
    if (!(lg_kit && glass_style_.Widget(GlassWidget::Divider, D2D1::RectF(g.footer.left + 12.0f * s, g.footer.top - 0.5f * s,
                                                                        g.footer.right - 12.0f * s, g.footer.top + 1.5f * s), {})))
        dc->DrawLine(D2D1::Point2F(g.footer.left, g.footer.top + 0.5f), D2D1::Point2F(g.footer.right, g.footer.top + 0.5f),
                     B(dark ? Rgba(0xFFFFFF, 0.06f) : Rgba(0x000000, 0.07f)), 1.0f);
    if (d.checked > 0) {
        std::wstring prefix = Fill(l10n::Get(StringId::TraySelectedFormat), L"{n}", std::to_wstring(d.checked));
        prefix += L" \u00B7 ";
        ShelfText(compositor_, ShelfFormat(4), B(p.sub), prefix,
                  D2D1::RectF(g.selinfo.left, g.selinfo.top, g.none_link.left + 1.0f * s, g.selinfo.bottom));
        ShelfText(compositor_, ShelfFormat(7), B(hot(TrayShelfHit::SelNone) ? p.strong : (dark ? Rgba(0xAAB5F5) : p.acc)),
                  l10n::Get(StringId::Cancel), D2D1::RectF(g.none_link.left, g.selinfo.top, g.none_link.right + 4.0f * s,
                  g.selinfo.bottom));
    } else {
        ShelfText(compositor_, ShelfFormat(4), B(p.sub),
                  Fill(l10n::Get(StringId::TrayNoneCheckedFormat), L"{n}", std::to_wstring(d.live_total)), g.selinfo);
    }
    if (d.checked == 2) {
        if (!(lg_kit && glass_style_.Widget(GlassWidget::Button, g.cmp,
                {.hovered = hot(TrayShelfHit::Compare), .selected = d.cmp_shown})))
            fill(g.cmp, ShelfCap(g.cmp), Alpha(p.acc, (hot(TrayShelfHit::Compare) || d.cmp_shown) ? 0.5f : 0.3f));
        ShelfText(compositor_, ShelfFormat(4), B(dark ? Rgba(0xFFFFFF) : p.strong), l10n::Get(StringId::TrayCompareThese),
                  g.cmp, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    {
        const D2D1_RECT_F sp = g.split;
        const float r = ShelfCap(sp);
        const bool usable = !d.target.empty() && d.target_count > 0;
        // Same accent family as the Floating Shelf's release button.
        const ShelfReleaseTones tones = ShelfReleaseToneFor(p.acc, 0, 0, d.mode_t);
        const float cap = dark ? 0.60f : 0.56f;
        const D2D1_COLOR_F ta = ShelfClampLightness(tones.a, 0.0f, cap);
        const D2D1_COLOR_F tb = ShelfClampLightness(tones.b, 0.0f, cap);
        const D2D1_COLOR_F base = Mix(ta, tb, 0.5f);
        // The library's split button in its accent glass (the release is this view's one action).
        const bool split_glass = lg_kit && glass_style_.Widget(GlassWidget::Split, sp, {.enabled = usable}, p.acc,
            hot(TrayShelfHit::ReleaseMenu) ? 1.0f : usable && hot(TrayShelfHit::Release) ? 0.0f : -1.0f, 0, L"accent");
        if (!split_glass) {
        for (int l = 0; l < 3; ++l) {
            const float off = (3.0f + 1.5f * static_cast<float>(l)) * s;
            const float inset = (4.0f - 1.0f * static_cast<float>(l)) * s;
            fill(D2D1::RectF(sp.left + inset, sp.top + off, sp.right - inset, sp.bottom + off), r,
                 Alpha(base, (usable ? 0.14f : 0.05f) * (1.0f - 0.3f * static_cast<float>(l))));
        }
        {
            const float dim = usable ? 1.0f : 0.5f;
            const D2D1_GRADIENT_STOP gs[2] = {
                {0.0f, Alpha(ta, ((dark ? 0.84f : 0.90f)) * dim)},
                {1.0f, Alpha(tb, ((dark ? 0.66f : 0.72f)) * dim)}};
            ComPtr<ID2D1GradientStopCollection> stops;
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(dc->CreateGradientStopCollection(gs, 2, &stops)) && stops.get() &&
                SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(sp.left, sp.top), D2D1::Point2F(sp.right, sp.top)), stops.get(), &grad)) &&
                grad.get())
                dc->FillRoundedRectangle(D2D1::RoundedRect(sp, r, r), grad.get());
            else
                fill(sp, r, usable ? base : Alpha(base, 0.45f));
        }
        dc->PushAxisAlignedClip(sp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (usable && hot(TrayShelfHit::Release))
            fill(D2D1::RectF(g.go.left, g.go.top, g.go.right + r, g.go.bottom), r, Rgba(0xFFFFFF, 0.12f));
        if (hot(TrayShelfHit::ReleaseMenu))
            fill(D2D1::RectF(g.dd.left - r, g.dd.top, g.dd.right, g.dd.bottom), r, Rgba(0xFFFFFF, 0.12f));
        dc->PopAxisAlignedClip();
        dc->DrawLine(D2D1::Point2F(g.dd.left, g.dd.top), D2D1::Point2F(g.dd.left, g.dd.bottom),
                     B(Rgba(0xFFFFFF, 0.22f)), 1.0f);
        DrawShelfIcon(dc, B(p.on_acc), ShelfIcon::Down, g.dd, 14.0f * s);
        }
        const D2D1_COLOR_F label_ink = split_glass ? (usable ? Rgba(0xFFFFFF) : p.sub) : p.on_acc;   // lg::SplitButton's accent ink
        std::wstring label = !d.target.empty()
            ? Fill(Fill(l10n::Get(d.move_mode ? StringId::TrayMoveNToFormat : StringId::TrayCopyNToFormat), L"{n}",
                        std::to_wstring(d.target_count)), L"{name}", d.target)
            : l10n::Get(StringId::TrayNoTarget);
        const float lt = Clamp01(d.label_t);
        const float e = EaseOutBack(lt);
        const D2D1_RECT_F lr = D2D1::RectF(g.go.left + 8.0f * s, g.go.top + 6.0f * s * (1.0f - e),
                                           g.go.right - 8.0f * s, g.go.bottom + 6.0f * s * (1.0f - e));
        ShelfText(compositor_, ShelfFormat(2), B(Alpha(label_ink, (usable ? 1.0f : 0.75f) * EaseOutCubic(lt))), label, lr,
                  DWRITE_TEXT_ALIGNMENT_CENTER);
        if (d.conflicts > 0 && usable) {
            const std::wstring c = Fill(l10n::Get(StringId::TrayConflictsFormat), L"{n}", std::to_wstring(d.conflicts));
            const float cw = MeasureTextWidth(dw, ShelfFormat(5), c) + 12.0f * s;
            const D2D1_RECT_F cb = D2D1::RectF(sp.right + 5.0f * s - cw, sp.top - 8.0f * s, sp.right + 5.0f * s,
                                               sp.top + 8.0f * s);
            const float ring = 2.5f * s;
            if (!(lg_kit && glass_style_.Widget(GlassWidget::Count, cb, {}, p.warn, 0.0f, 0, c))) {
                fill(D2D1::RectF(cb.left - ring, cb.top - ring, cb.right + ring, cb.bottom + ring), 8.0f * s + ring, p.tray);
                fill(cb, 8.0f * s, p.warn);
                ShelfText(compositor_, ShelfFormat(5), B(Rgba(0x2A1800)), c, cb, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }
}

void MainRenderer::DrawTrayCompareCard(const WindowViewModel& vm, const Theme& theme) {
    const TrayDeckView& d = vm.tray_deck;
    if (!d.cmp_shown || !compositor_ || !compositor_->Dc() || tray_panel_rc_.bottom <= tray_panel_rc_.top) return;
    ID2D1DeviceContext* dc = compositor_->Dc();
    bool dark = ThemeIsDark(theme);
    const float s = scale_;
    D2D1_SIZE_F target = dc->GetSize();
    const TrayCardGeom g = TrayCompareCardGeometry(tray_panel_rc_, s, target.width);
    ComPtr<ID2D1SolidColorBrush> br;
    dc->CreateSolidColorBrush(theme.text, &br);
    if (!br.get()) return;
    auto B = [&](const D2D1_COLOR_F& c) { br->SetColor(c); return br.get(); };
    auto fill = [&](const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& c) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), B(c));
    };
    auto hot = [&](TrayShelfHit h) { return IsHovered(vm, HitTestResult::TrayShelf, static_cast<int>(h)); };
    // #cmp.on: opacity .2 s, translateX(-14) scale(.97) -> none on (.2,1.3,.3,1) .45 s.
    const float t = Clamp01(d.cmp_t);
    const float e = EaseOutBack(t);
    const float a = EaseOutCubic(Clamp01(t * 0.45f / 0.2f));
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    const float k = 0.97f + 0.03f * e;
    dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k, D2D1::Point2F(g.box.left, g.box.bottom)) *
                     D2D1::Matrix3x2F::Translation(-14.0f * s * (1.0f - e), 0.0f) * old);
    const bool layered = a < 0.999f;
    if (layered)
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                            D2D1::IdentityMatrix(), a), nullptr);
    const float r = 24.0f * s;
    // 0 30px 70px -10px rgba(0,0,0,.75): a few soft layers.
    for (int l = 0; l < 6; ++l) {
        const float grow = (2.0f + 5.0f * static_cast<float>(l)) * s;
        fill(D2D1::RectF(g.box.left - grow + 10.0f * s, g.box.top - grow + 24.0f * s, g.box.right + grow - 10.0f * s,
                         g.box.bottom + grow + 24.0f * s), r + grow, Rgba(0x000000, (dark ? 0.11f : 0.04f)));
    }
    auto surface = theme;
    const bool optical = DrawInFrameFlyout(g.box, r, surface);
    if (optical) dark = ThemeIsDark(surface);
    else fill(g.box, r, (dark ? Rgba(0x1D222E) : Rgba(0xFFFFFF)));
    const ShelfPalette p = MakeShelfPalette(dark, surface, optical || painter_.GlassMode());
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(g.box.left + 0.5f, g.box.top + 0.5f, g.box.right - 0.5f,
        g.box.bottom - 0.5f), r, r), B(dark ? Rgba(0xFFFFFF, 0.08f) : Rgba(0x000000, 0.10f)), 1.0f);
    const TrayCompareView& cv = d.compare;
    ShelfText(compositor_, ShelfFormat(0), B(p.strong), L"\u21C4 " + l10n::Get(StringId::TrayCompareTwo), g.title);
    const bool lg_kit = glass_style_.Active();
    if (!(lg_kit && glass_style_.Widget(GlassWidget::Quiet, g.close, {.hovered = hot(TrayShelfHit::CardClose)})) &&
        hot(TrayShelfHit::CardClose))
        fill(g.close, ShelfCap(g.close), p.ib_hot);
    DrawShelfIcon(dc, B(p.sub), ShelfIcon::Close, g.close, 14.0f * s);
    const D2D1_COLOR_F key = optical ? p.sub : dark ? Rgba(0x7D869E) : p.faint;
    const D2D1_COLOR_F val = optical ? p.text : dark ? Rgba(0xDFE3F0) : p.text;
    const D2D1_COLOR_F newer = dark ? Rgba(0x7EE0A8) : Rgba(0x1F9D57);
    const D2D1_COLOR_F diff = dark ? Rgba(0xFFCF8A) : Rgba(0xB8730E);
    auto cell = [&](int row, int col) {
        const float h = (row == 0 ? 20.0f : 18.0f) * s;
        const float y = g.row_y[row];
        if (col < 0) return D2D1::RectF(g.label_l, y, g.label_l + 64.0f * s, y + h);
        return D2D1::RectF(g.col_l[col], y, g.col_l[col] + g.col_w, y + h);
    };
    const StringId keys[3] = {StringId::TrayCmpLocation, StringId::TrayCmpModified, StringId::TrayCmpSize};
    for (int row = 1; row <= 3; ++row)
        ShelfText(compositor_, ShelfFormat(1), B(key), l10n::Get(keys[row - 1]), cell(row, -1));
    for (int c = 0; c < 2; ++c) {
        ShelfText(compositor_, ShelfFormat(7), B(p.strong), cv.name[c], cell(0, c));
        ShelfText(compositor_, ShelfFormat(1), B(val), cv.where[c], cell(1, c));
        const bool nw = cv.newer == c;
        ShelfText(compositor_, ShelfFormat(1), B(nw ? newer : val),
                  nw ? cv.time[c] + L" \u00B7 " + l10n::Get(StringId::TrayCmpNewer) : cv.time[c], cell(2, c));
        ShelfText(compositor_, ShelfFormat(1), B(cv.size_differs ? diff : val), cv.size[c], cell(3, c));
    }
    // .res: the content verdict (clickable while it can do something).
    std::wstring res;
    D2D1_COLOR_F bg = Alpha(p.acc, 0.14f), ink = dark ? Rgba(0xC6CEFF) : p.acc;
    switch (cv.content) {
    case 0: res = l10n::Get(StringId::TrayCmpCheck); break;
    case 1: res = l10n::Get(StringId::TrayCmpChecking); break;
    case 2: res = l10n::Get(StringId::TrayCmpSame); bg = Alpha(newer, 0.14f); ink = newer; break;
    case 3:
        res = l10n::Get(cv.text == 1 ? StringId::TrayCmpViewDiff : (cv.text == 0 ? StringId::TrayCmpBinary
                                                                                  : StringId::TrayCmpDifferent));
        bg = Rgba(0xF2A93B, 0.12f);
        ink = diff;
        break;
    default: res = l10n::Get(StringId::TrayCmpFailed); bg = Rgba(0xF2A93B, 0.12f); ink = diff; break;
    }
    if (hot(TrayShelfHit::CardAction)) bg.a = std::min(1.0f, bg.a + 0.1f);
    if (!(lg_kit && glass_style_.Widget(GlassWidget::MenuItem, g.res, {.hovered = hot(TrayShelfHit::CardAction)},
                                        D2D1_COLOR_F{bg.r, bg.g, bg.b, 1.0f})))   // the verdict's tinted capsule
        fill(g.res, ShelfCap(g.res), bg);
    ShelfText(compositor_, ShelfFormat(7), B(ink), res,
              D2D1::RectF(g.res.left + 11.0f * s, g.res.top, g.res.right - 11.0f * s, g.res.bottom));
    if (layered) dc->PopLayer();
    dc->SetTransform(old);
}

} // namespace pulse::ui
