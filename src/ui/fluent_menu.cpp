#include "edit_host.h"
#include "../common/localization.h"
#include "../common/windows_compat.h"
// fluent_menu.cpp — See fluent_menu.h for the contract.
#include "fluent_menu.h"
#include "command_icons.h"
#include "anchored_popup_position.h"
#include "window_layout_diagram.h"
#include "FluentTokens.h"
#include "lumatext_renderer.h"
#include "typography.h"
#include "window_material.h"
#include "text_contrast_scope.h"

#include <windowsx.h>
#include <commctrl.h>
#include <imm.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <d2d1effects.h>
#pragma comment(lib, "dxguid.lib")
#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string_view>
#include <unordered_map>
#include <cstdio>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "dwmapi.lib")

namespace pulse::ui {

namespace {

// A row pinned from 「更多」 glows once it has grown (#ctx-pin-plus).
constexpr float kReflowGlowDelayMs = 320.0f;

// The pin at a row's end (#ctx-pin-plus) uses the plain drawn pin, the same
// outline as the 第一层 取消固定 icon without its slash, rather than the
// two-tone design: both levels of the menu show one pin. The states:
// E718 未固定 = outline, E841 已固定 = solid, E840 常用 = outline with a light
// body; E77A (取消固定, outline with a slash) stays the command icon.
bool IsRowPinGlyph(const std::wstring& glyph) {
    return glyph == L"\xE718" || glyph == L"\xE840" || glyph == L"\xE841";
}

float RowPinFill(const std::wstring& glyph) {
    return glyph == L"\xE841" ? 1.0f : glyph == L"\xE840" ? 0.22f : 0.0f;
}

void DrawRowPin(ID2D1DeviceContext* dc, D2D1_RECT_F bounds, const D2D1_COLOR_F& color, float fill) {
    namespace ci = command_icons;
    if (!dc) return;
    ID2D1PathGeometry* geometry = ci::GeometryFor(dc, ci::Icon::Pin);
    if (!geometry) return;
    ID2D1SolidColorBrush* brush = nullptr;
    if (FAILED(dc->CreateSolidColorBrush(color, &brush)) || !brush) return;
    ID2D1StrokeStyle* stroke = nullptr;
    ci::CreateStrokeStyle(dc, &stroke);
    const float side = (std::min)(bounds.right - bounds.left, bounds.bottom - bounds.top);
    D2D1_MATRIX_3X2_F previous{};
    dc->GetTransform(&previous);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(side / ci::kCanvas, side / ci::kCanvas) *
        D2D1::Matrix3x2F::Translation((bounds.left + bounds.right - side) * 0.5f,
                                      (bounds.top + bounds.bottom - side) * 0.5f) * previous);
    if (fill > 0.0f) {
        // The command icon's figures are hollow (stroked only): the body is
        // its own filled figure on the same outline.
        ID2D1Factory* factory = nullptr;
        dc->GetFactory(&factory);
        ID2D1PathGeometry* body = nullptr;
        ID2D1GeometrySink* sink = nullptr;
        if (factory && SUCCEEDED(factory->CreatePathGeometry(&body)) && SUCCEEDED(body->Open(&sink))) {
            static constexpr D2D1_POINT_2F kBody[] = {{16, 3}, {15, 9}, {19, 13}, {19, 15},
                                                      {5, 15}, {5, 13}, {9, 9}};
            sink->BeginFigure(D2D1::Point2F(8, 3), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLines(kBody, ARRAYSIZE(kBody));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                brush->SetOpacity(fill);
                dc->FillGeometry(body, brush);
                brush->SetOpacity(1.0f);
            }
        }
        if (sink) sink->Release();
        if (body) body->Release();
        if (factory) factory->Release();
    }
    dc->DrawGeometry(geometry, brush, ci::kStroke, stroke);
    dc->SetTransform(previous);
    if (stroke) stroke->Release();
    brush->Release();
}

#if defined(PULSE_PICKER_JUMP_UI_TEST_HOOKS)
bool SaveOwnedMenuBitmap(ID2D1DeviceContext* dc, ID2D1Bitmap1* bitmap, const wchar_t* path) {
    if (!dc || !bitmap || !path) return false;
    const auto size = bitmap->GetPixelSize();
    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        bitmap->GetPixelFormat(), 96, 96);
    ComPtr<ID2D1Bitmap1> readback;
    if (FAILED(dc->CreateBitmap(size, nullptr, 0, props, &readback)) ||
        FAILED(readback->CopyFromBitmap(nullptr, bitmap, nullptr))) return false;
    D2D1_MAPPED_RECT pixels{};
    if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &pixels))) return false;
    struct Unmap { ID2D1Bitmap1* bitmap; ~Unmap() { bitmap->Unmap(); } } unmap{readback.get()};
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize(size.width, size.height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
        SUCCEEDED(frame->WritePixels(size.height, pixels.pitch, pixels.pitch * size.height, pixels.bits)) &&
        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}
#endif

void ReportRequestFirstFrame(HWND hwnd) {
    wchar_t value[40]{};
    if (!GetEnvironmentVariableW(L"PULSE_MENU_REQUEST_QPC", value, 40)) return;
    const auto start = _wcstoi64(value, nullptr, 10);
    if (!start || !IsWindowVisible(hwnd)) return;
    SetEnvironmentVariableW(L"PULSE_MENU_REQUEST_QPC", nullptr);
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    const double submitted = (now.QuadPart - start) * 1000.0 / frequency.QuadPart;
    const HRESULT hr = DwmFlush();
    QueryPerformanceCounter(&now);
    std::printf("[REQUEST_FRAME] submit_ms=%.3f composed_ms=%.3f hr=0x%08X\n", submitted,
        (now.QuadPart - start) * 1000.0 / frequency.QuadPart, static_cast<unsigned>(hr));
}
class MenuFirstFrameTimer {
public:
    explicit MenuFirstFrameTimer(const char* label) : label_(label) {}
    void Visible() const {
        wchar_t value[4]{};
        if (!GetEnvironmentVariableW(L"PULSE_MENU_LATENCY", value, 4) || value[0] != L'1') return;
        const auto submitted = std::chrono::steady_clock::now();
        const HRESULT hr = DwmFlush();
        const auto composed = std::chrono::steady_clock::now();
        std::printf("[FIRST_FRAME] %s submit_ms=%.3f composed_ms=%.3f hr=0x%08X\n", label_,
            std::chrono::duration<double, std::milli>(submitted - start_).count(),
            std::chrono::duration<double, std::milli>(composed - start_).count(), static_cast<unsigned>(hr));
    }
private:
    const char* label_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};
constexpr UINT_PTR kAnimTimer = 1;
constexpr UINT_PTR kMaterialRetryTimer = 2;
constexpr UINT kPresentedMaterialFrame = WM_APP + 0x51;
constexpr wchar_t kMenuClass[] = L"PulseFluentMenu";

// Menu surfaces use physical pixels on 96-DPI bitmaps. Their compositor may
// belong to a logical-DIP window, including the global search popup.
class MenuPixelDpiScope {
public:
    explicit MenuPixelDpiScope(ID2D1DeviceContext* dc) : dc_(dc) {
        dc_->GetDpi(&x_, &y_);
        dc_->SetDpi(96, 96);
    }
    ~MenuPixelDpiScope() { dc_->SetDpi(x_, y_); }
private:
    ID2D1DeviceContext* dc_;
    float x_ = 96, y_ = 96;
};

bool SubmitLayered(HWND hwnd, const auto& surface, POINT dst, BYTE alpha) {
    if (!hwnd || !surface.mem_dc || !surface.bits || !surface.dib) return false;
    HGDIOBJ old = SelectObject(surface.mem_dc, surface.dib);
    if (!old || old == HGDI_ERROR) return false;
    POINT src{};
    SIZE size{surface.w, surface.h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    const BOOL submitted = UpdateLayeredWindow(hwnd, nullptr, &dst, &size, surface.mem_dc, &src, 0, &blend, ULW_ALPHA);
    SelectObject(surface.mem_dc, old);
    return submitted != FALSE;
}

float MeasureWidth(IDWriteFactory2* dwrite, IDWriteTextFormat* format,
                   const std::wstring& text) {
    if (!dwrite || !format || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), format,
                             10000.0f, 100.0f, &layout);
    if (!layout.get()) return 0.0f;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return (std::max)(m.width, m.widthIncludingTrailingWhitespace);
}

// Icon-button strips (glyph swatches) need wider slots and hit targets than
// the tag color dots that share the quick_swatches mechanism.
bool SwatchStripHasGlyphs(const FluentMenuItem& it) {
    for (const auto& s : it.quick_swatches)
        if (!s.glyph.empty()) return true;
    return false;
}

bool HasLayoutTiles(const FluentMenuItem& it) {
    return !it.quick_swatches.empty() && !it.quick_swatches.front().label.empty();
}

SwatchButtonStyle ButtonStyle(const FluentMenuItem& it) {
    return it.quick_swatches.empty() ? SwatchButtonStyle::None
                                     : it.quick_swatches.front().button_style;
}

bool HasLargeButtons(const FluentMenuItem& it) {
    return ButtonStyle(it) != SwatchButtonStyle::None;
}

float SwatchSpacingDip(const FluentMenuItem& it) {
    // Preferred widths for labelled tiles and color pickers. Compact icon
    // actions don't impose a fixed gap or dictate the menu's full width.
    if (ButtonStyle(it) == SwatchButtonStyle::Wide) return 72.0f;
    if (ButtonStyle(it) == SwatchButtonStyle::Narrow) return 52.0f;
    if (HasLayoutTiles(it)) return 94.0f;
    return SwatchStripHasGlyphs(it) ? 32.0f : 28.0f;
}

float SwatchHitRadiusDip(const FluentMenuItem& it) {
    if (ButtonStyle(it) == SwatchButtonStyle::Wide) return 36.0f;
    if (ButtonStyle(it) == SwatchButtonStyle::Narrow) return 26.0f;
    if (HasLayoutTiles(it)) return 44.0f;
    return SwatchStripHasGlyphs(it) ? 26.0f : 13.0f;
}

struct SwatchGeometry {
    float first, step, radius;
    float Center(size_t index) const { return first + step * static_cast<float>(index); }
};

SwatchGeometry LayoutSwatches(const FluentMenuItem& item, float width, float inset, float scale) {
    const float count = static_cast<float>(item.quick_swatches.size());
    const float room = (std::max)(0.0f, width - 24.0f * scale);
    const bool compact_icons = !HasLayoutTiles(item) && SwatchStripHasGlyphs(item);
    const float preferred = compact_icons ?
        std::clamp(width * 0.58f / count, 32.0f * scale, 52.0f * scale) :
        SwatchSpacingDip(item) * scale;
    const float step = (std::min)(preferred, room / count);
    const float radius = (std::min)(SwatchHitRadiusDip(item) * scale,
                                     (std::max)(0.0f, (step - scale) * 0.5f));
    return {inset + (width - step * (count - 1.0f)) * 0.5f, step, radius};
}

// When any row keeps a trailing button (pin, gear) at the card edge, every
// submenu row puts its chevron in the column just left of it, so the arrows
// line up whether or not their own row has a pin (root menu: 泛泰快传 / 更多).
bool HasEdgeButtonColumn(const std::vector<FluentMenuItem>& items) {
    for (const auto& item : items)
        if (item.trailing_command && !item.trailing_on_hover) return true;
    return false;
}

int TrailingCommandAt(const FluentMenuItem* item, float x, float right, float scale) {
    if (!item || !item->enabled || !item->trailing_command) return 0;
    const float edge = fluent::MenuTrailingActionRight(right, scale, !item->children.empty());
    if (x >= edge - (item->trailing_vector_icon != StoreIcon::None ? 24.0f : 30.0f) * scale &&
        x < edge) return item->trailing_command;
    return 0;
}

ComPtr<IDWriteTextFormat> MakeFormat(IDWriteFactory2* dwrite, float size) {
    ComPtr<IDWriteTextFormat> fmt;
    if (!dwrite) return fmt;
    typography::CreateTextFormat(dwrite,
        {typography::FontRole::Text, size, DWRITE_FONT_WEIGHT_NORMAL}, &fmt);
    return fmt;
}

// Root and cascading menus repeatedly measure the same labels on one UI thread.
// Keep their immutable widths, not menu rows or command IDs. Typography changes
// (including language/font scale), DPI, and factory changes invalidate the cache.
class MenuTextMeasurements {
public:
    void Prepare(IDWriteFactory2* factory, float scale) {
        const uint64_t generation = typography::Generation();
        if (factory_.get() == factory && generation_ == generation && scale_ == scale &&
            (!factory || (body_.get() && caption_.get()))) return;
        body_.reset();
        caption_.reset();
        factory_.reset();
        if (factory) { factory->AddRef(); factory_.p = factory; }
        generation_ = generation;
        scale_ = scale;
        body_widths_.clear();
        caption_widths_.clear();
        body_ = MakeFormat(factory, FluentMenuModel::kLabelDip * scale);
        caption_ = MakeFormat(factory, 12.0f * scale);
    }

    float Width(const std::wstring& text, bool caption = false) {
        auto& widths = caption ? caption_widths_ : body_widths_;
        if (const auto found = widths.find(text); found != widths.end()) return found->second;
        const float width = MeasureWidth(factory_.get(), caption ? caption_.get() : body_.get(), text);
        // Menus can contain unbounded search results/paths. Bound retained text,
        // and do not remember failed measurements as permanent zero widths.
        if (width > 0.0f && text.size() <= 512) {
            if (body_widths_.size() + caption_widths_.size() >= 512) {
                body_widths_.clear();
                caption_widths_.clear();
            }
            widths.emplace(text, width);
        }
        return width;
    }
private:
    ComPtr<IDWriteFactory2> factory_;
    ComPtr<IDWriteTextFormat> body_, caption_;
    uint64_t generation_ = 0;
    float scale_ = 0;
    std::unordered_map<std::wstring, float> body_widths_, caption_widths_;
};

MenuTextMeasurements& MenuMeasurements(IDWriteFactory2* factory, float scale) {
    static thread_local MenuTextMeasurements cache;
    cache.Prepare(factory, scale);
    return cache;
}

} // namespace

// ---------------------------------------------------------------------------
// FluentMenuModel
// ---------------------------------------------------------------------------
void FluentMenuModel::SetItems(std::vector<FluentMenuItem> items) {
    items_ = std::move(items);
}

namespace {

// The row of a visible flyout: same label, state and children (with IDs).
bool SameFlyoutRow(const FluentMenuItem& a, const FluentMenuItem& b) {
    if (a.group_tint != b.group_tint || a.group_start != b.group_start || a.group_end != b.group_end ||
        a.primary != b.primary || a.trailing_vector_icon != b.trailing_vector_icon || a.vector_icon != b.vector_icon || a.custom_icon != b.custom_icon || a.text != b.text || a.placement_key != b.placement_key || a.detail != b.detail || a.enabled != b.enabled || a.children.size() != b.children.size())
        return false;
    for (size_t i = 0; i < a.children.size(); ++i) {
        const auto& x = a.children[i];
        const auto& y = b.children[i];
        if (x.command != y.command || !SameFlyoutRow(x, y)) return false;
    }
    return true;
}

bool DisplayEqualItem(const FluentMenuItem& a, const FluentMenuItem& b) {
    if (a.group_tint != b.group_tint || a.group_start != b.group_start || a.group_end != b.group_end ||
        a.primary != b.primary || a.trailing_vector_icon != b.trailing_vector_icon || a.vector_icon != b.vector_icon || a.custom_icon != b.custom_icon || a.text != b.text || a.placement_key != b.placement_key || a.enabled != b.enabled ||
        a.toggle != b.toggle || a.secondary != b.secondary || a.checked != b.checked ||
        a.shortcut_inline != b.shortcut_inline || a.shortcut != b.shortcut || a.badge_text != b.badge_text ||
        a.heading != b.heading || a.match_start != b.match_start ||
        a.match_length != b.match_length || a.accent_glyph != b.accent_glyph ||
        a.separator_after != b.separator_after || a.tooltip != b.tooltip ||
        a.detail != b.detail || a.trailing_glyph != b.trailing_glyph ||
        a.trailing_glyph_always != b.trailing_glyph_always || a.trailing_lit != b.trailing_lit ||
        (a.trailing_command != 0) != (b.trailing_command != 0) ||
        a.children.size() != b.children.size() ||
        a.quick_swatches.size() != b.quick_swatches.size())
        return false;
    for (size_t i = 0; i < a.quick_swatches.size(); ++i) {
        const auto& x = a.quick_swatches[i];
        const auto& y = b.quick_swatches[i];
        if (x.button_style != y.button_style || x.checked != y.checked || x.label != y.label) return false;
    }
    for (size_t i = 0; i < a.children.size(); ++i) {
        if (!DisplayEqualItem(a.children[i], b.children[i])) return false;
    }
    return true;
}

void PatchItemCommands(FluentMenuItem& dest, const FluentMenuItem& src) {
    dest.command = src.command;
    dest.trailing_command = src.trailing_command;
    dest.mnemonic = src.mnemonic;
    // A predicted row gets its app icon when the live answer arrives; the
    // icon does not move anything, so it is patched like the command.
    if (src.icon) dest.icon = src.icon;
    const size_t n = (std::min)(dest.children.size(), src.children.size());
    for (size_t i = 0; i < n; ++i)
        PatchItemCommands(dest.children[i], src.children[i]);
    const size_t ns = (std::min)(dest.quick_swatches.size(), src.quick_swatches.size());
    for (size_t i = 0; i < ns; ++i) {
        dest.quick_swatches[i].command = src.quick_swatches[i].command;
        dest.quick_swatches[i].mnemonic = src.quick_swatches[i].mnemonic;
    }
}

wchar_t UpperKey(wchar_t key) {
    return key ? static_cast<wchar_t>(std::towupper(key)) : 0;
}

} // namespace

bool FluentMenuModel::PatchCommands(const std::vector<FluentMenuItem>& src) {
    if (items_.size() != src.size()) return false;
    for (size_t i = 0; i < items_.size(); ++i)
        if (!DisplayEqualItem(items_[i], src[i])) return false;
    for (size_t i = 0; i < items_.size(); ++i)
        PatchItemCommands(items_[i], src[i]);
    return true;
}

bool FluentMenuModel::PatchInPlace(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite) {
    if (src.size() != items_.size()) return false;
    for (size_t i = 0; i < src.size(); ++i)
        if (src[i].separator_after != items_[i].separator_after ||
            src[i].group_tint != items_[i].group_tint || src[i].heading != items_[i].heading ||
            (src[i].detail.empty() != items_[i].detail.empty() && !(src[i].detail_inline && items_[i].detail_inline))) return false;
    const int height = height_;
    items_ = std::move(src);
    locked_width_ = width_;
    Layout(dwrite, scale_, 0.0f);
    locked_width_ = 0;
    return height_ == height;
}

bool FluentMenuModel::PatchGrow(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite) {
    const size_t shown = items_.size();
    if (shown == 0 || src.size() <= shown) return false;
    for (size_t i = 0; i < shown; ++i)
        if (src[i].group_tint != items_[i].group_tint || src[i].heading != items_[i].heading || src[i].detail.empty() != items_[i].detail.empty()) return false;
    for (size_t i = 0; i + 1 < shown; ++i)
        if (src[i].separator_after != items_[i].separator_after) return false;
    if (items_[shown - 1].separator_after && !src[shown - 1].separator_after) return false;
    const float width = static_cast<float>(width_);
    items_ = std::move(src);
    Layout(dwrite, scale_, width);  // never narrower than shown
    return true;
}

bool FluentMenuModel::Reflow(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite) {
    if (src.empty()) return false;
    items_ = std::move(src);
    locked_width_ = width_;
    Layout(dwrite, scale_, 0.0f);
    locked_width_ = 0;
    return true;
}

void FluentMenuModel::SetRowHeightDip(float dip) {
    row_dip_ = std::clamp(dip, kMinRowDip, kMaxRowDip);
}

void FluentMenuModel::Layout(IDWriteFactory2* dwrite, float scale, float min_width_px) {
    scale_ = std::max(0.25f, scale);
    row_h_ = row_dip_ * scale_;  // theme.row_menu
    pad_v_ = 4.0f * scale_;
    sep_h_ = 5.0f * scale_;
    heading_h_ = std::round(26.0f * scale_);
    // A row with a detail line: label and caption stacked, 16 DIP taller.
    detail_row_h_ = std::round(row_h_ + 16.0f * scale_);

    auto& measurements = MenuMeasurements(dwrite, scale_);

    // Must match DrawMenuItem: inset 6, content pad 10, icon 16, gap 8, pad 10, inset 6.
    const float inset = 6.0f * scale_;
    const float content_pad = 10.0f * scale_;
    const float icon_w = 16.0f * scale_;
    const float icon_gap = 8.0f * scale_;
    const float left_chrome = inset + content_pad + icon_w + icon_gap;
    const float right_chrome = content_pad + inset;
    const float shortcut_gap = 24.0f * scale_;

    inline_label_width_ = 0.0f;
    std::vector<float> row_w;
    row_w.reserve(items_.size());
    float content_w = 160.0f * scale_;
    const bool edge_column = HasEdgeButtonColumn(items_);
    for (const auto& it : items_) {
        const float radio_col = it.radio_group ? 12.0f * scale_ : 0.0f;
        const float text_w = std::ceil(measurements.Width(it.text) + 2.0f * scale_);
        if (it.shortcut_inline && !it.shortcut.empty())
            inline_label_width_ = std::max(inline_label_width_, text_w);
        float w = radio_col + left_chrome + text_w + right_chrome;
        // A detail line may widen the card too, within the same max width below.
        if (!it.detail.empty() || (it.detail_inline && !it.detail_reserve.empty())) {
            float detail_w = it.detail.empty() ? 0.0f : std::ceil(measurements.Width(it.detail, true) + 2.0f * scale_);
            if (it.detail_inline && !it.detail_reserve.empty())
                detail_w = (std::max)(detail_w, std::ceil(measurements.Width(it.detail_reserve, true) + 2.0f * scale_));
            w = it.detail_inline ? w + 8.0f * scale_ + detail_w
                                 : (std::max)(w, radio_col + left_chrome + detail_w + right_chrome);
        }
        if (it.trailing_command && !(it.trailing_on_hover && !it.shortcut.empty())) w += 32.0f * scale_;
        if (it.toggle) w += 52.0f * scale_;
        if (!it.children.empty()) w += (fluent::kMenuChevronWidthDip + fluent::kMenuChevronGapDip) * scale_; // 22px chevron column + 4px gap
        if (!it.children.empty() && !it.trailing_command && edge_column) w += fluent::kMenuPinnedChevronInsetDip * scale_;
        if (it.children.empty() && !it.badge_text.empty()) {
            w += shortcut_gap + measurements.Width(it.badge_text, true) + 14.0f * scale_;
        } else if (!it.shortcut.empty()) {
            // DrawMenuItem keeps >= 80dip for the label plus an 8dip gap before
            // the shortcut column; reserve the same here, or a short label
            // ("文件夹") makes the card too narrow and "Ctrl+Shift+N" ellipsizes.
            // The 8dip slack covers LumaText ink running past the DWrite advance.
            w += (std::max)(shortcut_gap, 88.0f * scale_ - text_w) +
                 measurements.Width(it.shortcut, true) + 8.0f * scale_;
        }
        if (!it.quick_swatches.empty())
            w = (std::max)(w, (24.0f + SwatchSpacingDip(it) *
                               static_cast<float>(it.quick_swatches.size())) * scale_);
        row_w.push_back(it.quick_swatches.empty() ? w : 0.0f);
        content_w = (std::max)(content_w, w);
    }
    // Context menus stay compact; a long undo/file name ellipsizes instead of
    // stretching the flyout. Command palette passes a larger min_width_px.
    // Transient pin-state captions are measured but must not lift the cap.
    const float max_w = (std::max)(min_width_px, 320.0f * scale_);
    const bool grouped = std::any_of(items_.begin(), items_.end(), [](const FluentMenuItem& item) {
        return item.group_tint || item.primary;
    });
    // The extension menu design has a fixed 264 DIP card; detail text ellipsizes.
    // Explicit palette minimums and an already-locked live menu width still win.
    const float desired_width = grouped ? 264.0f * scale_ : (std::min)(content_w, max_w);
    width_ = locked_width_ > 0
        ? locked_width_
        : (int)std::ceil((std::max)(min_width_px, desired_width));
    truncated_.assign(items_.size(), 0);
    for (size_t i = 0; i < row_w.size(); ++i)
        truncated_[i] = row_w[i] > static_cast<float>(width_) + 0.5f ? 1 : 0;

    const float inline_space = std::max(0.0f, static_cast<float>(width_) -
        left_chrome - right_chrome - shortcut_gap);
    inline_label_width_ = std::min({inline_label_width_, 240.0f * scale_, inline_space * 0.4f});

    float h = pad_v_ * 2.0f;
    for (const auto& it : items_) {
        h += ButtonStyle(it) == SwatchButtonStyle::Segment ? 36.0f * scale_
            : HasLargeButtons(it) ? 62.0f * scale_
           : HasLayoutTiles(it) ? 72.0f * scale_ : it.heading ? heading_h_ : it.group_tint ? (it.detail.empty() ? 32.0f : 46.0f) * scale_ : it.detail.empty() || it.detail_inline ? row_h_ : detail_row_h_;
        if (it.separator_after) h += sep_h_;
    }
    height_ = (int)std::ceil(h);
}

const FluentMenuItem* FluentMenuModel::At(int i) const {
    return (i >= 0 && i < (int)items_.size()) ? &items_[i] : nullptr;
}

bool FluentMenuModel::Truncated(int i) const {
    return i >= 0 && i < (int)truncated_.size() && truncated_[static_cast<size_t>(i)] != 0;
}

float FluentMenuModel::RowHeightPx(int i) const {
    const FluentMenuItem* it = At(i);
    return it && ButtonStyle(*it) == SwatchButtonStyle::Segment ? 36.0f * scale_
        : it && HasLargeButtons(*it) ? 62.0f * scale_
        : it && HasLayoutTiles(*it) ? 72.0f * scale_ : it && it->heading ? heading_h_
        : it && it->group_tint ? (it->detail.empty() ? 32.0f : 46.0f) * scale_
        : it && !it->detail.empty() && !it->detail_inline ? detail_row_h_ : row_h_;
}

float FluentMenuModel::RowTopPx(int i) const {
    float y = pad_v_;
    for (int k = 0; k < i && k < (int)items_.size(); ++k) {
        y += RowHeightPx(k);
        if (items_[k].separator_after) y += sep_h_;
    }
    return y;
}

int FluentMenuModel::HitTestRow(float y_px) const {
    float y = pad_v_;
    for (int i = 0; i < (int)items_.size(); ++i) {
        const float row = RowHeightPx(i);
        if (y_px >= y && y_px < y + row) return items_[i].heading && !items_[i].trailing_command ? -1 : i;
        y += row;
        if (items_[i].separator_after) {
            if (y_px >= y && y_px < y + sep_h_) return -1; // dead zone
            y += sep_h_;
        }
    }
    return -1;
}

wchar_t MenuItemMnemonic(const FluentMenuItem& item) {
    if (item.mnemonic) return UpperKey(item.mnemonic);
    // "编辑(E)" / "打开方式(H)...": shell32's CJK "(&X)" after CleanMenuText.
    std::wstring_view text = item.text;
    while (!text.empty() && (text.back() == L'.' || text.back() == L'\x2026' || text.back() == L' '))
        text.remove_suffix(1);
    if (text.size() < 3) return 0;
    const wchar_t open = text[text.size() - 3];
    const wchar_t key = text[text.size() - 2];
    const wchar_t close = text.back();
    if (!((open == L'(' && close == L')') || (open == L'\xFF08' && close == L'\xFF09'))) return 0;
    const bool ascii_key = (key >= L'A' && key <= L'Z') || (key >= L'a' && key <= L'z') ||
                           (key >= L'0' && key <= L'9');
    return ascii_key ? UpperKey(key) : 0;
}

std::vector<MenuMnemonicTarget> FindMenuMnemonic(const std::vector<FluentMenuItem>& items,
                                                 wchar_t key_a, wchar_t key_b) {
    const wchar_t a = UpperKey(key_a);
    const wchar_t b = UpperKey(key_b);
    auto matches = [&](wchar_t key) { return key != 0 && (key == a || key == b); };
    std::vector<MenuMnemonicTarget> out;
    for (size_t i = 0; i < items.size(); ++i) {
        const FluentMenuItem& item = items[i];
        if (!item.enabled) continue;
        if ((item.command != 0 || (item.heading && item.trailing_command) || !item.children.empty()) && matches(MenuItemMnemonic(item)))
            out.push_back({ static_cast<int>(i), -1 });
        for (size_t s = 0; s < item.quick_swatches.size(); ++s) {
            const FluentMenuSwatch& swatch = item.quick_swatches[s];
            if (swatch.command != 0 && matches(UpperKey(swatch.mnemonic)))
                out.push_back({ static_cast<int>(i), static_cast<int>(s) });
        }
    }
    return out;
}

size_t NextMenuMnemonicTarget(const std::vector<MenuMnemonicTarget>& targets, int row,
                              int swatch) {
    for (size_t i = 0; i < targets.size(); ++i) {
        if (targets[i].row > row || (targets[i].row == row && targets[i].swatch > swatch))
            return i;
    }
    return 0;
}

int FluentMenuModel::NextEnabled(int from, int dir) const {
    if (items_.empty()) return -1;
    int n = (int)items_.size();
    int i = from;
    for (int step = 0; step < n; ++step) {
        i += dir > 0 ? 1 : -1;
        if (i < 0) i = n - 1;
        if (i >= n) i = 0;
        if (items_[i].enabled && (!items_[i].heading || items_[i].trailing_command)) return i;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// FluentMenu window
// ---------------------------------------------------------------------------
FluentMenu::SubmenuState::~SubmenuState() {
    if (hwnd) { SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); DestroyWindow(hwnd); }
    if (surf.dib) DeleteObject(surf.dib);
    if (surf.mem_dc) DeleteDC(surf.mem_dc);
}

FluentMenu::~FluentMenu() {
    HideSubWindow();
    sub_ = &first_sub_;
    deeper_subs_.clear();
    if (tooltip_) DestroyWindow(tooltip_);
    HideFilterEdit();
    if (edit_) {
        filter_lead_.clear();
        ApplyFilterLead();
        DestroyWindow(edit_);
        edit_ = nullptr;
    }
    if (edit_font_) { DeleteObject(edit_font_); edit_font_ = nullptr; }
    if (edit_brush_) { DeleteObject(edit_brush_); edit_brush_ = nullptr; }
    if (hwnd_) DestroyWindow(hwnd_);
    if (surf_.dib) DeleteObject(surf_.dib);
    if (surf_.mem_dc) DeleteDC(surf_.mem_dc);
    if (tip_surf_.dib) DeleteObject(tip_surf_.dib);
    if (tip_surf_.mem_dc) DeleteDC(tip_surf_.mem_dc);
}

namespace {

UINT OwnerDpiForWindow(HWND owner) noexcept {
    return (owner && IsWindow(owner)) ? compat::WindowDpi(owner) : 0;
}

} // namespace

bool FluentMenu::Create(HWND owner, Compositor* compositor, float scale) {
    if (compositor_ != compositor) icon_bitmaps_.clear();
    owner_ = owner;
    compositor_ = compositor;
    painter_.SetCompositor(compositor);
    SetScale(scale);
    return EnsureWindow();
}

void FluentMenu::ApplyScale(float scale, UINT dpi) {
    const float resolved = (std::max)(0.25f, scale);
    scale_dpi_ = dpi;
    if (std::abs(scale_ - resolved) <= 0.001f) {
        painter_.SetScale(scale_);
        return;
    }
    scale_ = resolved;
    painter_.SetScale(scale_);
    icon_bitmaps_.clear();
    surf_.plate.reset();
    first_sub_.surf.plate.reset();
    for (const auto& state : deeper_subs_) state->surf.plate.reset();
    UpdateTooltip(-1);
}

void FluentMenu::SetScale(float scale) {
    ApplyScale(scale, OwnerDpiForWindow(owner_));
}

HMONITOR FluentMenu::TargetMonitor(POINT screen_pt) const noexcept {
    if (dropdown_) {
        const POINT center{
            dropdown_rect_.left + (dropdown_rect_.right - dropdown_rect_.left) / 2,
            dropdown_rect_.top + (dropdown_rect_.bottom - dropdown_rect_.top) / 2
        };
        return MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    }
    if (anchor_to_rect_) {
        const POINT center{
            anchor_rect_.left + (anchor_rect_.right - anchor_rect_.left) / 2,
            anchor_rect_.top + (anchor_rect_.bottom - anchor_rect_.top) / 2
        };
        return MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    }
    if (top_center_ && owner_) {
        return MonitorFromWindow(owner_, MONITOR_DEFAULTTONEAREST);
    }
    return MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST);
}

void FluentMenu::SyncScaleForMonitor(HMONITOR monitor) {
    if (!monitor || scale_dpi_ == 0) return;
    const UINT target_dpi = compat::MonitorDpi(monitor);
    if (target_dpi >= 24 && target_dpi != scale_dpi_) {
        ApplyScale(static_cast<float>(target_dpi) / 96.0f, target_dpi);
    }
}

void FluentMenu::SetTheme(bool dark, D2D1_COLOR_F accent) {
    if (dark_ != dark || accent_.r != accent.r || accent_.g != accent.g ||
        accent_.b != accent.b || accent_.a != accent.a) icon_bitmaps_.clear();
    dark_ = dark;
    accent_ = accent;
}

void FluentMenu::SetRowHeightDip(float dip) {
    model_.SetRowHeightDip(dip);
    sub_->model.SetRowHeightDip(dip);
}

namespace {

// Native menus take letters as access keys even while a Chinese or Japanese
// IME is on: the IME never sees them, so no candidate window pops up behind
// the menu. A command menu has nothing to type into, so for its lifetime the
// input context is detached from the window keeping keyboard focus and from
// the menu itself (a click focuses it), then handed back unchanged.
class ImeSuspension {
public:
    ImeSuspension(HWND focus, HWND menu) : focus_(focus), menu_(menu) {
        if (focus_ && focus_ != menu_) saved_ = ImmAssociateContext(focus_, nullptr);
        if (menu_) ImmAssociateContextEx(menu_, nullptr, 0);
    }
    ~ImeSuspension() {
        if (menu_ && IsWindow(menu_)) ImmAssociateContextEx(menu_, nullptr, IACE_DEFAULT);
        if (focus_ && focus_ != menu_ && IsWindow(focus_)) ImmAssociateContext(focus_, saved_);
    }
    ImeSuspension(const ImeSuspension&) = delete;
    ImeSuspension& operator=(const ImeSuspension&) = delete;

private:
    HWND focus_ = nullptr;
    HWND menu_ = nullptr;
    HIMC saved_ = nullptr;
};

} // namespace

bool FluentMenu::EnsurePresentationWindow(bool native) {
    if (hwnd_ && ((GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) == native)
        return true;
    // NOREDIRECTIONBITMAP is a creation-time property; SetWindowLong drops it.
    HideSubWindow();
    deeper_subs_.clear();
    sub_ = &first_sub_;
    first_sub_.surf.native.Reset();
    if (first_sub_.hwnd) DestroyWindow(first_sub_.hwnd);
    first_sub_.hwnd = nullptr;
    surf_.native.Reset();
    for (auto* surface : {&surf_, &first_sub_.surf}) {
        if (surface->dib) DeleteObject(surface->dib);
        surface->dib = nullptr;
        surface->bits = nullptr;
        surface->w = surface->h = 0;
    }
    // The old popup owns both windows. Keep neither HWND after switching
    // layered/DComp modes, even if Windows reuses its handle immediately.
    UpdateTooltip(-1);
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = tooltip_ = edit_ = nullptr;
    filter_parent_painted_ = false;
    const bool requested = native_acrylic_requested_;
    native_acrylic_requested_ = native;
    const bool created = EnsureWindow();
    native_acrylic_requested_ = requested;
    return created;
}

bool FluentMenu::EnsureWindow() {
    if (hwnd_) return true;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MenuWndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kMenuClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!GetClassInfoExW(inst, kMenuClass, &wc)) RegisterClassExW(&wc);
    hwnd_ = CreateWindowExW((native_acrylic_requested_ ? WS_EX_NOREDIRECTIONBITMAP : WS_EX_LAYERED) |
                            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                            kMenuClass, L"PulseMenu", WS_POPUP,
                            0, 0, 10, 10, owner_, nullptr, inst, this);
    return hwnd_ != nullptr;
}

LRESULT CALLBACK FluentMenu::MenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<FluentMenu*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<FluentMenu*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    SubmenuState* previous_sub = self->sub_;
    struct RestoreSubmenu {
        SubmenuState*& selected;
        SubmenuState* previous;
        ~RestoreSubmenu() { selected = previous; }
    } restore{self->sub_, previous_sub};
    self->sub_ = &self->first_sub_;
    bool is_sub = hwnd == self->first_sub_.hwnd;
    for (const auto& state : self->deeper_subs_) {
        if (hwnd == state->hwnd) { self->sub_ = state.get(); is_sub = true; break; }
    }
#if defined(PULSE_PICKER_JUMP_UI_TEST_HOOKS)
    if (msg == WM_PAINT) {
        if (const auto path = static_cast<const wchar_t*>(RemovePropW(hwnd, L"Pulse.PickerTestSnapshot"))) {
            auto& surface = is_sub ? self->sub_->surf : self->surf_;
            if (self->compositor_) SaveOwnedMenuBitmap(self->compositor_->Dc(), surface.target.get(), path);
        }
    }
#endif
    Surface& surface = is_sub ? self->sub_->surf : self->surf_;
    switch (msg) {
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (ScreenToClient(hwnd, &pt) && !surface.Contains(pt)) return HTTRANSPARENT;
        break;
    }
    case WM_NCDESTROY:
        if (!is_sub) self->material_retry_pending_ = false;
        break;
    case kPresentedMaterialFrame:
    case WM_TIMER:
        if (msg == kPresentedMaterialFrame || wParam == kMaterialRetryTimer) {
            KillTimer(hwnd, kMaterialRetryTimer);
            self->material_retry_pending_ = false;
            if (self->open_ && !self->animating_out_) {
                if (self->Render()) self->Present(self->present_alpha_, self->present_offset_);
                SubmenuState* const prev_sub = self->sub_;
                if (self->first_sub_.hwnd && IsWindowVisible(self->first_sub_.hwnd)) {
                    self->sub_ = &self->first_sub_;
                    if (self->RenderSub()) self->PresentSub(255);
                }
                for (const auto& sub : self->deeper_subs_) {
                    if (sub->hwnd && IsWindowVisible(sub->hwnd)) {
                        self->sub_ = sub.get();
                        if (self->RenderSub()) self->PresentSub(255);
                    }
                }
                self->sub_ = prev_sub ? prev_sub : &self->first_sub_;
            }
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (self->activate_on_open_ && !is_sub && LOWORD(wParam) != WA_INACTIVE)
            self->activation_confirmed_ = true;
        break;
    case WM_CANCELMODE:
        if (self->activate_on_open_) {
            self->result_ = 0;
            self->open_ = false;
        }
        break;
    case WM_MOUSEWHEEL:
        if (is_sub) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            const int steps = delta / WHEEL_DELTA;
            if (delta && self->ScrollSubRows(steps ? -steps * 3 : delta > 0 ? -1 : 1) &&
                self->RenderSub()) self->PresentSub(255);
            return 0;
        }
        if (!is_sub && self->Scrollable()) {
            const int notches = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
            const int rows = notches != 0 ? -notches * 3
                : (GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? -1 : 1); // high-resolution wheels
            if (self->ScrollRows(rows) && self->Render())
                self->Present(self->present_alpha_, self->present_offset_);
            return 0;
        }
        break;
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (!is_sub && self->drag_row_ >= 0 && (wParam & MK_LBUTTON)) {
            if (std::hypot(static_cast<float>(pt.x - self->drag_start_.x),
                           static_cast<float>(pt.y - self->drag_start_.y)) >= 6.0f * self->scale_) {
                if (self->reorder_fn_) {
                    self->reordering_ = true;
                    self->OnMouse(pt, false);
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return 0;
                }
                self->dragged_command_ = self->model_.Items()[static_cast<size_t>(self->drag_row_)].drag_command;
                self->drag_point_ = pt;
                ClientToScreen(hwnd, &self->drag_point_);
                self->drag_row_ = -1;
                if (GetCapture() == hwnd) ReleaseCapture();
                self->result_ = 0;
                self->Dismiss();
                return 0;
            }
        }
        if (is_sub) {
            if (self->sub_->bar_drag) {
                if (self->SubBarDrag(static_cast<float>(pt.y)) && self->RenderSub())
                    self->PresentSub(255);
            } else {
                const bool hot = fluent::ScrollbarHitTest(self->SubBarSpec(),
                    static_cast<float>(pt.x), static_cast<float>(pt.y));
                const bool changed = hot != self->sub_->bar_hot;
                self->sub_->bar_hot = hot;
                if (hot) {
                    self->sub_->hover = self->sub_->hover_swatch = self->sub_->pending_row = -1;
                } else {
                    self->OnSubMouse(pt, false);
                }
                if (changed && self->RenderSub()) self->PresentSub(255);
            }
        } else if (self->bar_drag_) {
            if (self->BarDrag(static_cast<float>(pt.y)) && self->Render())
                self->Present(self->present_alpha_, self->present_offset_);
        } else {
            self->bar_hot_ = fluent::ScrollbarHitTest(self->BarSpec(),
                static_cast<float>(pt.x), static_cast<float>(pt.y));
            if (!self->bar_hot_) {
                self->OnMouse(pt, false);
            } else {
                // The bar sits over the rows' right edge: no row under it.
                self->sub_pending_row_ = -1;
                self->UpdateTooltip(-1);
                if (self->hover_row_ >= 0) self->UpdateHover(-1);
            }
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        surface.press = {};
        self->UpdateTooltip(-1);
        if (is_sub) {
            if (self->sub_->hover != -1 || (self->sub_->bar_hot && !self->sub_->bar_drag)) {
                self->sub_->hover = -1;
                self->sub_->hover_swatch = -1;
                if (!self->sub_->bar_drag) self->sub_->bar_hot = false;
                if (self->RenderSub()) self->PresentSub(255);
            }
        } else {
            // Keep the flyout: the pointer may be crossing onto it.
            if (!self->bar_drag_) self->bar_hot_ = false;
            self->UpdateHover(-1);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (!surface.Contains(point)) return 0;
        if (is_sub && self->SubBarPress(static_cast<float>(GET_X_LPARAM(lParam)),
                                      static_cast<float>(GET_Y_LPARAM(lParam)))) {
            SetCapture(hwnd);
            if (self->RenderSub()) self->PresentSub(255);
        }
        if (!is_sub) {
            self->OnMouse(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, false);
            if (self->hover_row_ >= 0 && self->model_.Items()[static_cast<size_t>(self->hover_row_)].drag_command) {
                self->drag_row_ = self->hover_row_;
                self->drag_start_ = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                SetCapture(hwnd);
            }
            SetFocus(self->external_edit_ ? self->external_edit_ : self->edit_ ? self->edit_ : hwnd);
            if (self->BarPress(static_cast<float>(GET_X_LPARAM(lParam)), static_cast<float>(GET_Y_LPARAM(lParam)))) {
                SetCapture(hwnd);
                if (self->Render()) self->Present(self->present_alpha_, self->present_offset_);
            }
        }
        if (!self->open_ || self->animating_out_ || !self->painter_.Glass().Active() ||
            (is_sub ? self->sub_->bar_drag : self->bar_drag_)) return 0;
        if (is_sub) self->OnSubMouse(point, false);
        const auto& rows = is_sub ? self->sub_->model : self->model_;
        const int row = is_sub ? self->sub_->hover : self->hover_row_;
        const auto* item = rows.At(row);
        if (item && item->enabled) {
            self->UpdateTooltip(-1);
            const float x = static_cast<float>(point.x);
            const float edge = static_cast<float>(self->ShadowMargin() + rows.WidthPx());
            surface.press = {row, self->HitTestSwatch(rows, row, x),
                             TrailingCommandAt(item, x, edge, self->scale_) != 0};
            if (is_sub) {
                if (self->RenderSub()) self->PresentSub(255);
            } else if (self->Render()) self->Present(self->present_alpha_, self->present_offset_);
        }
        return 0; // Draw only. As before, the release decides which command to invoke.
    }
    case WM_RBUTTONUP: {
        // 右键一行: the owner's row popover (固定 / 隐藏 / 在设置中查看).
        if (!self->row_menu_fn_ || !self->open_ || self->animating_out_) return 0;
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (!surface.Contains(pt)) return 0;
        int context = 0;
        if (is_sub) {
            const float y = static_cast<float>(pt.y) - static_cast<float>(self->ShadowMargin());
            const int row = y >= 0 && y < self->sub_->viewport_px
                ? self->sub_->model.HitTestRow(y + self->sub_->scroll_y) : -1;
            if (const FluentMenuItem* it = self->sub_->model.At(row)) context = it->context_command;
        } else {
            const float y = static_cast<float>(pt.y) - static_cast<float>(self->ShadowMargin()) - self->FilterHeaderPx();
            const int row = y >= 0 && y < self->BodyHeightPx() ? self->model_.HitTestRow(y + self->scroll_y_) : -1;
            if (const FluentMenuItem* it = self->model_.At(row)) context = it->context_command;
        }
        if (context == 0) return 0;
        // The row popover can pin/hide the same row as its trailing button.
        // Its descendants must not hold the parent layout frozen while it runs.
        if (is_sub) self->CloseSubmenusFrom(self->SubmenuDepth() + 1);
        else self->HideSubWindow();
        ClientToScreen(hwnd, &pt);
        const int command = self->row_menu_fn_(context, pt);
        if (command != 0 && self->open_) {
            self->result_ = command;
            self->Dismiss();
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        surface.press = {};
        if (!is_sub && self->reorder_fn_ && reinterpret_cast<HWND>(lParam) != hwnd) {
            self->drag_row_ = -1;
            self->reordering_ = false;
        }
        if (is_sub && reinterpret_cast<HWND>(lParam) != hwnd) self->sub_->bar_drag = false;
        if (!is_sub && self->bar_drag_ && reinterpret_cast<HWND>(lParam) != hwnd) self->BarRelease();
        break;
    case WM_LBUTTONUP: {
        const bool pressed = surface.press.row >= 0;
        surface.press = {};
        if (is_sub && self->sub_->bar_drag) {
            self->sub_->bar_drag = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (self->reordering_ && self->reorder_fn_) {
            self->reordering_ = false;
            const auto* from = self->model_.At(self->drag_row_);
            self->drag_row_ = -1;
            const float y = static_cast<float>(pt.y - self->ShadowMargin()) - self->FilterHeaderPx();
            const auto* to = y >= 0 && y < self->BodyHeightPx() && pt.x >= self->ShadowMargin() &&
                pt.x < self->ShadowMargin() + self->model_.WidthPx()
                ? self->model_.At(self->model_.HitTestRow(y + self->scroll_y_)) : nullptr;
            const int source = from ? from->drag_command : 0;
            const int dest = to ? to->drag_command : 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (source && dest && source != dest) self->reorder_fn_(source, dest);
            return 0;
        }
        self->drag_row_ = -1;
        if (GetCapture() == hwnd && !self->bar_drag_) ReleaseCapture();
        if (!is_sub && self->bar_drag_) {
            // A scrollbar drag ends here; it never invokes the row below.
            self->BarRelease();
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        auto* const pressed_level = self->sub_;
        if (surface.Contains(pt)) {
            if (is_sub) self->OnSubMouse(pt, true);
            else self->OnMouse(pt, true);
        }
        if (pressed && self->open_ && !self->animating_out_) {
            // A pin can keep this same level open after handling the click.
            if (is_sub) {
                self->sub_ = pressed_level;
                if (pressed_level->parent_row >= 0 && self->RenderSub()) self->PresentSub(255);
            } else if (self->Render()) self->Present(self->present_alpha_, self->present_offset_);
        }
        return 0;
    }
    case WM_MOUSEACTIVATE:
        if (self->external_edit_) return MA_NOACTIVATE;
        if (self->filter_fn_) {
            SetFocus(self->edit_ ? self->edit_ : hwnd);
            return MA_ACTIVATE;
        }
        break;
    case WM_PAINT:
        if (!is_sub && self->filter_parent_painted_ && self->filter_fn_ && !self->external_edit_) {
            // The native edit invalidates its parent for caret/selection and
            // IME updates. Consume the region even if rendering fails.
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            if (self->open_ && !self->animating_out_ && self->Render())
                self->Present(self->present_alpha_, self->present_offset_);
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT: {
        if (self->filter_parent_painted_ && reinterpret_cast<HWND>(lParam) == self->edit_) {
            const auto& c = self->filter_painted_ink_;
            const auto to_byte = [](float v) { return static_cast<BYTE>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); };
            if (SetEditRasterMatte(self->edit_, reinterpret_cast<HDC>(wParam),
                                  RGB(to_byte(c.r), to_byte(c.g), to_byte(c.b))))
                return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
        }
        const bool dark = self->dark_;
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, EditTextColor(dark));
        SetBkColor(hdc, EditBackColor(dark));
        if (!self->edit_brush_) {
            self->edit_brush_ = CreateSolidBrush(dark ? RGB(30, 30, 30) : RGB(255, 255, 255));
        }
        return reinterpret_cast<LRESULT>(EditBackBrush(self->edit_brush_));
    }
    case WM_COMMAND:
        if (HIWORD(wParam) == EN_CHANGE && self->edit_ &&
            reinterpret_cast<HWND>(lParam) == self->edit_) {
            self->SyncFilterFromEdit();
            return 0;
        }
        break;
    case WM_CHAR:
        if (self->HandleFilterKey(msg, wParam)) return 0;
        break;
    case WM_GETDLGCODE:
        if (self->filter_fn_) return DLGC_WANTCHARS | DLGC_WANTARROWS | DLGC_WANTALLKEYS;
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_DPICHANGED: {
        // Hidden/closing popups are already sized for TargetMonitor in TrackPopup;
        // ignore suggested rects sent while moving the hidden window across monitors.
        if (is_sub || !self->open_ || self->animating_out_) return 0;
        const UINT dpi = HIWORD(wParam);
        const float next_scale = static_cast<float>(dpi) / 96.0f;
        if (dpi >= 24 && (dpi != self->scale_dpi_ || std::abs(self->scale_ - next_scale) > 0.001f)) {
            self->HideSubWindow();
            self->ApplyScale(next_scale, dpi);
            const float minW = self->filter_fn_
                ? (self->filter_min_width_ > 0.0f ? self->filter_min_width_ : 440.0f) * self->scale_
                : self->dropdown_
                    ? static_cast<float>(self->dropdown_rect_.right - self->dropdown_rect_.left)
                    : 0.0f;
            if (self->compositor_)
                self->model_.Layout(self->compositor_->DwriteFactory(), self->scale_, minW);
            self->LayoutWindow(self->popup_pt_);
            if (self->filter_fn_ && self->edit_ && !self->external_edit_) {
                self->EnsureFilterEdit();
                self->PlaceFilterEdit(self->present_offset_);
            }
            if (self->Render()) self->Present(self->present_alpha_, self->present_offset_);
        }
        return 0;
    }
    case WM_APP:
        if (self->open_ && !self->animating_out_) self->RefreshFilter();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

float FluentMenu::BodyHeightPx() const {
    if (overflow_) return body_limit_px_;
    if (max_visible_rows_ <= 0) return static_cast<float>(model_.HeightPx());
    return std::min(body_limit_px_ > 0 ? body_limit_px_ : static_cast<float>(model_.HeightPx()),
        model_.RowTopPx(std::min(max_visible_rows_, model_.Count())) + 4.0f * scale_);
}

float FluentMenu::ViewportPx() const {
    return std::max(0.0f, BodyHeightPx());
}

float FluentMenu::MaxScrollPx() const {
    return std::max(0.0f, static_cast<float>(model_.HeightPx()) - ViewportPx());
}

void FluentMenu::ApplyHeightLimit(float available_px) {
    overflow_ = false;
    if (max_visible_rows_ > 0) {
        body_limit_px_ = std::max(model_.RowHeightPx(), available_px);
    } else if (static_cast<float>(model_.HeightPx()) > available_px) {
        // Taller than the work area (#67): keep the card on screen and scroll
        // the rows under the shared scrollbar.
        overflow_ = true;
        body_limit_px_ = std::max(available_px, model_.RowHeightPx());
    } else {
        body_limit_px_ = 0.0f;
    }
    scroll_y_ = std::clamp(scroll_y_, 0.0f, MaxScrollPx());
}

bool FluentMenu::ScrollTo(float y) {
    const float clamped = std::clamp(y, 0.0f, MaxScrollPx());
    if (std::abs(clamped - scroll_y_) < 0.01f) return false;
    scroll_y_ = clamped;
    // Rows moved under the pointer: drop the hover, its tooltip and a flyout
    // that was anchored to a row which is somewhere else now.
    if (sub_->parent_row >= 0) HideSubWindow();
    hover_row_ = -1;
    hover_swatch_ = -1;
    UpdateTooltip(-1);
    return true;
}

bool FluentMenu::ScrollRows(int rows) {
    if (rows == 0 || model_.Count() == 0) return false;
    // First row whose top is at or below the viewport top; a half-hidden row
    // above it is the one a step up reveals.
    // Scrolled rows sit flush with the top; only the very top keeps
    // the menu's leading padding.
    int first = model_.Count() - 1;
    for (int i = 0; i < model_.Count(); ++i) {
        if (model_.RowTopPx(i) >= scroll_y_ - 0.5f) {
            first = i;
            break;
        }
    }
    const int target = std::clamp(first + rows, 0, model_.Count() - 1);
    return ScrollTo(target == 0 ? 0.0f : model_.RowTopPx(target));
}

fluent::ScrollbarSpec FluentMenu::BarSpec() const {
    fluent::ScrollbarSpec bar;
    const float top = static_cast<float>(ShadowMargin()) + FilterHeaderPx();
    const float right = static_cast<float>(ShadowMargin() + model_.WidthPx()) - 2.0f * scale_;
    bar.viewport = D2D1::RectF(right - 12.0f * scale_, top + 4.0f * scale_,
                               right, top + BodyHeightPx() - 4.0f * scale_);
    bar.offset = scroll_y_;
    bar.viewport_extent = ViewportPx();
    bar.content_extent = static_cast<float>(model_.HeightPx());
    bar.expand_progress = bar_fade_.Expand();
    bar.opacity = bar_fade_.Opacity();
    bar.enabled = Scrollable() && MaxScrollPx() > 0.0f;
    return bar;
}

bool FluentMenu::BarPress(float x, float y) {
    const fluent::ScrollbarSpec bar = BarSpec();
    if (!fluent::ScrollbarHitTest(bar, x, y)) return false;
    const D2D1_RECT_F thumb = fluent::ScrollbarThumbRect(bar, scale_);
    bar_grab_ = fluent::ScrollbarGrabOffset(thumb.top, thumb.bottom - thumb.top, y);
    bar_drag_ = true;
    bar_hot_ = true;
    sub_pending_row_ = -1;
    UpdateTooltip(-1);
    hover_row_ = -1;
    BarDrag(y);   // a press on the track jumps the thumb there
    return true;
}

bool FluentMenu::BarDrag(float y) {
    if (!bar_drag_) return false;
    const fluent::ScrollbarSpec bar = BarSpec();
    const D2D1_RECT_F thumb = fluent::ScrollbarThumbRect(bar, scale_);
    return ScrollTo(fluent::ScrollbarDragOffset(bar.viewport.top, bar.viewport.bottom - bar.viewport.top,
                                                thumb.bottom - thumb.top, MaxScrollPx(), y, bar_grab_));
}

void FluentMenu::BarRelease() {
    bar_drag_ = false;
}

bool FluentMenu::TickBar() {
    const uint64_t now = ::pulse::ui::motion::NowMs();
    bar_fade_.KeepVisible(true);
    bar_fade_.SetHot(bar_hot_ || bar_drag_, now);
    if (bar_fade_.Tick(now) && Render()) Present(present_alpha_, present_offset_);
    return bar_fade_.Moving(now);
}

// Use a different work area only for an optical session with a usable local
// source. Invisible shadow pixels may hang outside it; the sampled card may not.
static bool FitOwnerWork(HWND owner, POINT anchor, int width, int margin, float row, RECT& work) {
    RECT client{}, visible{};
    if (!owner || !GetClientRect(owner, &client)) return false;
    MapWindowPoints(owner, nullptr, reinterpret_cast<POINT*>(&client), 2);
    if (!IntersectRect(&visible, &work, &client) || !PtInRect(&visible, anchor) ||
        visible.right - visible.left < width - 2 * margin || visible.bottom - visible.top < 3*row) return false;
    InflateRect(&visible, margin, margin);
    work = visible;
    return true;
}

void FluentMenu::LayoutWindow(POINT screen_pt) {
    int w = model_.WidthPx() + ShadowMargin() * 2;
    int h = static_cast<int>(std::ceil(BodyHeightPx())) + (int)FilterHeaderPx() + ShadowMargin() * 2;

    HMONITOR mon = TargetMonitor(screen_pt);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    const POINT anchor = dropdown_ ? POINT{dropdown_rect_.left,dropdown_rect_.bottom-1} :
        anchor_to_rect_ ? POINT{anchor_rect_.left,anchor_rect_.bottom-1} : screen_pt;
    const bool owner_work = !native_acrylic_active_ && material_tracking_ &&
        FitOwnerWork(owner_, anchor, w, ShadowMargin(), model_.RowHeightPx(), mi.rcWork);
    float available = static_cast<float>(mi.rcWork.bottom - mi.rcWork.top - ShadowMargin() * 2);
    if (owner_work && !dropdown_ && !top_center_) {
        // A scrolling context menu should not cover its opening mouse point
        // just to expose more rows. Prefer downward; flip when the space above
        // is greater and the full list doesn't fit below.
        const int top = anchor_to_rect_ ? anchor_rect_.top - ShadowMargin() : screen_pt.y;
        const int bottom = anchor_to_rect_ ? anchor_rect_.bottom + int(4*scale_) - ShadowMargin() : screen_pt.y;
        const float side = static_cast<float>(std::max(mi.rcWork.bottom - bottom, top - mi.rcWork.top));
        available = std::min(available, side - 2*ShadowMargin());
    }
    if (dropdown_) {
        // A tall control menu must scroll beside its anchor, not clamp across
        // the button and turn a second click/release into a menu command.
        const LONG side = (std::max)(dropdown_rect_.top - mi.rcWork.top,
                                    mi.rcWork.bottom - dropdown_rect_.bottom);
        available = (std::min)(available,
            static_cast<float>(side - ShadowMargin()) - 4.0f * scale_);
    }
    ApplyHeightLimit(available - FilterHeaderPx());
    h = static_cast<int>(std::ceil(BodyHeightPx())) + static_cast<int>(FilterHeaderPx()) + ShadowMargin() * 2;
    int x = screen_pt.x;
    int y = screen_pt.y;
    int natural_y = y; // where the menu sits when the work area has room
    if (dropdown_) {
        const int gap = static_cast<int>(std::lround(4 * scale_));
        const RECT placement = AnchoredPopupPosition(dropdown_rect_, mi.rcWork, w, h,
            ShadowMargin(), gap, dropdown_above_, dropdown_right_);
        x = placement.left;
        y = placement.top;
        natural_y = dropdown_rect_.bottom + gap - ShadowMargin();
    } else if (anchor_to_rect_) {
        x = anchor_rect_.left - ShadowMargin();
        y = (external_edit_ ? anchor_rect_.bottom + static_cast<int>(4 * scale_) : anchor_rect_.top) - ShadowMargin();
        natural_y = y;
        if (x + w > mi.rcWork.right) x = (std::max)(mi.rcWork.left, mi.rcWork.right - w);
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y + h > mi.rcWork.bottom) y = std::max(mi.rcWork.top, mi.rcWork.bottom - h);
    } else if (top_center_ && owner_) {
        RECT wr{};
        GetWindowRect(owner_, &wr);
        x = wr.left + ((wr.right - wr.left) - w) / 2;
        POINT top{ 0, static_cast<LONG>(std::lround(44.0f * scale_ + 4.0f * scale_)) };
        ClientToScreen(owner_, &top);
        y = top.y - ShadowMargin();
        natural_y = y;
        if (x + w > mi.rcWork.right) x = (std::max)(mi.rcWork.left, mi.rcWork.right - w);
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y + h > mi.rcWork.bottom) y = (std::max)(mi.rcWork.top, mi.rcWork.bottom - h);
        if (y < mi.rcWork.top) y = mi.rcWork.top;
    } else {
        if (x + w > mi.rcWork.right) x = (std::max)(mi.rcWork.left, mi.rcWork.right - w);
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y + h > mi.rcWork.bottom) y = (std::max)(mi.rcWork.top, mi.rcWork.bottom - h);
        if (y < mi.rcWork.top) y = mi.rcWork.top;
    }
    // The detached history list is wider than a narrow search EDIT. Keep the card
    // (not its invisible shadow margin) inside its owner when it fits. Cursor
    // menus and dropdowns keep their normal screen-based placement.
    if (owner_work && !dropdown_ && !top_center_ && !anchor_to_rect_ &&
        screen_pt.y + h > mi.rcWork.bottom && screen_pt.y - h >= mi.rcWork.top) {
        y = screen_pt.y - h;
    }
    if (external_edit_ && anchor_to_rect_ && !native_acrylic_active_ && material_tracking_ && owner_) {
        RECT client{}, visible{};
        if (GetClientRect(owner_, &client)) {
            MapWindowPoints(owner_, nullptr, reinterpret_cast<POINT*>(&client), 2);
            if (IntersectRect(&visible, &client, &mi.rcWork)) {
                const int margin = ShadowMargin();
                if (w - 2*margin <= visible.right - visible.left)
                    x = std::clamp(x, static_cast<int>(visible.left) - margin, static_cast<int>(visible.right) - w + margin);
                if (h - 2*margin <= visible.bottom - visible.top)
                    y = std::clamp(y, static_cast<int>(visible.top) - margin, static_cast<int>(visible.bottom) - h + margin);
            }
        }
    }
    base_x_ = x;
    base_y_ = y;
    // Slide in from the anchor side: down from above normally, up from below
    // when the menu had to flip or lift above its natural spot (screen
    // bottom). Chosen at open; a re-layout while open keeps the direction.
    if (!open_) slide_sign_ = y < natural_y ? 1 : -1;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (activate_on_open_ || (filter_fn_ && !external_edit_))
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex & ~WS_EX_NOACTIVATE);
    else
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    // While open (late rows), stay where the running slide put the window;
    // the next frame continues from there instead of jumping to rest.
    // Opening: place and size only. The window is shown by Show() after its
    // first frame is in the layered surface; showing here put whatever the
    // previous popup last presented (often the settled, fully opaque menu)
    // on screen for a compositor frame before the open animation began.
    const UINT show = open_ ? SWP_SHOWWINDOW : 0;
    SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_TOP, x, open_ ? y + present_offset_ : y, w, h,
                 (filter_fn_ && !external_edit_) ? show : (SWP_NOACTIVATE | show));
}

namespace {
std::atomic<bool> g_menu_acrylic{false};
}

void FluentMenu::SetAcrylicEnabled(bool enabled) noexcept {
    g_menu_acrylic.store(enabled, std::memory_order_relaxed);
    Compositor::SetFrameCopyEnabled(enabled);
}

bool FluentMenu::AcrylicEnabled() noexcept {
    return g_menu_acrylic.load(std::memory_order_relaxed);
}

bool FluentMenu::EnsurePlate(Surface& s, const D2D1_RECT_F& card, POINT origin,
                             ID2D1Image* target) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    const int pw = static_cast<int>(std::ceil(card.right - card.left));
    const int ph = static_cast<int>(std::ceil(card.bottom - card.top));
    if (!dc || pw <= 0 || ph <= 0) return false;
    const RECT key{ origin.x + static_cast<LONG>(std::floor(card.left)),
                    origin.y + static_cast<LONG>(std::floor(card.top)), pw, ph };
    if (s.plate.get() && EqualRect(&s.plate_key, &key) && s.plate_dark == dark_) return true;
    s.plate.reset();

    // The owner window must be on screen and under the card; a tray menu over
    // the taskbar would otherwise blur a frame nobody can see.
    ID2D1Bitmap1* frame = compositor_->FrameCopy();
    const HWND host = compositor_->Hwnd();
    if (!frame || !host || !IsWindowVisible(host) || IsIconic(host)) return false;
    POINT client{ 0, 0 };
    if (!ClientToScreen(host, &client)) return false;
    // Clearer than the capsule recipe (0.96 / 0.85) so the window shows
    // through; typography_policy_test keeps body text at 4.5:1 or better
    // over white (dark menus) and black (light menus).
    ComPtr<ID2D1Bitmap1> plate;
    const bool ok = BuildAcrylicPlate(dc, frame, client, RECT{ key.left, key.top, key.left + pw, key.top + ph },
                                      16.0f * scale_, dark_, dark_ ? 0.80f : 0.72f, dark_ ? 0.20f : 0.05f, plate);
    dc->SetTarget(target);
    if (!ok) return false;
    s.plate = std::move(plate);
    s.plate_key = key;
    s.plate_dark = dark_;
    return true;
}

ID2D1Bitmap* FluentMenu::IconBitmapFor(const common::MenuIconRef& pixels,
                                       ID2D1DeviceContext* dc) {
    if (!pixels || !pixels->Valid() || !dc) return nullptr;
    if (!icon_bitmaps_.empty() && icon_bitmaps_.front().context.get() != dc)
        icon_bitmaps_.clear();
    static thread_local uint64_t use_sequence = 0;
    const uint64_t use = ++use_sequence;
    for (auto& entry : icon_bitmaps_) {
        if (entry.pixels == pixels) {
            entry.last_used = use;
            return entry.bitmap.get();
        }
    }
    IconBitmap entry;
    entry.pixels = pixels; // Strong ownership prevents pointer reuse from aliasing a new icon.
    dc->AddRef();
    entry.context.p = dc;
    entry.last_used = use;
    const auto props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(pixels->width, pixels->height), pixels->bgra.data(),
                                pixels->width * 4u, props, &entry.bitmap)))
        entry.bitmap.reset();  // remembered as missing: no retry every frame
    // At most 4 MiB each of CPU pixels and GPU pixels (256 x 64 x 64 x 4).
    // Eviction only discards a cached upload, never a menu row or its icon.
    constexpr size_t kMaxCachedIcons = 256;
    if (icon_bitmaps_.size() >= kMaxCachedIcons) {
        auto oldest = std::min_element(icon_bitmaps_.begin(), icon_bitmaps_.end(),
            [](const IconBitmap& a, const IconBitmap& b) { return a.last_used < b.last_used; });
        *oldest = std::move(entry);
        return oldest->bitmap.get();
    }
    icon_bitmaps_.push_back(std::move(entry));
    return icon_bitmaps_.back().bitmap.get();
}

bool FluentMenu::Surface::Contains(POINT client) const noexcept {
    if (card.right <= card.left || card.bottom <= card.top) return true; // not rendered yet
    const float x = static_cast<float>(client.x) + 0.5f;
    const float y = static_cast<float>(client.y) + 0.5f;
    if (x < card.left || x >= card.right || y < card.top || y >= card.bottom) return false;
    const float r = (std::min)({radius, (card.right - card.left) * 0.5f, (card.bottom - card.top) * 0.5f});
    const float dx = x - std::clamp(x, card.left + r, card.right - r);
    const float dy = y - std::clamp(y, card.top + r, card.bottom - r);
    return dx * dx + dy * dy <= r * r;
}

bool FluentMenu::Render() {
    // While the flyout is open its header row stays visually active even if
    // the pointer moved into the flyout window.
    const int hov = hover_row_ >= 0 ? hover_row_ : first_sub_.parent_row;
    return RenderSurface(model_, hov, hover_swatch_, FilterHeaderPx(),
                         filter_fn_ != nullptr, surf_);
}

bool FluentMenu::RenderSub() {
    const size_t depth = SubmenuDepth();
    const SubmenuState* child = depth < deeper_subs_.size() ? deeper_subs_[depth].get() : nullptr;
    const int hover = sub_->hover >= 0 ? sub_->hover : child ? child->parent_row : -1;
    return RenderSurface(sub_->model, hover, sub_->hover_swatch, 0.0f, false, sub_->surf);
}

bool FluentMenu::RenderSurface(const FluentMenuModel& model, int hover_row, int hover_swatch,
                               float header_px, bool draw_filter_field, Surface& s) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    if (!dc || model.Count() == 0) return false;
    const MenuPixelDpiScope pixel_dpi(dc);

    const int cw = model.WidthPx();
    const int header = (int)header_px;
    const bool main = &model == &model_;
    // A reflow draws the card at its animated height in a surface tall
    // enough for both ends: nothing is reallocated or re-blurred per frame.
    const bool reflowing = main && reflow_.active;
    const float body_px = main ? BodyHeightPx() : sub_->viewport_px;
    const int body = static_cast<int>(std::ceil(reflowing ? (std::max)(body_px, reflow_.from_body + reflow_.lift) : body_px));
    const float shown_body = reflowing ? ReflowBodyPx() : static_cast<float>(body);
    // When the window rose to keep a taller menu on screen, the card's top
    // edge glides up from where it was instead of jumping.
    const float card_drop = reflowing ? reflow_.lift * (1.0f - ReflowSlide()) : 0.0f;
    const float scroll = main ? scroll_y_ : sub_->scroll_y;
    const int ch = body + header;
    const int w = cw + ShadowMargin() * 2;
    const int h = ch + ShadowMargin() * 2;

    const D2D1_SIZE_U target_size{static_cast<UINT32>(w), static_cast<UINT32>(h)};
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (s.dc_key != dc || s.tw != w || s.th != h) {
        s.target.reset();
        s.scaled.reset();
        s.readback.reset();
        s.dc_key = dc;
        s.tw = w;
        s.th = h;
    }
    if (!s.target.get() && FAILED(dc->CreateBitmap(target_size, nullptr, 0, props, &s.target))) return false;
    ID2D1Bitmap1* bmp = s.target.get();

    // Open / close transition of the main card (pulse_motion_v2 tokens).
    float card_scale = 1.0f;
    // Keep an opaque container settle; command text never waits for a mask.
    const bool morphing = false;  // Keep command text readable from the first frame.
    float morph_p = 1.0f;
    if (main && motion_) {
        if (animating_out_) card_scale = 1.0f - 0.03f * close_k_;
        else if (morphing)
            morph_p = ::pulse::ui::motion::SpringProgress(::pulse::ui::motion::spring::Open, open_t_ms_);
        else if (open_t_ms_ >= 0.0f)
            card_scale = 0.985f + 0.015f * ::pulse::ui::motion::EaseOutCubic(open_t_ms_ / 100.0f);
    }
    // Rows follow the card at once; a row a reflow inserted fades in (280 ms).
    auto row_alpha = [&](int i) {
        if (!reflowing || i < 0 || i >= static_cast<int>(reflow_.born.size()) || !reflow_.born[i]) return 1.0f;
        return ::pulse::ui::motion::EaseOutCubic((std::min)(1.0f, ReflowMs() / 280.0f));
    };

    ComPtr<ID2D1Image> old_target;
    dc->GetTarget(&old_target);
    dc->SetTarget(bmp);
    // Match the main compositor: grayscale text AA. Default ClearType writes
    // subpixel RGB coverage that survives premultiplied readback as ghosted
    // glyphs (worst on CJK) once composited by UpdateLayeredWindow.
    const D2D1_TEXT_ANTIALIAS_MODE old_text_aa = dc->GetTextAntialiasMode();
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    const bool high_contrast = IsHighContrast();
    const TextContrastScope text_contrast_scope(high_contrast);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));

    const auto card = D2D1::RectF((float)ShadowMargin(), (float)ShadowMargin() + card_drop,
                                  (float)(ShadowMargin() + cw), (float)ShadowMargin() + card_drop + (float)header + shown_body);
    const auto drop = (anchor_to_rect_ && header > 0)
        ? D2D1::RectF(card.left, card.top + (float)header, card.right, card.bottom)
        : card;
    Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
    const float radius = (corner_radius_dip_ > 0.0f ? corner_radius_dip_ : theme.radius_flyout) * scale_;

    const POINT material_origin = main ? POINT{base_x_, base_y_} : POINT{sub_->x, sub_->y};
    const bool supplied_material = material_painter_ && !high_contrast;
    material_level_ = main ? 0 : SubmenuDepth() + 1;
    material_light_ink_ = -1;
    material_bands_valid_ = false;
    material_bands_.fill({});
    bool plate = supplied_material && material_painter_(dc, drop, material_origin, radius, dark_);
    if (!plate && native_acrylic_active_ && !high_contrast)
        plate = s.native.PaintForeground(dc, drop, radius, dark_);
    if (!plate && !material_painter_ && !native_acrylic_requested_ && acrylic_active_ && !high_contrast && drop.right > drop.left && drop.bottom > drop.top) {
        const POINT origin = main ? POINT{ base_x_, base_y_ } : POINT{ sub_->x, sub_->y };
        // Baked once for the whole surface a reflow may use, clipped to the card.
        const auto bake = reflowing
            ? D2D1::RectF(drop.left, (float)(ShadowMargin() + header), drop.right, (float)(ShadowMargin() + ch))
            : drop;
        plate = EnsurePlate(s, bake, origin, bmp);
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        ComPtr<ID2D1RoundedRectangleGeometry> shape;
        if (plate && factory.get() &&
            SUCCEEDED(factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(drop, radius, radius), &shape))) {
            dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), shape.get(),
                                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
            dc->DrawImage(s.plate.get(), D2D1::Point2F(std::floor(bake.left), std::floor(bake.top)));
            dc->PopLayer();
        } else {
            plate = false;
        }
    }

    s.glass_plate_painted = supplied_material && plate;
    // Static menus may receive no more owner paints once the owner settles.
    // Retry a missing sample on our bounded timer, not on the next mouse move.
    if (supplied_material && !plate && open_) RequestMaterialRefresh();
    // The host may not yet have a valid frame on the first open. Use the
    // same readable overlay before and after it arrives, not a white card.
    const bool glass_pending = supplied_material && !plate;
    const auto tint = dark_ ? D2D1::ColorF(0x1C1C1E, 0.72f) : D2D1::ColorF(0xFFFFFF, 0.66f);   // LiquidGlassUI pane: neutral, no blue cast

    // Query real-time screen-space per-band ink polarity whenever native glass / live
    // popup backdrop is active (or material_painter_ didn't populate bands already).
    if (!high_contrast && !material_bands_valid_ && popup_ink_provider_ &&
        (plate || native_acrylic_active_ || glass_surface_) &&
        drop.right > drop.left && drop.bottom > drop.top) {
        const RECT card_screen{
            material_origin.x + static_cast<LONG>(std::floor(drop.left)),
            material_origin.y + static_cast<LONG>(std::floor(drop.top)),
            material_origin.x + static_cast<LONG>(std::ceil(drop.right)),
            material_origin.y + static_cast<LONG>(std::ceil(drop.bottom))
        };
        PopupBandInk queried[kPopupInkBands]{};
        if (popup_ink_provider_(material_level_ ? 1u : 0u, card_screen, dark_, queried)) {
            SetMaterialInkBands(queried);
        }
    }

    const bool sampled_ink = !high_contrast && (material_bands_valid_ || (plate && material_light_ink_ >= 0));
    const bool use_glass_rows = !high_contrast && (sampled_ink || native_acrylic_active_ || glass_surface_ || s.glass_plate_painted || glass_pending);
    auto make_glass_row_theme = [&](bool light_ink) -> Theme {
        Theme rt = light_ink == dark_ ? theme : MakeTheme(light_ink, accent_);
        if (light_ink) {
            rt.text = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f);
            rt.text_secondary = D2D1::ColorF(0.95f, 0.96f, 0.99f, 0.88f);
            rt.text_disabled = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.50f);
        } else {
            rt.text = D2D1::ColorF(0.024f, 0.035f, 0.059f, 0.98f);
            rt.text_secondary = D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.86f);
            rt.text_disabled = D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.48f);
        }
        return rt;
    };
    // Fixed-ink frost takes one theme, without rebinding every brush per row.
    if (use_glass_rows && !sampled_ink) theme = make_glass_row_theme(dark_);
    const Theme light_row_theme = sampled_ink ? make_glass_row_theme(true) : theme;
    const Theme dark_row_theme = sampled_ink ? make_glass_row_theme(false) : theme;
    const float drop_h = (std::max)(1.0f, drop.bottom - drop.top);
    auto band_for_y = [&](float mid_y) noexcept -> PopupBandInk {
        if (material_bands_valid_) {
            const float norm = std::clamp((mid_y - drop.top) / drop_h, 0.0f, 0.9999f);
            const size_t idx = (std::min)(kPopupInkBands - 1u, static_cast<size_t>(norm * static_cast<float>(kPopupInkBands)));
            if (material_bands_[idx].valid) return material_bands_[idx];
        }
        if (material_light_ink_ >= 0) return {true, material_light_ink_ != 0, 0.0f};
        return {true, dark_, tint.a};
    };
    const PopupBandInk base_band = band_for_y((drop.top + drop.bottom) * 0.5f);
    if (sampled_ink) {
        theme = base_band.light_ink ? light_row_theme : dark_row_theme;
    }
    if (painter_.BeginFrame(theme, high_contrast)) {
        if (use_glass_rows) painter_.SetGlassMode(true, base_band.veil_alpha);
        if (drop.right > drop.left && drop.bottom > drop.top) {
            // For both native and owner-frame frost, let the original lens
            // supply pixels. LG adds only the tint, edge and inner light.
            const bool overlay = plate || glass_pending;
            if (!painter_.Glass().Widget(GlassWidget::Menu, drop, {.selected = overlay}, tint, radius)) {
                if (glass_pending) painter_.FillRoundedRect(drop, radius, tint);
                painter_.DrawMenuSurface(drop, overlay);
            }
        }
        if (anchor_to_rect_ && header > 0) {
            if (sampled_ink) {
                const PopupBandInk hb = band_for_y(card.top + (float)header * 0.5f);
                painter_.SetGlassRowTheme(hb.light_ink ? light_row_theme : dark_row_theme, hb.veil_alpha);
            }
            fluent::ControlState bar;
            bar.focused = true;
            painter_.DrawTextFieldFrame(
                D2D1::RectF(card.left, card.top, card.right, card.top + (float)header), bar);
        }
        const bool parent_draws_edit = main && header > 0 && filter_parent_painted_ && edit_ && !external_edit_;
        bool input_light_ink = dark_;
        float y = (float)ShadowMargin() + card_drop;
        if (header > 0 && draw_filter_field && !anchor_to_rect_) {
            if (sampled_ink) {
                const PopupBandInk hb = band_for_y(card.top + (float)header * 0.5f);
                input_light_ink = hb.light_ink;
                painter_.SetGlassRowTheme(hb.light_ink ? light_row_theme : dark_row_theme, hb.veil_alpha);
            }
            fluent::TextFieldSpec field;
            field.bounds = D2D1::RectF(card.left + 8.0f * scale_, card.top + 6.0f * scale_,
                                       card.right - 8.0f * scale_, card.top + (float)header - 4.0f * scale_);
            const std::wstring placeholder = FilterPlaceholder();  // the spec holds a view
            field.placeholder = placeholder;
            field.text = filter_query_;
            field.leading_glyph = L"\xE721";
            field.state.focused = true;
            field.suppress_text = edit_ != nullptr;
            // An inset filter shares the menu material; layering a second
            // near-opaque frost here hides the background of the popup.
            field.share_glass_surface = parent_draws_edit && glass_surface_;
            painter_.DrawTextField(field);
        }
        if (parent_draws_edit) {
            if (anchor_to_rect_ && use_glass_rows)
                input_light_ink = band_for_y(card.top + (float)header * 0.5f).light_ink;
            // Same polarity as the rounded input plate. The child provides
            // editing and IME state, never its own opaque rectangle.
            filter_painted_ink_ = ColorFromRef(EditTextColor(input_light_ink));
            const RECT r = FilterEditBoundsPx(card_drop);
            if (!animating_out_) PlacePaintedFilterEdit(r);
            if (!DrawPulsePaintedChildEdit(*compositor_, painter_.RampFormat(fluent::Painter::TextRamp::Body),
                    filter_painted_ink_, D2D1::ColorF(0, 0, 0, 0), edit_,
                    D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom)))) {
                SetChildEditParentPainted(edit_, false);
                filter_parent_painted_ = false;
            }
        }
        if (header > 0) y += (float)header;
        dc->PushAxisAlignedClip(D2D1::RectF(static_cast<float>(ShadowMargin()), y,
            static_cast<float>(ShadowMargin() + cw), y + shown_body), D2D1_ANTIALIAS_MODE_ALIASED);
        // Draw one contiguous tint behind the declared group, before its hover plate.
        for (int first = 0; first < model.Count(); ++first) {
            const auto* head = model.At(first);
            if (!head->group_tint || !head->group_start) continue;
            int last = first;
            while (last + 1 < model.Count() && !model.At(last)->group_end &&
                   model.At(last + 1)->group_tint && !model.At(last + 1)->group_start) ++last;
            const float offset = y - scroll;
            const auto bounds = D2D1::RectF(ShadowMargin() + 4.0f*scale_,
                offset + model.RowTopPx(first), ShadowMargin() + static_cast<float>(cw) - 4.0f*scale_,
                offset + model.RowTopPx(last) + model.RowHeightPx(last));
            // The list selection pair at half strength (accent .30 -> .08 becomes
            // .15 -> .04, left to right), so the group reads as a quiet tint
            // rather than a selection; faded with the rows.
            const float fade = 0.5f * (std::max)(0.0f, row_alpha(first));
            const Theme& gt = use_glass_rows
                ? (band_for_y((bounds.top + bounds.bottom) * 0.5f).light_ink ? light_row_theme : dark_row_theme)
                : theme;
            auto from = gt.list_selected_start, to = gt.list_selected_end;
            from.a *= fade;
            to.a *= fade;
            if (!high_contrast) painter_.FillHorizontalGradientRect(bounds, 7.0f*scale_, from, to);
            first = last;
        }
        // Hover plate: one rounded rect that glides between rows (Plate
        // spring) instead of each row lighting up on its own. High contrast
        // keeps the per-row system highlight.
        const bool glide = !high_contrast;
        int plate_row = -1;
        if (glide && hover_row >= 0) {
            const FluentMenuItem* hv = model.At(hover_row);
            if (hv && hv->enabled && !hv->heading && hv->quick_swatches.empty()) plate_row = hover_row;
        }
        {
            ::pulse::ui::motion::SpringRectMotion& pm = main ? plate_ : sub_->plate;
            uint64_t& pf = main ? plate_frame_ : sub_->plate_frame;
            if (plate_row >= 0) {
                const float top = y + model.RowTopPx(plate_row) - scroll + (reflowing ? ReflowShiftPx(plate_row) : 0.0f);
                float right = static_cast<float>(ShadowMargin() + cw) - plate_inset_dip_ * scale_;
                if (model.At(plate_row)->trailing_command && !model.At(plate_row)->trailing_on_hover) right -= 32.0f * scale_;
                const D2D1_RECT_F target = D2D1::RectF(static_cast<float>(ShadowMargin()) + plate_inset_dip_ * scale_,
                    top + 2.0f * scale_, right, top + model.RowHeightPx(plate_row) - 2.0f * scale_);
                const uint64_t ctx = main ? plate_context_
                    : plate_context_ * 1315423911ull + static_cast<uint64_t>(sub_->parent_row + 2);
                const D2D1_RECT_F r = pm.Update(ctx, plate_row, target, ++pf, ::pulse::ui::motion::NowMs(), ::pulse::ui::motion::spring::Plate);
                const bool hover_light = use_glass_rows ? band_for_y((r.top + r.bottom) * 0.5f).light_ink : dark_;
                D2D1_COLOR_F fill = use_glass_rows
                    ? (hover_light ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.09f))
                    : (dark_ ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 9.0f / 255.0f));
                fill.a *= (std::max)(0.0f, row_alpha(plate_row));
                const bool pressed = s.press.row == plate_row && !s.press.trailing;
                if (!painter_.Glass().Widget(GlassWidget::MenuItem, pressed ? target : r, {true, true, pressed}))
                    painter_.FillRoundedRect(r, plate_radius_dip_ * scale_, fill);
            } else {
                pf += 2;
                pm.Hide();
            }
        }
        if (reflowing && ReflowMs() >= kReflowGlowDelayMs && ReflowMs() < kReflowGlowDelayMs + 1100.0f) {
            // A row pinned here glows in the accent once it has grown (the
            // mockup's .grow holds the animation for 320 ms), fading over 1.1 s.
            const float k = 1.0f - ::pulse::ui::motion::EaseOutCubic((ReflowMs() - kReflowGlowDelayMs) / 1100.0f);
            const float grown = (std::clamp)(ReflowSlide(), 0.0f, 1.0f);
            for (int i = 0; i < model.Count() && i < static_cast<int>(reflow_.born.size()); ++i) {
                if (!reflow_.born[i]) continue;
                const float top = y + model.RowTopPx(i) - scroll + ReflowShiftPx(i);
                const float bottom = top + (std::max)(4.0f * scale_, model.RowHeightPx(i) * grown - 2.0f * scale_);
                D2D1_COLOR_F fill = theme.accent;
                fill.a = 0.26f * k;
                painter_.FillRoundedRect(D2D1::RectF(static_cast<float>(ShadowMargin()) + plate_inset_dip_ * scale_,
                    top + 2.0f * scale_, static_cast<float>(ShadowMargin() + cw) - plate_inset_dip_ * scale_, bottom),
                    plate_radius_dip_ * scale_, fill);
            }
        }
        const float body_top = y;
        y += model.RowTopPx(0) - scroll;
        for (int i = 0; i < model.Count(); ++i) {
            const FluentMenuItem* it = model.At(i);
            // Rows scrolled wholly outside the clipped body are skipped.
            if ((main ? max_visible_rows_ > 0 : SubMaxScrollPx() > 0) &&
                (y + model.RowHeightPx(i) < body_top - 4.0f * scale_ || y > body_top + body + 4.0f * scale_)) {
                y += model.RowHeightPx(i) + (it->separator_after ? 5.0f * scale_ : 0.0f);
                continue;
            }
            // Rows follow the card in with a short stagger and a 4dip rise.
            const float ra = row_alpha(i);
            const bool layered = ra < 0.999f;
            const float rise = layered ? (1.0f - (std::max)(0.0f, ra)) * 4.0f * scale_ : 0.0f;
            if (layered)
                dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr,
                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), (std::max)(0.0f, ra)), nullptr);
            y += rise;
            // Reflow: from the place on screen to the new one; an inserted row
            // grows from nothing as the rows below make room.
            const float shift = reflowing ? ReflowShiftPx(i) : 0.0f;
            const bool growing = reflowing && i < static_cast<int>(reflow_.born.size()) && reflow_.born[i] &&
                                 ReflowSlide() < 0.999f;
            y += shift;
            if (growing)
                dc->PushAxisAlignedClip(D2D1::RectF(static_cast<float>(ShadowMargin()), y,
                    static_cast<float>(ShadowMargin() + cw), y + model.RowHeightPx(i) * (std::max)(0.0f, ReflowSlide())),
                    D2D1_ANTIALIAS_MODE_ALIASED);
            const float row_h = model.RowHeightPx(i);
            const Theme* active_row_theme = &theme;
            if (sampled_ink) {
                const PopupBandInk rb = band_for_y(y + row_h * 0.5f);
                active_row_theme = rb.light_ink ? &light_row_theme : &dark_row_theme;
                painter_.SetGlassRowTheme(*active_row_theme, rb.veil_alpha);
            }
            fluent::MenuItemSpec spec;
            spec.bounds = D2D1::RectF((float)ShadowMargin(), y,
                                      (float)(ShadowMargin() + cw), y + row_h);
            spec.text = it->text;
            spec.detail = it->detail;
            spec.heading = it->heading;
            spec.match_start = it->match_start;
            spec.match_length = it->match_length;
            spec.glyph = it->glyph;
            spec.vector_icon = it->vector_icon;
            spec.custom_icon = it->custom_icon;
            spec.group_tint = it->group_tint;
            spec.primary = it->primary;
            spec.glyph_scale = it->glyph_scale;
            spec.accent_glyph = it->accent_glyph || it->primary;
            spec.shortcut = it->shortcut;
            spec.shortcut_inline = it->shortcut_inline;
            spec.inline_label_width = model.InlineLabelWidthPx();
            spec.badge_text = it->badge_text;
            spec.has_submenu = !it->children.empty();
            spec.state.enabled = it->enabled;
            // A quick-swatch strip owns its hover feedback per dot; treating it
            // as a regular menu row produces a misleading full-width highlight.
            spec.state.hovered = (i == hover_row && !it->heading && it->quick_swatches.empty()) && !glide;
            spec.separator_after = it->separator_after;
            spec.has_swatch = it->has_swatch;
            spec.checked = it->checked;
            spec.toggle = it->toggle;
            spec.secondary = it->secondary;
            spec.mixed = it->mixed;
            spec.radio = it->radio;
            spec.radio_group = it->radio_group;
            spec.pictogram = it->pictogram;
            spec.swatch_color = it->swatch_color;
            if (it->icon) spec.icon_bitmap = IconBitmapFor(it->icon, dc);
            spec.detail_inline = it->detail_inline;
            spec.current = it->current;
            // The row popover's 固定到第一层 draws the rows' 📌, not the two-tone icon.
            const bool row_pin_lead = it->glyph_row_pin && IsRowPinGlyph(it->glyph);
            if (row_pin_lead) spec.glyph = {};
            if (it->trailing_command && it->trailing_on_hover) {
                // The × replaces the shortcut while hovered; the row keeps its full width.
                if (i == hover_row && it->enabled) {
                    spec.shortcut = {};
                    spec.trailing_reserve = 26.0f * scale_;
                }
            } else if (it->trailing_command) {
                // The 📌 owns the right edge on every row. A submenu row's
                // chevron sits just left of it, so the pin column never jogs.
                spec.bounds.right -= (spec.has_submenu ? fluent::kMenuPinnedChevronInsetDip : 32.0f) * scale_;
            } else if (spec.has_submenu && HasEdgeButtonColumn(model.Items())) {
                // No pin of its own, but the menu has a pin column: same arrow column.
                spec.bounds.right -= fluent::kMenuPinnedChevronInsetDip * scale_;
            }
            float bump = 1.0f;
            if (reflowing && i == reflow_.bump_row && BumpMs() < 420.0f) {
                const float u = BumpMs() / 420.0f;
                bump = u < 0.35f ? 1.0f + 0.4f * ::pulse::ui::motion::EaseOutCubic(u / 0.35f)
                                 : 1.4f - 0.4f * ::pulse::ui::motion::EaseOutCubic((u - 0.35f) / 0.65f);
            }
            if (bump > 1.001f && spec.has_submenu && !it->shortcut.empty()) {
                // 「更多」's count bumps (1 -> 1.4 -> 1); the rest of the row stays still.
                fluent::MenuItemSpec count = spec;
                spec.shortcut = {};
                painter_.DrawMenuItem(spec);
                count.text = {};
                count.detail = {};
                count.glyph = {};
                count.icon_bitmap = nullptr;
                count.vector_icon = StoreIcon::None;
                count.custom_icon = 0;
                count.separator_after = false;
                count.has_swatch = false;
                count.checked = false;
                count.toggle = false;
                count.radio = false;
                count.pictogram = fluent::MenuPictogram::None;
                const float chevron_left = fluent::MenuChevronRight(spec.bounds.right, scale_) - fluent::kMenuChevronWidthDip * scale_;
                const float text_w = MenuMeasurements(compositor_->DwriteFactory(), scale_).Width(it->shortcut, true);
                const auto center = D2D1::Point2F(chevron_left - (fluent::kMenuChevronGapDip + 2.0f) * scale_ - spec.trailing_reserve - text_w * 0.5f,
                                                  (spec.bounds.top + spec.bounds.bottom) * 0.5f);
                D2D1_MATRIX_3X2_F old_transform{};
                dc->GetTransform(&old_transform);
                dc->PushAxisAlignedClip(D2D1::RectF(spec.bounds.left, spec.bounds.top, chevron_left, spec.bounds.bottom),
                                        D2D1_ANTIALIAS_MODE_ALIASED);
                dc->SetTransform(D2D1::Matrix3x2F::Scale(bump, bump, center) * old_transform);
                painter_.DrawMenuItem(count);
                dc->SetTransform(old_transform);
                dc->PopAxisAlignedClip();
            } else {
                painter_.DrawMenuItem(spec);
            }
            if (row_pin_lead) {
                IDWriteTextFormat* format = compositor_ ? compositor_->IconFormat() : nullptr;
                const float size = format ? (std::min)(20.0f * scale_, format->GetFontSize() * 1.2f) : 18.0f * scale_;
                const float cx = spec.bounds.left + (6.0f + 10.0f + 8.0f + (it->radio_group ? 12.0f : 0.0f)) * scale_;
                const float cy = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
                const auto box = D2D1::RectF(cx - 10.0f * scale_, cy - 10.0f * scale_, cx + 10.0f * scale_, cy + 10.0f * scale_);
                DrawRowPin(dc, command_icons::CenteredBounds(box, size), it->enabled ? theme.text : theme.text_disabled,
                           RowPinFill(it->glyph));
            }
            if (it->trailing_command && it->trailing_vector_icon != StoreIcon::None) {
                const float right = fluent::MenuTrailingActionRight(static_cast<float>(ShadowMargin() + cw), scale_, spec.has_submenu);
                const float top = y + (model.RowHeightPx(i) - 22.0f * scale_) * .5f;
                const auto button = D2D1::RectF(right - 24.0f * scale_, top, right, top + 22.0f * scale_);
                const bool hot = i == hover_row && it->enabled;
                if (hot && !painter_.Glass().Widget(GlassWidget::Quiet, button,
                        {true, true, s.press.row == i && s.press.trailing}))
                    painter_.FillRoundedRect(button, 5.0f * scale_, active_row_theme->fill_hover);
                const auto ink = !it->enabled ? active_row_theme->text_disabled : hot ? active_row_theme->accent : active_row_theme->text_secondary;
                const auto icon = D2D1::RectF(button.left + 4*scale_, top + 3*scale_, right - 4*scale_, top + 19*scale_);
                DrawStoreIcon(dc, it->trailing_vector_icon, icon, ink, 1.35f*scale_);
            } else if (it->trailing_command && !it->trailing_glyph.empty() &&
                       ((i == hover_row && it->enabled) || it->trailing_glyph_always || it->trailing_lit)) {
                const float right = fluent::MenuTrailingActionRight(static_cast<float>(ShadowMargin() + cw), scale_, spec.has_submenu);
                const float top = y + (model.RowHeightPx(i) - 22.0f * scale_) * .5f;
                const auto button = D2D1::RectF(right - 26.0f * scale_, top, right, top + 22.0f * scale_);
                const bool hot = i == hover_row && it->enabled;
                if (hot && !painter_.Glass().Widget(GlassWidget::Quiet, button,
                        {true, true, s.press.row == i && s.press.trailing}))
                    painter_.FillRoundedRect(button, 5.0f * scale_, theme.fill_hover);
                auto ink = !it->enabled ? theme.text_disabled : it->trailing_lit ? theme.accent : theme.text_secondary;
                // A column of 📌 reads as noise: idle pins stay faint until
                // their row is hovered; pinned / lit ones keep full ink.
                if (it->enabled && !hot && !it->trailing_lit && IsRowPinGlyph(it->trailing_glyph)) ink.a *= 0.32f;
                const auto glyph_box = D2D1::RectF(button.left + 3.0f * scale_, top + 1.0f * scale_,
                                                   right - 3.0f * scale_, top + 21.0f * scale_);
                if (IsRowPinGlyph(it->trailing_glyph)) {
                    // Sized like Painter::DrawGlyph sizes a drawn command icon.
                    IDWriteTextFormat* format = compositor_ ? compositor_->IconFormat() : nullptr;
                    const float size = format ? (std::min)(20.0f * scale_, format->GetFontSize() * 1.2f)
                                              : 18.0f * scale_;
                    DrawRowPin(dc, command_icons::CenteredBounds(glyph_box, size), ink,
                               RowPinFill(it->trailing_glyph));
                } else {
                    painter_.DrawGlyph(it->trailing_glyph, glyph_box, ink);
                }
            } else if (it->trailing_command && it->trailing_glyph.empty() && i == hover_row && it->enabled) {
                const float right = fluent::MenuTrailingActionRight(static_cast<float>(ShadowMargin() + cw), scale_, spec.has_submenu) - 2.0f * scale_;
                const float glyph_top = y + (model.RowHeightPx(i) - 20.0f * scale_) * 0.5f;
                painter_.DrawGlyph(L"\xE711", D2D1::RectF(right - 20.0f * scale_,
                    glyph_top, right, glyph_top + 20.0f * scale_), active_row_theme->text_secondary);
            }
            if (!it->quick_swatches.empty()) {
                const auto strip = LayoutSwatches(*it, static_cast<float>(cw),
                                                  static_cast<float>(ShadowMargin()), scale_);
                const float center_y = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
                for (size_t swatch_index = 0; swatch_index < it->quick_swatches.size(); ++swatch_index) {
                    const auto& swatch = it->quick_swatches[swatch_index];
                    const float center_x = strip.Center(swatch_index);
                    const bool hovered = it->enabled && i == hover_row &&
                                         static_cast<int>(swatch_index) == hover_swatch;
                    fluent::ControlState action{it->enabled, hovered,
                        hovered && s.press.row == i && s.press.swatch == hover_swatch};
                    if (swatch.button_style == SwatchButtonStyle::Segment) {
                        const float half = strip.step * .5f - 2 * scale_;
                        const auto pill = D2D1::RectF(center_x - half, center_y - 14 * scale_,
                                                      center_x + half, center_y + 14 * scale_);
                        const auto ink = swatch.checked ? active_row_theme->accent : active_row_theme->text;
                        if (swatch.checked || hovered) {
                            auto fill = swatch.checked ? active_row_theme->accent : active_row_theme->fill_hover;
                            if (swatch.checked) fill.a = hovered ? .21f : .13f;
                            action.selected = swatch.checked;
                            if (!painter_.Glass().Widget(GlassWidget::MenuItem, pill, action,
                                    swatch.checked ? active_row_theme->accent : D2D1_COLOR_F{}))
                                painter_.FillRoundedRect(pill, 6 * scale_, fill);
                        }
                        painter_.DrawText(swatch.label, pill, painter_.RampFormat(fluent::Painter::TextRamp::Caption),
                                          ink, fluent::HorizontalAlignment::Center);
                    } else if (swatch.button_style != SwatchButtonStyle::None) {
                        // File Explorer style action: big glyph on top, its
                        // name underneath. The whole tile is the hit target.
                        // Narrow keeps the same glyph size but trims the tile
                        // and label padding so four buttons fit the menu width.
                        const bool narrow = swatch.button_style == SwatchButtonStyle::Narrow;
                        const float half_w = (std::min)((narrow ? 23.0f : 30.0f) * scale_, strip.radius);
                        const float glyph_half = (narrow ? 10.0f : 11.0f) * scale_;
                        const float pad = (narrow ? 1.0f : 2.0f) * scale_;
                        const auto tile = D2D1::RectF(center_x - half_w, center_y - 28*scale_,
                                                      center_x + half_w, center_y + 28*scale_);
                        if (hovered && !painter_.Glass().Widget(GlassWidget::MenuItem, tile, action))
                            painter_.FillRoundedRect(tile, 6*scale_, active_row_theme->fill_hover);
                        const auto ink = it->enabled ? active_row_theme->text : active_row_theme->text_disabled;
                        if (!swatch.glyph.empty())
                            painter_.DrawGlyph(swatch.glyph,
                                D2D1::RectF(center_x - glyph_half, tile.top + 5*scale_,
                                            center_x + glyph_half, tile.top + 27*scale_), ink);
                        if (!swatch.label.empty())
                            painter_.DrawText(swatch.label,
                                D2D1::RectF(tile.left + pad, tile.top + 31*scale_,
                                            tile.right - pad, tile.bottom - 1*scale_),
                                painter_.RampFormat(fluent::Painter::TextRamp::Caption), ink, fluent::HorizontalAlignment::Center);
                    } else if (!swatch.label.empty()) {
                        const float half_w = (std::min)(43.0f * scale_, strip.radius);
                        const auto tile = D2D1::RectF(center_x - half_w, center_y - 32*scale_, center_x + half_w, center_y + 32*scale_);
                        if (hovered && !painter_.Glass().Active() && !painter_.Glass().Widget(GlassWidget::MenuItem, tile, action)) {
                            painter_.FillRoundedRect(tile, 7*scale_, active_row_theme->fill_hover);
                            painter_.StrokeRoundedRect(tile, 7*scale_, active_row_theme->stroke_card);
                        }
                        const auto ink = it->enabled ? active_row_theme->text : active_row_theme->text_disabled;
                        using P=fluent::MenuPictogram;
                        const int layout=swatch.pictogram==P::LayoutSideBySide?0:swatch.pictogram==P::LayoutStacked?1:
                            swatch.pictogram==P::LayoutColumns?2:swatch.pictogram==P::LayoutFour?3:swatch.pictogram==P::LayoutThree?4:swatch.pictogram==P::LayoutCascade?5:
                            swatch.pictogram==P::LayoutMainRight?6:swatch.pictogram==P::LayoutMainTop?7:8;
                        // 玻璃模式：示意图是玻璃屏幕上的几扇玻璃小窗（当前窗是强调色实色玻璃，颜色映到邻窗边上）。
                        const bool glass_diagram = painter_.Glass().Active() && painter_.Glass().Widget(GlassWidget::Lens,
                            tile, action, it->enabled ? active_row_theme->accent : active_row_theme->text_disabled,
                            static_cast<float>(layout + 1), 0, L"arrange");
                        ComPtr<ID2D1SolidColorBrush> diagram_brush; if (!glass_diagram) dc->CreateSolidColorBrush(ink,&diagram_brush);
                        if (diagram_brush.get()) DrawWindowLayoutDiagram(dc,
                            D2D1::RectF(center_x-29*scale_,tile.top+5*scale_,center_x+29*scale_,tile.top+41*scale_),
                            layout,diagram_brush.get(),scale_,it->enabled ? active_row_theme->accent : active_row_theme->text_disabled,true);
                        painter_.DrawText(swatch.label, D2D1::RectF(tile.left+2*scale_, tile.top+43*scale_, tile.right-2*scale_, tile.bottom), painter_.RampFormat(fluent::Painter::TextRamp::Caption), ink, fluent::HorizontalAlignment::Center);
                    } else if (!swatch.glyph.empty()) {
                        // Icon button: hover pill + Fluent glyph in text color.
                        const float half_w = (std::min)(18.0f * scale_, strip.radius);
                        const float half_h = 13.0f * scale_;
                        const D2D1_RECT_F pill = D2D1::RectF(
                            center_x - half_w, center_y - half_h,
                            center_x + half_w, center_y + half_h);
                        if (hovered && !painter_.Glass().Widget(GlassWidget::MenuItem, pill, action))
                            painter_.FillRoundedRect(pill, 4.0f * scale_, active_row_theme->fill_hover);
                        const float g = 8.0f * scale_;
                        painter_.DrawGlyph(swatch.glyph,
                            D2D1::RectF(center_x - g, center_y - g, center_x + g, center_y + g),
                            it->enabled ? active_row_theme->text : active_row_theme->text_disabled);
                    } else if (swatch.custom_color) {
                        painter_.DrawTagDotState(D2D1::Point2F(center_x, center_y), 6.0f,
                            active_row_theme->text_secondary, false, false, hovered);
                        const D2D1_COLOR_F colors[] = {
                            HexColor(0xEF4444), HexColor(0xF59E0B), HexColor(0xEAB308),
                            HexColor(0x22C55E), HexColor(0x3B82F6), HexColor(0xA855F7)};
                        ComPtr<ID2D1SolidColorBrush> brush;
                        if (SUCCEEDED(dc->CreateSolidColorBrush(colors[0], &brush))) {
                            for (int part = 0; part < 24; ++part) {
                                const float angle = static_cast<float>(part) * 6.2831853f / 24.0f;
                                brush->SetColor(colors[part / 4]);
                                dc->DrawLine(D2D1::Point2F(center_x, center_y),
                                    D2D1::Point2F(center_x + std::cos(angle) * 5.0f * scale_,
                                        center_y + std::sin(angle) * 5.0f * scale_), brush.get(), 2.0f * scale_);
                            }
                            brush->SetColor(D2D1::ColorF(D2D1::ColorF::White));
                            dc->DrawLine(D2D1::Point2F(center_x - 2.5f * scale_, center_y),
                                D2D1::Point2F(center_x + 2.5f * scale_, center_y), brush.get(), scale_);
                            dc->DrawLine(D2D1::Point2F(center_x, center_y - 2.5f * scale_),
                                D2D1::Point2F(center_x, center_y + 2.5f * scale_), brush.get(), scale_);
                        }
                    } else {
                        // Quiet in the menu: smaller, softened toward the menu
                        // surface; full colour only when checked, mixed or hovered.
                        const bool roomy = it->palette_choice;
                        const D2D1_COLOR_F dot = roomy || swatch.checked || swatch.mixed || hovered ? swatch.color
                            : MixColor(swatch.color, theme.surface_flyout, 0.4f);
                        painter_.DrawTagDotState(D2D1::Point2F(center_x, center_y), roomy ? 7.0f : 4.5f,
                                                 dot, swatch.checked, swatch.mixed,
                                                 hovered);
                    }
                }
            }
            if (growing) dc->PopAxisAlignedClip();
            y -= shift;
            y -= rise;
            if (layered) dc->PopLayer();
            y += model.RowHeightPx(i);
            if (it->separator_after) y += 5.0f * scale_;
        }
        dc->PopAxisAlignedClip();
        // The shared scrollbar, thin at rest, full width under the pointer.
        if (sampled_ink) painter_.SetGlassRowTheme(theme, base_band.veil_alpha);
        if (main && Scrollable()) painter_.DrawScrollbar(BarSpec());
        if (!main && SubMaxScrollPx() > 0) painter_.DrawScrollbar(SubBarSpec());
    }

    if (use_glass_rows) painter_.SetGlassMode(false);
    HRESULT hr = dc->EndDraw();
    dc->SetTextAntialiasMode(old_text_aa);
    dc->SetTarget(old_target.get());
    if (FAILED(hr)) {
        s.target.reset();
        s.scaled.reset();
        s.readback.reset();
        return false;
    }

    // Grow / shrink: scale the finished card about the anchor point in a
    // second pass, so painter code never sees a transform.
    ID2D1Bitmap1* src_bmp = bmp;
    if (morphing && morph_p < 0.999f) {
        if (!s.scaled.get() && FAILED(dc->CreateBitmap(target_size, nullptr, 0, props, &s.scaled))) s.scaled.reset();
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        if (s.scaled.get() && factory.get()) {
            const float m = static_cast<float>(ShadowMargin());
            const float fw = static_cast<float>(w), fh = static_cast<float>(h);
            // Full card plus its shadow margin, reached as the spring lands.
            const float grow = m * std::clamp(morph_p, 0.0f, 1.0f);
            const D2D1_RECT_F to = D2D1::RectF(m - grow, m - grow, fw - m + grow, fh - m + grow);
            auto lerp = [&](float a, float b) { return a + (b - a) * morph_p; };
            const D2D1_RECT_F mask = D2D1::RectF(lerp(morph_from_.left, to.left), lerp(morph_from_.top, to.top),
                                                 lerp(morph_from_.right, to.right), lerp(morph_from_.bottom, to.bottom));
            const float r0 = (morph_from_.bottom - morph_from_.top) * 0.5f;
            const float clip_r = (std::max)(0.0f, lerp(r0, 8.0f * scale_));
            ComPtr<ID2D1RoundedRectangleGeometry> geo;
            if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(mask, clip_r, clip_r), &geo)) &&
                geo.get()) {
                dc->SetTarget(s.scaled.get());
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0, 0, 0, 0));
                dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), geo.get()), nullptr);
                dc->DrawBitmap(bmp, D2D1::RectF(0.0f, 0.0f, fw, fh), 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
                dc->PopLayer();
                if (SUCCEEDED(dc->EndDraw())) src_bmp = s.scaled.get();
                dc->SetTarget(old_target.get());
            }
        }
    } else if (std::abs(card_scale - 1.0f) > 0.0005f) {
        if (!s.scaled.get() && FAILED(dc->CreateBitmap(target_size, nullptr, 0, props, &s.scaled))) s.scaled.reset();
        if (s.scaled.get()) {
            D2D1_MATRIX_3X2_F old_tf{};
            dc->GetTransform(&old_tf);
            dc->SetTarget(s.scaled.get());
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0, 0, 0, 0));
            dc->SetTransform(D2D1::Matrix3x2F::Scale(card_scale, card_scale, open_origin_));
            dc->DrawBitmap(bmp, D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)),
                           1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
            dc->SetTransform(old_tf);
            if (SUCCEEDED(dc->EndDraw())) src_bmp = s.scaled.get();
            dc->SetTarget(old_target.get());
        }
    }

    // Hit testing tracks the final card, never its shadow, previous content
    // or animated pixels. In native mode transparent corners still get input.
    s.card = card;
    s.radius = radius;
    if (native_acrylic_active_) {
        s.w = w;
        s.h = h;
        return true;
    }
    return s.Stage(dc, src_bmp);
}

bool FluentMenu::Surface::Stage(ID2D1DeviceContext* dc, ID2D1Bitmap1* image) {
    const auto size = image->GetPixelSize();
    const int width = static_cast<int>(size.width), height = static_cast<int>(size.height);
    // Reuse one readback and top-down DIB per menu, submenu or tooltip.
    auto cpu_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (!readback.get() && FAILED(dc->CreateBitmap(size, nullptr, 0, cpu_props, &readback))) return false;
    if (FAILED(readback->CopyFromBitmap(nullptr, image, nullptr))) return false;
    if (!mem_dc) mem_dc = CreateCompatibleDC(nullptr);
    if (!mem_dc) return false;
    if (!dib || w != width || h != height) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* next_bits = nullptr;
        HBITMAP next = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &next_bits, nullptr, 0);
        if (!next) return false;
        if (dib) DeleteObject(dib);
        dib = next;
        bits = next_bits;
        w = width;
        h = height;
    }
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
    const size_t stride = static_cast<size_t>(width) * 4;
    for (int row = 0; row < height; ++row) {
        std::memcpy(static_cast<uint8_t*>(bits) + static_cast<size_t>(row) * stride,
                    mapped.bits + static_cast<size_t>(row) * mapped.pitch, stride);
    }
    readback->Unmap();
    return true;
}

void FluentMenu::AbortNativePresentation() {
    result_ = 0;
    open_ = false;
    animating_out_ = false;
    UpdateTooltip(-1);
    HideFilterEdit();
    HideSubWindow();
    HideRootWindow();
    surf_.native.Reset();
    first_sub_.surf.native.Reset();
    for (const auto& state : deeper_subs_) state->surf.native.Reset();
    native_acrylic_active_ = false;
}

void FluentMenu::Present(BYTE alpha, int y_offset_px) {
    if (native_acrylic_active_) {
        const HRESULT hr = surf_.native.Present(compositor_->Dc(), surf_.target.get(), {base_x_, base_y_}, (corner_radius_dip_ > 0.0f ? corner_radius_dip_ : MakeTheme(dark_, accent_).radius_flyout) * scale_);
        if (FAILED(hr)) { LogWindowMaterial("menu native Present hr=0x%08X", static_cast<unsigned>(hr)); AbortNativePresentation(); }
        present_offset_ = 0;
        present_alpha_ = alpha;
        if (SUCCEEDED(hr) && alpha) ReportRequestFirstFrame(hwnd_);
        if (filter_fn_ && edit_ && open_ && !animating_out_) PlaceFilterEdit(0);
        return;
    }
    if (!SubmitLayered(hwnd_, surf_, {base_x_, base_y_ + y_offset_px}, alpha)) {
        // Never reveal the DIB from the previous invocation after a failed upload.
        result_ = 0;
        open_ = false;
        HideRootWindow();
        return;
    }
    present_offset_ = y_offset_px;
    present_alpha_ = alpha;
    if (alpha > 0) ReportRequestFirstFrame(hwnd_);
    if (filter_fn_ && edit_ && open_ && !animating_out_)
        PlaceFilterEdit(y_offset_px);
}

void FluentMenu::PresentSub(BYTE alpha) {
    if (native_acrylic_active_) {
        const HRESULT hr = sub_->surf.native.Present(compositor_->Dc(), sub_->surf.target.get(), {sub_->x, sub_->y}, (corner_radius_dip_ > 0.0f ? corner_radius_dip_ : MakeTheme(dark_, accent_).radius_flyout) * scale_);
        if (FAILED(hr)) { LogWindowMaterial("menu native sub Present hr=0x%08X", static_cast<unsigned>(hr)); AbortNativePresentation(); }
        return;
    }
    const POINT dst{sub_->x + sub_->dx, sub_->y + sub_->dy};
    if (!SubmitLayered(sub_->hwnd, sub_->surf, dst, (std::min)(alpha, sub_->alpha)))
        CloseSubmenusFrom(SubmenuDepth());
}

bool FluentMenu::EnsureSubWindow() {
    if (sub_->hwnd) return true;
    if (!hwnd_) return false;
    // Same class as the main popup (registered in EnsureWindow); the shared
    // wndproc routes by hwnd.
    sub_->hwnd = CreateWindowExW((native_acrylic_active_ ? WS_EX_NOREDIRECTIONBITMAP : WS_EX_LAYERED) |
                                WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                kMenuClass, L"PulseSubMenu", WS_POPUP,
                                0, 0, 10, 10, hwnd_, nullptr,
                                GetModuleHandleW(nullptr), this);
    return sub_->hwnd != nullptr;
}

size_t FluentMenu::SubmenuDepth() const {
    for (size_t i = 0; i < deeper_subs_.size(); ++i)
        if (deeper_subs_[i].get() == sub_) return i + 1;
    return 0;
}

FluentMenu::SubmenuState* FluentMenu::SubmenuAt(size_t depth) {
    if (depth == 0) return &first_sub_;
    while (deeper_subs_.size() < depth) deeper_subs_.push_back(std::make_unique<SubmenuState>());
    return deeper_subs_[depth - 1].get();
}

void FluentMenu::SelectDeepestSubmenu() {
    sub_ = &first_sub_;
    for (const auto& state : deeper_subs_) {
        if (state->parent_row < 0) break;
        sub_ = state.get();
    }
}

void FluentMenu::CloseSubmenusFrom(size_t depth) {
    for (size_t i = depth; i <= deeper_subs_.size(); ++i) {
        auto* state = SubmenuAt(i);
        state->parent_row = state->hover = state->hover_swatch = state->pending_row = -1;
        state->close_pending = false;
        state->has_last_pt = false;
        if (state->bar_drag && GetCapture() == state->hwnd) ReleaseCapture();
        state->bar_hot = state->bar_drag = false;
        state->scroll_y = 0.0f;
        state->animating = false;
        state->dx = state->dy = 0;
        state->alpha = 255;
        state->surf.press = {};
        state->plate.Hide();
        if (state->hwnd) ShowWindow(state->hwnd, SW_HIDE);
    }
}

void FluentMenu::HideSubWindow() {
    sub_pending_row_ = -1;
    CloseSubmenusFrom(0);
    sub_ = &first_sub_;
}

bool FluentMenu::TickSubMotion() {
    if (!sub_->animating || sub_->parent_row < 0) return false;
    const float e = std::chrono::duration<float, std::milli>(
        std::chrono::steady_clock::now() - sub_->anim_start).count();
    const ::pulse::ui::motion::SpringSpec spec = sub_->fade ? ::pulse::ui::motion::spring::Pop : ::pulse::ui::motion::spring::Plate;
    const bool done = e >= 260.0f;
    const float k = done ? 1.0f : ::pulse::ui::motion::SpringProgress(spec, e);
    sub_->dx = static_cast<int>(std::lround(static_cast<float>(sub_->from_dx) * (1.0f - k)));
    sub_->dy = static_cast<int>(std::lround(static_cast<float>(sub_->from_dy) * (1.0f - k)));
    sub_->alpha = sub_->fade ? static_cast<BYTE>(std::lround(255.0f * ::pulse::ui::motion::EaseOutCubic(e / 110.0f))) : 255;
    if (done) {
        sub_->animating = false;
        sub_->dx = sub_->dy = 0;
        sub_->alpha = 255;
    }
    PresentSub(255);
    return !done;
}

HWND FluentMenu::SubmenuWheelTarget(POINT screen_pt) const {
    const auto hit = [&](const SubmenuState& state) -> HWND {
        RECT r{};
        if (state.parent_row < 0 || !IsWindowVisible(state.hwnd) || !GetWindowRect(state.hwnd, &r))
            return nullptr;
        InflateRect(&r, -ShadowMargin(), -ShadowMargin());
        POINT client = screen_pt;
        return PtInRect(&r, screen_pt) && ScreenToClient(state.hwnd, &client) && state.surf.Contains(client)
            ? state.hwnd : nullptr;
    };
    for (auto it = deeper_subs_.rbegin(); it != deeper_subs_.rend(); ++it)
        if (const HWND hwnd = hit(**it)) return hwnd;
    return hit(first_sub_);
}

float FluentMenu::SubMaxScrollPx() const {
    return (std::max)(0.0f, static_cast<float>(sub_->model.HeightPx()) - sub_->viewport_px);
}

bool FluentMenu::ScrollSubTo(float offset, bool keep_hover) {
    offset = std::clamp(offset, 0.0f, SubMaxScrollPx());
    if (std::abs(offset - sub_->scroll_y) < 0.01f) return false;
    sub_->scroll_y = offset;
    UpdateTooltip(-1);
    CloseSubmenusFrom(SubmenuDepth() + 1);
    sub_->pending_row = -1;
    if (!keep_hover) sub_->hover = sub_->hover_swatch = -1;
    sub_->plate.Hide();
    return true;
}

bool FluentMenu::ScrollSubRows(int rows) {
    const auto& model = sub_->model;
    if (!rows || model.Count() <= 0 || SubMaxScrollPx() <= 0.0f) return false;
    int first = 0;
    while (first < model.Count() - 1 && model.RowTopPx(first) < sub_->scroll_y - 0.5f) ++first;
    const int target = std::clamp(first + rows, 0, model.Count() - 1);
    return ScrollSubTo(target == 0 ? 0.0f : model.RowTopPx(target));
}

void FluentMenu::SetSubKeyboardHover(int row, int swatch) {
    sub_->hover = row;
    sub_->hover_swatch = swatch;
    if (row >= 0 && SubMaxScrollPx() > 0.0f) {
        const float top = sub_->model.RowTopPx(row);
        const float bottom = top + sub_->model.RowHeightPx(row);
        if (top < sub_->scroll_y) ScrollSubTo(row == 0 ? 0.0f : top, true);
        else if (bottom > sub_->scroll_y + sub_->viewport_px)
            ScrollSubTo(row + 1 == sub_->model.Count() ? SubMaxScrollPx() : bottom - sub_->viewport_px, true);
    }
    if (RenderSub()) PresentSub(255);
}

fluent::ScrollbarSpec FluentMenu::SubBarSpec() const {
    fluent::ScrollbarSpec bar;
    const float top = static_cast<float>(ShadowMargin());
    const float right = static_cast<float>(ShadowMargin() + sub_->model.WidthPx()) - 2.0f * scale_;
    bar.viewport = D2D1::RectF(right - 12.0f * scale_, top + 4.0f * scale_,
        right, top + sub_->viewport_px - 4.0f * scale_);
    bar.viewport_extent = sub_->viewport_px;
    bar.content_extent = static_cast<float>(sub_->model.HeightPx());
    bar.offset = sub_->scroll_y;
    bar.expand_progress = sub_->bar_hot || sub_->bar_drag ? 1.0f : 0.0f;
    bar.opacity = 1.0f;
    bar.enabled = SubMaxScrollPx() > 0.0f;
    return bar;
}

bool FluentMenu::SubBarPress(float x, float y) {
    const auto bar = SubBarSpec();
    if (!fluent::ScrollbarHitTest(bar, x, y)) return false;
    const auto thumb = fluent::ScrollbarThumbRect(bar, scale_);
    sub_->bar_grab = fluent::ScrollbarGrabOffset(thumb.top, thumb.bottom - thumb.top, y);
    sub_->bar_drag = sub_->bar_hot = true;
    sub_->hover = sub_->hover_swatch = sub_->pending_row = -1;
    SubBarDrag(y);
    return true;
}

bool FluentMenu::SubBarDrag(float y) {
    const auto bar = SubBarSpec();
    const auto thumb = fluent::ScrollbarThumbRect(bar, scale_);
    return ScrollSubTo(fluent::ScrollbarDragOffset(bar.viewport.top, bar.viewport.bottom - bar.viewport.top,
        thumb.bottom - thumb.top, SubMaxScrollPx(), y, sub_->bar_grab));
}

// Opens a cascading flyout for a row, anchored to its parent card's right
// edge (flips to the left when the work area runs out).
void FluentMenu::OpenPendingSubmenu(size_t depth, std::chrono::steady_clock::time_point now) {
    if (sub_->pending_row < 0 ||
        std::chrono::duration<double, std::milli>(now - sub_->pending_since).count() < sub_->pending_delay_ms)
        return;
    const int row = sub_->pending_row;
    sub_->pending_row = -1;
    if (row == sub_->hover) OpenSubmenu(row, depth + 1);
}

void FluentMenu::OpenSubmenu(int row, size_t depth) {
    MenuFirstFrameTimer first_frame("submenu");
    SubmenuState* parent = depth > 0 ? SubmenuAt(depth - 1) : nullptr;
    const FluentMenuModel& parent_model = parent ? parent->model : model_;
    const FluentMenuItem* it = parent_model.At(row);
    if (!it || !it->enabled || it->children.empty() || !compositor_) return;
    sub_ = SubmenuAt(depth);
    if (row == sub_->parent_row && !refreshing_sub_) return; // already showing this row's children
    if (!EnsureSubWindow()) return;
    UpdateTooltip(-1);
    if (GetEnvironmentVariableW(L"PULSE_MENU_LATENCY", nullptr, 0))
        LogWindowMaterial("menu cascade depth=%zu row=%d more=%d root_plate=%d", depth, row,
            it->placement_key == L"pulse:context-more", surf_.glass_plate_painted);
    ResetMaterialRefresh();
    CloseSubmenusFrom(depth + 1);
    sub_->model.SetRowHeightDip(model_.RowHeightPx() / scale_);
    sub_->plate.SetAnimationsEnabled(hover_motion_);
    const bool was_shown = sub_->parent_row >= 0 && IsWindowVisible(sub_->hwnd);
    const int shown_y = sub_->y + sub_->dy;
    sub_->surf.press = {};
    sub_->model.SetItems(it->children);
    sub_->model.Layout(compositor_->DwriteFactory(), scale_);
    sub_->parent_row = row;
    sub_->hover = -1;
    sub_->hover_swatch = -1;
    sub_->scroll_y = 0.0f;
    sub_->bar_hot = sub_->bar_drag = false;
    sub_pending_row_ = -1;

    HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return;
    if (!native_acrylic_active_ && material_tracking_) {
        const POINT parent_point{(parent ? parent->x : base_x_) + ShadowMargin() + 1,
            (parent ? parent->y : base_y_) + ShadowMargin() + 1};
        if (FitOwnerWork(owner_, parent_point, sub_->model.WidthPx() + 2*ShadowMargin(),
                         ShadowMargin(), sub_->model.RowHeightPx(), mi.rcWork))
            InflateRect(&mi.rcWork, -ShadowMargin(), -ShadowMargin());
    }
    const LONG available = (std::max)(1L, mi.rcWork.bottom - mi.rcWork.top - ShadowMargin() * 2L);
    sub_->viewport_px = static_cast<float>((std::min)(static_cast<LONG>(sub_->model.HeightPx()), available));
    const int content_w = sub_->model.WidthPx();
    const int w = content_w + ShadowMargin() * 2;
    const int h = static_cast<int>(sub_->viewport_px) + ShadowMargin() * 2;
    const int overlap = (int)std::lround(4.0f * scale_);
    // First child row lines up with the header row.
    const int parent_x = parent ? parent->x : base_x_;
    const int parent_y = parent ? parent->y : base_y_ + present_offset_;
    int y = parent_y + static_cast<int>((parent ? -parent->scroll_y : FilterHeaderPx() - scroll_y_) +
        parent_model.RowTopPx(row) - sub_->model.RowTopPx(0));
    int x = parent_x + parent_model.WidthPx() - overlap;

    // One rule for every flyout: the right side when the card fits there, the left only when it
    // does not. A deeper card keeps the direction its parent took (flipping each card independently
    // at the screen edge alternated over the ancestor cards).
    bool open_left = false;
    if (parent) {
        const int ancestor_x = depth > 1 ? SubmenuAt(depth - 2)->x : base_x_;
        open_left = parent->x < ancestor_x;
    }
    if (open_left || x + ShadowMargin() + content_w > mi.rcWork.right)
        x = parent_x - content_w + overlap;
    if (x + ShadowMargin() < mi.rcWork.left &&
        parent_x + parent_model.WidthPx() + content_w + ShadowMargin() - overlap <= mi.rcWork.right)
        x = parent_x + parent_model.WidthPx() - overlap;
    if (y + h - ShadowMargin() > mi.rcWork.bottom)
        y = mi.rcWork.bottom - h + ShadowMargin();
    if (y < mi.rcWork.top - ShadowMargin()) y = mi.rcWork.top - ShadowMargin();
    x = (std::max)(static_cast<int>(mi.rcWork.left) - ShadowMargin(), x);
    // A refreshed flyout (「更多」's 📌) keeps its place even when its header
    // row moved: it is where the pointer is.
    if (refreshing_sub_ && was_shown)
        y = (std::max)(static_cast<int>(mi.rcWork.top) - ShadowMargin(),
                       (std::min)(shown_y, static_cast<int>(mi.rcWork.bottom) - h + ShadowMargin()));
    sub_->x = x;
    sub_->y = y;
    sub_->surf.plate.reset();
    sub_->animating = false;
    sub_->dx = sub_->dy = 0;
    sub_->alpha = 255;
    // The initial reveal can ease in. When replacing a sibling, present the
    // new content directly at its own anchor; moving its hit target makes
    // fast up/down tracking feel sticky.
    sub_->plate.Hide();
    if (motion_ && !was_shown) {
        sub_->anim_start = std::chrono::steady_clock::now();
        sub_->animating = true;
        sub_->fade = true;
        const int travel = static_cast<int>(std::lround(6.0f * scale_));
        sub_->from_dx = x < parent_x ? travel : -travel;
        sub_->from_dy = 0;
        sub_->dx = sub_->from_dx;
        sub_->alpha = 0;
    }
    // Frame first, then show: a hidden flyout still holds the last child list
    // it presented, which would flash at full opacity for one frame.
    if (!was_shown) SetWindowPos(sub_->hwnd, nullptr, x + sub_->dx, y + sub_->dy, w, h,
                                 SWP_NOACTIVATE | SWP_NOZORDER);
    if (native_acrylic_active_ && !sub_->surf.native.Ready()) {
        const HRESULT hr = sub_->surf.native.Initialize(sub_->hwnd, compositor_->Dc(), dark_, native_backdrop_factory_);
        if (FAILED(hr)) {
            LogWindowMaterial("menu native sub Initialize hr=0x%08X", static_cast<unsigned>(hr));
            sub_->parent_row = -1;
            return;
        }
    }
    if (!RenderSub()) {
        // A sibling reused the HWND, but its old pixels no longer describe
        // these commands. Do not leave the stale card actionable.
        CloseSubmenusFrom(depth);
        return;
    }
    PresentSub(255);
    if (!open_ || sub_->parent_row < 0) return;
    SetWindowPos(sub_->hwnd, topmost_ ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    first_frame.Visible();
    if (Render()) Present(present_alpha_, present_offset_); // header row stays active
    if (GetEnvironmentVariableW(L"PULSE_MENU_LATENCY", nullptr, 0))
        LogWindowMaterial("menu cascade visible more=%d root_plate=%d child_plate=%d",
            it->placement_key == L"pulse:context-more", surf_.glass_plate_painted, sub_->surf.glass_plate_painted);
}

void FluentMenu::CloseSubmenu() {
    const bool was_open = sub_->parent_row >= 0;
    const size_t depth = SubmenuDepth();
    const int parent_row = sub_->parent_row;
    UpdateTooltip(-1);
    CloseSubmenusFrom(depth);
    sub_ = SubmenuAt(depth > 0 ? depth - 1 : 0);
    if (depth > 0) {
        sub_->hover = parent_row;
        if (RenderSub()) PresentSub(255);
    }
    if (was_open && open_ && !animating_out_ && Render()) Present(present_alpha_, present_offset_);
}

void FluentMenu::OnSubMouse(POINT client_pt, bool button_up) {
    if (!open_ || animating_out_ || sub_->parent_row < 0) return;
    const float y = (float)client_pt.y - (float)ShadowMargin();
    if (fluent::ScrollbarHitTest(SubBarSpec(), static_cast<float>(client_pt.x), static_cast<float>(client_pt.y)))
        return;
    int row = y >= 0 && y < sub_->viewport_px ? sub_->model.HitTestRow(y + sub_->scroll_y) : -1;
    const FluentMenuItem* it = sub_->model.At(row);
    if (it && (!it->enabled || (it->heading && !it->trailing_command))) {
        row = -1;
        it = nullptr;
    }
    const size_t depth = SubmenuDepth();
    const int trailing = TrailingCommandAt(it, static_cast<float>(client_pt.x),
        static_cast<float>(ShadowMargin() + sub_->model.WidthPx()), scale_);
    const bool header = it && !it->children.empty() && !trailing;
    // The pointer reached a flyout: the switch it was aiming past is off.
    sub_close_pending_ = false;
    if (depth == 0) {
        sub_pending_row_ = -1;
    } else {
        // Reaching this level also cancels the parent's pending switch / close.
        SubmenuState* parent = SubmenuAt(depth - 1);
        parent->pending_row = -1;
        parent->close_pending = false;
    }
    if (button_up) {
        if (header) { OpenSubmenu(row, depth + 1); return; }
        // A flyout row can have a distinct pin (or other trailing action).
        // Close only its descendants so the parent can reflow in place.
        if (trailing && it && !it->children.empty()) CloseSubmenusFrom(depth + 1);
        const int command = InvokeAt(sub_->model, row, static_cast<float>(client_pt.x));
        if (command != 0) {
            if (KeepOpen(command)) return;
            result_ = command;
            Dismiss();
        }
        return;
    }
    const auto* child = depth < deeper_subs_.size() ? deeper_subs_[depth].get() : nullptr;
    const bool child_open = child && child->parent_row >= 0 && child->hwnd && IsWindowVisible(child->hwnd);
    // Like the root card: while the pointer travels inside the triangle
    // towards the open child flyout, crossing a neighbour row (or the open
    // row's own 📌) neither switches nor closes it; a settled pointer on
    // another row closes it after 160 ms instead of at once.
    POINT screen = client_pt;
    ClientToScreen(sub_->hwnd, &screen);
    const bool aiming = child_open && sub_->has_last_pt && AimingAtWindow(child->hwnd, sub_->last_pt, screen);
    sub_->last_pt = screen;
    sub_->has_last_pt = true;
    const auto now = std::chrono::steady_clock::now();
    if (child_open && row == child->parent_row) {
        sub_->pending_row = -1;
        sub_->close_pending = false;
    } else if (header) {
        if (sub_->pending_row != row) {
            sub_->pending_row = row;
            sub_->pending_since = now;
            sub_->pending_delay_ms = aiming ? 300.0 : child_open ? 32.0 : 90.0;
        } else if (aiming) {
            sub_->pending_delay_ms = 300.0;
        }
    } else {
        sub_->pending_row = -1;
        if (child_open && row >= 0) {
            if (!sub_->close_pending) {
                sub_->close_pending = true;
                sub_->close_since = now;
            }
            sub_->close_delay_ms = aiming ? 300.0 : 160.0;
        }
    }
    UpdateTooltip(row, &sub_->model);
    const int swatch = HitTestSwatch(sub_->model, row, static_cast<float>(client_pt.x));
    if (row != sub_->hover || swatch != sub_->hover_swatch) {
        sub_->hover = row;
        sub_->hover_swatch = swatch;
        if (RenderSub()) PresentSub(255);
    }
}

void FluentMenu::OnMouse(POINT client_pt, bool button_up) {
    if (!open_ || animating_out_) return;
    float y = (float)client_pt.y - (float)ShadowMargin() - FilterHeaderPx();
    const float body_h = BodyHeightPx();
    int row = y >= 0 && y < body_h ? model_.HitTestRow(y + scroll_y_) : -1;
    const FluentMenuItem* it = model_.At(row);
    const int trailing = TrailingCommandAt(it, static_cast<float>(client_pt.x),
        static_cast<float>(ShadowMargin() + model_.WidthPx()), scale_);
    const bool flyout_header = it && it->enabled && !it->children.empty() && !trailing;
    if (button_up) {
        if (trailing && it && !it->children.empty()) HideSubWindow();
        if (flyout_header) {
            OpenSubmenu(row); // the row body only opens its children
            return;
        }
        if (row >= 0) {
            int cmd = InvokeAt(row, static_cast<float>(client_pt.x));
            if (cmd != 0) {
                if (KeepOpen(cmd)) return;
                result_ = cmd;
                Dismiss();
            }
        }
        return;
    }
    UpdateHover(row, HitTestSwatch(row, static_cast<float>(client_pt.x)));
    UpdateTooltip(row);
    // Flyout scheduling: a header opens after its delay (「更多」 at once,
    // others 90 ms); another row closes the open flyout after 160 ms. While
    // the pointer travels inside the triangle towards the open flyout, both
    // wait 300 ms, so cutting across a neighbour row does not switch.
    // Leaving the window (towards the flyout) keeps it open.
    POINT screen = client_pt;
    ClientToScreen(hwnd_, &screen);
    const bool aiming = sub_->parent_row >= 0 && AimingAtFlyout(screen);
    last_pointer_ = screen;
    has_last_pointer_ = true;
    const auto now = std::chrono::steady_clock::now();
    if (flyout_header) {
        if (row == sub_->parent_row) {
            sub_pending_row_ = -1;
            sub_close_pending_ = false;
        } else if (sub_pending_row_ != row) {
            sub_pending_row_ = row;
            sub_pending_since_ = now;
            sub_pending_delay_ms_ = aiming ? 300.0 : it->instant_flyout ? 0.0 : 90.0;
        } else if (aiming) {
            sub_pending_delay_ms_ = 300.0;
        }
    } else if (row >= 0) {
        sub_pending_row_ = -1;
        if (sub_->parent_row >= 0) {
            if (!sub_close_pending_) {
                sub_close_pending_ = true;
                sub_close_since_ = now;
            }
            sub_close_delay_ms_ = aiming ? 300.0 : 160.0;
        }
    } else {
        sub_pending_row_ = -1;
    }
}

// The pointer moves from its previous point into the triangle spanned by that
// point and the open flyout's near edge (6 px beyond its top and bottom).
bool FluentMenu::AimingAtFlyout(POINT p) const {
    if (!has_last_pointer_ || first_sub_.parent_row < 0 || !first_sub_.hwnd) return false;
    return AimingAtWindow(first_sub_.hwnd, last_pointer_, p);
}

// Same test for any cascade level; `from` is the previous pointer position.
bool FluentMenu::AimingAtWindow(HWND flyout, POINT from, POINT p) const {
    RECT r{};
    if (!flyout || !GetWindowRect(flyout, &r)) return false;
    const int margin = ShadowMargin();
    r.left += margin; r.right -= margin; r.top += margin; r.bottom -= margin;
    const POINT a = from;
    const LONG edge = a.x <= r.left ? r.left : a.x >= r.right ? r.right : -1;
    if (edge < 0) return false;
    const POINT b{ edge, r.top - 6 };
    const POINT c{ edge, r.bottom + 6 };
    auto cross = [](POINT o, POINT u, POINT v) {
        return static_cast<double>(u.x - o.x) * (v.y - o.y) - static_cast<double>(u.y - o.y) * (v.x - o.x);
    };
    const double d1 = cross(a, b, p), d2 = cross(b, c, p), d3 = cross(c, a, p);
    const bool neg = d1 < 0 || d2 < 0 || d3 < 0;
    const bool pos = d1 > 0 || d2 > 0 || d3 > 0;
    return !(neg && pos) && (p.x != a.x || p.y != a.y);
}

void FluentMenu::RefreshFirstSubmenu() {
    const int row = first_sub_.parent_row;
    const FluentMenuItem* it = model_.At(row);
    if (row < 0 || !it || it->children.empty()) return;
    const int hover = first_sub_.hover;
    const float scroll = first_sub_.scroll_y;
    sub_ = &first_sub_;
    refreshing_sub_ = true;
    OpenSubmenu(row, 0);
    refreshing_sub_ = false;
    sub_ = &first_sub_;
    const int w = first_sub_.model.WidthPx() + ShadowMargin() * 2;
    const int h = static_cast<int>(first_sub_.viewport_px) + ShadowMargin() * 2;
    SetWindowPos(first_sub_.hwnd, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    first_sub_.hover = hover < first_sub_.model.Count() ? hover : -1;
    if (scroll > 0.0f) ScrollSubTo(scroll, true);
    if (RenderSub()) PresentSub(255);
}

void FluentMenu::UpdateTooltip(int row, const FluentMenuModel* source) {
    const auto& rows = source ? *source : model_;
    const auto* item = rows.At(row);
    // Ellipsized labels (long Explorer verbs) show their full text.
    const std::wstring text = !item ? std::wstring{}
        : !item->tooltip.empty() ? item->tooltip
        : rows.Truncated(row) ? item->text : std::wstring{};
    if (text == tooltip_text_) return;
    tooltip_text_ = text;
    if (text.empty()) {
        if (tooltip_) ShowWindow(tooltip_, SW_HIDE);
        return;
    }
    if (!tooltip_ && hwnd_) {
        // No create param: the shared wndproc treats it as a plain window.
        tooltip_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                                   WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                                   kMenuClass, L"PulseMenuTip", WS_POPUP, 0, 0, 1, 1, hwnd_,
                                   nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    if (!tooltip_ || !RenderTip(text)) {
        if (tooltip_) ShowWindow(tooltip_, SW_HIDE);
        tooltip_text_.clear();
        return;
    }
    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int x = pt.x + static_cast<int>(12.0f * scale_);
    int y = pt.y + static_cast<int>(18.0f * scale_);
    x = (std::min)(x, static_cast<int>(mi.rcWork.right) - tip_surf_.w);
    if (y + tip_surf_.h > mi.rcWork.bottom) y = pt.y - tip_surf_.h - static_cast<int>(8.0f * scale_);
    x = (std::max)(x, static_cast<int>(mi.rcWork.left));
    y = (std::max)(y, static_cast<int>(mi.rcWork.top));
    if (!SubmitLayered(tooltip_, tip_surf_, {x, y}, 255)) {
        ShowWindow(tooltip_, SW_HIDE);
        tooltip_text_.clear();
        return;
    }
    SetWindowPos(tooltip_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

bool FluentMenu::RenderTip(const std::wstring& text) {
    ID2D1DeviceContext* dc = compositor_ ? compositor_->Dc() : nullptr;
    IDWriteFactory2* dwrite = compositor_ ? compositor_->DwriteFactory() : nullptr;
    ComPtr<IDWriteTextFormat> scaled_fmt = MakeFormat(dwrite, 12.0f * scale_);
    IDWriteTextFormat* fmt = scaled_fmt.get()
        ? scaled_fmt.get()
        : (compositor_ ? compositor_->SmallFormat() : nullptr);
    if (!dc || !dwrite || !fmt || text.empty()) return false;
    const MenuPixelDpiScope pixel_dpi(dc);
    std::vector<std::wstring> lines;
    for (size_t start = 0;;) {
        const size_t nl = text.find(L'\n', start);
        lines.push_back(text.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start));
        if (nl == std::wstring::npos || lines.size() >= 6) break;
        start = nl + 1;
    }
    float tw = 0.0f;
    for (const auto& line : lines) tw = (std::max)(tw, MeasureWidth(dwrite, fmt, line));
    const float line_h = 18.0f * scale_;
    const bool multi = lines.size() > 1;
    const int w = static_cast<int>(std::ceil((std::min)(tw + 20.0f * scale_, 480.0f * scale_)));
    const int h = static_cast<int>(std::ceil(multi ? 10.0f * scale_ + line_h * lines.size() : 28.0f * scale_));
    if (w <= 0 || h <= 0) return false;

    D2D1_SIZE_U size{static_cast<UINT32>(w), static_cast<UINT32>(h)};
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    auto& tip = tip_surf_;
    if (tip.dc_key != dc || tip.tw != w || tip.th != h) {
        tip.target.reset();
        tip.readback.reset();
        tip.dc_key = dc;
        tip.tw = w;
        tip.th = h;
    }
    if (!tip.target.get() && FAILED(dc->CreateBitmap(size, nullptr, 0, props, &tip.target))) return false;
    ComPtr<ID2D1Image> old_target;
    dc->GetTarget(&old_target);
    dc->SetTarget(tip.target.get());
    const D2D1_TEXT_ANTIALIAS_MODE old_text_aa = dc->GetTextAntialiasMode();
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    const bool high_contrast = IsHighContrast();
    const TextContrastScope text_contrast_scope(high_contrast);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    const Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
    // The layered window has nothing behind it: flatten the flyout colour onto bg.
    D2D1_COLOR_F fill = theme.surface_flyout;
    const float a = fill.a;
    fill = D2D1::ColorF(fill.r * a + theme.bg.r * (1.0f - a), fill.g * a + theme.bg.g * (1.0f - a),
                        fill.b * a + theme.bg.b * (1.0f - a), 1.0f);
    const float r = 4.0f * scale_;
    const D2D1_RECT_F card = D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f);
    ComPtr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(fill, &brush);
    if (brush.get()) {
        if (!painter_.BeginFrame(theme, high_contrast) ||
            !painter_.Glass().Widget(GlassWidget::Tooltip, card, {}, {}, 8.0f * scale_)) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.get());
            brush->SetColor(theme.stroke_card);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(card, r, r), brush.get(), 1.0f);
        }
        brush->SetColor(theme.text);
        for (size_t i = 0; i < lines.size(); ++i) {
            const float top = multi ? 5.0f * scale_ + line_h * i : 0.0f;
            const float row_h = multi ? line_h : static_cast<float>(h);
            ComPtr<IDWriteTextLayout> layout;
            if (FAILED(dwrite->CreateTextLayout(lines[i].c_str(), static_cast<UINT32>(lines[i].size()), fmt,
                    (std::max)(1.0f, w - 20.0f * scale_), row_h, &layout)) || !layout.get()) continue;
            layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            compositor_->DrawTextLayout(D2D1::Point2F(10.0f * scale_, top), layout.get(), brush.get(),
                                        D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
    const HRESULT hr = dc->EndDraw();
    dc->SetTextAntialiasMode(old_text_aa);
    dc->SetTarget(old_target.get());
    if (FAILED(hr) || !brush.get()) {
        tip.target.reset();
        tip.readback.reset();
        return false;
    }
    return tip.Stage(dc, tip.target.get());
}

void FluentMenu::UpdateHover(int row, int swatch) {
    if (row >= 0) {
        const FluentMenuItem* it = model_.At(row);
        if (it && (!it->enabled || (it->heading && !it->trailing_command))) {
            row = -1;
            swatch = -1;
        } else if (!it || it->quick_swatches.empty()) {
            swatch = -1;
        } else if (HasLayoutTiles(*it) && swatch < 0) {
            swatch = 0;
        }
    }
    if (row == hover_row_ && swatch == hover_swatch_) return;
    UpdateTooltip(-1);
    hover_row_ = row;
    hover_swatch_ = swatch;
    if (row >= 0 && Scrollable()) {
        const float top = model_.RowTopPx(row);
        // The first row of a palette group brings its heading along.
        const FluentMenuItem* above = model_.At(row - 1);
        const float reveal = above && above->heading ? model_.RowTopPx(row - 1) : top;
        if (reveal < scroll_y_) scroll_y_ = reveal <= model_.RowTopPx(0) + 0.5f ? 0.0f : reveal;
        if (top + model_.RowHeightPx(row) > scroll_y_ + ViewportPx())
            scroll_y_ = row == model_.Count() - 1 ? MaxScrollPx()
                                                  : top + model_.RowHeightPx(row) - ViewportPx();
    }
    if (Render()) Present(present_alpha_, present_offset_);
}

int FluentMenu::HitTestSwatch(int row, float client_x) const {
    return HitTestSwatch(model_, row, client_x);
}

int FluentMenu::HitTestSwatch(const FluentMenuModel& model, int row, float client_x) const {
    const FluentMenuItem* item = model.At(row);
    if (!item || !item->enabled || item->quick_swatches.empty()) return -1;
    const auto strip = LayoutSwatches(*item, static_cast<float>(model.WidthPx()),
                                     static_cast<float>(ShadowMargin()), scale_);
    for (size_t i = 0; i < item->quick_swatches.size(); ++i) {
        if (std::abs(client_x - strip.Center(i)) <= strip.radius)
            return static_cast<int>(i);
    }
    return -1;
}

int FluentMenu::InvokeRow(int row) {
    const FluentMenuItem* it = model_.At(row);
    if (!it || !it->enabled) return 0;
    return it->heading ? it->trailing_command : it->command;
}

int FluentMenu::InvokeAt(int row, float client_x) const {
    return InvokeAt(model_, row, client_x);
}

int FluentMenu::InvokeAt(const FluentMenuModel& model, int row, float client_x) const {
    const FluentMenuItem* item = model.At(row);
    if (const int trailing = TrailingCommandAt(item, client_x,
            static_cast<float>(ShadowMargin() + model.WidthPx()), scale_)) return trailing;
    if (!item || !item->enabled || item->quick_swatches.empty())
        return item && item->enabled && !item->heading ? item->command : 0;
    const int swatch = HitTestSwatch(model, row, client_x);
    if (swatch >= 0) return item->quick_swatches[static_cast<size_t>(swatch)].command;
    return item->command;
}

bool FluentMenu::HandleMnemonicKey(const MSG& msg) {
    if (filter_fn_ || animating_out_ || !open_) return false;
    if (msg.message != WM_KEYDOWN && msg.message != WM_SYSKEYDOWN) return false;
    if (GetKeyState(VK_CONTROL) & 0x8000) return false; // Ctrl+C etc. stay app shortcuts
    UINT vk = static_cast<UINT>(msg.wParam);
    // An active IME (Chinese/Japanese input in the window behind) reports
    // VK_PROCESSKEY; menus take the physical key, as native menus do.
    if (vk == VK_PROCESSKEY) vk = ImmGetVirtualKey(msg.hwnd);
    wchar_t latin = 0;
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))
        latin = static_cast<wchar_t>(vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        latin = static_cast<wchar_t>(L'0' + (vk - VK_NUMPAD0));
    // The keyboard layout's own character covers non-Latin access keys.
    const UINT mapped = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR);
    wchar_t layout = (mapped & 0x80000000u) ? 0 : static_cast<wchar_t>(mapped & 0xFFFF);
    if (layout <= L' ') layout = 0;
    if (!latin && !layout) return false; // navigation / function keys

    // Keys go to the flyout only once it has a highlighted row, like native
    // menus: a flyout merely opened by hovering leaves the parent current.
    const bool in_sub = sub_->parent_row >= 0 && sub_->hover >= 0;
    const FluentMenuModel& model = in_sub ? sub_->model : model_;
    const auto targets = FindMenuMnemonic(model.Items(), latin, layout);
    if (targets.empty()) return true;
    if (targets.size() == 1) {
        const MenuMnemonicTarget target = targets.front();
        const FluentMenuItem* item = model.At(target.row);
        if (!item) return true;
        if (target.swatch >= 0) {
            result_ = item->quick_swatches[static_cast<size_t>(target.swatch)].command;
            Dismiss();
        } else if (!item->children.empty()) {
            if (in_sub) SetSubKeyboardHover(target.row);
            else UpdateHover(target.row);
            OpenSubmenu(target.row, in_sub ? SubmenuDepth() + 1 : 0);
            SetSubKeyboardHover(sub_->model.FirstEnabled());
        } else if ((item->heading ? item->trailing_command : item->command) != 0) {
            result_ = item->heading ? item->trailing_command : item->command;
            Dismiss();
        }
        return true;
    }
    const size_t next = NextMenuMnemonicTarget(targets, in_sub ? sub_->hover : hover_row_,
                                               in_sub ? sub_->hover_swatch : hover_swatch_);
    if (in_sub) {
        SetSubKeyboardHover(targets[next].row, targets[next].swatch);
    } else {
        CloseSubmenu();
        UpdateHover(targets[next].row, targets[next].swatch);
    }
    return true;
}

float FluentMenu::FilterHeaderPx() const {
    if (!filter_fn_ || external_edit_) return 0.0f;
    if (anchor_to_rect_) {
        const float h = static_cast<float>(anchor_rect_.bottom - anchor_rect_.top);
        return (std::max)(h, 32.0f * scale_);
    }
    return 44.0f * scale_;
}

bool FluentMenu::IsPaletteHwnd(HWND hwnd) const {
    if (!hwnd) return false;
    if (hwnd == hwnd_ || hwnd == edit_ || hwnd == external_edit_ || hwnd == first_sub_.hwnd) return true;
    for (const auto& state : deeper_subs_) if (hwnd == state->hwnd) return true;
    return false;
}

std::wstring FluentMenu::FilterPlaceholder() const {
    return filter_placeholder_.empty()
        ? pulse::l10n::Get(pulse::l10n::StringId::TabMenuSearch) : filter_placeholder_;
}

bool FluentMenu::EnsureFilterEdit() {
    if (!filter_fn_ || !hwnd_ || external_edit_) return false;
    // The menu outlives settings changes: follow the interface font size.
    if (!edit_font_ || edit_font_generation_ != typography::Generation() ||
        std::abs(edit_font_scale_ - scale_) > 0.001f) {
        if (HFONT font = typography::CreateEditFont(scale_)) {
            if (edit_font_) DeleteObject(edit_font_);
            edit_font_ = font;
            edit_font_generation_ = typography::Generation();
            edit_font_scale_ = scale_;
            if (edit_) SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), FALSE);
        }
    }
    if (edit_brush_) { DeleteObject(edit_brush_); edit_brush_ = nullptr; }
    edit_brush_ = CreateSolidBrush(dark_ ? RGB(30, 30, 30) : RGB(255, 255, 255));
    if (!edit_) {
        edit_ = CreateChildEdit(hwnd_);
        if (!edit_) return false;
        SetWindowTheme(edit_, L"", L"");
        SendMessageW(edit_, WM_SETFONT, (WPARAM)edit_font_, TRUE);
        SetWindowSubclass(edit_, FilterEditProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    const bool on_glass = (glass_surface_ || native_acrylic_active_) && !IsHighContrast();
    filter_parent_painted_ = on_glass && SetChildEditParentPainted(edit_, true);
    if (!filter_parent_painted_) SetChildEditParentPainted(edit_, false);
    // The same edit is reused by popups with different prompts.
    const auto placeholder = FilterPlaceholder();
    SendMessageW(edit_, EM_SETCUEBANNER, TRUE,
        reinterpret_cast<LPARAM>(placeholder.c_str()));
    return true;
}

void FluentMenu::ApplyFilterLead() {
    if (!edit_) return;
    if (filter_lead_.empty()) {
        RemovePropW(edit_, L"Pulse.EditLead");
        RemovePropW(edit_, L"Pulse.EditLeadColor");
        RemovePropW(edit_, L"Pulse.EditTail");
        return;
    }
    // Dark: the accent lifted toward white, as accent text reads there.
    const float lift = dark_ ? 0.45f : 0.0f;
    const auto channel = [lift](float c) {
        return static_cast<UINT_PTR>(std::lround((c + (1.0f - c) * lift) * 255.0f)) & 0xFFu;
    };
    const UINT_PTR rgb = 0x01000000u | channel(accent_.r) | (channel(accent_.g) << 8) | (channel(accent_.b) << 16);
    SetPropW(edit_, L"Pulse.EditLead", const_cast<wchar_t*>(filter_lead_.c_str()));
    SetPropW(edit_, L"Pulse.EditLeadColor", reinterpret_cast<HANDLE>(rgb));
    if (filter_lead_hint_.empty()) RemovePropW(edit_, L"Pulse.EditTail");
    else SetPropW(edit_, L"Pulse.EditTail", const_cast<wchar_t*>(filter_lead_hint_.c_str()));
}

RECT FluentMenu::FilterEditBoundsPx(float card_drop) const {
    const float s = scale_, margin = static_cast<float>(ShadowMargin());
    const float header = FilterHeaderPx();
    const float left = margin + (anchor_to_rect_ ? 12.0f : 42.0f) * s;
    const float right = margin + model_.WidthPx() - (anchor_to_rect_ ? 8.0f : 16.0f) * s;
    const float inset_top = anchor_to_rect_ ? 0.0f : 6.0f * s;
    const float inset_bottom = anchor_to_rect_ ? 0.0f : 4.0f * s;
    const int cell_h = (std::max)(18, static_cast<int>(std::lround(header - inset_top - inset_bottom)));
    const int line_h = EditLineHeight(edit_, edit_font_, cell_h);
    const LONG x = std::lround(left);
    const LONG y = std::lround(margin + card_drop + inset_top) + (std::max)(0, (cell_h - line_h) / 2);
    return {x, y, x + (std::max)(40L, std::lround(right - left)), y + line_h};
}

void FluentMenu::PlacePaintedFilterEdit(const RECT& bounds) {
    RECT old{};
    GetWindowRect(edit_, &old);
    MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&old), 2);
    if (EqualRect(&bounds, &old) && (GetWindowLongPtrW(edit_, GWL_STYLE) & WS_VISIBLE)) return;
    SetWindowPos(edit_, HWND_TOP, bounds.left, bounds.top, bounds.right - bounds.left,
                 bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void FluentMenu::PlaceFilterEdit(int y_offset_px) {
    if (!edit_ || !filter_fn_ || external_edit_ || filter_parent_painted_) return;
    const float s = scale_;
    int x = 0, y = 0, w = 40, cell_h = 18;
    if (anchor_to_rect_) {
        const float left = 12.0f * s;
        const float right = 8.0f * s;
        x = anchor_rect_.left + static_cast<int>(std::lround(left));
        w = std::max(40, static_cast<int>(std::lround(
            static_cast<float>(anchor_rect_.right - anchor_rect_.left) - left - right)));
        cell_h = std::max(18, static_cast<int>(anchor_rect_.bottom - anchor_rect_.top));
        y = anchor_rect_.top;
    } else {
        const float header = FilterHeaderPx();
        const float field_l = static_cast<float>(ShadowMargin()) + 8.0f * s;
        const float field_t = static_cast<float>(ShadowMargin()) + 6.0f * s;
        const float field_r = static_cast<float>(ShadowMargin() + model_.WidthPx()) - 8.0f * s;
        const float field_b = static_cast<float>(ShadowMargin()) + header - 4.0f * s;
        const float text_l = field_l + 34.0f * s;
        const float text_r = field_r - 8.0f * s;
        x = base_x_ + static_cast<int>(std::lround(text_l));
        y = base_y_ + y_offset_px + static_cast<int>(std::lround(field_t));
        w = std::max(40, static_cast<int>(std::lround(text_r - text_l)));
        cell_h = std::max(18, static_cast<int>(std::lround(field_b - field_t)));
    }
    const int line_h = EditLineHeight(edit_, edit_font_, cell_h);
    y += std::max(0, (cell_h - line_h) / 2);
    POINT client{x, y};
    ScreenToClient(hwnd_, &client);
    SetWindowPos(edit_, HWND_TOP, client.x, client.y, w, line_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void FluentMenu::HideFilterEdit() {
    if (edit_ && IsWindow(edit_)) ShowWindow(edit_, SW_HIDE);
}

void FluentMenu::SyncFilterFromEdit() {
    const HWND edit = external_edit_ ? external_edit_ : edit_;
    if (!edit || !filter_fn_) return;
    const int length = GetWindowTextLengthW(edit);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    text.resize(GetWindowTextW(edit, text.data(), length + 1));
    if (filter_query_ == text) return;
    if (TakeEmptyFilterKey(text)) {
        SetWindowTextW(edit, L"");
        return;
    }
    filter_query_ = std::move(text);
    RefreshFilter();
}

bool FluentMenu::TakeEmptyFilterKey(const std::wstring& typed) {
    if (!filter_query_.empty() || typed.size() != 1) return false;
    for (const auto& [key, command] : empty_filter_keys_) {
        if (key != typed[0]) continue;
        result_ = command;
        Dismiss();
        return true;
    }
    return false;
}

LRESULT CALLBACK FluentMenu::ExternalFilterEditProc(HWND hwnd, UINT msg, WPARAM wParam,
        LPARAM lParam, UINT_PTR, DWORD_PTR data) {
    auto* self = reinterpret_cast<FluentMenu*>(data);
    if (msg == WM_IME_STARTCOMPOSITION) self->filter_composing_ = true;
    if (msg == WM_IME_ENDCOMPOSITION) self->filter_composing_ = false;
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && self->HandleFilterKey(msg, wParam))
        return 0;
    if (!self->filter_composing_ && msg == WM_CHAR && (wParam == VK_RETURN || wParam == VK_ESCAPE || wParam == VK_TAB))
        return 0;
    const auto result = DefSubclassProc(hwnd, msg, wParam, lParam);
    if (!self->filter_composing_ && (msg == WM_CHAR || msg == WM_SETTEXT || msg == WM_PASTE || msg == WM_CUT ||
        msg == WM_CLEAR || msg == WM_UNDO || msg == WM_KEYDOWN || msg == WM_IME_ENDCOMPOSITION))
        self->SyncFilterFromEdit();
    return result;
}

LRESULT CALLBACK FluentMenu::FilterEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                            UINT_PTR, DWORD_PTR dwRefData) {
    auto* self = reinterpret_cast<FluentMenu*>(dwRefData);
    if (!self) return DefSubclassProc(hwnd, msg, wParam, lParam);
    // Menu-specific: IME state, navigation keys and live filtering.
    if (msg == WM_IME_STARTCOMPOSITION) self->filter_composing_ = true;
    if (msg == WM_IME_ENDCOMPOSITION) self->filter_composing_ = false;
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && !self->filter_composing_ &&
        (wParam == VK_ESCAPE || wParam == VK_UP || wParam == VK_DOWN || wParam == VK_RETURN)) {
        self->HandleFilterKey(msg, wParam);
        return 0;
    }
    if (msg == WM_CHAR && (wParam == VK_RETURN || wParam == VK_ESCAPE)) return 0;
    // ← → open and close a row's flyout; otherwise they move the caret.
    if (msg == WM_KEYDOWN && !self->filter_composing_ && (wParam == VK_LEFT || wParam == VK_RIGHT) &&
        self->HandleFilterKey(msg, wParam))
        return 0;
    // Everything visual is the shared hosted-edit handling: LumaText
    // presentation, the caret timer, and the switch back to the native EDIT
    // when a layered present fails (so the filter never turns invisible).
    LRESULT result = 0;
    if (!self->compositor_) {
        result = DefSubclassProc(hwnd, msg, wParam, lParam);
    } else {
        const D2D1_COLOR_F fg = ColorFromRef(EditTextColor(self->dark_));
        const D2D1_COLOR_F bg = ColorFromRef(EditBackColor(self->dark_));
        IDWriteTextFormat* format = self->painter_.RampFormat(fluent::Painter::TextRamp::Body);
        if (!HandleChildEditMessage(*self->compositor_, format, fg, bg, EditBackBrush(self->edit_brush_),
                                    hwnd, msg, wParam, lParam, result)) {
            result = DefPresentedChildEditProc(*self->compositor_, format, fg, bg, hwnd, msg, wParam, lParam);
        }
    }
    // Delete has no WM_CHAR; every message that can change the text resyncs
    // (SyncFilterFromEdit returns early when nothing changed).
    if (!self->filter_composing_ &&
        (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR ||
         msg == WM_UNDO || msg == WM_SETTEXT || msg == WM_IME_ENDCOMPOSITION))
        self->SyncFilterFromEdit();
    return result;
}

bool FluentMenu::AppendFilterChar(wchar_t ch) {
    if (!filter_fn_ || ch < 32 || ch == 127) return false;
    if (TakeEmptyFilterKey(std::wstring(1, ch))) return true;
    filter_query_.push_back(ch);
    RefreshFilter();
    return true;
}

void FluentMenu::PasteFilterText() {
    if (!filter_fn_ || !OpenClipboard(hwnd_ ? hwnd_ : owner_)) return;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (data) {
        if (const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(data))) {
            for (const wchar_t* p = text; *p; ++p) {
                if (*p >= 32 && *p != 127) filter_query_.push_back(*p);
            }
            GlobalUnlock(data);
            RefreshFilter();
        }
    }
    CloseClipboard();
}

bool FluentMenu::HandleFilterKey(UINT msg, WPARAM wParam) {
    if (filter_composing_) return false;
    if (!filter_fn_ || animating_out_) return false;
    if (msg == WM_CHAR || msg == WM_SYSCHAR)
        return AppendFilterChar(static_cast<wchar_t>(wParam));
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN) return false;

    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl && wParam == VK_TAB) {
        result_ = 0;
        open_ = false;
        forward_tab_key_ = true;
        UpdateTooltip(-1);
        HideFilterEdit();
        HideSubWindow();
        HideRootWindow();
        return true;
    }
    // A row's flyout (the palette's 排序方式 ›): → or Enter opens it, ↑ ↓
    // move in it, Enter runs the choice, ← or Esc closes only the flyout.
    if (sub_->parent_row >= 0 && sub_->hover >= 0) {
        if (wParam == VK_ESCAPE || wParam == VK_LEFT) {
            CloseSubmenu();
            return true;
        }
        if (wParam == VK_DOWN || wParam == VK_UP) {
            SetSubKeyboardHover(sub_->model.NextEnabled(sub_->hover, wParam == VK_DOWN ? 1 : -1));
            return true;
        }
        if (wParam == VK_RETURN || wParam == VK_RIGHT) {
            const FluentMenuItem* child = sub_->model.At(sub_->hover);
            if (child && child->enabled && !child->children.empty()) {
                OpenSubmenu(sub_->hover, SubmenuDepth() + 1);
                SetSubKeyboardHover(sub_->model.FirstEnabled());
            } else if (child && child->enabled && (child->heading ? child->trailing_command : child->command) != 0) {
                result_ = child->heading ? child->trailing_command : child->command;
                Dismiss();
            }
            return true;
        }
    }
    if (wParam == VK_RIGHT || wParam == VK_RETURN) {
        const FluentMenuItem* row = hover_row_ >= 0 ? model_.At(hover_row_) : nullptr;
        bool caret_at_end = true;  // → still moves the caret inside the text
        if (wParam == VK_RIGHT) {
            const HWND edit = external_edit_ ? external_edit_ : edit_;
            if (edit) {
                DWORD lo = 0, hi = 0;
                SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&lo), reinterpret_cast<LPARAM>(&hi));
                caret_at_end = lo == hi && static_cast<int>(hi) >= GetWindowTextLengthW(edit);
            }
        }
        if (row && row->enabled && !row->children.empty() && caret_at_end) {
            if (sub_->parent_row != hover_row_) OpenSubmenu(hover_row_);
            SetSubKeyboardHover(sub_->model.FirstEnabled());
            return true;
        }
        if (wParam == VK_RIGHT) return false;
    }
    if (wParam == VK_ESCAPE) {
        UpdateTooltip(-1);
        result_ = 0;
        HideFilterEdit();
        animating_out_ = true;
        anim_start_ = std::chrono::steady_clock::now();
        return true;
    }
    if (wParam == VK_DOWN || wParam == VK_UP) {
        int next = hover_row_ < 0
            ? model_.FirstEnabled()
            : model_.NextEnabled(hover_row_, wParam == VK_DOWN ? 1 : -1);
        UpdateHover(next);
        return true;
    }
    if (wParam == VK_RETURN) {
        int cmd = 0;
        if (hover_row_ >= 0) {
            const FluentMenuItem* it = model_.At(hover_row_);
            cmd = it && it->enabled && hover_swatch_ >= 0 &&
                          static_cast<size_t>(hover_swatch_) < it->quick_swatches.size()
                      ? it->quick_swatches[static_cast<size_t>(hover_swatch_)].command
                      : InvokeRow(hover_row_);
        }
        // A highlighted row without a command of its own (a swatch strip
        // under the resting pointer) must not swallow Enter: commit the text.
        if (cmd != 0) {
            result_ = cmd;
        } else {
            filter_committed_ = true;
            result_ = 0;
        }
        Dismiss();
        return true;
    }
    if (wParam == VK_BACK) {
        if (edit_ || external_edit_) return false;
        if (!filter_query_.empty()) {
            filter_query_.pop_back();
            RefreshFilter();
        }
        return true;
    }
    if (ctrl && (wParam == L'V' || wParam == L'v')) {
        if (edit_ || external_edit_) return false;
        PasteFilterText();
        return true;
    }
    return false;
}

void FluentMenu::HideRootWindow() {
    ResetMaterialRefresh();
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    const HWND foreground = GetForegroundWindow();
    const HWND owner = owner_ ? GetAncestor(owner_, GA_ROOT) : nullptr;
    // Hand activation back before hiding the active popup, otherwise Windows
    // may choose another application's previous window. Never undo an Alt+Tab
    // or a secure-desktop transition (which can report no foreground window).
    if (foreground && IsPaletteHwnd(foreground) && owner &&
        IsWindowVisible(owner) && IsWindowEnabled(owner) && !IsIconic(owner)) {
        SetForegroundWindow(owner);
    }
    ShowWindow(hwnd_, SW_HIDE);
}

int FluentMenu::RunModalLoop() {
    MSG msg{};
    const HWND initial_foreground = GetForegroundWindow();
    const HWND owner_root = owner_ ? GetAncestor(owner_, GA_ROOT) : nullptr;
    bool owner_was_foreground = false;
    // The fade-out starts from what is on screen: a dismiss during the
    // fade-in must not flash back to opaque or snap the slide into place.
    bool fade_out_started = false;
    BYTE out_alpha = 255;
    int out_offset = 0;
    while (open_) {
        // WM_ACTIVATE is sent, not queued. A non-activating menu can
        // outlive its owner unless we also check the actual foreground.
        const HWND foreground = GetForegroundWindow();
        const bool palette_active = IsPaletteHwnd(foreground);
        if (activate_on_open_) {
            if (palette_active) activation_confirmed_ = true;
            else if (activation_confirmed_ || std::chrono::steady_clock::now() - anim_start_ > std::chrono::milliseconds(250)) {
                result_ = 0;
                open_ = false;
                break;
            }
        } else if (foreground) {
            if (palette_active || (owner_root && GetAncestor(foreground, GA_ROOT) == owner_root)) {
                owner_was_foreground = true;
            } else if (owner_was_foreground || foreground != initial_foreground) {
                result_ = 0;
                open_ = false;
                break;
            }
        }
        bool animating = false;
        // Animation progress (fade + slide for open, fade for dismiss).
        if (hwnd_) {
            double elapsed = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - anim_start_).count();
            if (animating_out_) {
                if (!fade_out_started) {
                    fade_out_started = true;
                    out_alpha = present_alpha_;
                    out_offset = present_offset_;
                }
                // Exit is quicker than entry: 90ms, shrinking to 0.97 about the
                // anchor while fading from the alpha on screen.
                const float kOutMs = motion_ ? 90.0f : 1.0f;
                float t = (float)(elapsed / kOutMs);
                if (t >= 1.0f) {
                    open_ = false;
                    HideRootWindow();
                    break;
                }
                if (motion_) {
                    close_k_ = t;
                    open_t_ms_ = -1.0f;
                    Render();
                }
                const float fade = 1.0f - t * t;  // ease-in
                Present((BYTE)std::lround(out_alpha * fade), out_offset);
                for (size_t depth = 0; depth <= deeper_subs_.size(); ++depth) {
                    sub_ = SubmenuAt(depth);
                    if (sub_->parent_row < 0) break;
                    PresentSub((BYTE)std::lround(255.0f * fade));
                }
                sub_ = &first_sub_;
                animating = true;
            } else {
                // One short opaque container settle; hover motion remains independent.
                fluent::MotionSpec spec{ 120.0f, fluent::EasingCurve::OutQuad };
                float t = fluent::EvaluateMotion(spec, (float)elapsed);
                if (open_t_ms_ >= 0.0f) {
                    const float kOpenMs = 100.0f;
                    const float e = static_cast<float>(elapsed);
                    open_t_ms_ = e >= kOpenMs ? -1.0f : e;
                    if (Render()) Present(255, 0);
                    animating = open_t_ms_ >= 0.0f;
                } else if (present_alpha_ == 255 && present_offset_ == 0) {
                    // settled
                } else if (!motion_) {
                    Present(255, 0);
                } else if (t < 1.0f) {
                    const float dip = (anchor_to_rect_ && filter_fn_)
                        ? 0.0f : fluent::motion::MenuTravelDip * scale_;
                    Present((BYTE)(255 * t),
                            (int)std::lround(static_cast<float>(slide_sign_) * dip * (1.0f - t)));
                    animating = true;
                } else {
                    Present(255, 0);
                }
            }
        }
        // Hover plates still gliding, flyout sliding in or moving.
        if (open_ && !animating_out_ && hwnd_) {
            const uint64_t now_ms = ::pulse::ui::motion::NowMs();
            const bool reflowing = TickReflow();
            if (open_t_ms_ < 0.0f && (plate_.Active(now_ms) || reflowing) && Render()) {
                Present(present_alpha_, present_offset_);
                animating = true;
            }
            for (size_t depth = 0; depth <= deeper_subs_.size(); ++depth) {
                sub_ = SubmenuAt(depth);
                if (sub_->parent_row < 0) break;
                const bool sub_glide = sub_->plate.Active(now_ms);
                if (sub_glide) RenderSub();
                if (TickSubMotion()) animating = true;
                else if (sub_glide) PresentSub(255);
                if (sub_glide) animating = true;
                SubmenuState* level = sub_;
                OpenPendingSubmenu(depth, std::chrono::steady_clock::now());
                if (level->close_pending &&
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - level->close_since).count() >=
                        level->close_delay_ms) {
                    level->close_pending = false;
                    const SubmenuState* child = depth < deeper_subs_.size() ? deeper_subs_[depth].get() : nullptr;
                    if (child && child->parent_row >= 0 && level->hover != child->parent_row) {
                        CloseSubmenusFrom(depth + 1);
                        sub_ = level;
                        if (RenderSub()) PresentSub(255);
                    }
                }
            }
            sub_ = &first_sub_;
        }
        // Hover-to-open flyout delay (like native menus; 120ms, prototype
        // token - 200ms felt sluggish next to the gliding plate).
        if (open_ && !animating_out_ && sub_pending_row_ >= 0) {
            const double dwell = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sub_pending_since_).count();
            if (dwell >= sub_pending_delay_ms_) {
                const int r = sub_pending_row_;
                sub_pending_row_ = -1;
                if (r == hover_row_) {
                    sub_close_pending_ = false;
                    sub_ = &first_sub_;
                    OpenSubmenu(r);
                }
            }
        }
        if (open_ && !animating_out_ && sub_close_pending_) {
            const double waited = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sub_close_since_).count();
            if (waited >= sub_close_delay_ms_) {
                sub_close_pending_ = false;
                if (first_sub_.parent_row >= 0 && hover_row_ != first_sub_.parent_row) {
                    sub_ = &first_sub_;
                    CloseSubmenu();
                }
            }
        }
        if (open_ && !animating_out_ && Scrollable() && TickBar()) animating = true;
        // Animation frames follow the compositor: a 16 ms timeout rounds up to
        // two 15.6 ms timer ticks, which left the 120 ms fade ~4 uneven frames
        // (smooth only while the pointer moved).
        // MWMO_INPUTAVAILABLE also wakes for messages a bounded drain below
        // left queued, not only for ones that arrived since the last peek.
        // A native backdrop stays still. Never hold its input queue inside
        // DwmFlush just to advance a row highlight.
        if (!animating || native_acrylic_active_ || FAILED(DwmFlush()))
            MsgWaitForMultipleObjectsEx(0, nullptr, animating && !native_acrylic_active_ ? 1 : 16,
                                        QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (topmost_ && open_ && !animating_out_ &&
            ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000)) {
            // A press over the foreign overlay never reaches this thread's
            // queue; treat it like any other click outside the palette.
            POINT cursor{};
            GetCursorPos(&cursor);
            const HWND under = WindowFromPoint(cursor);
            if (under && !IsPaletteHwnd(under) &&
                GetWindowThreadProcessId(under, nullptr) != GetCurrentThreadId()) {
                result_ = 0;
                open_ = false;
                HideFilterEdit();
                HideSubWindow();
                HideRootWindow();
            }
        }
        // While the owner animates (rows leaving after a delete, the recycle
        // gulp) its frame pump posts a frame every vsync and paints it
        // synchronously, so draining until empty would last as long as that
        // motion and the menu, opened at alpha 0, would only fade in after it.
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8);
        while (open_ && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                open_ = false;
                PostQuitMessage((int)msg.wParam);
                break;
            }
            bool swallow = false;
            if (open_ && !animating_out_) {
                switch (msg.message) {
                case WM_MOUSEWHEEL:
                    if (const HWND target = SubmenuWheelTarget({GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)})) {
                        SendMessageW(target, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
                        swallow = true;
                    } else if (Scrollable()) {
                        SendMessageW(hwnd_, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
                        swallow = true;
                    }
                    break;
                case WM_KEYDOWN:
                case WM_SYSKEYDOWN:
                    keyboard_targeted_ = true;
                    UpdateTooltip(-1);
                    SelectDeepestSubmenu();
                    if (HandleFilterKey(msg.message, msg.wParam)) {
                        swallow = true;
                    } else if (!filter_fn_ && msg.wParam == VK_ESCAPE) {
                        if (sub_->parent_row >= 0) {
                            CloseSubmenu(); // first Esc only closes the flyout
                        } else {
                            result_ = 0;
                            animating_out_ = true;
                            anim_start_ = std::chrono::steady_clock::now();
                        }
                        swallow = true;
                    } else if (!filter_fn_ && (msg.wParam == VK_DOWN || msg.wParam == VK_UP)) {
                        if (sub_->parent_row >= 0) {
                            const int next = sub_->hover < 0
                                ? sub_->model.FirstEnabled()
                                : sub_->model.NextEnabled(sub_->hover, msg.wParam == VK_DOWN ? 1 : -1);
                            SetSubKeyboardHover(next);
                        } else {
                            int next = hover_row_ < 0
                                ? model_.FirstEnabled()
                                : model_.NextEnabled(hover_row_, msg.wParam == VK_DOWN ? 1 : -1);
                            UpdateHover(next);
                        }
                        swallow = true;
                    } else if (!filter_fn_ && (msg.wParam == VK_RIGHT || msg.wParam == VK_LEFT) &&
                               sub_->parent_row < 0 && model_.At(hover_row_) && HasLayoutTiles(*model_.At(hover_row_))) {
                        const auto count=static_cast<int>(model_.At(hover_row_)->quick_swatches.size());
                        UpdateHover(hover_row_, (std::max(0,hover_swatch_)+(msg.wParam==VK_RIGHT?1:count-1))%count);
                        swallow=true;
                    } else if (!filter_fn_ && msg.wParam == VK_RIGHT && sub_->parent_row >= 0) {
                        const auto* row = sub_->model.At(sub_->hover);
                        if (row && row->enabled && !row->children.empty()) {
                            OpenSubmenu(sub_->hover, SubmenuDepth() + 1);
                            SetSubKeyboardHover(sub_->model.FirstEnabled());
                        }
                        swallow = true;
                    } else if (!filter_fn_ && msg.wParam == VK_RIGHT && sub_->parent_row < 0 &&
                               hover_row_ >= 0 && model_.At(hover_row_) &&
                               !model_.At(hover_row_)->children.empty()) {
                        OpenSubmenu(hover_row_);
                        SetSubKeyboardHover(sub_->model.FirstEnabled());
                        swallow = true;
                    } else if (!filter_fn_ && msg.wParam == VK_LEFT && sub_->parent_row >= 0) {
                        CloseSubmenu();
                        swallow = true;
                    } else if (!filter_fn_ && msg.wParam == VK_RETURN) {
                        if (sub_->parent_row >= 0) {
                            const FluentMenuItem* child = sub_->model.At(sub_->hover);
                            if (child && child->enabled && !child->children.empty()) {
                                OpenSubmenu(sub_->hover, SubmenuDepth() + 1);
                                SetSubKeyboardHover(sub_->model.FirstEnabled());
                            } else if (child && child->enabled && (child->heading ? child->trailing_command : child->command) != 0) {
                                result_ = child->heading ? child->trailing_command : child->command;
                                Dismiss();
                            }
                        } else if (hover_row_ >= 0) {
                            const FluentMenuItem* hov = model_.At(hover_row_);
                            if (hov && hov->enabled && !hov->children.empty()) {
                                OpenSubmenu(hover_row_);
                                SetSubKeyboardHover(sub_->model.FirstEnabled());
                            } else {
                                int cmd = hov && HasLayoutTiles(*hov) && hover_swatch_ >= 0
                                    ? hov->quick_swatches[static_cast<size_t>(hover_swatch_)].command : InvokeRow(hover_row_);
                                if (cmd != 0 && !KeepOpen(cmd)) { result_ = cmd; Dismiss(); }
                            }
                        }
                        swallow = true;
                    } else if (HandleMnemonicKey(msg)) {
                        swallow = true;
                    } else if (filter_fn_ && !edit_ && !external_edit_) {
                        msg.hwnd = hwnd_;
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                        swallow = true;
                    }
                    sub_ = &first_sub_;
                    break;
                case WM_KEYUP:
                case WM_SYSKEYUP:
                    if (filter_fn_ && !edit_ && !external_edit_) swallow = true;
                    break;
                case WM_CHAR:
                case WM_SYSCHAR:
                    if (!edit_ && !external_edit_ && HandleFilterKey(msg.message, msg.wParam)) swallow = true;
                    break;
                case WM_LBUTTONDOWN:
                case WM_RBUTTONDOWN:
                case WM_MBUTTONDOWN:
                case WM_NCLBUTTONDOWN:
                case WM_NCRBUTTONDOWN:
                    if (!IsPaletteHwnd(msg.hwnd)) {
                        result_ = 0;
                        open_ = false;
                        HideFilterEdit();
                        HideSubWindow();
                        HideRootWindow();
                    }
                    break;
                default:
                    break;
                }
            }
            if (!swallow) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (std::chrono::steady_clock::now() >= drain_deadline) break;
        }
    }
    HideSubWindow();
    HideRootWindow();
    HideFilterEdit();
    keep_open_fn_ = nullptr;
    reorder_fn_ = nullptr;
    reordering_ = false;
    row_menu_fn_ = nullptr;
    sub_close_pending_ = false;
    has_last_pointer_ = false;
    return result_;
}

int FluentMenu::TrackDropdown(RECT control_rect, std::vector<FluentMenuItem> items) {
    SetDropdownRect(control_rect);
    for (auto& item : items) {
        if (item.checked) item.glyph = L"\xE73E";
    }
    return TrackPopup({control_rect.left, control_rect.bottom}, std::move(items));
}

int FluentMenu::TrackPopup(POINT screen_pt, std::vector<FluentMenuItem> items,
                           FilterFn filter, bool top_center) {
    struct MaterialSession {
        std::function<void(bool)> track;
        ~MaterialSession() { if (track) track(false); }
    } session{[this, track=material_tracking_](bool begin) {
        if (!begin) {
            surf_.native.Reset();
            first_sub_.surf.native.Reset();
            for (const auto& child : deeper_subs_) child->surf.native.Reset();
        }
        if (track) track(begin);
    }};
    if (session.track) session.track(true);
    ResetMaterialRefresh();
    if (!EnsureWindow()) {
        dropdown_ = false;
        external_edit_ = nullptr;
        max_visible_rows_ = 0;
        return 0;
    }
    native_acrylic_active_ = false;
    if (!EnsurePresentationWindow(native_acrylic_requested_)) return 0;
    if (!native_acrylic_requested_) {
        surf_.native.Reset();
        first_sub_.surf.native.Reset();
        for (const auto& state : deeper_subs_) state->surf.native.Reset();
    }
    // Lay out for the chosen presentation path before creating its lens.
    native_acrylic_active_ = native_acrylic_requested_;
    drag_row_ = -1;
    dragged_command_ = 0;
    HideSubWindow(); // stale flyout state from the previous invocation
    // Acrylic is baked from what the window shows now; never reuse a plate.
    acrylic_active_ = !solid_backdrop_ && AcrylicEnabled() && compositor_ && compositor_->FrameCopy() &&
                      SystemAllowsPopupAcrylic();
    surf_.plate.reset();
    sub_->surf.plate.reset();
    // Reuse successful uploads across popups. A transient failed upload may
    // retry on the next popup, but not on every animation frame of this one.
    std::erase_if(icon_bitmaps_, [](const IconBitmap& entry) { return !entry.bitmap.get(); });
    filter_fn_ = std::move(filter);
    filter_query_ = initial_filter_text_;
    filter_committed_ = false;
    filter_composing_ = false;
    forward_tab_key_ = false;
    popup_pt_ = screen_pt;
    top_center_ = top_center;
    SyncScaleForMonitor(TargetMonitor(screen_pt));
    scroll_y_ = 0.0f;
    body_limit_px_ = 0.0f;
    overflow_ = false;
    bar_hot_ = false;
    bar_drag_ = false;
    bar_fade_ = {};
    if (items.empty() && !filter_fn_) {
        dropdown_ = false;
        external_edit_ = nullptr;
        max_visible_rows_ = 0;
        return 0;
    }
    const float minW = filter_fn_
        ? (filter_min_width_ > 0.0f ? filter_min_width_ : 440.0f) * scale_
        : dropdown_ ? static_cast<float>(dropdown_rect_.right - dropdown_rect_.left) : 0.0f;
    // A single-choice dropdown opens on its current value, not the first
    // command. Ordinary menus (including several radio groups) keep their
    // previous keyboard behavior.
    int selected_row = -1;
    if (dropdown_ && !filter_fn_ && hover_first_on_open_) {
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& row = items[i];
            if (!row.radio_group || row.heading || row.separator_after || !row.children.empty() ||
                (row.radio && (selected_row >= 0 || !row.enabled))) {
                selected_row = -1;
                break;
            }
            if (row.radio) selected_row = static_cast<int>(i);
        }
    }
    model_.SetItems(std::move(items));
    model_.Layout(compositor_->DwriteFactory(), scale_, minW);
    hover_row_ = selected_row >= 0 ? selected_row : hover_first_on_open_ ? model_.FirstEnabled() : -1;
    keyboard_targeted_ = false;
    hover_swatch_ = -1;
    result_ = 0;
    animating_out_ = false;
    LayoutWindow(screen_pt);
    if (native_acrylic_active_) {
        const HRESULT hr = surf_.native.Initialize(hwnd_, compositor_->Dc(), dark_, native_backdrop_factory_);
        native_acrylic_active_ = SUCCEEDED(hr);
        LogWindowMaterial("menu native Initialize hr=0x%08X", static_cast<unsigned>(hr));
        if (!native_acrylic_active_) {
            if (!EnsurePresentationWindow(false)) return 0;
            LayoutWindow(screen_pt);
        }
    }
    if (selected_row >= 0 && Scrollable()) {
        const float bottom = model_.RowTopPx(selected_row) + model_.RowHeightPx(selected_row);
        scroll_y_ = std::clamp(bottom - ViewportPx(), 0.0f, MaxScrollPx());
    }
    hover_motion_ = ::pulse::ui::motion::SystemAnimationsEnabled();
    motion_ = !native_acrylic_active_ && hover_motion_;
    surf_.press = {};
    plate_.SetAnimationsEnabled(hover_motion_);
    sub_->plate.SetAnimationsEnabled(hover_motion_);
    plate_.Hide();
    sub_->plate.Hide();
    ++plate_context_;
    reflow_ = {};
    close_k_ = 0.0f;
    open_t_ms_ = (motion_ && !(anchor_to_rect_ && filter_fn_)) ? 0.0f : -1.0f;
    {
        // Grow from where the menu was asked for: the cursor, the dropdown's
        // edge, or the top centre of a centred palette.
        const float cw = static_cast<float>(model_.WidthPx());
        const float ch = static_cast<float>(std::ceil(BodyHeightPx())) + FilterHeaderPx();
        const float m = static_cast<float>(ShadowMargin());
        float ox = static_cast<float>(screen_pt.x - base_x_);
        float oy = static_cast<float>(screen_pt.y - base_y_);
        if (dropdown_) {
            ox = static_cast<float>((dropdown_rect_.left + dropdown_rect_.right) / 2 - base_x_);
            oy = slide_sign_ < 0 ? m : m + ch;
        } else if (anchor_to_rect_) {
            ox = static_cast<float>(anchor_rect_.left - base_x_);
            oy = static_cast<float>(anchor_rect_.top - base_y_);
        } else if (top_center_) {
            ox = m + cw * 0.5f;
            oy = m;
        }
        open_origin_ = D2D1::Point2F(std::clamp(ox, m, m + cw), std::clamp(oy, m, m + ch));
        morph_ = morph_next_ && open_t_ms_ >= 0.0f;
        if (morph_) {
            // The pill starts flush with the card's top edge under the button.
            const float bw = static_cast<float>(morph_button_.right - morph_button_.left);
            const float bh = (std::min)(static_cast<float>(morph_button_.bottom - morph_button_.top), ch);
            const float left = std::clamp(static_cast<float>(morph_button_.left - base_x_), m, m + cw);
            const float right = std::clamp(left + bw, left + 1.0f, m + cw);
            const bool above = static_cast<float>(morph_button_.top - base_y_) > m + ch * 0.5f;
            morph_from_ = above ? D2D1::RectF(left, m + ch - bh, right, m + ch)
                                : D2D1::RectF(left, m, right, m + bh);
        }
        morph_next_ = false;
    }
    const bool own_filter_edit = !external_edit_ && filter_fn_ && EnsureFilterEdit();
    if (own_filter_edit) {
        ApplyFilterLead();
        SetWindowTextW(edit_, filter_query_.c_str());
    }
    bool first_ready = Render();
    const bool trace_reveal = GetEnvironmentVariableW(L"PULSE_MENU_LATENCY", nullptr, 0) != 0;
    if (trace_reveal) LogWindowMaterial("menu reveal native=%d callback=%d glass=%d painted=%d dib=%d",
        native_acrylic_active_, !!material_painter_, glass_surface_, surf_.glass_plate_painted, surf_.bits != nullptr);
    if (first_ready && !native_acrylic_active_ && material_painter_ && !IsHighContrast() &&
        !surf_.glass_plate_painted && surf_.bits) {
        // The owner copy or the popup's final z-order may not be established on
        // the first cold open. Give it one preparation paint at its true z-order
        // with zero window alpha: no flash and no focus or input during warm-up.
        if (SubmitLayered(hwnd_, surf_, {base_x_, base_y_}, 0) &&
            SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE)) {
            if (owner_) RedrawWindow(owner_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            open_t_ms_ = -1.0f;
            first_ready = Render();
            if (trace_reveal) LogWindowMaterial("menu reveal warmup painted=%d", surf_.glass_plate_painted);
        }
    }
    if (!first_ready) {
        external_edit_ = nullptr;
        max_visible_rows_ = 0;
        HideFilterEdit();
        HideRootWindow();
        anchor_to_rect_ = false;
        dropdown_ = false;
        hover_first_on_open_ = true;
        select_all_on_open_ = true;
        return 0;
    }
    open_ = true;
    if (material_painter_ && !IsHighContrast() && !surf_.glass_plate_painted) RequestMaterialRefresh();
    anim_start_ = std::chrono::steady_clock::now();
    Present(255, 0);
    if (!open_) {
        dropdown_ = false;
        external_edit_ = nullptr;
        max_visible_rows_ = 0;
        return 0;
    }
    activation_confirmed_ = false;
    SetWindowPos(hwnd_, topmost_ ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW |
                     ((activate_on_open_ || (filter_fn_ && !external_edit_)) ? 0 : SWP_NOACTIVATE));
    // Both presentation paths submit while hidden; report once ShowWindow has
    // made that submitted frame visible, not on a later animation Present.
    ReportRequestFirstFrame(hwnd_);
    if (activate_on_open_) {
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
    }
    if (external_edit_) {
        HideFilterEdit();
        SetWindowSubclass(external_edit_, ExternalFilterEditProc, 2, reinterpret_cast<DWORD_PTR>(this));
    } else if (own_filter_edit) {
        PlaceFilterEdit(0);
        SetForegroundWindow(GetAncestor(edit_, GA_ROOT));
        SetFocus(edit_);
        if (select_all_on_open_) {
            SendMessageW(edit_, EM_SETSEL, 0, -1);
        } else {
            const int len = GetWindowTextLengthW(edit_);
            SendMessageW(edit_, EM_SETSEL, len, len);
        }
    } else {
        HideFilterEdit();
    }
    int popup_result = 0;
    {
        const bool command_menu = !filter_fn_ && !external_edit_;
        ImeSuspension ime(command_menu ? GetFocus() : nullptr, command_menu ? hwnd_ : nullptr);
        popup_result = RunModalLoop();
    }
    if (external_edit_) RemoveWindowSubclass(external_edit_, ExternalFilterEditProc, 2);
    external_edit_ = nullptr;
    UpdateTooltip(-1);
    initial_filter_text_.clear();
    filter_lead_.clear();
    filter_lead_hint_.clear();
    ApplyFilterLead();
    filter_min_width_ = 0.0f;
    empty_filter_keys_.clear();
    max_visible_rows_ = 0;
    scroll_y_ = 0.0f;
    overflow_ = false;
    bar_hot_ = false;
    bar_drag_ = false;
    bar_fade_ = {};
    anchor_to_rect_ = false;
    dropdown_ = false;
    hover_first_on_open_ = true;
    select_all_on_open_ = true;
    // Queue only after the modal loop has unwound, avoiding nested tab changes.
    if (forward_tab_key_ && owner_) PostMessageW(owner_, WM_KEYDOWN, VK_TAB, 0);
    return popup_result;
}

void FluentMenu::RefreshFilter() {
    if (!filter_fn_ || !compositor_) return;
    auto items = filter_fn_(filter_query_);
    scroll_y_ = 0.0f;
    UpdateTooltip(-1);
    if (items.empty()) {
        FluentMenuItem none;
        none.text = filter_query_.empty() ? pulse::l10n::Get(pulse::l10n::StringId::MenuTypeSearch).c_str() : pulse::l10n::Get(pulse::l10n::StringId::MenuNoMatch).c_str();
        none.enabled = false;
        items.push_back(std::move(none));
    }
    model_.SetItems(std::move(items));
    model_.Layout(compositor_->DwriteFactory(), scale_,
                  (filter_min_width_ > 0.0f ? filter_min_width_ : 440.0f) * scale_);
    hover_row_ = model_.FirstEnabled();
    hover_swatch_ = -1;
    LayoutWindow(popup_pt_);
    if (Render()) Present(present_alpha_, present_offset_);
    // Refresh only the results; a cached internal editor may be hidden while
    // an external search field owns input, selection and IME composition.
}

void FluentMenu::RequestFilterRefresh() {
    if (hwnd_ && open_) PostMessageW(hwnd_, WM_APP, 0, 0);
}

void FluentMenu::NotifyMaterialFrame() {
    if (!open_ || !hwnd_ || (!material_painter_ && !popup_ink_provider_) || material_retry_pending_) return;
    // Coalesce emitted frames, not time. A 16ms USER timer halves 120Hz updates.
    if (PostMessageW(hwnd_, kPresentedMaterialFrame, 0, 0)) material_retry_pending_ = true;
}

void FluentMenu::RequestMaterialRefresh() {
    if (!hwnd_ || material_retry_pending_ || material_retries_left_ == 0) return;
    if (SetTimer(hwnd_, kMaterialRetryTimer, 16, nullptr)) {
        --material_retries_left_;
        material_retry_pending_ = true;
    }
}

void FluentMenu::ResetMaterialRefresh() {
    if (hwnd_) KillTimer(hwnd_, kMaterialRetryTimer);
    material_retry_pending_ = false;
    material_retries_left_ = 16;
}

float FluentMenu::ReflowMs() const {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - reflow_.start).count();
}

float FluentMenu::BumpMs() const {
    return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - reflow_.bump_start).count();
}

float FluentMenu::ReflowSlide() const {
    return ::pulse::ui::motion::SpringProgress(::pulse::ui::motion::spring::Smooth, ReflowMs());
}

float FluentMenu::ReflowShiftPx(int row) const {
    if (!reflow_.active || row < 0 || row >= static_cast<int>(reflow_.from_dy.size())) return 0.0f;
    return reflow_.from_dy[static_cast<size_t>(row)] * (1.0f - ReflowSlide());
}

float FluentMenu::ReflowBodyPx() const {
    const float to = BodyHeightPx();
    if (!reflow_.active) return to;
    return reflow_.from_body + (to - reflow_.from_body) * ReflowSlide();
}

bool FluentMenu::TickReflow() {
    if (!reflow_.active) return false;
    const float settle = static_cast<float>(::pulse::ui::motion::SpringSettleMs(::pulse::ui::motion::spring::Smooth));
    if (ReflowMs() >= (std::max)(kReflowGlowDelayMs + 1100.0f, settle) && (reflow_.bump_row < 0 || BumpMs() >= 420.0f))
        reflow_ = {};  // this frame draws the settled menu
    return true;
}

bool FluentMenu::TryReflow(std::vector<FluentMenuItem>& items, bool animate) {
    const std::vector<FluentMenuItem>& old = model_.Items();
    const size_t n = old.size(), m = items.size();
    if (n == 0 || m == 0 || n * m > 40000) return false;
    // Rows match by label (longest common run); the rest were inserted or removed.
    const auto same = [](const FluentMenuItem& a, const FluentMenuItem& b) {
        if (!a.placement_key.empty() || !b.placement_key.empty()) return a.placement_key == b.placement_key;
        return a.heading == b.heading && a.quick_swatches.empty() == b.quick_swatches.empty() && a.text == b.text;
    };
    std::vector<uint16_t> lcs((n + 1) * (m + 1), 0);
    const auto at = [&](size_t i, size_t j) -> uint16_t& { return lcs[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            at(i, j) = same(old[i], items[j]) ? static_cast<uint16_t>(at(i + 1, j + 1) + 1)
                                              : (std::max)(at(i + 1, j), at(i, j + 1));
    std::vector<int> new_of_old(n, -1), old_of_new(m, -1);
    for (size_t i = 0, j = 0; i < n && j < m;) {
        if (same(old[i], items[j]) && at(i, j) == at(i + 1, j + 1) + 1) {
            new_of_old[i] = static_cast<int>(j);
            old_of_new[j] = static_cast<int>(i);
            ++i;
            ++j;
        } else if (at(i + 1, j) >= at(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    const size_t matched = at(0, 0);
    if (matched == n && matched == m) return false;      // same rows: patched in place
    if (matched == n && new_of_old[n - 1] == static_cast<int>(n - 1)) return false;  // appended: PatchGrow
    const auto is_native_caption = [](const FluentMenuItem& row) {
        return row.placement_key.starts_with(L"native-caption:");
    };
    bool native_move = false;
    if (animate) {
        for (size_t i = 0; i < n; ++i) native_move |= new_of_old[i] < 0 && is_native_caption(old[i]);
        for (size_t j = 0; j < m; ++j) native_move |= old_of_new[j] < 0 && is_native_caption(items[j]);
    }
    if (!native_move && matched != n && (n - matched) + (m - matched) > 4) return false;  // another menu
    const int parent = first_sub_.parent_row;
    const int new_parent = parent >= 0 && parent < static_cast<int>(n) ? new_of_old[static_cast<size_t>(parent)] : -1;
    bool refresh_sub = false;
    if (parent >= 0 && native_move && new_parent < 0) HideSubWindow();
    if (parent >= 0 && new_parent >= 0) {
        const FluentMenuItem& next = items[static_cast<size_t>(new_parent)];
        const bool deeper_open = !deeper_subs_.empty() && deeper_subs_.front()->parent_row >= 0;
        if (!SameFlyoutRow(old[static_cast<size_t>(parent)], next)) {
            if (!old[static_cast<size_t>(parent)].instant_flyout || !next.instant_flyout || next.children.empty() ||
                deeper_open)
                return false;
            refresh_sub = true;
        }
    }
    if (parent >= 0 && new_parent < 0 && !native_move) return false;
    // Where every row is on screen now (a running reflow included).
    std::vector<float> was_top(n);
    for (size_t i = 0; i < n; ++i)
        was_top[i] = model_.RowTopPx(static_cast<int>(i)) + ReflowShiftPx(static_cast<int>(i));
    const float was_body = ReflowBodyPx();
    const float was_drop = reflow_.active ? reflow_.lift * (1.0f - ReflowSlide()) : 0.0f;
    int bump = -1;
    for (size_t j = 0; j < m; ++j) {
        const int i = old_of_new[j];
        if (i >= 0 && !items[j].children.empty() && items[j].shortcut != old[static_cast<size_t>(i)].shortcut)
            bump = static_cast<int>(j);
    }
    const auto remap = [&](int row) { return row >= 0 && row < static_cast<int>(n) ? new_of_old[static_cast<size_t>(row)] : -1; };
    hover_row_ = remap(hover_row_);
    if (hover_row_ < 0) hover_swatch_ = -1;
    sub_pending_row_ = remap(sub_pending_row_);
    if (parent >= 0 && new_parent >= 0) first_sub_.parent_row = new_parent;
    const int was_y = base_y_;
    model_.Reflow(std::move(items), compositor_->DwriteFactory());
    LayoutWindow(popup_pt_);
    // The top edge stays: a shorter menu never drops (the next Present moves
    // the window back); a taller one rises only to stay on the work area.
    if (base_y_ > was_y) base_y_ = was_y;
    reflow_.lift = static_cast<float>(was_y - base_y_) + was_drop;
    reflow_.from_dy.assign(m, 0.0f);
    reflow_.born.assign(m, 0);
    for (size_t j = 0; j < m; ++j) {
        const int i = old_of_new[j];
        if (i < 0) reflow_.born[j] = 1;
        else reflow_.from_dy[j] = was_top[static_cast<size_t>(i)] - model_.RowTopPx(static_cast<int>(j));
    }
    reflow_.from_body = was_body;
    reflow_.bump_row = bump;
    reflow_.start = std::chrono::steady_clock::now();
    reflow_.bump_start = reflow_.start;
    reflow_.active = animate && motion_ && !Scrollable();
    if (!reflow_.active) reflow_ = {};
    UpdateTooltip(-1);
    if (Render()) Present(present_alpha_, present_offset_);
    if (refresh_sub) RefreshFirstSubmenu();
    return true;
}

bool FluentMenu::CanPlaceLateRows() const noexcept {
    return !keyboard_targeted_ && !(has_last_pointer_ && hover_row_ >= 0) &&
        first_sub_.parent_row < 0 && !bar_drag_ && drag_row_ < 0 &&
        !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(HIWORD(GetQueueStatus(QS_MOUSEBUTTON)) & QS_MOUSEBUTTON);
}

bool FluentMenu::ReplaceItems(std::vector<FluentMenuItem> items, bool animate_reflow) {
    if (!open_ || animating_out_ || filter_fn_ || !compositor_ || items.empty()) return false;
    if (TryReflow(items, animate_reflow)) return true;
    // A flyout owns a copy of its parent row's children (and the controller
    // keeps the display snapshot their IDs come from): while one is visible,
    // that row must stay exactly as shown.
    bool refresh_sub = false;
    if (first_sub_.parent_row >= 0) {
        const FluentMenuItem* parent = model_.At(first_sub_.parent_row);
        if (!parent || first_sub_.parent_row >= static_cast<int>(items.size())) return false;
        const FluentMenuItem& next = items[static_cast<size_t>(first_sub_.parent_row)];
        if (!SameFlyoutRow(*parent, next)) {
            // 「更多」 re-lays its open flyout (its 📌 toggles, late rows),
            // unless a deeper flyout of it is open.
            const bool deeper_open = !deeper_subs_.empty() && deeper_subs_.front()->parent_row >= 0;
            if (!parent->instant_flyout || !next.instant_flyout || parent->text != next.text ||
                next.children.empty() || deeper_open)
                return false;
            refresh_sub = true;
        }
    }
    if (model_.PatchCommands(items)) {
        // Commands alone change nothing visible; icons that came with the
        // live answer do.
        bool icons = false;
        for (const auto& it : items) icons = icons || it.icon != nullptr;
        if (icons) Render();
        return true;
    }
    // Same shape, other contents: late rows already mapped onto the shown
    // ones. The old in-place rebuild (#73) moved rows under the cursor; rows
    // the first frame could not place are now appended below the shown ones.
    if (items.size() == static_cast<size_t>(model_.Count())) {
        // A flyout's count (「更多」) that changed bumps, as in a reflow; the
        // pending "…" coming off is no change.
        const auto count_of = [](const FluentMenuItem& row) {
            std::wstring digits;
            if (row.children.empty()) return digits;
            for (const wchar_t c : row.shortcut) {
                if (c < L'0' || c > L'9') break;
                digits += c;
            }
            return digits;
        };
        std::vector<std::wstring> counts;
        counts.reserve(model_.Items().size());
        for (const auto& row : model_.Items()) counts.push_back(count_of(row));
        if (!model_.PatchInPlace(std::move(items), compositor_->DwriteFactory())) return false;
        for (size_t i = 0; i < counts.size() && motion_ && !Scrollable(); ++i) {
            const FluentMenuItem* row = model_.At(static_cast<int>(i));
            if (!row || counts[i].empty() || count_of(*row).empty() || count_of(*row) == counts[i]) continue;
            if (!reflow_.active) {
                reflow_ = {};
                reflow_.from_dy.assign(counts.size(), 0.0f);
                reflow_.born.assign(counts.size(), 0);
                reflow_.from_body = BodyHeightPx();
                reflow_.start = std::chrono::steady_clock::now() - std::chrono::seconds(10);  // nothing slides
                reflow_.active = true;
            }
            reflow_.bump_start = std::chrono::steady_clock::now();
            reflow_.bump_row = static_cast<int>(i);
        }
    } else {
        if (!model_.PatchGrow(std::move(items), compositor_->DwriteFactory())) return false;
        // The same placement as at open: the top edge stays unless the taller
        // menu would leave the work area (then it lifts, or scrolls).
        const int top = base_y_;
        const int left = base_x_;
        LayoutWindow(popup_pt_);
        if ((base_y_ != top || base_x_ != left) && first_sub_.parent_row >= 0) HideSubWindow();
    }
    if (const FluentMenuItem* it = model_.At(hover_row_); it && !it->enabled &&
        hover_row_ != first_sub_.parent_row)
        hover_row_ = -1;
    if (sub_pending_row_ >= 0) {
        const FluentMenuItem* pending = model_.At(sub_pending_row_);
        if (!pending || pending->children.empty() || !pending->enabled) sub_pending_row_ = -1;
    }
    // The pointer rests on a row that just got its flyout (a predicted row
    // whose live answer arrived): open it after the usual dwell, as if the
    // pointer had just arrived.
    if (const FluentMenuItem* it = model_.At(hover_row_);
        it && it->enabled && !it->children.empty() && first_sub_.parent_row < 0 &&
        sub_pending_row_ != hover_row_) {
        sub_pending_row_ = hover_row_;
        sub_pending_since_ = std::chrono::steady_clock::now();
    }
    UpdateTooltip(-1);
    // The modal loop presents every frame (and owns the open fade).
    Render();
    if (refresh_sub) RefreshFirstSubmenu();
    return true;
}

void FluentMenu::Dismiss() {
    if (!open_) return;
    UpdateTooltip(-1);
    HideFilterEdit();
    HideSubWindow();
    if (result_ != 0) {
        // Do not put a decorative close animation on the command's critical path.
        animating_out_ = false;
        open_ = false;
        HideRootWindow();
        return;
    }
    animating_out_ = true;
    anim_start_ = std::chrono::steady_clock::now();
}

bool FluentMenu::SaveDebugSnapshot(const wchar_t* png_path,
                                   std::vector<FluentMenuItem> items, int hover_row) {
    if (!compositor_ || items.empty()) return false;
    acrylic_active_ = false;  // snapshots are not on screen: keep them solid
    model_.SetItems(std::move(items));
    model_.Layout(compositor_->DwriteFactory(), scale_, dropdown_
        ? static_cast<float>(dropdown_rect_.right - dropdown_rect_.left) : filter_min_width_ * scale_);
    hover_row_ = hover_row;
    hover_swatch_ = -1;
    // Motion regression shots: PULSE_MENUSHOT_OPEN_MS freezes the open
    // transition at that time (grown from the top-left corner);
    // PULSE_MENUSHOT_HOVER overrides the hovered row.
    wchar_t env[32]{};
    open_t_ms_ = -1.0f;
    if (GetEnvironmentVariableW(L"PULSE_MENUSHOT_OPEN_MS", env, ARRAYSIZE(env)) > 0) {
        motion_ = true;
        open_t_ms_ = static_cast<float>(_wtof(env));
        open_origin_ = D2D1::Point2F(static_cast<float>(ShadowMargin()), static_cast<float>(ShadowMargin()));
    }
    if (GetEnvironmentVariableW(L"PULSE_MENUSHOT_HOVER", env, ARRAYSIZE(env)) > 0)
        hover_row_ = _wtoi(env);
    const bool rendered = Render();
    open_t_ms_ = -1.0f;
    if (!rendered) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))))
        return false;
    ComPtr<IWICStream> stream;
    wic->CreateStream(&stream);
    if (!stream.get() || FAILED(stream->InitializeFromFilename(png_path, GENERIC_WRITE)))
        return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize((UINT)surf_.w, (UINT)surf_.h))) return false;
    // The layered-window DIB contains premultiplied alpha. Tell WIC that
    // explicitly; treating it as straight BGRA darkens thin CJK/icon strokes
    // in visual-regression PNGs and makes them appear partially clipped.
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frame->SetPixelFormat(&format))) return false;
    if (FAILED(frame->WritePixels((UINT)surf_.h, (UINT)surf_.w * 4,
                                  (UINT)surf_.w * 4 * (UINT)surf_.h,
                                  static_cast<BYTE*>(surf_.bits))))
        return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(encoder->Commit());
}

} // namespace pulse::ui
