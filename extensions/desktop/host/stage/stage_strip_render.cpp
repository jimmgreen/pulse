// stage_strip_render.cpp - see stage_strip_render.h.
#include "host/stage/stage_strip_render.h"
#include "host/render/desktop_text_renderer.h"
#include "host/render/dock_snapshot_cache.h"

#include <wrl/client.h>
#include <algorithm>
#include <cmath>

namespace pulse::desktop::stage {
bool StageImage::UseWindowSnapshot(const render::CachedDockSnapshot& snapshot) {
    if (!snapshot.ShareTo(width, height, stored_)) return false;
    std::vector<uint32_t>().swap(bgra);
    return true;
}

bool StageImage::StoreWindowPixels() {
    if (!Valid()) return false;
    if (!bgra.empty()) {
        if (bgra.size() < render::WindowSnapshotPixels::kMinPixels) return false;
        stored_ = render::WindowSnapshotPixels(std::move(bgra));
    }
    // Stage may be the only owner left before the Dock's first idle tick.
    return stored_.CompactAsync();
}

const uint32_t* StageImage::Pixels(std::vector<uint32_t>& scratch) const {
    if (!Valid()) return nullptr;
    if (!bgra.empty()) return bgra.data();
    return stored_.CopyTo(scratch) ? scratch.data() : nullptr;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> StageImage::Bitmap(ID2D1DeviceContext* dc) const {
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    std::vector<uint32_t> scratch;
    const auto* pixels = Pixels(scratch);
    if (!pixels) return bmp;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)), pixels,
                     static_cast<UINT32>(width) * 4u, props, &bmp);
    return bmp;
}

namespace {
using Microsoft::WRL::ComPtr;

D2D1_COLOR_F Rgba(float r, float g, float b, float a) { return D2D1::ColorF(r, g, b, a); }

// Fills `rect` with the whole of `bmp`, stretched to it, inside rounded corners.
void FillWithBitmap(ID2D1DeviceContext* dc, ID2D1Bitmap1* bmp, const D2D1_RECT_F& rect, float radius, float opacity) {
    const D2D1_SIZE_F sz = bmp->GetSize();
    if (sz.width <= 0 || sz.height <= 0) return;
    ComPtr<ID2D1BitmapBrush1> brush;
    if (FAILED(dc->CreateBitmapBrush(bmp, D2D1::BitmapBrushProperties1(), D2D1::BrushProperties(opacity), &brush))) return;
    brush->SetInterpolationMode1(D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    brush->SetTransform(D2D1::Matrix3x2F::Scale((rect.right - rect.left) / sz.width, (rect.bottom - rect.top) / sz.height) *
                        D2D1::Matrix3x2F::Translation(rect.left, rect.top));
    dc->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush.Get());
}

ComPtr<IDWriteTextFormat> Format(IDWriteFactory* dw, float size, DWRITE_FONT_WEIGHT weight) {
    ComPtr<IDWriteTextFormat> f;
    if (!dw) return f;
    if (FAILED(dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &f)) &&
        FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    size, L"zh-CN", &f))) {
        return nullptr;
    }
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return f;
}

// DirectWrite lays the text out (ellipsis when it does not fit); `tr` puts LumaText's glyphs down, as everywhere
// else on the desktop. Without `tr` (or when LumaText declines the layout) DirectWrite draws it.
void Text(ID2D1DeviceContext* dc, IDWriteFactory* dw, IDWriteTextFormat* f, const std::wstring& s, const D2D1_RECT_F& r,
          const D2D1_COLOR_F& c, render::DesktopTextRenderer* tr) {
    if (!f || !dw || s.empty()) return;
    ComPtr<ID2D1SolidColorBrush> b;
    if (FAILED(dc->CreateSolidColorBrush(c, &b))) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), f, r.right - r.left, r.bottom - r.top, &layout)))
        return;
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(f, &ellipsis))) layout->SetTrimming(&trim, ellipsis.Get());
    if (tr) tr->DrawLayout(dw, dc, D2D1::Point2F(r.left, r.top), layout.Get(), b.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    else dc->DrawTextLayout(D2D1::Point2F(r.left, r.top), layout.Get(), b.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

void DrawStack(ID2D1DeviceContext* dc, const StripCard& card, const CardStyle& style, IDWriteFactory* dw, float ox, float oy) {
    std::vector<double> aspects = card.aspects;
    aspects.resize(std::max<size_t>(1, std::min<size_t>(3, card.stack.size() ? card.stack.size() : aspects.size())), 1.6);
    for (size_t i = 0; i < aspects.size(); ++i) {
        if (i < card.stack.size() && card.stack[i] && card.stack[i]->Valid())
            aspects[i] = static_cast<double>(card.stack[i]->width) / card.stack[i]->height;
        if (!(aspects[i] > 0.2 && aspects[i] < 6.0)) aspects[i] = 1.6;
    }
    const auto minis = LayoutStack(aspects, style.right_side);
    ComPtr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(Rgba(0, 0, 0, 0), &brush);
    if (!brush) return;
    ComPtr<ID2D1Bitmap1> icon = card.icon ? card.icon->Bitmap(dc) : nullptr;
    D2D1_RECT_F front{};
    for (size_t k = 0; k < minis.size(); ++k) {
        const size_t depth = minis.size() - 1 - k;
        const D2D1_RECT_F r = D2D1::RectF(ox + minis[k].x, oy + minis[k].y, ox + minis[k].x + minis[k].w, oy + minis[k].y + minis[k].h);
        // A soft shadow from a few widening, fading sheets (cheap, and the same in the software renderer).
        for (int s = 3; s >= 1; --s) {
            const float grow = 1.6f * static_cast<float>(s), drop = 1.0f + 1.8f * static_cast<float>(s);
            brush->SetColor(Rgba(0, 0, 0, 0.07f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left - grow, r.top - grow + drop, r.right + grow, r.bottom + grow + drop),
                                                       6.0f + grow, 6.0f + grow), brush.Get());
        }
        const float opacity = depth == 0 ? 1.0f : (depth == 1 ? 0.92f : 0.84f);
        const StageImage* img = k < card.stack.size() && card.stack[k] && card.stack[k]->Valid() ? card.stack[k].get() : nullptr;
        if (img) {
            if (auto bmp = img->Bitmap(dc)) FillWithBitmap(dc, bmp.Get(), r, 5.0f, opacity);
        } else {
            // No picture yet (or the app cannot be captured): its icon on a plain sheet.
            brush->SetColor(style.dark ? Rgba(0.17f, 0.18f, 0.21f, opacity) : Rgba(0.95f, 0.96f, 0.97f, opacity));
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush.Get());
            if (icon && depth == 0) {
                const float s = std::min(r.right - r.left, r.bottom - r.top) * 0.42f;
                const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
                FillWithBitmap(dc, icon.Get(), D2D1::RectF(cx - s * 0.5f, cy - s * 0.5f, cx + s * 0.5f, cy + s * 0.5f), s * 0.22f, 1.0f);
            }
        }
        brush->SetColor(Rgba(0, 0, 0, 0.28f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, 5.0f, 5.0f), brush.Get(), 0.6f);
        if (style.dark) {   // a dark window on dark glass needs a lit rim to stand apart from it
            brush->SetColor(Rgba(1, 1, 1, 0.16f));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.6f, r.top + 0.6f, r.right - 0.6f, r.bottom - 0.6f), 4.4f, 4.4f),
                                     brush.Get(), 0.6f);
        }
        if (depth == 0) front = r;
    }
    if (!card.tag.empty()) {
        if (auto f = Format(dw, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dw->CreateTextLayout(card.tag.c_str(), static_cast<UINT32>(card.tag.size()), f.Get(), 80.0f, 16.0f, &layout))) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                const float w = tm.width + 12.0f;
                const D2D1_RECT_F pill = style.right_side ? D2D1::RectF(front.left + 5.0f, front.bottom - 21.0f, front.left + 5.0f + w, front.bottom - 5.0f)
                                                          : D2D1::RectF(front.right - 5.0f - w, front.bottom - 21.0f, front.right - 5.0f, front.bottom - 5.0f);
                brush->SetColor(Rgba(0.05f, 0.06f, 0.08f, 0.72f));
                dc->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), brush.Get());
                Text(dc, dw, f.Get(), card.tag, pill, Rgba(1, 1, 1, 0.96f), style.text);
            }
        }
    }
    if (card.windows > 1) {
        const float cx = style.right_side ? front.left + 4.0f : front.right - 4.0f, cy = front.top + 2.0f;
        brush->SetColor(style.dark ? Rgba(0.15f, 0.16f, 0.19f, 0.92f) : Rgba(1, 1, 1, 0.94f));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.0f, 10.0f), brush.Get());
        brush->SetColor(Rgba(0, 0, 0, 0.18f));
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.0f, 10.0f), brush.Get(), 0.6f);
        if (auto f = Format(dw, 11.0f, DWRITE_FONT_WEIGHT_BOLD))
            Text(dc, dw, f.Get(), std::to_wstring(card.windows), D2D1::RectF(cx - 10, cy - 10, cx + 10, cy + 10),
                 style.dark ? Rgba(0.95f, 0.96f, 0.98f, 1) : Rgba(0.08f, 0.09f, 0.11f, 1), style.text);
    }
}

}  // namespace

std::vector<MiniRect> LayoutStack(const std::vector<double>& aspects, bool right_side) {
    std::vector<MiniRect> out;
    const size_t n = std::min<size_t>(aspects.size(), 3);
    for (size_t k = 0; k < n; ++k) {
        const float depth = static_cast<float>(n - 1 - k);
        const float s = std::pow(0.9f, depth);
        const float bw = kCardW * s, bh = kCardH * s;
        const float a = (aspects[k] > 0.2 && aspects[k] < 6.0) ? static_cast<float>(aspects[k]) : 1.6f;
        float w = bw, h = bw / a;
        if (h > bh) { h = bh; w = bh * a; }
        const float step = 9.0f * depth * (right_side ? -1.0f : 1.0f);
        out.push_back(MiniRect{(kCardW - w) * 0.5f + step, (kCardH - h) * 0.5f - 8.0f * depth, w, h});
    }
    return out;
}

namespace {
constexpr float kStripEnds = 14.0f;   // above the first card and below the last one's label

float CardsHeight(size_t n) {   // n cards and the label hanging under the last one
    return n ? static_cast<float>(n) * kCardH + static_cast<float>(n - 1) * kCardGap + kLabelH : 0.0f;
}
size_t ShelfCols(bool dense) { return dense ? 4 : 3; }
float ShelfIcon(bool dense) { return dense ? kShelfIconDenseDip : kShelfIconDip; }
float ShelfColGap(bool dense) {
    const size_t cols = ShelfCols(dense);
    return (kStripBandDip - 2.0f * kCardInset - static_cast<float>(cols) * ShelfIcon(dense)) / static_cast<float>(cols - 1);
}
float ShelfRowsHeight(size_t rows, bool dense) {   // the rows and the label under the last one
    return rows ? static_cast<float>(rows) * ShelfIcon(dense) + static_cast<float>(rows - 1) * kShelfRowGap + kLabelH : 0.0f;
}
float ShelfHeight(size_t m, bool dense, bool after_cards) {
    if (!m) return 0.0f;
    const size_t cols = ShelfCols(dense);
    return (after_cards ? kShelfTop : 0.0f) + ShelfRowsHeight((m + cols - 1) / cols, dense);
}
// How many big cards fit with the shelf taking the rest (-1: not even the shelf alone fits).
int FitCards(size_t groups, float room, bool dense) {
    for (size_t n = std::min(groups, kStripMaxCards) + 1; n-- > 0;)
        if (CardsHeight(n) + ShelfHeight(groups - n, dense, n > 0) <= room) return static_cast<int>(n);
    return -1;
}
}  // namespace

StripLayout LayoutStrip(const RECT& work, float scale, size_t groups, bool right_side, float bar_h) {
    StripLayout out;
    const float s = std::max(0.1f, scale);
    auto px = [s](float dip) { return static_cast<LONG>(std::lround(dip * s)); };
    const LONG band_w = px(kStripBandDip);
    out.band = right_side ? RECT{work.right - band_w, work.top, work.right, work.bottom}
                          : RECT{work.left, work.top, work.left + band_w, work.bottom};
    const float work_h = static_cast<float>(work.bottom - work.top) / s;
    float top = kStripEnds;
    if (bar_h > 0.0f) {
        out.bar = RECT{out.band.left + px(kBarInset), work.top + px(kBarInset), out.band.left + px(kStripBandDip - kBarInset),
                       work.top + px(kBarInset + bar_h)};
        top = kBarInset + bar_h + 16.0f;
    }
    const float bottom = work_h - kStripEnds;
    const float room = std::max(0.0f, bottom - top);
    if (!groups) return out;

    // Three to a shelf row while that leaves three big cards (or every group fits as a card); else four smaller.
    bool dense = false;
    int n = FitCards(groups, room, false);
    if (n < static_cast<int>(std::min<size_t>(3, groups))) {
        const int d = FitCards(groups, room, true);
        if (d > n || n < 0) { n = d; dense = true; }
    }
    const size_t cards = n > 0 ? static_cast<size_t>(n) : 0;
    const size_t cols = ShelfCols(dense);
    // Not even the shelf alone fits (a very short screen, dozens of apps): the rows that fit.
    size_t shelf_n = groups - cards;
    if (n < 0) {
        size_t rows = 0;
        while (ShelfRowsHeight(rows + 1, dense) <= room) ++rows;
        shelf_n = std::min(shelf_n, rows * cols);
    }
    const float cards_h = CardsHeight(cards);
    const float total = cards_h + (shelf_n ? (cards ? kShelfTop : 0.0f) + ShelfRowsHeight((shelf_n + cols - 1) / cols, dense) : 0.0f);
    // Centred like the cards always were (the trailing label not counted), below the stage bar, inside the screen.
    const float region_top = bar_h > 0.0f ? top - kStripEnds : 0.0f;
    float y0 = (region_top + work_h - (total - kLabelH)) * 0.5f;
    y0 = std::max(top, std::min(y0, bottom - total));

    const float card_x = right_side ? kStripBandDip - kCardInset - kCardW : kCardInset;
    for (size_t i = 0; i < cards; ++i) {
        const float y = y0 + static_cast<float>(i) * (kCardH + kCardGap);
        RECT r{};
        r.left = out.band.left + px(card_x);
        r.top = work.top + px(y);
        r.right = r.left + px(kCardW);
        r.bottom = r.top + px(kCardH);
        out.cards.push_back(r);
    }
    if (shelf_n) {
        const float icon = ShelfIcon(dense), gap = ShelfColGap(dense);
        const float shelf_y = y0 + cards_h + (cards ? kShelfTop : 0.0f);
        out.shelf_icon = icon;
        if (cards) out.divider_y = work.top + px(y0 + cards_h + kShelfTop * 0.5f);
        for (size_t j = 0; j < shelf_n; ++j) {
            const size_t row = j / cols, col = j % cols;
            const float step = static_cast<float>(col) * (icon + gap);
            const float x = right_side ? kStripBandDip - kCardInset - icon - step : kCardInset + step;
            const float y = shelf_y + static_cast<float>(row) * (icon + kShelfRowGap);
            RECT r{};
            r.left = out.band.left + px(x);
            r.top = work.top + px(y);
            r.right = r.left + px(icon);
            r.bottom = r.top + px(icon);
            out.shelf.push_back(r);
        }
    }
    return out;
}

namespace {
constexpr float kBarPadX = 10.0f, kBarTop = 8.0f, kBarHeader = 20.0f, kBarHeadGap = 8.0f, kBarRowGap = 10.0f,
                kBarItemGap = 9.0f, kBarBottom = 11.0f;
constexpr float kBarGroupIcon = 22.0f, kBarGroupStep = 13.0f, kBarGroupPad = 3.0f;   // a merged group: its apps in a capsule
}  // namespace

BarLayout LayoutStageBar(const StageBar& bar) {
    BarLayout out;
    out.w = kStripBandDip - 2.0f * kBarInset;
    const float inner = out.w - 2.0f * kBarPadX;
    float x = 0.0f, y = kBarTop + kBarHeader + kBarHeadGap;
    size_t rows = 1;
    for (const auto& item : bar.items) {
        const size_t k = std::clamp<size_t>(item.icons.size(), 1, 3);
        const float w = k == 1 ? kBarIconDip : 2.0f * kBarGroupPad + kBarGroupIcon + static_cast<float>(k - 1) * kBarGroupStep;
        if (x > 0.0f && x + w > inner) {
            x = 0.0f;
            y += kBarIconDip + kBarRowGap;
            ++rows;
        }
        out.items.push_back(D2D1::RectF(kBarPadX + x, y, kBarPadX + x + w, y + kBarIconDip));
        x += w + kBarItemGap;
    }
    out.h = kBarTop + kBarHeader + kBarHeadGap + static_cast<float>(rows) * kBarIconDip + static_cast<float>(rows - 1) * kBarRowGap +
            kBarBottom;
    return out;
}

int BarItemAt(const BarLayout& lay, D2D1_POINT_2F p) {
    for (size_t i = 0; i < lay.items.size(); ++i) {
        const auto& r = lay.items[i];
        if (p.x >= r.left - 4.0f && p.x < r.right + 4.0f && p.y >= r.top - 4.0f && p.y < r.bottom + 4.0f) return static_cast<int>(i);
    }
    return -1;
}

bool BarCloseAt(const D2D1_RECT_F& item, D2D1_POINT_2F p) {
    const float dx = p.x - (item.right - 3.0f), dy = p.y - (item.top + 3.0f);
    return dx * dx + dy * dy <= (kBarCloseR + 2.0f) * (kBarCloseR + 2.0f);
}

bool DrawCard(ID2D1DeviceContext* dc, const StripCard& card, const CardStyle& style, IDWriteFactory* dwrite) {
    if (!dc) return false;
    if (!style.tilted) {
        DrawStack(dc, card, style, dwrite, kCardPad, kCardPad);
        return true;
    }
    // Flat first, into a bitmap of the surface's size; then onto the target in perspective, turned about the
    // edge away from the stage so the side nearer the stage recedes (the Mac's look).
    float dpi_x = 96.0f, dpi_y = 96.0f;
    dc->GetDpi(&dpi_x, &dpi_y);
    const UINT32 pw = static_cast<UINT32>(std::ceil(kCardSurfaceW * dpi_x / 96.0f));
    const UINT32 ph = static_cast<UINT32>(std::ceil(kCardSurfaceH * dpi_y / 96.0f));
    ComPtr<ID2D1Bitmap1> flat;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
                                                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                                dpi_x, dpi_y);
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(pw, ph), nullptr, 0, props, &flat)) || !flat) {
        DrawStack(dc, card, style, dwrite, kCardPad, kCardPad);
        return true;
    }
    ComPtr<ID2D1Image> old_target;
    dc->GetTarget(&old_target);
    D2D1_MATRIX_3X2_F old_tf{};
    dc->GetTransform(&old_tf);
    dc->SetTarget(flat.Get());
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawStack(dc, card, style, dwrite, kCardPad, kCardPad);
    dc->SetTarget(old_target.Get());
    dc->SetTransform(old_tf);
    const float ox = style.right_side ? kCardPad + kCardW : kCardPad;   // the edge away from the stage stays put
    const float oy = kCardPad + kCardH * 0.5f;
    const float angle = style.right_side ? -kTiltDeg : kTiltDeg;
    const D2D1_MATRIX_4X4_F m = D2D1::Matrix4x4F::Translation(-ox, -oy, 0.0f) * D2D1::Matrix4x4F::RotationY(angle) *
                                D2D1::Matrix4x4F::PerspectiveProjection(520.0f) * D2D1::Matrix4x4F::Translation(ox, oy, 0.0f);
    const D2D1_RECT_F dest = D2D1::RectF(0, 0, kCardSurfaceW, kCardSurfaceH);
    // Perspective takes only nearest or linear sampling (cubic fails the whole draw with E_INVALIDARG); the flat
    // picture is already at the target's DPI, so linear loses nothing.
    dc->DrawBitmap(flat.Get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, &m);
    return true;
}

namespace {
// An app's own icon with nothing under it, as the Dock shows it; a soft shadow of its own shape keeps it clear of
// a light picture behind it. No icon (yet): a plain tile, so the place still shows an app goes there.
void DrawAppIcon(ID2D1DeviceContext* dc, const StageImage* icon, const D2D1_RECT_F& at, float shadow_alpha = 0.42f) {
    const float s = at.right - at.left;
    if (icon && icon->Valid()) {
        if (auto bmp = icon->Bitmap(dc)) {
            const D2D1_SIZE_F bs = bmp->GetSize();
            ComPtr<ID2D1Effect> scale, shadow;
            if (bs.width > 0 && bs.height > 0 && SUCCEEDED(dc->CreateEffect(CLSID_D2D1Scale, &scale)) &&
                SUCCEEDED(dc->CreateEffect(CLSID_D2D1Shadow, &shadow))) {
                scale->SetInput(0, bmp.Get());
                scale->SetValue(D2D1_SCALE_PROP_SCALE, D2D1::Vector2F(s / bs.width, (at.bottom - at.top) / bs.height));
                scale->SetValue(D2D1_SCALE_PROP_INTERPOLATION_MODE, D2D1_SCALE_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                shadow->SetInputEffect(0, scale.Get());
                shadow->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 1.4f * s / kIconDip);
                shadow->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, shadow_alpha));
                const D2D1_POINT_2F off = D2D1::Point2F(at.left, at.top + 1.3f * s / kIconDip);
                dc->DrawImage(shadow.Get(), &off);
            }
            dc->DrawBitmap(bmp.Get(), at, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
            return;
        }
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(Rgba(0, 0, 0, 0.22f), &brush))) return;
    const float r = s * 0.25f, drop = 1.3f * s / kIconDip;
    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(at.left, at.top + drop, at.right, at.bottom + drop), r, r), brush.Get());
    brush->SetColor(Rgba(0.30f, 0.45f, 0.95f, 1));
    dc->FillRoundedRectangle(D2D1::RoundedRect(at, r, r), brush.Get());
}

ComPtr<IDWriteTextFormat> LeadingFormat(IDWriteFactory* dw, float size, DWRITE_FONT_WEIGHT weight) {
    auto f = Format(dw, size, weight);
    if (f) f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    return f;
}

float TextWidth(IDWriteFactory* dw, IDWriteTextFormat* f, const std::wstring& s, float max_w) {
    if (!dw || !f || s.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), f, max_w, 40.0f, &layout))) return 0.0f;
    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    return tm.width;
}
}  // namespace

void DrawCardIcon(ID2D1DeviceContext* dc, const StripCard& card, bool dark) {
    (void)dark;
    DrawAppIcon(dc, card.icon.get(), D2D1::RectF(1.0f, 0.5f, kIconDip + 1.0f, kIconDip + 0.5f));
}

void DrawShelfIcon(ID2D1DeviceContext* dc, const StripCard& card, float size, bool dark, IDWriteFactory* dw, render::DesktopTextRenderer* text) {
    const float p = kShelfPad;
    if (card.icon2) {
        // Two apps merged: the second behind, up and towards the edge; the first in front.
        const float s2 = std::round(size * 0.76f);
        DrawAppIcon(dc, card.icon2.get(), D2D1::RectF(p, p, p + s2, p + s2), 0.30f);
        DrawAppIcon(dc, card.icon.get(), D2D1::RectF(p + size - s2, p + size - s2, p + size, p + size));
    } else {
        DrawAppIcon(dc, card.icon.get(), D2D1::RectF(p, p, p + size, p + size));
    }
    if (card.windows > 1) {
        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(dc->CreateSolidColorBrush(Rgba(0, 0, 0, 0), &brush))) return;
        const float cx = p + size - 1.0f, cy = p + size - 1.0f, r = 7.5f;
        brush->SetColor(dark ? Rgba(0.15f, 0.16f, 0.19f, 0.96f) : Rgba(1, 1, 1, 0.97f));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush.Get());
        brush->SetColor(Rgba(0, 0, 0, 0.22f));
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush.Get(), 0.6f);
        if (auto f = Format(dw, 9.5f, DWRITE_FONT_WEIGHT_BOLD))
            Text(dc, dw, f.Get(), std::to_wstring(card.windows), D2D1::RectF(cx - r, cy - r, cx + r, cy + r),
                 dark ? Rgba(0.95f, 0.96f, 0.98f, 1) : Rgba(0.08f, 0.09f, 0.11f, 1), text);
    }
}

void DrawStageBar(ID2D1DeviceContext* dc, const StageBar& bar, const BarLayout& lay, bool dark, int hot, bool hot_close, IDWriteFactory* dw,
                  render::DesktopTextRenderer* text, bool on_glass) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(Rgba(0, 0, 0, 0), &brush))) return;
    constexpr float kR = 14.0f;
    const D2D1_RECT_F body = D2D1::RectF(0.5f, 0.5f, lay.w - 0.5f, lay.h - 1.5f);
    if (!on_glass) {
        // No Liquid Glass under it: a plain body that reads on any wallpaper.
        brush->SetColor(Rgba(0, 0, 0, dark ? 0.22f : 0.10f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(body.left, body.top + 1.5f, body.right, body.bottom + 1.0f), kR, kR), brush.Get());
        brush->SetColor(dark ? Rgba(0.10f, 0.11f, 0.14f, 0.84f) : Rgba(0.975f, 0.98f, 0.985f, 0.90f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(body, kR, kR), brush.Get());
        brush->SetColor(dark ? Rgba(1, 1, 1, 0.14f) : Rgba(0, 0, 0, 0.09f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(body, kR, kR), brush.Get(), 1.0f);
    }
    const D2D1_COLOR_F ink = dark ? Rgba(0.93f, 0.94f, 0.96f, 1) : Rgba(0.13f, 0.14f, 0.17f, 1);
    const D2D1_COLOR_F ink2 = dark ? Rgba(0.93f, 0.94f, 0.96f, 0.66f) : Rgba(0.13f, 0.14f, 0.17f, 0.62f);
    const D2D1_COLOR_F warn = dark ? Rgba(1.0f, 0.82f, 0.54f, 1) : Rgba(0.64f, 0.35f, 0.0f, 1);
    const D2D1_COLOR_F accent = Rgba(0.30f, 0.76f, 1.0f, 1);

    // The header: what it is, and how many seats are taken.
    if (auto f = LeadingFormat(dw, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD))
        Text(dc, dw, f.Get(), bar.title, D2D1::RectF(kBarPadX, kBarTop, lay.w * 0.6f, kBarTop + kBarHeader), ink2, text);
    if (auto f = Format(dw, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD); f && !bar.count.empty()) {
        const float tw = TextWidth(dw, f.Get(), bar.count, 80.0f);
        const D2D1_RECT_F pill = D2D1::RectF(lay.w - kBarPadX - tw - 12.0f, kBarTop + 2.0f, lay.w - kBarPadX, kBarTop + kBarHeader - 2.0f);
        brush->SetColor(bar.full ? Rgba(1.0f, 0.70f, 0.25f, dark ? 0.24f : 0.26f) : (dark ? Rgba(1, 1, 1, 0.11f) : Rgba(0, 0, 0, 0.07f)));
        dc->FillRoundedRectangle(D2D1::RoundedRect(pill, 6.0f, 6.0f), brush.Get());
        Text(dc, dw, f.Get(), bar.count, pill, bar.full ? warn : ink, text);
    }

    for (size_t i = 0; i < bar.items.size() && i < lay.items.size(); ++i) {
        const auto& item = bar.items[i];
        const D2D1_RECT_F r = lay.items[i];
        const bool is_hot = static_cast<int>(i) == hot;
        if (is_hot) {
            brush->SetColor(dark ? Rgba(1, 1, 1, 0.12f) : Rgba(0, 0, 0, 0.07f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left - 3.0f, r.top - 3.0f, r.right + 3.0f, r.bottom + 3.0f), 10.0f, 10.0f),
                                     brush.Get());
        }
        const size_t k = std::clamp<size_t>(item.icons.size(), 1, 3);
        if (k == 1) {
            DrawAppIcon(dc, item.icons.empty() ? nullptr : item.icons.front().get(), r, 0.32f);
        } else {
            brush->SetColor(dark ? Rgba(1, 1, 1, 0.28f) : Rgba(0, 0, 0, 0.18f));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), 9.0f, 9.0f),
                                     brush.Get(), 1.0f);
            for (size_t j = 0; j < k; ++j) {
                const float x = r.left + kBarGroupPad + static_cast<float>(j) * kBarGroupStep, y = r.top + kBarGroupPad;
                DrawAppIcon(dc, item.icons[j].get(), D2D1::RectF(x, y, x + kBarGroupIcon, y + kBarGroupIcon), 0.30f);
            }
        }
        const float cx = (r.left + r.right) * 0.5f;
        if (item.focus) {
            brush->SetColor(accent);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.0f, r.bottom + 3.0f, cx + 7.0f, r.bottom + 6.0f), 1.5f, 1.5f), brush.Get());
        }
        if (item.next_out) {   // the next pick sends it back
            const D2D1_ELLIPSE dot = D2D1::Ellipse(D2D1::Point2F(r.right - 1.0f, r.bottom - 1.0f), 4.5f, 4.5f);
            brush->SetColor(dark ? Rgba(0.10f, 0.11f, 0.14f, 1) : Rgba(0.975f, 0.98f, 0.985f, 1));
            dc->FillEllipse(D2D1::Ellipse(dot.point, 6.0f, 6.0f), brush.Get());
            brush->SetColor(Rgba(1.0f, 0.70f, 0.25f, 1));
            dc->FillEllipse(dot, brush.Get());
        }
        if (is_hot) {   // × : back to the strip
            const D2D1_POINT_2F c = D2D1::Point2F(r.right - 3.0f, r.top + 3.0f);
            brush->SetColor(hot_close ? Rgba(0.82f, 0.24f, 0.20f, 1) : (dark ? Rgba(0.25f, 0.26f, 0.30f, 1) : Rgba(0.36f, 0.37f, 0.41f, 1)));
            dc->FillEllipse(D2D1::Ellipse(c, kBarCloseR, kBarCloseR), brush.Get());
            brush->SetColor(Rgba(1, 1, 1, 0.35f));
            dc->DrawEllipse(D2D1::Ellipse(c, kBarCloseR, kBarCloseR), brush.Get(), 0.8f);
            brush->SetColor(Rgba(1, 1, 1, 1));
            constexpr float a = 3.0f;
            dc->DrawLine(D2D1::Point2F(c.x - a, c.y - a), D2D1::Point2F(c.x + a, c.y + a), brush.Get(), 1.4f);
            dc->DrawLine(D2D1::Point2F(c.x + a, c.y - a), D2D1::Point2F(c.x - a, c.y + a), brush.Get(), 1.4f);
        }
    }
}

void DrawCardLabel(ID2D1DeviceContext* dc, const StripCard& card, bool dark, IDWriteFactory* dwrite, bool centred,
                   render::DesktopTextRenderer* text) {
    auto f = Format(dwrite, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (!f || card.label.empty()) return;
    const float w = std::min(kLabelW, TextWidth(dwrite, f.Get(), card.label, kLabelW - 18.0f) + 18.0f);
    const float h = kLabelH;
    const float x0 = centred ? std::round((kLabelW - w) * 0.5f) : 0.0f;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(dark ? Rgba(0.12f, 0.13f, 0.16f, 0.92f) : Rgba(1, 1, 1, 0.95f), &brush))) return;
    const D2D1_RECT_F pill = D2D1::RectF(x0, 0, x0 + w, h);
    dc->FillRoundedRectangle(D2D1::RoundedRect(pill, 8.0f, 8.0f), brush.Get());
    brush->SetColor(dark ? Rgba(1, 1, 1, 0.12f) : Rgba(0, 0, 0, 0.10f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0 + 0.5f, 0.5f, x0 + w - 0.5f, h - 0.5f), 8.0f, 8.0f), brush.Get(), 1.0f);
    const D2D1_COLOR_F ink = dark ? Rgba(0.95f, 0.96f, 0.98f, 1) : Rgba(0.08f, 0.09f, 0.11f, 1);
    Text(dc, dwrite, f.Get(), card.label, D2D1::RectF(x0 + 9.0f, 0, x0 + w - 9.0f, kLabelH), ink, text);
}

D2D1_RECT_F StripSheetRect(const StripLayout& lay, float scale) {
    const float bw = static_cast<float>(lay.band.right - lay.band.left) / scale;
    const float bh = static_cast<float>(lay.band.bottom - lay.band.top) / scale;
    constexpr float kSide = 10.0f, kEnds = 12.0f;
    if (lay.cards.empty() && lay.shelf.empty() && IsRectEmpty(&lay.bar)) return D2D1::RectF(kSide, kEnds, bw - kSide, bh - kEnds);
    auto dip = [&](LONG y) { return static_cast<float>(y - lay.band.top) / scale; };
    float top = bh, bottom = 0.0f;
    if (!IsRectEmpty(&lay.bar)) {
        top = std::min(top, dip(lay.bar.top) - 6.0f);
        bottom = std::max(bottom, dip(lay.bar.bottom) + 8.0f);
    }
    // Above the first card: its hover lift. Below the last: its icon, which hangs off the box, and its label.
    if (!lay.cards.empty()) {
        top = std::min(top, dip(lay.cards.front().top) - 22.0f);
        bottom = std::max(bottom, dip(lay.cards.back().bottom) + kLabelH + 22.0f);
    }
    if (!lay.shelf.empty()) {
        top = std::min(top, dip(lay.shelf.front().top) - 14.0f);
        bottom = std::max(bottom, dip(lay.shelf.back().bottom) + kLabelH + 12.0f);
    }
    return D2D1::RectF(kSide, std::max(kEnds, top), bw - kSide, std::min(bh - kEnds, bottom));
}

namespace {
// Three box passes approximate a Gaussian; `r` in pixels of `img`. Premultiplied BGRA, edges clamped.
void BoxBlur3(std::vector<uint32_t>& px, int w, int h, int r) {
    if (r < 1 || w < 2 || h < 2) return;
    std::vector<uint32_t> tmp(px.size());
    auto pass = [&](const std::vector<uint32_t>& src, std::vector<uint32_t>& dst, bool horizontal) {
        const int n = horizontal ? w : h, lines = horizontal ? h : w;
        for (int line = 0; line < lines; ++line) {
            auto at = [&](int i) -> uint32_t {
                i = std::clamp(i, 0, n - 1);
                return horizontal ? src[static_cast<size_t>(line) * w + i] : src[static_cast<size_t>(i) * w + line];
            };
            uint32_t sum[4] = {0, 0, 0, 0};
            for (int i = -r; i <= r; ++i) {
                const uint32_t p = at(i);
                for (int c = 0; c < 4; ++c) sum[c] += (p >> (8 * c)) & 0xFF;
            }
            const uint32_t span = static_cast<uint32_t>(2 * r + 1);
            for (int i = 0; i < n; ++i) {
                uint32_t out = 0;
                for (int c = 0; c < 4; ++c) out |= ((sum[c] + span / 2) / span) << (8 * c);
                (horizontal ? dst[static_cast<size_t>(line) * w + i] : dst[static_cast<size_t>(i) * w + line]) = out;
                const uint32_t add = at(i + r + 1), drop = at(i - r);
                for (int c = 0; c < 4; ++c) sum[c] += ((add >> (8 * c)) & 0xFF) - ((drop >> (8 * c)) & 0xFF);
            }
        }
    };
    for (int k = 0; k < 3; ++k) {
        pass(px, tmp, true);
        pass(tmp, px, false);
    }
}

// The glass's fine grain: grey specks, a few percent opaque, the same every time (no shimmer between redraws).
ComPtr<ID2D1BitmapBrush1> GrainBrush(ID2D1DeviceContext* dc, float opacity) {
    constexpr UINT kSize = 64;
    std::vector<uint32_t> px(static_cast<size_t>(kSize) * kSize);
    uint32_t seed = 0x9E3779B9u;
    for (auto& p : px) {
        seed = seed * 1664525u + 1013904223u;
        const uint32_t a = 0x16;                       // ~9 % alpha before the brush opacity
        const uint32_t v = ((seed >> 24) * a) / 255;   // premultiplied grey
        p = (a << 24) | (v << 16) | (v << 8) | v;
    }
    ComPtr<ID2D1Bitmap1> bmp;
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1BitmapBrush1> brush;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(kSize, kSize), px.data(), kSize * 4, props, &bmp)) ||
        FAILED(dc->CreateBitmapBrush(bmp.Get(), D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP),
                                     D2D1::BrushProperties(opacity), &brush)))
        return nullptr;
    return brush;
}
}  // namespace

std::shared_ptr<StageImage> FrostBehindBand(const StageImage& pic, const RECT& mon, const RECT& band) {
    const LONG mw = mon.right - mon.left, mh = mon.bottom - mon.top;
    std::vector<uint32_t> scratch;
    const auto* pixels = pic.Pixels(scratch);
    if (!pixels || mw <= 0 || mh <= 0) return nullptr;
    const double sx = static_cast<double>(pic.width) / mw, sy = static_cast<double>(pic.height) / mh;
    const int x0 = std::clamp(static_cast<int>(std::floor((band.left - mon.left) * sx)), 0, pic.width);
    const int x1 = std::clamp(static_cast<int>(std::ceil((band.right - mon.left) * sx)), 0, pic.width);
    const int y0 = std::clamp(static_cast<int>(std::floor((band.top - mon.top) * sy)), 0, pic.height);
    const int y1 = std::clamp(static_cast<int>(std::ceil((band.bottom - mon.top) * sy)), 0, pic.height);
    const int cw = x1 - x0, ch = y1 - y0;
    if (cw < 2 || ch < 2) return nullptr;
    // Small on purpose: about 40 px across the band, so the blur below is wide in screen terms and cheap.
    const int k = std::max(1, cw / 40);
    const int w = std::max(2, cw / k), h = std::max(2, ch / k);
    auto out = std::make_shared<StageImage>();
    out->width = w;
    out->height = h;
    out->bgra.resize(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint32_t sum[4] = {0, 0, 0, 0}, n = 0;
            for (int yy = y0 + y * k; yy < std::min(y1, y0 + (y + 1) * k); ++yy)
                for (int xx = x0 + x * k; xx < std::min(x1, x0 + (x + 1) * k); ++xx) {
                    const uint32_t p = pixels[static_cast<size_t>(yy) * pic.width + xx];
                    for (int c = 0; c < 4; ++c) sum[c] += (p >> (8 * c)) & 0xFF;
                    ++n;
                }
            uint32_t v = 0;
            for (int c = 0; c < 4; ++c) v |= (n ? sum[c] / n : 0) << (8 * c);
            out->bgra[static_cast<size_t>(y) * w + x] = v | 0xFF000000u;   // what is behind is opaque
        }
    }
    BoxBlur3(out->bgra, w, h, std::max(1, w / 14));
    // A little more colour, as glass over a lit scene shows it (luma kept).
    for (auto& p : out->bgra) {
        const float b = static_cast<float>(p & 0xFF), g = static_cast<float>((p >> 8) & 0xFF), r = static_cast<float>((p >> 16) & 0xFF);
        const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        auto sat = [&](float c) { return static_cast<uint32_t>(std::clamp(l + (c - l) * 1.35f, 0.0f, 255.0f) + 0.5f); };
        p = 0xFF000000u | (sat(r) << 16) | (sat(g) << 8) | sat(b);
    }
    return out;
}

void DrawStripPanel(ID2D1DeviceContext* dc, float bw, float bh, bool dark, const D2D1_RECT_F& r, const StageImage* behind, bool shadow,
                    bool live_backdrop) {
    constexpr float kRadius = kSheetRadiusDip;
    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1RoundedRectangleGeometry> body;
    ComPtr<ID2D1RectangleGeometry> all;
    ComPtr<ID2D1PathGeometry> outside;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, kRadius, kRadius);
    if (!fac || FAILED(dc->CreateSolidColorBrush(Rgba(0, 0, 0, 0), &brush)) || FAILED(fac->CreateRoundedRectangleGeometry(rr, &body)) ||
        FAILED(fac->CreateRectangleGeometry(D2D1::RectF(0, 0, bw, bh), &all)) || FAILED(fac->CreatePathGeometry(&outside)))
        return;
    {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(outside->Open(&sink))) {
            all->CombineWithGeometry(body.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
            sink->Close();
        }
    }
    // 1. A soft shadow, only outside the sheet (inside, it would darken the glass): rings fading outwards.
    if (shadow) dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), outside.Get()), nullptr);
    for (int i = 1; shadow && i <= 7; ++i) {
        const float g = static_cast<float>(i) * 1.15f;
        brush->SetColor(Rgba(0, 0, 0, (dark ? 0.085f : 0.040f) * (1.0f - static_cast<float>(i - 1) / 7.0f)));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left - g, r.top - g + 2.5f, r.right + g, r.bottom + g + 2.5f), kRadius + g, kRadius + g),
                                 brush.Get(), 1.3f);
    }
    if (shadow) dc->PopLayer();
    // 2. The glass: what is behind, frosted, under a tint; light from above; grain.
    dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), body.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
    bool frosted = false;
    if (behind && behind->Valid() && !live_backdrop) {
        if (auto bmp = behind->Bitmap(dc)) {
            dc->DrawBitmap(bmp.Get(), D2D1::RectF(0, 0, bw, bh), 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
            frosted = true;
        }
    }
    brush->SetColor(live_backdrop ? (dark ? Rgba(0.10f, 0.11f, 0.14f, 0.10f) : Rgba(1.0f, 1.0f, 1.0f, 0.14f))
                    : frosted ? (dark ? Rgba(0.075f, 0.085f, 0.11f, 0.46f) : Rgba(0.975f, 0.98f, 0.99f, 0.70f))
                              : (dark ? Rgba(0.10f, 0.11f, 0.14f, 0.90f) : Rgba(0.95f, 0.955f, 0.965f, 0.92f)));
    dc->FillRectangle(r, brush.Get());
    {
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, Rgba(1, 1, 1, dark ? 0.10f : 0.38f)}, {1.0f, Rgba(1, 1, 1, 0.0f)}};
        ComPtr<ID2D1GradientStopCollection> coll;
        ComPtr<ID2D1LinearGradientBrush> sheen;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &coll)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, r.top), D2D1::Point2F(0, r.top + 110.0f)),
                                                    coll.Get(), &sheen)))
            dc->FillRectangle(D2D1::RectF(r.left, r.top, r.right, std::min(r.bottom, r.top + 110.0f)), sheen.Get());
    }
    if (auto grain = GrainBrush(dc, dark ? 0.55f : 0.35f)) dc->FillRectangle(r, grain.Get());
    dc->PopLayer();
    // 3. The edge: a hairline that holds it apart from a busy background, and a lit rim just inside.
    brush->SetColor(dark ? Rgba(0, 0, 0, 0.55f) : Rgba(0, 0, 0, 0.12f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left - 0.5f, r.top - 0.5f, r.right + 0.5f, r.bottom + 0.5f), kRadius + 0.5f, kRadius + 0.5f),
                             brush.Get(), 1.0f);
    brush->SetColor(dark ? Rgba(1, 1, 1, 0.16f) : Rgba(1, 1, 1, 0.90f));
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.75f, r.top + 0.75f, r.right - 0.75f, r.bottom - 0.75f), kRadius - 0.75f, kRadius - 0.75f),
                             brush.Get(), 1.0f);
}

}  // namespace pulse::desktop::stage
