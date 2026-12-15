#include "legacy_icons.h"
#include "command_icons.h"
#include "../common/localization.h"
#include "fluent_components.h"
#include "pulse_glass_style.h"
#include "window_glass_theme.h"
#include "window_action_icon.h"
#include "tab_shape.h"
#include "typography.h"
#include "ellipsis_layout_cache.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace pulse::ui::fluent {

namespace {

// Corner radius of buttons, dropdowns and text fields (DIPs).

constexpr std::wstring_view kChevronDown = L"\xE70D";
constexpr std::wstring_view kChevronUp = L"\xE70E";
constexpr std::wstring_view kChevronRight = L"\xE76C";
constexpr std::wstring_view kSearch = L"\xE721";
constexpr std::wstring_view kClose = L"\xE8BB";
constexpr std::wstring_view kMinimize = L"\xE921";
constexpr std::wstring_view kMaximize = L"\xE922";
constexpr std::wstring_view kRestore = L"\xE923";
constexpr std::wstring_view kCopyIntent = L"\xE8C8";
constexpr std::wstring_view kMoveIntent = L"\xE7C2";
constexpr std::wstring_view kSort = L"\xE8CB";
constexpr std::wstring_view kInfo = L"\xE946";
constexpr std::wstring_view kSuccess = L"\xE73E";
constexpr std::wstring_view kWarning = L"\xE7BA";
constexpr std::wstring_view kError = L"\xEA39";

float Clamp01(float value) noexcept {
    return std::clamp(value, 0.0f, 1.0f);
}

D2D1_RECT_F Inset(D2D1_RECT_F bounds, float amount) noexcept {
    bounds.left += amount;
    bounds.top += amount;
    bounds.right -= amount;
    bounds.bottom -= amount;
    return bounds;
}

D2D1_RECT_F Inflate(D2D1_RECT_F bounds, float amount) noexcept {
    return Inset(bounds, -amount);
}

float Width(const D2D1_RECT_F& bounds) noexcept {
    return std::max(0.0f, bounds.right - bounds.left);
}

float Height(const D2D1_RECT_F& bounds) noexcept {
    return std::max(0.0f, bounds.bottom - bounds.top);
}

float MeasureTextWidth(IDWriteFactory2* factory, IDWriteTextFormat* format,
                       std::wstring_view text) {
    return typography::MeasureAdvance(factory, format, text);
}

float MeasureTextWidth(Compositor* compositor, IDWriteTextFormat* format,
                       std::wstring_view text) {
    return typography::MeasureLine(compositor, format, text);
}

// Where the next run starts: the plain advance, without the ink pad
// MeasureLine adds so a box does not clip the last glyph.
float RunAdvance(Compositor* compositor, IDWriteTextFormat* format, std::wstring_view text) {
    IDWriteFactory2* factory = compositor ? compositor->DwriteFactory() : nullptr;
    if (!factory || !format || text.empty()) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(factory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format,
                                         10000.0f, 100.0f, &layout)) || !layout)
        return MeasureTextWidth(compositor, format, text);
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    const HRESULT hr = layout->GetMetrics(&metrics);
    layout->Release();
    return SUCCEEDED(hr) ? metrics.widthIncludingTrailingWhitespace : MeasureTextWidth(compositor, format, text);
}

D2D1_COLOR_F TextFieldFillColor(const Theme& theme, const ControlState& state,
                                bool /*dark*/, bool high_contrast,
                                bool hosted_edit) noexcept {
    if (high_contrast) return theme.fill_input;
    if (hosted_edit) {
        // Layered EDIT paints an opaque #1E1E1E / white plate. Rest fill_input
        // is a translucent wash, so the overlay reads as a box inside a box.
        return theme.fill_input_focus;
    }
    if (!state.enabled) return theme.fill_input_disabled;
    if (state.focused) return theme.fill_input_focus;
    if (state.hovered) return theme.fill_input_hover;
    return theme.fill_input;
}

struct TextLayoutKey {
    IDWriteTextFormat* format = nullptr;
    std::wstring text;
    int width_64 = 0;
    int height_64 = 0;
    DWRITE_TEXT_ALIGNMENT alignment = DWRITE_TEXT_ALIGNMENT_LEADING;
    std::uint64_t generation = 0;

    bool operator==(const TextLayoutKey&) const = default;
};

struct TextLayoutKeyHash {
    size_t operator()(const TextLayoutKey& key) const noexcept {
        size_t value = std::hash<void*>{}(key.format);
        const auto combine = [&value](size_t next) {
            value ^= next + 0x9e3779b9u + (value << 6) + (value >> 2);
        };
        combine(std::hash<std::wstring>{}(key.text));
        combine(std::hash<int>{}(key.width_64));
        combine(std::hash<int>{}(key.height_64));
        combine(std::hash<int>{}(static_cast<int>(key.alignment)));
        combine(std::hash<std::uint64_t>{}(key.generation));
        return value;
    }
};

thread_local std::unordered_map<TextLayoutKey, ComPtr<IDWriteTextLayout>, TextLayoutKeyHash>
    g_text_layout_cache;
constexpr size_t kTextLayoutCacheLimit = 1024;
thread_local std::unordered_map<TextLayoutKey, ComPtr<IDWriteTextLayout>, TextLayoutKeyHash>
    g_wrapped_layout_cache;
constexpr size_t kWrappedLayoutCacheLimit = 256;

void ClearTextLayoutCache() {
    g_text_layout_cache.clear();
    g_wrapped_layout_cache.clear();
}

IDWriteTextLayout* GetTextLayout(Compositor* compositor, IDWriteTextFormat* format,
                                 std::wstring_view text, float width, float height,
                                 DWRITE_TEXT_ALIGNMENT alignment) {
    if (!compositor || !compositor->DwriteFactory() || !format || text.empty()) return nullptr;
    TextLayoutKey key{
        format,
        std::wstring(text),
        static_cast<int>(std::lround(width * 64.0f)),
        static_cast<int>(std::lround(height * 64.0f)),
        alignment,
        typography::Generation(),
    };
    if (const auto found = g_text_layout_cache.find(key); found != g_text_layout_cache.end()) {
        return found->second.get();
    }

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(compositor->DwriteFactory()->CreateTextLayout(
            text.data(), static_cast<UINT32>(text.size()), format,
            width, height, &layout)) || !layout.get()) return nullptr;
    layout->SetTextAlignment(alignment);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (g_text_layout_cache.size() >= kTextLayoutCacheLimit) g_text_layout_cache.clear();
    IDWriteTextLayout* result = layout.get();
    g_text_layout_cache.emplace(std::move(key), std::move(layout));
    return result;
}

// Unbounded-height, word-wrapped layout; height_64 = 0 marks it in the key.
IDWriteTextLayout* GetWrappedTextLayout(Compositor* compositor, IDWriteTextFormat* format,
                                        std::wstring_view text, float width) {
    if (!compositor || !compositor->DwriteFactory() || !format || text.empty() || width <= 0.0f)
        return nullptr;
    TextLayoutKey key{
        format,
        std::wstring(text),
        static_cast<int>(std::lround(width * 64.0f)),
        0,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        typography::Generation(),
    };
    if (const auto found = g_wrapped_layout_cache.find(key); found != g_wrapped_layout_cache.end()) {
        return found->second.get();
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(compositor->DwriteFactory()->CreateTextLayout(
            text.data(), static_cast<UINT32>(text.size()), format,
            width, 100000.0f, &layout)) || !layout.get()) return nullptr;
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    const DWRITE_TRIMMING no_trimming{DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0};
    layout->SetTrimming(&no_trimming, nullptr);
    if (g_wrapped_layout_cache.size() >= kWrappedLayoutCacheLimit) g_wrapped_layout_cache.clear();
    IDWriteTextLayout* result = layout.get();
    g_wrapped_layout_cache.emplace(std::move(key), std::move(layout));
    return result;
}

D2D1_COLOR_F MultiplyAlpha(D2D1_COLOR_F color, float opacity) noexcept {
    color.a *= Clamp01(opacity);
    return color;
}

D2D1_COLOR_F Rgba(uint32_t rgb, int alpha) noexcept {
    return HexColor(rgb, static_cast<float>(std::clamp(alpha, 0, 255)) / 255.0f);
}

D2D1_COLOR_F RgbaF(uint32_t rgb, float alpha) noexcept {
    return HexColor(rgb, Clamp01(alpha));
}

float Ease(EasingCurve curve, float value) noexcept {
    const float t = Clamp01(value);
    switch (curve) {
    case EasingCurve::Linear:
        return t;
    case EasingCurve::OutQuad:
        return 1.0f - (1.0f - t) * (1.0f - t);
    case EasingCurve::OutCubic:
        return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    case EasingCurve::InOutQuad:
        return t < 0.5f ? 2.0f * t * t
                        : 1.0f - std::pow(-2.0f * t + 2.0f, 2.0f) * 0.5f;
    case EasingCurve::InOutSine:
        return -(std::cos(3.14159265f * t) - 1.0f) * 0.5f;
    case EasingCurve::OutSine:
        return std::sin(3.14159265f * t * 0.5f);
    }
    return t;
}

const wchar_t* OmnibarHintBadge() {
    return pulse::l10n::Get(pulse::l10n::StringId::Command).c_str();
}

// Layout text (wrapping, trimming) with the same LumaText glyphs as the
// single-line path; high contrast keeps DirectWrite.
void DrawLayoutText(Compositor* compositor, ID2D1DeviceContext* dc, bool high_contrast,
                    D2D1_POINT_2F origin, IDWriteTextLayout* layout, ID2D1SolidColorBrush* brush,
                    D2D1_DRAW_TEXT_OPTIONS options = D2D1_DRAW_TEXT_OPTIONS_NONE) {
    if (!dc || !layout || !brush) return;
    if (!high_contrast && compositor && compositor->Dc() == dc) {
        compositor->DrawTextLayout(origin, layout, brush, options);
    } else {
        dc->DrawTextLayout(origin, layout, brush, options);
    }
}

} // namespace

float EvaluateMotion(const MotionSpec& motion, float elapsed_ms) noexcept {
    if (motion.duration_ms <= 0.0f) {
        return elapsed_ms >= motion.delay_ms ? 1.0f : 0.0f;
    }
    return Ease(motion.easing, (elapsed_ms - motion.delay_ms) / motion.duration_ms);
}

Painter::Painter(Compositor* compositor) noexcept : compositor_(compositor) {}

void Painter::SetCompositor(Compositor* compositor) noexcept {
    if (compositor_ == compositor && (!compositor || dc_ == compositor->Dc())) {
        return;
    }
    ClearTextLayoutCache();
    local_glass_.Reset();
    compositor_ = compositor;
    dc_ = nullptr;
    theme_ = nullptr;
    for (auto& brush : brushes_) {
        brush.reset();
    }
    scratch_brush_.reset();
    for (auto& entry : gradient_cache_) {
        entry.brush.reset();
    }
    round_stroke_.reset();
    body_format_.reset();
    nav_format_.reset();
    section_format_.reset();
    caption_format_.reset();
    small_icon_format_.reset();
    icon_format_.reset();
    menu_icon_format_.reset();
    micro_icon_format_.reset();
    ellipsis_sign_.reset();
    nav_ellipsis_sign_.reset();
    format_scale_ = 0.0f;
}

void Painter::SetScale(float scale) noexcept {
    const float resolved = std::max(0.25f, scale);
    if (std::abs(scale_ - resolved) > 0.001f) {
        ClearTextLayoutCache();
        scale_ = resolved;
        body_format_.reset();
        nav_format_.reset();
        section_format_.reset();
        caption_format_.reset();
        small_icon_format_.reset();
        icon_format_.reset();
        menu_icon_format_.reset();
        micro_icon_format_.reset();
        ellipsis_sign_.reset();
        nav_ellipsis_sign_.reset();
        format_scale_ = 0.0f;
    }
}

bool Painter::BeginFrame(const Theme& theme, bool high_contrast) {
    if (!compositor_ || !compositor_->Dc()) {
        dc_ = nullptr;
        theme_ = nullptr;
        return false;
    }

    dc_ = compositor_->Dc();
    theme_ = &theme;
    high_contrast_ = high_contrast;
    dark_ = 0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f;
    if (!scene_glass_) local_glass_.BeginControls(dc_, dark_, scale_, high_contrast);
    dc_->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    EnsureTextFormats();
    EnsureStrokeStyle();

    UpdateBrush(BrushId::Background, theme.bg);
    UpdateBrush(BrushId::Text, theme.text);
    UpdateBrush(BrushId::TextSecondary, theme.text_secondary);
    UpdateBrush(BrushId::TextDisabled, theme.text_disabled);
    UpdateBrush(BrushId::Hover, theme.fill_hover);
    UpdateBrush(BrushId::Pressed, theme.fill_pressed);
    UpdateBrush(BrushId::Selected, theme.fill_selected);
    UpdateBrush(BrushId::Input, theme.fill_input);
    UpdateBrush(BrushId::InputHover, theme.fill_input_hover);
    UpdateBrush(BrushId::StrokeCard, theme.stroke_card);
    UpdateBrush(BrushId::Divider, theme.stroke_divider);
    UpdateBrush(BrushId::InputBottom, theme.stroke_input_bottom);
    UpdateBrush(BrushId::Flyout, theme.surface_flyout);
    UpdateBrush(BrushId::Accent, theme.accent);
    UpdateBrush(BrushId::AccentHover, theme.accent_hover);
    UpdateBrush(BrushId::AccentPressed, theme.accent_pressed);
    UpdateBrush(BrushId::AccentText, theme.accent_text);
    UpdateBrush(BrushId::AccentTextPressed, MultiplyAlpha(theme.accent_text, 0.63f));
    UpdateBrush(BrushId::Danger, theme.danger);
    UpdateBrush(BrushId::DangerHover, theme.danger_hover);
    UpdateBrush(BrushId::CloseText, HexColor(0xFFFFFF));
    UpdateBrush(BrushId::Scrollbar, theme.scrollbar_thumb);
    UpdateBrush(BrushId::TabActive, theme.tab_active_bg);
    return true;
}

void Painter::SetGlassRowTheme(const Theme& row_theme, float veil_alpha) noexcept {
    if (!dc_ || high_contrast_) return;
    theme_ = &row_theme;
    dark_ = 0.2126f * row_theme.bg.r + 0.7152f * row_theme.bg.g + 0.0722f * row_theme.bg.b < 0.5f;
    glass_veil_alpha_ = veil_alpha;
    UpdateBrush(BrushId::Text, row_theme.text);
    UpdateBrush(BrushId::TextSecondary, row_theme.text_secondary);
    UpdateBrush(BrushId::TextDisabled, row_theme.text_disabled);
    UpdateBrush(BrushId::Hover, row_theme.fill_hover);
    UpdateBrush(BrushId::Pressed, row_theme.fill_pressed);
    UpdateBrush(BrushId::Selected, row_theme.fill_selected);
    UpdateBrush(BrushId::Input, row_theme.fill_input);
    UpdateBrush(BrushId::InputHover, row_theme.fill_input_hover);
    UpdateBrush(BrushId::StrokeCard, row_theme.stroke_card);
    UpdateBrush(BrushId::Divider, row_theme.stroke_divider);
    UpdateBrush(BrushId::Scrollbar, row_theme.scrollbar_thumb);
}

void Painter::EnsureTextFormats() {
    if (!compositor_ || !compositor_->DwriteFactory() ||
        (body_format_.get() && caption_format_.get() &&
         small_icon_format_.get() && icon_format_.get() &&
         menu_icon_format_.get() && micro_icon_format_.get() &&
         std::abs(format_scale_ - scale_) <= 0.001f &&
         format_generation_ == typography::Generation())) {
        return;
    }
    // Every painter (main window, menus, dialogs) follows font settings the
    // same way: formats are rebuilt when the typography generation moves.
    format_generation_ = typography::Generation();
    body_format_.reset();
    nav_format_.reset();
    section_format_.reset();
    caption_format_.reset();
    small_icon_format_.reset();
    icon_format_.reset();
    menu_icon_format_.reset();
    micro_icon_format_.reset();
    ellipsis_sign_.reset();
    nav_ellipsis_sign_.reset();
    auto create = [this](float size, DWRITE_FONT_WEIGHT weight,
                         ComPtr<IDWriteTextFormat>& format) {
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Text, size * scale_, weight}, &format);
        if (format.get()) {
            format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            format->SetTrimming(&trimming, nullptr);
        }
    };
    auto create_icon = [this](float size, ComPtr<IDWriteTextFormat>& format) {
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {typography::FontRole::Icon, size * scale_}, &format);
        if (format.get()) {
            format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };
    create(14.0f, DWRITE_FONT_WEIGHT_NORMAL, body_format_);
    create(13.0f, DWRITE_FONT_WEIGHT_NORMAL, nav_format_);
    create(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, section_format_);
    create(12.0f, DWRITE_FONT_WEIGHT_NORMAL, caption_format_);
    create_icon(12.0f, small_icon_format_);
    create_icon(16.0f, icon_format_);
    create_icon(14.0f, menu_icon_format_);
    create_icon(10.0f, micro_icon_format_);
    if (body_format_.get())
        compositor_->DwriteFactory()->CreateEllipsisTrimmingSign(
            body_format_.get(), &ellipsis_sign_);
    if (nav_format_.get())
        compositor_->DwriteFactory()->CreateEllipsisTrimmingSign(
            nav_format_.get(), &nav_ellipsis_sign_);
    format_scale_ = scale_;
}

void Painter::EnsureStrokeStyle() {
    if (!dc_ || round_stroke_.get()) {
        return;
    }
    ComPtr<ID2D1Factory> factory;
    dc_->GetFactory(&factory);
    if (!factory.get()) {
        return;
    }
    const auto properties = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
    factory->CreateStrokeStyle(properties, nullptr, 0, &round_stroke_);
}

IDWriteTextFormat* Painter::BodyFormat() const noexcept {
    return body_format_.get() ? body_format_.get()
                              : compositor_ ? compositor_->TextFormat() : nullptr;
}

IDWriteTextFormat* Painter::CaptionFormat() const noexcept {
    return caption_format_.get() ? caption_format_.get()
                                 : compositor_ ? compositor_->SmallFormat() : nullptr;
}

IDWriteTextFormat* Painter::NavFormat() const noexcept {
    return nav_format_.get() ? nav_format_.get() : BodyFormat();
}

IDWriteTextFormat* Painter::SectionFormat() const noexcept {
    return section_format_.get() ? section_format_.get() : CaptionFormat();
}

IDWriteTextFormat* Painter::SmallIconFormat() const noexcept {
    return small_icon_format_.get() ? small_icon_format_.get()
                                    : compositor_ ? compositor_->IconFormat() : nullptr;
}

IDWriteTextFormat* Painter::IconFormat() const noexcept {
    return icon_format_.get() ? icon_format_.get()
                              : compositor_ ? compositor_->IconFormat() : nullptr;
}

IDWriteTextFormat* Painter::MenuChevronFormat() const noexcept {
    return SmallIconFormat();
}

IDWriteTextFormat* Painter::MenuIconFormat() const noexcept {
    return menu_icon_format_.get() ? menu_icon_format_.get()
                                   : compositor_ ? compositor_->IconFormat() : nullptr;
}

IDWriteTextFormat* Painter::MicroIconFormat() const noexcept {
    return micro_icon_format_.get() ? micro_icon_format_.get()
                                    : SmallIconFormat();
}

void Painter::UpdateBrush(BrushId id, const D2D1_COLOR_F& color) {
    auto& brush = brushes_[static_cast<size_t>(id)];
    if (brush.get()) {
        brush->SetColor(color);
    } else if (dc_) {
        dc_->CreateSolidColorBrush(color, &brush);
    }
}

ID2D1SolidColorBrush* Painter::Brush(BrushId id) const noexcept {
    return brushes_[static_cast<size_t>(id)].get();
}

ID2D1SolidColorBrush* Painter::ScratchBrush(const D2D1_COLOR_F& color) {
    if (!dc_) {
        return nullptr;
    }
    if (scratch_brush_.get()) {
        scratch_brush_->SetColor(color);
    } else {
        dc_->CreateSolidColorBrush(color, &scratch_brush_);
    }
    return scratch_brush_.get();
}

// Buttons and text fields follow the theme's control corner (a pack's
// radiusControl plus 圆角), capped at a pill so a short field stays round.
float Painter::ControlCorner(const D2D1_RECT_F& bounds) const noexcept {
    return (std::min)(Px(theme_ ? theme_->radius_control : 8.0f), Height(bounds) * 0.5f);
}

float Painter::Px(float dips) const noexcept {
    return dips * scale_;
}

void Painter::Fill(const D2D1_RECT_F& bounds, BrushId brush) {
    if (dc_ && Width(bounds) > 0.0f && Height(bounds) > 0.0f) {
        dc_->FillRectangle(bounds, Brush(brush));
    }
}

void Painter::FillRounded(const D2D1_RECT_F& bounds, float radius, BrushId brush) {
    if (dc_ && Width(bounds) > 0.0f && Height(bounds) > 0.0f) {
        dc_->FillRoundedRectangle(D2D1::RoundedRect(bounds, radius, radius), Brush(brush));
    }
}

void Painter::StrokeRounded(const D2D1_RECT_F& bounds, float radius, BrushId brush, float width) {
    if (!dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) {
        return;
    }
    const float stroke = std::max(1.0f, width);
    const auto aligned = Inset(bounds, stroke * 0.5f);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(aligned, radius, radius), Brush(brush), stroke,
                              round_stroke_.get());
}

void Painter::FillRoundedRect(const D2D1_RECT_F& bounds, float radius,
                              const D2D1_COLOR_F& color) {
    if (dc_ && Width(bounds) > 0.0f && Height(bounds) > 0.0f) {
        dc_->FillRoundedRectangle(D2D1::RoundedRect(bounds, radius, radius), ScratchBrush(color));
    }
}

void Painter::StrokeRoundedRect(const D2D1_RECT_F& bounds, float radius,
                                const D2D1_COLOR_F& color, float width) {
    if (!dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) {
        return;
    }
    const float stroke = std::max(1.0f, width);
    const auto aligned = Inset(bounds, stroke * 0.5f);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(aligned, radius, radius),
                              ScratchBrush(color), stroke, round_stroke_.get());
}

void Painter::DrawGlassTextShadow(std::wstring_view text, const D2D1_RECT_F& snapped,
                                  IDWriteTextFormat* format, DWRITE_TEXT_ALIGNMENT alignment,
                                  const D2D1_COLOR_F& ink_color) {
    if (!GlassMode() || !dc_ || !compositor_ || !format || text.empty() || ink_color.a < 0.35f) {
        return;
    }
    if (text.size() == 1 && text[0] >= 0xE000 && text[0] <= 0xF8FF) {
        return;
    }
    const bool light_ink = GlassPerceivedLuma(ink_color) > 0.55f;
    const GlassTextProtection prot = MakeGlassTextProtection(light_ink, glass_veil_alpha_, true);
    if (!prot.active) return;
    const float width = snapped.right - snapped.left;
    const float height = snapped.bottom - snapped.top;
    if (width <= 0.0f || height <= 0.0f) return;
    D2D1_COLOR_F sh = prot.color;
    sh.a *= Clamp01(ink_color.a);
    if (sh.a < 0.015f) return;
    const float dy = GlassShadowOffsetPx(prot.offset_y_dip, scale_);
    const D2D1_RECT_F shadow_snapped = D2D1::RectF(
        snapped.left, snapped.top + dy, snapped.right, snapped.bottom + dy);
    if (!high_contrast_ && dc_ == compositor_->Dc() &&
        compositor_->DrawLumaText(text, format, shadow_snapped, sh,
                                  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f), alignment)) {
        return;
    }
    IDWriteTextLayout* layout = GetTextLayout(compositor_, format, text, width, height, alignment);
    if (!layout) return;
    dc_->DrawTextLayout(D2D1::Point2F(shadow_snapped.left, shadow_snapped.top),
                        layout, ScratchBrush(sh), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Painter::DrawText(std::wstring_view text, const D2D1_RECT_F& bounds,
                       IDWriteTextFormat* format, const D2D1_COLOR_F& color,
                       HorizontalAlignment alignment) {
    if (GlassMode() && dc_ && format && !text.empty()) {
        const D2D1_RECT_F snapped = typography::SnapVerticalBounds(bounds);
        const DWRITE_TEXT_ALIGNMENT text_alignment = alignment == HorizontalAlignment::Center
            ? DWRITE_TEXT_ALIGNMENT_CENTER
            : alignment == HorizontalAlignment::Right
                ? DWRITE_TEXT_ALIGNMENT_TRAILING
                : DWRITE_TEXT_ALIGNMENT_LEADING;
        DrawGlassTextShadow(text, snapped, format, text_alignment, color);
    }
    DrawText(text, bounds, format, color, alignment,
             theme_ ? theme_->bg : D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
}

void Painter::DrawText(std::wstring_view text, const D2D1_RECT_F& bounds,
                       IDWriteTextFormat* format, const D2D1_COLOR_F& color,
                       HorizontalAlignment alignment, const D2D1_COLOR_F& background) {
    if (!dc_ || !format || text.empty() || !compositor_ ||
        !compositor_->DwriteFactory()) {
        return;
    }

    if (DrawLegacyIcon(dc_, compositor_->DwriteFactory(), text, bounds, ScratchBrush(color), format->GetFontSize())) return;
    const D2D1_RECT_F snapped = typography::SnapVerticalBounds(bounds);
    const float width = snapped.right - snapped.left;
    const float height = snapped.bottom - snapped.top;
    if (width <= 0.0f || height <= 0.0f) return;
    DWRITE_TEXT_ALIGNMENT text_alignment = DWRITE_TEXT_ALIGNMENT_LEADING;
    if (alignment == HorizontalAlignment::Center) {
        text_alignment = DWRITE_TEXT_ALIGNMENT_CENTER;
    } else if (alignment == HorizontalAlignment::Right) {
        text_alignment = DWRITE_TEXT_ALIGNMENT_TRAILING;
    }
    if (!high_contrast_ && compositor_->DrawLumaText(
            text, format, snapped, color, background, text_alignment)) {
        return;
    }
    IDWriteTextLayout* layout = GetTextLayout(
        compositor_, format, text, width, height, text_alignment);
    if (!layout) return;
    DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top), layout,
                   ScratchBrush(color), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Painter::DrawTextWithBrush(std::wstring_view text, const D2D1_RECT_F& bounds,
                                IDWriteTextFormat* format, BrushId brush,
                                HorizontalAlignment alignment) {
    if (!dc_ || !format || text.empty() || !compositor_ ||
        !compositor_->DwriteFactory()) {
        return;
    }

    const D2D1_RECT_F snapped = typography::SnapVerticalBounds(bounds);
    const float width = snapped.right - snapped.left;
    const float height = snapped.bottom - snapped.top;
    if (width <= 0.0f || height <= 0.0f) return;
    const DWRITE_TEXT_ALIGNMENT text_alignment = alignment == HorizontalAlignment::Center
        ? DWRITE_TEXT_ALIGNMENT_CENTER
        : alignment == HorizontalAlignment::Right
            ? DWRITE_TEXT_ALIGNMENT_TRAILING
            : DWRITE_TEXT_ALIGNMENT_LEADING;
    ID2D1SolidColorBrush* text_brush = Brush(brush);
    if (DrawLegacyIcon(dc_, compositor_->DwriteFactory(), text, bounds, text_brush, format->GetFontSize())) return;
    if (text_brush) DrawGlassTextShadow(text, snapped, format, text_alignment, text_brush->GetColor());
    if (!high_contrast_ && theme_ && text_brush && compositor_->DrawLumaText(
            text, format, snapped, text_brush->GetColor(), theme_->bg, text_alignment)) {
        return;
    }
    IDWriteTextLayout* layout = GetTextLayout(
        compositor_, format, text, width, height, text_alignment);
    if (!layout) return;
    DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top), layout,
                   text_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float Painter::MeasureWrappedBodyHeight(std::wstring_view text, float width) const {
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, BodyFormat(), text, width);
    DWRITE_TEXT_METRICS metrics{};
    if (!layout || FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return std::ceil(metrics.height);
}

void Painter::DrawWrappedBody(std::wstring_view text, D2D1_POINT_2F origin, float width,
                              const D2D1_COLOR_F& color) {
    if (!dc_) return;
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, BodyFormat(), text, width);
    ID2D1SolidColorBrush* brush = ScratchBrush(color);
    if (layout && brush) DrawLayoutText(compositor_, dc_, high_contrast_, origin, layout, brush);
}

float Painter::MeasureWrappedCaptionHeight(std::wstring_view text, float width) const {
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, CaptionFormat(), text, width);
    DWRITE_TEXT_METRICS metrics{};
    if (!layout || FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return std::ceil(metrics.height);
}

void Painter::DrawWrappedCaption(std::wstring_view text, D2D1_POINT_2F origin, float width,
                                 const D2D1_COLOR_F& color) {
    if (!dc_) return;
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, CaptionFormat(), text, width);
    ID2D1SolidColorBrush* brush = ScratchBrush(color);
    if (layout && brush) DrawLayoutText(compositor_, dc_, high_contrast_, origin, layout, brush);
}

float Painter::MeasureWrappedSectionHeight(std::wstring_view text, float width) const {
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, SectionFormat(), text, width);
    DWRITE_TEXT_METRICS metrics{};
    if (!layout || FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return std::ceil(metrics.height);
}

void Painter::DrawWrappedSection(std::wstring_view text, D2D1_POINT_2F origin, float width,
                                 const D2D1_COLOR_F& color) {
    if (!dc_) return;
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, SectionFormat(), text, width);
    ID2D1SolidColorBrush* brush = ScratchBrush(color);
    if (layout && brush) DrawLayoutText(compositor_, dc_, high_contrast_, origin, layout, brush);
}

IDWriteTextFormat* Painter::RampFormat(TextRamp ramp) const {
    if (ramp == TextRamp::Body) return BodyFormat();
    if (ramp == TextRamp::Caption) return CaptionFormat();
    if (ramp == TextRamp::Section) return SectionFormat();
    if (!compositor_ || !compositor_->DwriteFactory()) return BodyFormat();
    if (std::abs(ramp_scale_ - scale_) > 0.001f || ramp_generation_ != typography::Generation()) {
        for (auto& format : ramp_formats_) format.reset();
        ramp_scale_ = scale_;
        ramp_generation_ = typography::Generation();
    }
    auto& slot = ramp_formats_[static_cast<size_t>(ramp)];
    if (!slot.get()) {
        const bool code = ramp == TextRamp::Code;
        const float size = ramp == TextRamp::Subtitle ? 20.0f : ramp == TextRamp::Title ? 28.0f
                         : code ? 13.0f : 14.0f;
        typography::CreateTextFormat(compositor_->DwriteFactory(),
            {code ? typography::FontRole::Monospace : typography::FontRole::Text, size * scale_,
             code ? DWRITE_FONT_WEIGHT_NORMAL : DWRITE_FONT_WEIGHT_SEMI_BOLD}, &slot);
        if (slot.get()) {
            slot->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            slot->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            slot->SetTrimming(&trimming, nullptr);
        }
    }
    return slot.get() ? slot.get() : BodyFormat();
}

float Painter::MeasureWrappedHeight(IDWriteTextFormat* format, std::wstring_view text, float width) const {
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, format ? format : BodyFormat(), text, width);
    DWRITE_TEXT_METRICS metrics{};
    if (!layout || FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return std::ceil(metrics.height);
}

void Painter::DrawWrapped(IDWriteTextFormat* format, std::wstring_view text, D2D1_POINT_2F origin, float width,
                          const D2D1_COLOR_F& color) {
    if (!dc_) return;
    IDWriteTextLayout* layout = GetWrappedTextLayout(compositor_, format ? format : BodyFormat(), text, width);
    ID2D1SolidColorBrush* brush = ScratchBrush(color);
    if (layout && brush) DrawLayoutText(compositor_, dc_, high_contrast_, origin, layout, brush);
}

void Painter::DrawGlyph(std::wstring_view glyph, const D2D1_RECT_F& bounds,
                        const D2D1_COLOR_F& color) {
    if (!compositor_) {
        return;
    }
    DrawGlyphWithFormat(glyph, bounds, color, IconFormat());
}

void Painter::DrawGlyphWithBrush(std::wstring_view glyph, const D2D1_RECT_F& bounds,
                                 BrushId brush) {
    if (!compositor_) {
        return;
    }
    if (glyph.starts_with(L"icon:")) {
        if (auto* solid = Brush(brush)) {
            const auto icon_bounds = command_icons::CenteredBounds(bounds, Px(16.0f));
            if (DrawExtensionIconGlyph(dc_, glyph, icon_bounds, solid->GetColor(), theme_, Px(1.35f))) return;
        }
    }
    const auto command = command_icons::FromGlyph(glyph);
    if (command != command_icons::Icon::None) {
        EnsureStrokeStyle();
        const auto icon_bounds = command_icons::CenteredBounds(bounds, Px(20.0f));
        if (command_icons::Draw(dc_, Brush(brush), round_stroke_.get(), command, icon_bounds)) return;
    }
    DrawTextWithBrush(glyph, bounds, IconFormat(), brush,
                      HorizontalAlignment::Center);
}

void Painter::DrawAliasMark(const D2D1_RECT_F& tile) {
    if (!theme_ || !dc_) return;
    D2D1_COLOR_F soft = theme_->accent;
    soft.a = dark_ ? 0.24f : 0.14f;
    FillRoundedRect(tile, Px(4.0f), soft);
    ComPtr<ID2D1Factory> factory;
    dc_->GetFactory(&factory);
    ComPtr<ID2D1PathGeometry> path;
    if (!factory.get() || FAILED(factory->CreatePathGeometry(&path))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink))) return;
    // The prototype's tag: "M2.5 9.5l5-6.5h6v6l-6.5 5z" in a 16-unit box,
    // shown 10 DIPs wide in the middle of the tile.
    const float u = (tile.right - tile.left) * (10.0f / 14.0f) / 16.0f;
    const float ox = (tile.left + tile.right) * 0.5f - 8.0f * u;
    const float oy = (tile.top + tile.bottom) * 0.5f - 8.0f * u;
    const auto P = [&](float x, float y) { return D2D1::Point2F(ox + x * u, oy + y * u); };
    sink->BeginFigure(P(2.5f, 9.5f), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine(P(7.5f, 3.0f));
    sink->AddLine(P(13.5f, 3.0f));
    sink->AddLine(P(13.5f, 9.0f));
    sink->AddLine(P(7.0f, 14.0f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return;
    EnsureStrokeStyle();
    ID2D1SolidColorBrush* brush = ScratchBrush(theme_->accent);
    if (!brush) return;
    dc_->DrawGeometry(path.get(), brush, (std::max)(1.0f, 2.0f * u), round_stroke_.get());
    dc_->FillEllipse(D2D1::Ellipse(P(10.5f, 5.5f), 1.1f * u, 1.1f * u), brush);
}

void Painter::DrawGlyphWithFormat(std::wstring_view glyph, const D2D1_RECT_F& bounds,
                                  const D2D1_COLOR_F& color, IDWriteTextFormat* format) {
    if (glyph.starts_with(L"icon:")) {
        const float size = format ? (std::min)(Px(20.0f), format->GetFontSize() * 1.15f) : Px(16.0f);
        if (DrawExtensionIconGlyph(dc_, glyph, command_icons::CenteredBounds(bounds, size),
                                   color, theme_, Px(1.35f))) return;
    }
    const auto command = command_icons::FromGlyph(glyph);
    if (command != command_icons::Icon::None) {
        EnsureStrokeStyle();
        const float size = format ? (std::min)(Px(20.0f), format->GetFontSize() * 1.2f) : Px(18.0f);
        const D2D1_RECT_F icon_bounds = command_icons::CenteredBounds(bounds, size);
        if (GlassMode() && !high_contrast_ && color.a >= 0.35f) {
            const GlassTextProtection prot = MakeGlassTextProtection(
                GlassPerceivedLuma(color) > 0.55f, glass_veil_alpha_, true);
            if (prot.active) {
                D2D1_COLOR_F sh = prot.color;
                sh.a *= Clamp01(color.a);
                if (sh.a >= 0.015f) {
                    const float dy = Px(prot.offset_y_dip);
                    const D2D1_RECT_F sh_rc = D2D1::RectF(
                        icon_bounds.left, icon_bounds.top + dy, icon_bounds.right, icon_bounds.bottom + dy);
                    command_icons::Draw(dc_, ScratchBrush(sh), round_stroke_.get(), command, sh_rc);
                }
            }
        }
        if (command_icons::Draw(dc_, ScratchBrush(color), round_stroke_.get(), command, icon_bounds)) return;
    }
    DrawText(glyph, bounds, format, color, HorizontalAlignment::Center);
}

void Painter::DrawCheckMark(const D2D1_RECT_F& bounds, const D2D1_COLOR_F& color) {
    if (!dc_) {
        return;
    }
    const auto first = D2D1::Point2F(bounds.left + Px(4.2f),
                                    (bounds.top + bounds.bottom) * 0.5f);
    const auto middle = D2D1::Point2F(bounds.left + Px(7.6f),
                                     bounds.bottom - Px(4.2f));
    const auto last = D2D1::Point2F(bounds.right - Px(3.5f),
                                   bounds.top + Px(4.0f));
    const float stroke = std::max(1.0f, Px(1.7f));
    auto* brush = ScratchBrush(color);
    dc_->DrawLine(first, middle, brush, stroke, round_stroke_.get());
    dc_->DrawLine(middle, last, brush, stroke, round_stroke_.get());
}

void Painter::DrawPaneLayoutIcon(const D2D1_RECT_F& bounds, MenuPictogram kind,
                                 const D2D1_COLOR_F& color) {
    if (!dc_ || kind == MenuPictogram::None) {
        return;
    }
    EnsureStrokeStyle();
    if (kind >= MenuPictogram::WindowNew && kind <= MenuPictogram::WindowMerge) {
        const float inset = (std::min)(Width(bounds), Height(bounds)) * 0.08f;
        DrawWindowActionIcon(dc_, D2D1::RectF(bounds.left + inset, bounds.top + inset,
            bounds.right - inset, bounds.bottom - inset),
            static_cast<WindowActionIcon>(static_cast<int>(kind) - static_cast<int>(MenuPictogram::WindowNew) + 1),
            ScratchBrush(color));
        return;
    }
    const float box = std::min(Width(bounds), Height(bounds)) * 0.72f;
    if (box < 6.0f) {
        return;
    }
    const float x0 = bounds.left + (Width(bounds) - box) * 0.5f;
    const float y0 = bounds.top + (Height(bounds) - box) * 0.5f;
    const float stroke = std::max(1.0f, Px(1.4f));
    const float radius = std::min(Px(2.25f), box * 0.18f);
    StrokeRoundedRect(D2D1::RectF(x0, y0, x0 + box, y0 + box), radius, color, stroke);
    if (kind == MenuPictogram::LayoutSingle) {
        return;
    }

    const float inset = stroke;
    const float left = x0 + inset;
    const float top = y0 + inset;
    const float right = x0 + box - inset;
    const float bottom = y0 + box - inset;
    const float mid_x = x0 + box * 0.5f;
    const float mid_y = y0 + box * 0.5f;
    auto* brush = ScratchBrush(color);
    auto vline = [&](float x, float y1, float y2) {
        dc_->DrawLine(D2D1::Point2F(x, y1), D2D1::Point2F(x, y2),
                      brush, stroke, round_stroke_.get());
    };
    auto hline = [&](float x1, float x2, float y) {
        dc_->DrawLine(D2D1::Point2F(x1, y), D2D1::Point2F(x2, y),
                      brush, stroke, round_stroke_.get());
    };
    switch (kind) {
    case MenuPictogram::LayoutSideBySide:
        vline(mid_x, top, bottom);
        break;
    case MenuPictogram::LayoutStacked:
        hline(left, right, mid_y);
        break;
    case MenuPictogram::LayoutThree:
        vline(mid_x, top, bottom);
        hline(mid_x, right, mid_y);
        break;
    case MenuPictogram::LayoutColumns:
        vline(left + (right-left)/3, top, bottom);
        vline(left + (right-left)*2/3, top, bottom);
        break;
    case MenuPictogram::LayoutCascade:
        StrokeRoundedRect(D2D1::RectF(left + box*0.22f, top + box*0.22f, right, bottom), radius, color, stroke);
        StrokeRoundedRect(D2D1::RectF(left + box*0.44f, top + box*0.44f, right, bottom), radius, color, stroke);
        break;
    case MenuPictogram::LayoutFour:
        vline(mid_x, top, bottom);
        hline(left, right, mid_y);
        break;
    default:
        break;
    }
}

void Painter::DrawArc(D2D1_POINT_2F center, float radius, float start_degrees,
                      float span_degrees, float stroke_width,
                      const D2D1_COLOR_F& color) {
    if (!dc_ || radius <= 0.0f || std::abs(span_degrees) < 0.01f) {
        return;
    }
    const int segments = std::max(2, static_cast<int>(std::ceil(std::abs(span_degrees) / 2.0f)));
    const float start = start_degrees * 3.14159265f / 180.0f;
    const float span = span_degrees * 3.14159265f / 180.0f;
    auto* brush = ScratchBrush(color);
    D2D1_POINT_2F previous = D2D1::Point2F(center.x + std::cos(start) * radius,
                                           center.y + std::sin(start) * radius);
    for (int i = 1; i <= segments; ++i) {
        const float angle = start + span * static_cast<float>(i) / static_cast<float>(segments);
        const auto point = D2D1::Point2F(center.x + std::cos(angle) * radius,
                                        center.y + std::sin(angle) * radius);
        dc_->DrawLine(previous, point, brush, stroke_width, round_stroke_.get());
        previous = point;
    }
    const float cap = stroke_width * 0.5f;
    const float end = start + span;
    dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(center.x + std::cos(start) * radius,
                                                center.y + std::sin(start) * radius),
                                   cap, cap), brush);
    dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(center.x + std::cos(end) * radius,
                                                center.y + std::sin(end) * radius),
                                   cap, cap), brush);
}

void Painter::DrawFocusRing(const D2D1_RECT_F& bounds, float radius) {
    if (!theme_) {
        return;
    }
    const float width = std::max(1.0f, Px(theme_->focus_ring));
    StrokeRounded(Inflate(bounds, Px(1.0f)), radius + Px(1.0f), BrushId::Accent, width);
}

void Painter::DrawCommandButton(const ButtonSpec& spec) {
    if (!dc_ || !theme_) return;
    const auto& state = spec.state;
    if (state.enabled && (state.hovered || state.selected) &&
        !Glass().Widget(GlassWidget::Quiet, spec.bounds, state))
        FillRoundedRect(spec.bounds, Px(theme_->radius_control), state.hovered ? theme_->fill_hover : theme_->fill_selected);
    const auto color = !state.enabled ? theme_->text_disabled : state.selected ? theme_->accent : theme_->text_secondary;
    const auto command = command_icons::FromGlyph(spec.glyph);
    EnsureStrokeStyle();
    if (!command_icons::Draw(dc_, ScratchBrush(color), round_stroke_.get(), command,
        command_icons::CenteredBounds(spec.bounds, Px(20.0f))))
        DrawGlyph(spec.glyph, spec.bounds, color);
    if (state.keyboard_focus) DrawFocusRing(spec.bounds, Px(theme_->radius_control));
}

ID2D1LinearGradientBrush* Painter::CachedGradient(const D2D1_COLOR_F& from, const D2D1_COLOR_F& to) {
    if (!dc_) return nullptr;
    const auto same = [](const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    };
    for (auto& entry : gradient_cache_) {
        if (entry.brush.get() && same(entry.from, from) && same(entry.to, to)) return entry.brush.get();
    }
    GradientEntry& slot = gradient_cache_[gradient_next_];
    gradient_next_ = (gradient_next_ + 1) % gradient_cache_.size();
    slot.brush.reset();
    slot.from = from;
    slot.to = to;
    const D2D1_GRADIENT_STOP stops[2] = {{0.0f, from}, {1.0f, to}};
    ComPtr<ID2D1GradientStopCollection> collection;
    if (SUCCEEDED(dc_->CreateGradientStopCollection(stops, 2, &collection))) {
        dc_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, 1.0f)),
            collection.get(), &slot.brush);
    }
    return slot.brush.get();
}

void Painter::StrokeGlassControlOutline(const D2D1_RECT_F& bounds, float radius,
                                       const D2D1_COLOR_F& border) {
    if (!dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) return;
    // Keep the elevated border's footprint at fractional DPI, without its bright top gradient.
    const auto aligned = Inset(bounds, 0.5f);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(aligned, radius, radius), ScratchBrush(border),
                              std::max(1.0f, std::round(scale_)), round_stroke_.get());
}

void Painter::StrokeElevationRect(const D2D1_RECT_F& bounds, float radius,
                                  const D2D1_COLOR_F& border, const D2D1_COLOR_F& edge,
                                  bool edge_on_top) {
    if (!dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) {
        return;
    }
    const auto same = [](const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    };
    ID2D1LinearGradientBrush* brush = nullptr;
    if (!same(border, edge)) brush = CachedGradient(border, edge);
    if (!brush) {
        StrokeRoundedRect(bounds, radius, border);
        return;
    }
    // The gradient runs over the last few pixels and is clamped beyond, so
    // the darker edge follows the corners instead of stopping where they start.
    const float band = std::max(1.0f, Px(3.0f));
    if (edge_on_top) {
        brush->SetStartPoint(D2D1::Point2F(bounds.left, bounds.top + band));
        brush->SetEndPoint(D2D1::Point2F(bounds.left, bounds.top));
    } else {
        brush->SetStartPoint(D2D1::Point2F(bounds.left, bounds.bottom - band));
        brush->SetEndPoint(D2D1::Point2F(bounds.left, bounds.bottom));
    }
    const auto aligned = Inset(bounds, 0.5f);
    dc_->DrawRoundedRectangle(D2D1::RoundedRect(aligned, radius, radius), brush, 1.0f,
                              round_stroke_.get());
}

void Painter::DrawButton(const ButtonSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }

    const auto& state = spec.state;
    const bool toggle = spec.kind == ButtonKind::Toggle ||
                        spec.kind == ButtonKind::TransparentToggle;
    const bool danger = spec.kind == ButtonKind::Danger;
    const bool primary = spec.kind == ButtonKind::Primary || (toggle && state.checked);
    const bool transparent = spec.kind == ButtonKind::Transparent ||
                             (spec.kind == ButtonKind::TransparentToggle && !state.checked);
    // 画廊式胶囊按钮：高度一半的圆角，大按钮最多 22 DIP。
    const float radius = high_contrast_ ? ControlCorner(spec.bounds)
                                        : (std::min)(Height(spec.bounds) * 0.5f, Px(22.0f));
    D2D1_COLOR_F foreground = dark_ ? HexColor(0xFFFFFF) : HexColor(0x000000);
    D2D1_COLOR_F fill{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F edge{};
    bool draw_fill = true;
    bool draw_border = !transparent && spec.bordered;
    bool edge_on_top = dark_;
    bool glass_outline = false;

    if (high_contrast_) {
        draw_fill = !transparent || (state.enabled && (state.hovered || state.pressed));
        draw_border = !transparent && spec.bordered;
        fill = !state.enabled ? theme_->fill_input
               : primary ? theme_->accent
               : danger ? theme_->danger
                       : state.hovered || state.pressed ? theme_->fill_hover : theme_->fill_input;
        border = theme_->stroke_card;
        edge = border;
        foreground = state.enabled
            ? ((primary || danger) ? theme_->accent_text : theme_->text)
            : theme_->text_disabled;
        if (danger && state.enabled) foreground = HexColor(0xFFFFFF);
    } else if (spec.kind == ButtonKind::AccentSubtle) {
        draw_border = false;
        if (!state.enabled) {
            fill = dark_ ? RgbaF(0xFFFFFF, 0.0419f) : RgbaF(0x000000, 0.04f);
            foreground = theme_->text_disabled;
        } else {
            fill = AccentSubtleFill(theme_->accent, dark_, state.hovered, state.pressed);
            foreground = AccentSubtleInk(theme_->accent, dark_);
        }
        border = fill;
        edge = fill;
    } else if (danger) {
        if (!state.enabled) {
            fill = dark_ ? HexColor(0x343434) : HexColor(0xCDCDCD);
            border = fill;
            edge = fill;
            foreground = dark_ ? RgbaF(0xFFFFFF, 0.43f) : RgbaF(0xFFFFFF, 0.90f);
        } else {
            fill = state.pressed || state.hovered ? theme_->danger_hover : theme_->danger;
            border = fill;
            edge = fill;
            foreground = HexColor(0xFFFFFF);
        }
    } else if (GlassMode() && primary) {
        fill = GlassPrimaryCtaFill(theme_->accent, state.hovered, state.pressed, state.enabled, dark_);
        border = state.enabled ? RgbaF(0xFFFFFF, 0.20f) : theme_->stroke_card;
        glass_outline = state.enabled;
        edge = border;
        foreground = !state.enabled ? theme_->text_disabled
                   : (state.pressed ? MultiplyAlpha(AutoAccentText(fill), 0.72f) : AutoAccentText(fill));
    } else if (GlassMode() && transparent) {
        draw_border = false;
        draw_fill = state.enabled && (state.hovered || state.pressed);
        fill = state.pressed ? theme_->fill_pressed : theme_->fill_hover;
        foreground = !state.enabled ? theme_->text_disabled
                   : (state.pressed ? MultiplyAlpha(theme_->text, 0.76f) : theme_->text);
    } else if (GlassMode()) {
        if (dark_) {
            fill = !state.enabled ? RgbaF(0xFFFFFF, 0.04f)
                   : state.pressed ? RgbaF(0xFFFFFF, 0.075f)
                   : state.hovered ? RgbaF(0xFFFFFF, 0.145f) : RgbaF(0xFFFFFF, 0.09f);
            border = !state.enabled ? RgbaF(0xFFFFFF, 0.09f) : RgbaF(0xFFFFFF, 0.20f);
        } else {
            fill = !state.enabled ? RgbaF(0xFFFFFF, 0.16f)
                   : state.pressed ? RgbaF(0xFFFFFF, 0.24f)
                   : state.hovered ? RgbaF(0xFFFFFF, 0.40f) : RgbaF(0xFFFFFF, 0.28f);
            border = !state.enabled ? RgbaF(0x0B1018, 0.07f) : RgbaF(0x0B1018, 0.13f);
        }
        glass_outline = state.enabled && !state.pressed;
        edge = border;
        foreground = !state.enabled ? theme_->text_disabled
                   : (state.pressed ? MultiplyAlpha(theme_->text, 0.72f) : theme_->text);
    } else if (primary) {
        const AccentShades shades = DeriveAccentShades(theme_->accent);
        if (!state.enabled) {
            fill = dark_ ? HexColor(0x343434) : HexColor(0xCDCDCD);
            border = fill;
            edge = fill;
            foreground = dark_ ? RgbaF(0xFFFFFF, 0.43f) : RgbaF(0xFFFFFF, 0.90f);
        } else if (dark_) {
            fill = state.pressed ? shades.dark2 : state.hovered ? shades.dark1 : theme_->accent;
            border = state.pressed ? shades.dark2 : shades.light1;
            edge = state.pressed ? shades.dark2 : shades.light2;
            edge_on_top = false;
            foreground = state.pressed ? RgbaF(0x000000, 0.63f) : HexColor(0x000000);
        } else {
            fill = state.pressed ? shades.light3 : state.hovered ? shades.light1 : theme_->accent;
            border = state.pressed ? shades.light3 : state.hovered ? shades.light2 : shades.light1;
            edge = state.pressed ? shades.light3 : shades.dark1;
            edge_on_top = false;
            foreground = state.pressed ? RgbaF(0xFFFFFF, 0.63f) : HexColor(0xFFFFFF);
        }
        if (spec.kind == ButtonKind::TransparentToggle && state.enabled) {
            foreground = state.pressed
                ? MultiplyAlpha(theme_->accent_text, 0.63f)
                : theme_->accent_text;
        }
        if (!spec.bordered && state.enabled) {
            foreground = state.pressed
                ? MultiplyAlpha(theme_->accent_text, 0.63f)
                : theme_->accent_text;
        }
    } else if (transparent) {
        draw_border = false;
        draw_fill = state.enabled && (state.hovered || state.pressed);
        fill = dark_ ? Rgba(0xFFFFFF, state.pressed ? 6 : 9)
                     : Rgba(0x000000, state.pressed ? 6 : 9);
        if (!state.enabled) {
            foreground = dark_ ? RgbaF(0xFFFFFF, 0.3628f) : RgbaF(0x000000, 0.36f);
        } else if (state.pressed) {
            foreground = MultiplyAlpha(foreground, dark_ ? 0.786f : 0.63f);
        }
    } else if (dark_) {
        fill = !state.enabled ? RgbaF(0xFFFFFF, 0.0419f)
               : state.pressed ? RgbaF(0xFFFFFF, 0.0326f)
               : state.hovered ? RgbaF(0xFFFFFF, 0.0837f)
                               : RgbaF(0xFFFFFF, 0.0605f);
        border = !state.enabled || state.pressed ? RgbaF(0xFFFFFF, 0.053f)
                 : state.hovered ? RgbaF(0xFFFFFF, 0.075f) : RgbaF(0xFFFFFF, 0.065f);
        edge = !state.enabled || state.pressed ? border
               : state.hovered ? RgbaF(0xFFFFFF, 0.14f) : RgbaF(0xFFFFFF, 0.12f);
        foreground = !state.enabled ? RgbaF(0xFFFFFF, 0.3628f)
                     : state.pressed ? RgbaF(0xFFFFFF, 0.786f) : HexColor(0xFFFFFF);
    } else {
        // A solid face one step brighter than the card it sits on, so the
        // button reads as a control rather than a line under some text.
        fill = !state.enabled ? RgbaF(0xF9F9F9, 0.50f)
               : state.pressed ? HexColor(0xF2F4F0)
               : state.hovered ? HexColor(0xF8F9F7) : HexColor(0xFFFFFF);
        border = !state.enabled ? RgbaF(0x000000, 0.06f)
                 : state.hovered && !state.pressed ? RgbaF(0x000000, 0.085f)
                                                   : RgbaF(0x000000, 0.075f);
        edge = !state.enabled || state.pressed ? border
               : state.hovered ? RgbaF(0x000000, 0.19f) : RgbaF(0x000000, 0.17f);
        foreground = !state.enabled ? RgbaF(0x000000, 0.36f)
                     : state.pressed ? RgbaF(0x000000, 0.63f) : HexColor(0x000000);
    }

    if (!high_contrast_) {
        if (primary && state.enabled) {
            const D2D1_COLOR_F accent_fg = GlassMode() ? AutoAccentText(fill) : theme_->accent_text;
            foreground = state.pressed ? MultiplyAlpha(accent_fg, 0.68f) : accent_fg;
        } else if (danger && state.enabled) {
            foreground = AutoAccentText(fill);
        } else if (!primary && !danger) {
            foreground = !state.enabled ? theme_->text_disabled
                : state.pressed ? MultiplyAlpha(theme_->text, 0.72f) : theme_->text;
        }
    }
    const auto kind = primary || danger || spec.kind == ButtonKind::AccentSubtle
        ? GlassWidget::Accent : transparent ? GlassWidget::Quiet : GlassWidget::Button;
    const bool glass_button = Glass().Widget(kind, spec.bounds, state, fill);
    if (glass_button && !state.enabled) foreground = theme_->text_disabled;
    if (!glass_button) {
        if (draw_fill) {
            FillRoundedRect(spec.bounds, radius, fill);
        }
        if (draw_border) {
            if (glass_outline) {
                StrokeGlassControlOutline(spec.bounds, radius, border);
            } else {
                StrokeElevationRect(spec.bounds, radius, border, edge, edge_on_top);
            }
        }
    }

    const float pad_x = Px(8.0f);
    if (spec.quiet_text && state.enabled && !high_contrast_ && !state.hovered && !state.pressed)
        foreground = theme_->text_secondary;
    IDWriteTextFormat* const button_format = spec.text_format ? spec.text_format : BodyFormat();
    const float line = button_format ? button_format->GetFontSize() * 1.35f : Px(19.0f);
    float pad_y = Px(4.0f);
    if (Height(spec.bounds) - pad_y * 2.0f < line)
        pad_y = std::max(0.0f, (Height(spec.bounds) - line) * 0.5f);
    D2D1_RECT_F content = spec.bounds;
    content.left += pad_x;
    content.right -= pad_x;
    content.top += pad_y;
    content.bottom -= pad_y;
    if (spec.icon_only) {
        if (!spec.skip_glyph) DrawGlyph(spec.glyph, content, foreground);
    } else if (Width(content) > 0.0f && Height(content) > 0.0f) {
        float left = content.left;
        // Icon + text as one centred group: a button wider than its label (a grid of
        // equal-width actions) no longer leaves the label hugging the left edge.
        if (!spec.glyph.empty() && !spec.skip_glyph && !spec.drop_down && spec.keycap.empty()) {
            IDWriteTextFormat* const measure_format = spec.text_format ? spec.text_format : BodyFormat();
            const float group = Px(20.0f) + Px(4.0f) + typography::MeasureLine(compositor_, measure_format, spec.text);
            if (group < Width(content)) left += std::floor((Width(content) - group) * 0.5f);
        }
        if (!spec.glyph.empty()) {
            const float icon_width = Px(20.0f);
            if (!spec.skip_glyph) {
                DrawGlyph(spec.glyph,
                          D2D1::RectF(left, content.top, left + icon_width, content.bottom),
                          foreground);
            }
            left += icon_width + Px(4.0f);
        }
        float right = content.right;
        if (spec.drop_down) {
            const float arrow_width = Px(16.0f);
            const D2D1_RECT_F arrow =
                D2D1::RectF(right - arrow_width, content.top, right, content.bottom);
            const float turn = std::clamp(spec.chevron_turn, 0.0f, 1.0f);
            if (turn > 0.0f) {
                // Rotate about the glyph centre (the vector chevron is centred there).
                D2D1::Matrix3x2F saved;
                dc_->GetTransform(&saved);
                const D2D1_POINT_2F centre = D2D1::Point2F((arrow.left + arrow.right) * 0.5f,
                                                           (arrow.top + arrow.bottom) * 0.5f);
                dc_->SetTransform(D2D1::Matrix3x2F::Rotation(180.0f * turn, centre) * saved);
                DrawGlyph(kChevronDown, arrow, foreground);
                dc_->SetTransform(saved);
            } else {
                DrawGlyph(kChevronDown, arrow, foreground);
            }
            right -= arrow_width + Px(4.0f);
        }
        IDWriteTextFormat* body = button_format;
        DWRITE_WORD_WRAPPING old_wrap = DWRITE_WORD_WRAPPING_WRAP;
        if (body) {
            old_wrap = body->GetWordWrapping();
            body->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        const bool center = spec.glyph.empty() && !spec.drop_down;
        if (!spec.keycap.empty()) {
            // Text and keycap as one centred group; the key in a thin frame.
            IDWriteTextFormat* caption = CaptionFormat();
            const float key_w = typography::MeasureLine(compositor_, caption, spec.keycap) + Px(10.0f);
            const float text_w = typography::MeasureLine(compositor_, body, spec.text);
            const float gap = Px(8.0f);
            float x = center ? std::max(left, (left + right - text_w - gap - key_w) * 0.5f) : left;
            DrawText(spec.text, D2D1::RectF(x, content.top, std::min(right, x + text_w + Px(1.0f)), content.bottom),
                     body, foreground, HorizontalAlignment::Left);
            x += text_w + gap;
            const float mid = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
            const D2D1_RECT_F key = D2D1::RectF(x, mid - Px(8.0f), std::min(right, x + key_w), mid + Px(8.0f));
            if (Width(key) > Px(12.0f)) {
                StrokeRoundedRect(key, Px(4.0f), MultiplyAlpha(foreground, 0.42f), std::max(1.0f, Px(1.0f)));
                DrawText(spec.keycap, key, caption, MultiplyAlpha(foreground, 0.66f), HorizontalAlignment::Center);
            }
        } else {
            DrawText(spec.text, D2D1::RectF(left, content.top, right, content.bottom),
                     body, foreground,
                     center ? HorizontalAlignment::Center : HorizontalAlignment::Left);
        }
        if (body) body->SetWordWrapping(old_wrap);
    }

    if (state.keyboard_focus) {
        DrawFocusRing(spec.bounds, glass_button ? (std::min)(Width(spec.bounds), Height(spec.bounds)) * 0.5f : radius);
    }
}

void Painter::DrawTextFieldFrame(const D2D1_RECT_F& bounds, const ControlState& state,
                                 bool hosted_edit, D2D1_COLOR_F* edit_layer_fill, bool share_glass_surface) {
    if (!theme_ || !dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) {
        return;
    }

    if (!share_glass_surface && Glass().Widget(GlassWidget::Field, bounds, state, theme_->accent)) {
        if (edit_layer_fill) *edit_layer_fill = state.focused ? theme_->fill_input_hover : theme_->fill_input;
        return;
    }
    // The store search (the painted-child-edit field) is a capsule on glass,
    // matching the pill track and filter chips around it.
    const float radius = edit_layer_fill && GlassMode() ? Height(bounds) * 0.5f : ControlCorner(bounds);
    if (GlassMode()) {
        // A frosted input plate a step more solid than the glass cards, so the
        // field reads as the place to type instead of a see-through outline.
        const float plate = !state.enabled ? 0.0f : state.focused ? 2.0f : state.hovered ? 1.0f : 0.0f;
        const D2D1_COLOR_F frosted = share_glass_surface
            ? (dark_ ? RgbaF(0x060910, 0.14f) : RgbaF(0x222B38, 0.07f))
            : dark_ ? RgbaF(0x0E1117, 0.40f + 0.08f * plate)
                                           : RgbaF(0xFFFFFF, 0.70f + 0.08f * plate);
        // A painted child edit keeps a clear layer (it draws only its text), so
        // the parent lays the frosted plate under it; an empty layer alone left
        // the field a see-through outline on the bare glass pane.
        const D2D1_COLOR_F fill = edit_layer_fill ? frosted : hosted_edit
            ? (dark_ ? RgbaF(0x131822, 0.88f) : RgbaF(0xF6F8FC, 0.92f))
            : frosted;
        if (edit_layer_fill) *edit_layer_fill = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f);
        // Focus is the accent bar below, as on solid surfaces; a full accent
        // outline around a translucent plate looked like a thin wire box.
        const D2D1_COLOR_F border = dark_ ? RgbaF(0xFFFFFF, !state.enabled ? 0.09f : state.focused ? 0.22f : 0.16f)
                                          : RgbaF(0x0B1018, !state.enabled ? 0.08f : state.focused ? 0.16f : 0.12f);
        if (fill.a > 0.0f) FillRoundedRect(bounds, radius, fill);
        StrokeRoundedRect(bounds, radius, border, std::max(1.0f, std::round(scale_)));
        if (state.enabled && !share_glass_surface) {
            DrawGlassCapsuleSpecularRim(dc_, bounds, radius, scale_, dark_, state.focused || state.hovered);
        }
        if (state.focused && state.enabled) {
            const float arc = std::max(2.0f, Px(2.0f));
            const float bowl = Px(10.0f);
            const auto clip = D2D1::RectF(bounds.left, bounds.bottom - arc,
                                          bounds.right, bounds.bottom);
            dc_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            FillRoundedRect(D2D1::RectF(bounds.left, bounds.bottom - bowl,
                                        bounds.right, bounds.bottom),
                            radius, theme_->accent);
            dc_->PopAxisAlignedClip();
        } else if (state.enabled) {
            const auto clip = D2D1::RectF(bounds.left + 1.0f,
                                          bounds.bottom - std::max(1.5f, Px(1.5f)),
                                          bounds.right - 1.0f,
                                          bounds.bottom);
            dc_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            StrokeRoundedRect(bounds, radius, GlassBottomEdgeStroke(dark_));
            dc_->PopAxisAlignedClip();
        }
        return;
    }
    const auto fill = TextFieldFillColor(*theme_, state, dark_, high_contrast_, hosted_edit);
    if (edit_layer_fill) *edit_layer_fill = fill;
    D2D1_COLOR_F border;
    D2D1_COLOR_F bottom;
    if (high_contrast_) {
        border = theme_->stroke_card;
        bottom = state.focused ? theme_->accent : theme_->stroke_input_bottom;
    } else if (dark_) {
        border = !state.enabled ? RgbaF(0xFFFFFF, 0.0698f)
                                : RgbaF(0xFFFFFF, 0.08f);
        bottom = state.focused ? theme_->accent : theme_->stroke_input_bottom;
    } else {
        border = Rgba(0x000000, 13);
        bottom = state.focused ? theme_->accent : theme_->stroke_input_bottom;
    }

    FillRoundedRect(bounds, radius, fill);
    StrokeRoundedRect(bounds, radius, border);

    if (state.focused && state.enabled) {
        const float arc = std::max(2.0f, Px(2.0f));
        const float bowl = Px(10.0f);
        const auto clip = D2D1::RectF(bounds.left, bounds.bottom - arc,
                                      bounds.right, bounds.bottom);
        dc_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        FillRoundedRect(D2D1::RectF(bounds.left, bounds.bottom - bowl,
                                    bounds.right, bounds.bottom),
                        radius, bottom);
        dc_->PopAxisAlignedClip();
    } else if (state.enabled) {
        const auto clip = D2D1::RectF(bounds.left + 1.0f,
                                      bounds.bottom - std::max(1.5f, Px(1.5f)),
                                      bounds.right - 1.0f,
                                      bounds.bottom);
        dc_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        StrokeRoundedRect(bounds, radius, bottom);
        dc_->PopAxisAlignedClip();
    }
}

void Painter::DrawTextField(const TextFieldSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }

    DrawTextFieldFrame(spec.bounds, spec.state, spec.hosted_edit, nullptr, spec.share_glass_surface);

    const D2D1_COLOR_F foreground = spec.state.enabled ? theme_->text : theme_->text_disabled;
    const D2D1_COLOR_F placeholder_color = theme_->text_secondary;

    auto content = Inset(spec.bounds, Px(10.0f));
    content.top = spec.bounds.top;
    content.bottom = spec.bounds.bottom;
    if (!spec.leading_glyph.empty()) {
        const float icon_width = Px(18.0f);
        if (!spec.suppress_leading_glyph) DrawGlyphWithFormat(
            spec.leading_glyph,
            D2D1::RectF(content.left, content.top,
                        content.left + icon_width, content.bottom),
            spec.state.enabled ? placeholder_color : theme_->text_disabled,
            spec.compact_leading_glyph ? SmallIconFormat()
                                       : compositor_->IconFormat());
        content.left += icon_width + Px(6.0f);
    }
    float trailing = 0.0f;
    if (!spec.trailing_glyph.empty() || spec.trailing_width > 0.0f) {
        trailing = spec.trailing_width > 0.0f ? Px(spec.trailing_width) : Px(18.0f);
    }
    if (!spec.trailing_keycap.empty())
        trailing += MeasureBadgeWidth(spec.trailing_keycap) + Px(6.0f);
    if (!spec.trailing_badge.empty())
        trailing += MeasureBadgeWidth(spec.trailing_badge) + Px(6.0f);
    if (trailing > 0.0f)
        content.right -= trailing;
    float badge_right = spec.bounds.right - Px(8.0f);
    auto draw_trailing_badge = [&](std::wstring_view label, BadgeKind kind) {
        if (label.empty()) return;
        const float w = MeasureBadgeWidth(label);
        const float y0 = spec.bounds.top + Px(3.0f);
        const float y1 = spec.bounds.bottom - Px(3.0f);
        DrawBadge({D2D1::RectF(badge_right - w, y0, badge_right, y1), label, kind});
        badge_right -= w + Px(6.0f);
    };
    draw_trailing_badge(spec.trailing_keycap, BadgeKind::Keycap);
    draw_trailing_badge(spec.trailing_badge, BadgeKind::Keycap);
    if (!spec.trailing_glyph.empty()) {
        const float icon_width = spec.trailing_width > 0.0f
                                     ? Px(spec.trailing_width) : Px(18.0f);
        DrawGlyphWithFormat(spec.trailing_glyph,
                            D2D1::RectF(content.right, content.top,
                                       content.right + icon_width, content.bottom),
                            foreground, SmallIconFormat());
    }
    if (!spec.suppress_text) {
        const bool is_placeholder = spec.text.empty();
        const std::wstring_view draw_str = is_placeholder ? spec.placeholder : spec.text;
        const D2D1_COLOR_F draw_ink = is_placeholder ? placeholder_color : foreground;
        const D2D1_COLOR_F luma_bg = BlendOver(
            TextFieldFillColor(*theme_, spec.state, dark_, high_contrast_,
                               spec.hosted_edit), theme_->bg);
        // No glass text halo here: the field's frosted plate gives the contrast,
        // and the halo made the hint look smudged and bold.
        DrawText(draw_str, content, BodyFormat(), draw_ink, HorizontalAlignment::Left, luma_bg);
    }

    if (spec.state.keyboard_focus) {
        const float radius = Glass().Active() && !spec.share_glass_surface
            ? (std::min)(Width(spec.bounds), Height(spec.bounds)) * 0.5f : ControlCorner(spec.bounds);
        DrawFocusRing(spec.bounds, radius);
    }
}

void Painter::DrawCheckBox(const D2D1_RECT_F& bounds, std::wstring_view text,
                           const ControlState& state, IDWriteTextFormat* text_format) {
    if (!theme_ || !compositor_) {
        return;
    }
    const float indicator = Px(18.0f);
    const float top = bounds.top + (Height(bounds) - indicator) * 0.5f;
    const auto box = D2D1::RectF(bounds.left, top, bounds.left + indicator, top + indicator);
    const float radius = Px(4.5f);
    D2D1_COLOR_F foreground = state.enabled ? theme_->text : theme_->text_disabled;
    if (Glass().Widget(GlassWidget::Check, box, state, theme_->accent)) {
        DrawText(text,
                 D2D1::RectF(box.right + Px(8.0f), bounds.top, bounds.right, bounds.bottom),
                 text_format ? text_format : BodyFormat(), foreground);
        if (state.keyboard_focus) {
            DrawFocusRing(box, radius);
        }
        return;
    }
    D2D1_COLOR_F border;
    D2D1_COLOR_F fill;
    if (high_contrast_) {
        border = !state.enabled ? theme_->text_disabled
                 : state.checked ? theme_->accent : theme_->stroke_input_bottom;
        fill = !state.enabled ? (state.checked ? theme_->text_disabled : theme_->fill_input)
               : state.checked ? theme_->accent : theme_->fill_input;
    } else if (state.checked && state.enabled) {
        const AccentShades shades = DeriveAccentShades(theme_->accent);
        fill = state.pressed ? (dark_ ? shades.dark2 : shades.light2)
               : state.hovered ? (dark_ ? shades.dark1 : shades.light1)
                               : theme_->accent;
        border = fill;
    } else if (state.checked) {
        fill = dark_ ? Rgba(0xFFFFFF, 41) : Rgba(0x000000, 56);
        border = Rgba(0x000000, 0);
    } else if (dark_) {
        border = !state.enabled ? Rgba(0xFFFFFF, 41)
                 : state.pressed ? Rgba(0xFFFFFF, 40) : Rgba(0xFFFFFF, 141);
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? Rgba(0xFFFFFF, 18)
               : state.hovered ? Rgba(0xFFFFFF, 11) : Rgba(0x000000, 26);
    } else {
        border = !state.enabled ? Rgba(0x000000, 56)
                 : state.pressed ? Rgba(0x000000, 69)
                 : state.hovered ? Rgba(0x000000, 143) : Rgba(0x000000, 122);
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? Rgba(0x000000, 31)
               : state.hovered ? Rgba(0x000000, 13) : Rgba(0x000000, 6);
    }
    FillRoundedRect(box, radius, fill);
    StrokeRoundedRect(box, radius, border);
    if (state.checked) {
        D2D1_COLOR_F check_color = high_contrast_ ? theme_->accent_text
                                                  : dark_ ? HexColor(0x000000)
                                                          : HexColor(0xFFFFFF);
        if (!state.enabled) {
            check_color = MultiplyAlpha(check_color, 0.8f);
        }
        // A light mark centred at under half the box (WinUI's proportion); the menu
        // check (DrawCheckMark) fills its own row cell and stays as it is.
        const float unit = Width(box) / 18.0f;
        const auto at = [&](float x, float y) { return D2D1::Point2F(box.left + x * unit, box.top + y * unit); };
        auto* brush = ScratchBrush(check_color);
        const float stroke = std::max(1.0f, 1.5f * unit);
        dc_->DrawLine(at(5.3f, 9.3f), at(7.8f, 11.7f), brush, stroke, round_stroke_.get());
        dc_->DrawLine(at(7.8f, 11.7f), at(12.8f, 6.5f), brush, stroke, round_stroke_.get());
    }
    DrawText(text,
             D2D1::RectF(box.right + Px(8.0f), bounds.top, bounds.right, bounds.bottom),
             text_format ? text_format : BodyFormat(), foreground);
    if (state.keyboard_focus) {
        DrawFocusRing(box, radius);
    }
}

void Painter::DrawRadioButton(const D2D1_RECT_F& bounds, std::wstring_view text,
                              const ControlState& state, float indicator_dip, IDWriteTextFormat* text_format) {
    if (!theme_ || !compositor_) {
        return;
    }
    const float ratio = std::clamp(indicator_dip, 8.0f, 40.0f) / 20.0f;
    const float indicator = Px(20.0f * ratio);
    const float top = bounds.top + (Height(bounds) - indicator) * 0.5f;
    const auto radio = D2D1::RectF(bounds.left, top, bounds.left + indicator, top + indicator);
    if (Glass().Widget(GlassWidget::Radio, radio, state, theme_->accent)) {
        DrawText(text,
                 D2D1::RectF(bounds.left + indicator + Px(8.0f), bounds.top,
                             bounds.right, bounds.bottom),
                 text_format ? text_format : BodyFormat(), state.enabled ? theme_->text : theme_->text_disabled);
        if (state.keyboard_focus) {
            DrawFocusRing(D2D1::RectF(bounds.left, top, bounds.left + indicator, top + indicator),
                          indicator * 0.5f);
        }
        return;
    }
    const auto center = D2D1::Point2F(bounds.left + indicator * 0.5f,
                                     top + indicator * 0.5f);
    const float outer_radius = indicator * 0.5f;
    D2D1_COLOR_F border;
    D2D1_COLOR_F fill;
    float thickness = Px(1.0f * ratio);
    if (high_contrast_) {
        border = !state.enabled ? theme_->text_disabled
                 : state.checked ? theme_->accent : theme_->stroke_input_bottom;
        fill = state.checked ? theme_->bg : theme_->fill_input;
        thickness = state.checked ? Px(5.0f * ratio) : Px(1.0f * ratio);
    } else if (state.checked) {
        border = state.enabled ? theme_->accent
                               : dark_ ? Rgba(0xFFFFFF, 40) : Rgba(0x000000, 55);
        fill = dark_ ? HexColor(0x000000) : HexColor(0xFFFFFF);
        thickness = state.hovered && !state.pressed ? Px(4.0f * ratio) : Px(5.0f * ratio);
    } else if (dark_) {
        border = state.enabled && !state.pressed ? Rgba(0xFFFFFF, 153)
                                                 : Rgba(0xFFFFFF, 40);
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? HexColor(0x000000)
               : state.hovered ? Rgba(0xFFFFFF, 11) : Rgba(0x000000, 26);
    } else {
        border = state.enabled && !state.pressed ? Rgba(0x000000, 153)
                                                 : Rgba(0x000000, 55);
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? HexColor(0xFFFFFF)
               : state.hovered ? Rgba(0x000000, 15) : Rgba(0x000000, 6);
    }

    dc_->FillEllipse(D2D1::Ellipse(center, outer_radius - thickness * 0.5f,
                                   outer_radius - thickness * 0.5f),
                     ScratchBrush(fill));
    dc_->DrawEllipse(D2D1::Ellipse(center, outer_radius - thickness * 0.5f,
                                   outer_radius - thickness * 0.5f),
                     ScratchBrush(border), thickness);
    if (!state.checked && state.enabled && state.pressed) {
        const D2D1_COLOR_F pressed_ring = dark_ ? Rgba(0xFFFFFF, 40) : Rgba(0x000000, 24);
        dc_->DrawEllipse(D2D1::Ellipse(center, Px(7.0f * ratio), Px(7.0f * ratio)),
                         ScratchBrush(pressed_ring), Px(4.0f * ratio));
    }
    DrawText(text,
             D2D1::RectF(bounds.left + indicator + Px(8.0f), bounds.top,
                         bounds.right, bounds.bottom),
             text_format ? text_format : BodyFormat(), state.enabled ? theme_->text : theme_->text_disabled);
    if (state.keyboard_focus) {
        DrawFocusRing(D2D1::RectF(bounds.left, top, bounds.left + indicator, top + indicator),
                      indicator * 0.5f);
    }
}

void Painter::DrawSwitch(const D2D1_RECT_F& bounds, std::wstring_view text,
                         const ControlState& state) {
    if (!theme_ || !compositor_) {
        return;
    }
    // This renderer uses device-pixel coordinates. Align the outer silhouette
    // before insetting the stroke so fractional DPI/scroll offsets do not blur it.
    const float switch_width = std::round(Px(42.0f));
    const float switch_height = std::round(Px(22.0f));
    const float top = std::round(bounds.top + (Height(bounds) - switch_height) * 0.5f);
    const float left = std::round(bounds.left);
    const auto track = D2D1::RectF(left, top, left + switch_width, top + switch_height);
    if (Glass().Widget(GlassWidget::Switch, track, state, theme_->accent)) {
        DrawText(text,
                 D2D1::RectF(track.right + Px(12.0f), bounds.top, bounds.right, bounds.bottom),
                 BodyFormat(), state.enabled ? theme_->text : theme_->text_disabled);
        if (state.keyboard_focus) {
            DrawFocusRing(track, switch_height * 0.5f);
        }
        return;
    }
    D2D1_COLOR_F fill;
    D2D1_COLOR_F border;
    D2D1_COLOR_F knob;
    if (high_contrast_) {
        fill = !state.enabled ? theme_->fill_input
               : state.checked ? theme_->accent : theme_->fill_input;
        border = !state.enabled ? theme_->text_disabled
                 : state.checked ? theme_->accent : theme_->stroke_input_bottom;
        knob = !state.enabled ? theme_->text_disabled
               : state.checked ? theme_->accent_text : theme_->text;
    } else if (state.checked) {
        const AccentShades shades = DeriveAccentShades(theme_->accent);
        fill = !state.enabled ? (dark_ ? Rgba(0xFFFFFF, 41) : Rgba(0x000000, 56))
               : state.pressed ? shades.light2
               : state.hovered ? shades.light1 : theme_->accent;
        border = state.enabled ? fill : Rgba(0x000000, 0);
        knob = !state.enabled ? (dark_ ? Rgba(0xFFFFFF, 77) : HexColor(0xFFFFFF))
                              : GlassMode() ? AutoAccentText(fill)
                              : dark_ ? HexColor(0x000000) : HexColor(0xFFFFFF);
    } else if (dark_) {
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? Rgba(0xFFFFFF, 18)
               : state.hovered ? Rgba(0xFFFFFF, 10) : Rgba(0x000000, 0);
        border = state.enabled ? Rgba(0xFFFFFF, 153) : Rgba(0xFFFFFF, 41);
        knob = state.enabled ? Rgba(0xFFFFFF, 201) : Rgba(0xFFFFFF, 96);
    } else {
        fill = !state.enabled ? Rgba(0x000000, 0)
               : state.pressed ? Rgba(0x000000, 23)
               : state.hovered ? Rgba(0x000000, 15) : Rgba(0x000000, 0);
        border = state.enabled ? Rgba(0x000000, 133) : Rgba(0x000000, 56);
        knob = state.enabled ? Rgba(0x000000, 156) : Rgba(0x000000, 91);
    }
    const float stroke = std::max(1.0f, std::round(Px(1.0f)));
    const auto painted_track = Inset(track, stroke);
    const float radius = Height(painted_track) * 0.5f;
    FillRoundedRect(painted_track, radius, fill);
    StrokeRoundedRect(painted_track, radius - stroke * 0.5f, border, stroke);
    const float position = state.check_progress < 0.0f
                               ? (state.checked ? 1.0f : 0.0f)
                               : Clamp01(state.check_progress);
    const float knob_radius = Px(6.0f);
    const float knob_x = painted_track.left + radius +
        (Width(painted_track) - 2.0f * radius) * position;
    dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob_x, top + switch_height * 0.5f),
                                   knob_radius, knob_radius),
                     ScratchBrush(knob));
    DrawText(text,
             D2D1::RectF(track.right + Px(12.0f), bounds.top, bounds.right, bounds.bottom),
             BodyFormat(), state.enabled ? theme_->text : theme_->text_disabled);
    if (state.keyboard_focus) {
        DrawFocusRing(track, switch_height * 0.5f);
    }
}

void Painter::DrawTitleBarButton(const D2D1_RECT_F& bounds, TitleBarButtonRole role,
                                 std::wstring_view custom_glyph,
                                 const ControlState& state) {
    if (!theme_ || !dc_) {
        return;
    }
    // 对话框的最小化 / 关闭：和主窗口标题栏一样是一颗颗圆珠（画廊 Window Frame），平时就看得见，
    // 悬停时关闭珠变红、按下略缩；高对比度仍是整格高亮。
    if (role != TitleBarButtonRole::Custom && !high_contrast_) {
        const float side = (std::min)(bounds.right - bounds.left, bounds.bottom - bounds.top);
        const bool hot = state.enabled && (state.hovered || state.pressed);
        const bool red = hot && role == TitleBarButtonRole::Close;
        const float br = (std::max)(Px(8.0f), (std::min)(Px(12.0f), side * 0.5f - Px(3.0f)));
        const float bx = (bounds.left + bounds.right) * 0.5f, by = (bounds.top + bounds.bottom) * 0.5f;
        const D2D1_RECT_F bead = D2D1::RectF(bx - br, by - br, bx + br, by + br);
        // 画廊 Window Frame 的珠子就是活的 lg::Button：悬停长大、边缘光跟着指针、按下压扁并亮起，
        // 关闭珠悬停时换成红色实色玻璃——把真实的悬停 / 按下交给它，不再自己缩放、叠底色。
        const D2D1_COLOR_F tint = role == TitleBarButtonRole::Close
            ? CaptionCloseFill(theme_->danger, theme_->danger_hover, state.pressed) : D2D1_COLOR_F{};
        if (!Glass().Widget(GlassWidget::Button, bead, state, tint, 0.0f, 0, L"caption")) {
            const float squash = state.pressed ? 0.92f : 1.0f;
            const D2D1_RECT_F flat = D2D1::RectF(bx - br * squash, by - br * squash, bx + br * squash, by + br * squash);
            const D2D1_COLOR_F rest = dark_ ? Rgba(0xFFFFFF, 22) : Rgba(0x000000, 14);
            FillRoundedRect(flat, br * squash, red ? tint : hot ? theme_->fill_hover : rest);
            if (!red) StrokeRoundedRect(flat, br * squash, dark_ ? Rgba(0xFFFFFF, 26) : Rgba(0xFFFFFF, 150), Px(1.0f));
        }
        const D2D1_COLOR_F ink = red ? HexColor(0xFFFFFF) : state.enabled ? theme_->text : theme_->text_disabled;
        auto cap = command_icons::Icon::CapClose;
        if (role == TitleBarButtonRole::Minimize) cap = command_icons::Icon::CapMinimize;
        if (role == TitleBarButtonRole::Maximize) cap = command_icons::Icon::CapMaximize;
        if (role == TitleBarButtonRole::Restore) cap = command_icons::Icon::CapRestore;
        EnsureStrokeStyle();
        if (command_icons::Draw(dc_, ScratchBrush(ink), round_stroke_.get(), cap,
                                command_icons::CenteredBounds(bead, Px(15.0f)))) {
            return;
        }
    }
    D2D1_COLOR_F fill{};
    D2D1_COLOR_F foreground = state.enabled ? theme_->text : theme_->text_disabled;
    bool draw_fill = false;
    if (state.enabled && (state.hovered || state.pressed)) {
        draw_fill = true;
        if (role == TitleBarButtonRole::Close) {
            if (high_contrast_) {
                fill = state.pressed ? theme_->fill_pressed : theme_->fill_hover;
                foreground = theme_->accent_text;
            } else {
                // As the main title bar's close (ui_renderer.cpp).
                fill = CaptionCloseFill(theme_->danger, theme_->danger_hover, state.pressed);
                foreground = HexColor(0xFFFFFF);
            }
        } else {
            // Minimize and maximize keep the hover fill while pressed, as in
            // the main title bar; custom buttons show the press.
            fill = state.pressed && role == TitleBarButtonRole::Custom ? theme_->fill_pressed : theme_->fill_hover;
            if (high_contrast_) foreground = theme_->accent_text;
        }
    } else if (state.enabled && state.checked) {
        draw_fill = true;
        fill = high_contrast_ ? theme_->fill_selected
                              : dark_ ? Rgba(0xFFFFFF, 12) : Rgba(0x000000, 12);
    }
    // 玻璃标题按钮与主窗口一致：居中的圆形镜片（直径 = 格子短边 - 12 DIP），而非撑满格子的圆角块。
    const float lens_side = (std::max)(Px(16.0f), (std::min)(bounds.right - bounds.left, bounds.bottom - bounds.top) - Px(12.0f));
    const float lens_cx = (bounds.left + bounds.right) * 0.5f, lens_cy = (bounds.top + bounds.bottom) * 0.5f;
    const D2D1_RECT_F lens = D2D1::RectF(lens_cx - lens_side * 0.5f, lens_cy - lens_side * 0.5f,
                                         lens_cx + lens_side * 0.5f, lens_cy + lens_side * 0.5f);
    if (draw_fill && !Glass().Widget(role == TitleBarButtonRole::Close ? GlassWidget::Accent : GlassWidget::Quiet,
                                     lens, state, fill)) {
        dc_->FillRectangle(bounds, ScratchBrush(fill));
    }

    // Caption buttons draw as the main title bar's: its Cap shapes in the
    // shared 18 DIP icon box, at the icon grid's own weight.
    auto caption = command_icons::Icon::None;
    if (role == TitleBarButtonRole::Minimize) caption = command_icons::Icon::CapMinimize;
    if (role == TitleBarButtonRole::Maximize) caption = command_icons::Icon::CapMaximize;
    if (role == TitleBarButtonRole::Restore) caption = command_icons::Icon::CapRestore;
    if (role == TitleBarButtonRole::Close) caption = command_icons::Icon::CapClose;
    if (caption != command_icons::Icon::None) {
        EnsureStrokeStyle();
        if (command_icons::Draw(dc_, ScratchBrush(foreground), round_stroke_.get(), caption,
                                command_icons::CenteredBounds(bounds, Px(18.0f)))) {
            return;
        }
    }

    std::wstring_view glyph = custom_glyph;
    if (role == TitleBarButtonRole::Minimize) glyph = kMinimize;
    if (role == TitleBarButtonRole::Maximize) glyph = kMaximize;
    if (role == TitleBarButtonRole::Restore) glyph = kRestore;
    if (role == TitleBarButtonRole::Close) glyph = kClose;
    const auto command = command_icons::FromGlyph(glyph);
    if (command != command_icons::Icon::None) {
        EnsureStrokeStyle();
        const auto icon_bounds = command_icons::CenteredBounds(bounds, Px(16.0f * 0.66f));
        if (command_icons::Draw(dc_, ScratchBrush(foreground), round_stroke_.get(), command,
                                icon_bounds)) {
            return;
        }
    }
    DrawGlyphWithFormat(glyph, Inset(bounds, Px(12.0f)), foreground,
                        SmallIconFormat());
}

void Painter::DrawTab(const TabSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }
    const float radius = Px(theme_->radius_control);
    ChromeTabShape shape;
    shape.top_radius = radius;
    shape.bottom_radius = Px(8.0f);
    shape.connect_bottom = spec.state.selected;
    const bool glass_tab = (spec.state.selected || spec.state.hovered || spec.state.pressed) &&
        Glass().Widget(GlassWidget::Button, Inset(spec.bounds, Px(2.0f)), spec.state);
    if (!glass_tab && spec.state.selected) {
        if (!high_contrast_) {
            auto shadow = spec.bounds;
            shadow.left += Px(1.0f);
            shadow.top += Px(2.0f);
            shadow.right -= Px(1.0f);
            shadow.bottom += Px(1.0f);
            FillChromeTab(dc_, ScratchBrush(Rgba(0x000000, dark_ ? 24 : 18)), shadow, shape);
        }
        const D2D1_COLOR_F selected_fill = high_contrast_ ? theme_->fill_selected
                                           : ThemePackColorOr("tabActiveBackground", dark_, dark_ ? HexColor(0x282828) : HexColor(0xF9F9F9));
        FillChromeTab(dc_, ScratchBrush(selected_fill), spec.bounds, shape);
    }
    if (!glass_tab && !spec.state.selected && spec.state.enabled &&
        (spec.state.hovered || spec.state.pressed)) {
        const D2D1_COLOR_F interaction = high_contrast_ ? (spec.state.pressed
                                                              ? theme_->fill_pressed
                                                              : theme_->fill_hover)
                                         : dark_ ? Rgba(0xFFFFFF, spec.state.pressed ? 12 : 15)
                                                 : Rgba(0x000000, spec.state.pressed ? 7 : 10);
        FillChromeTab(dc_, ScratchBrush(interaction), Inset(spec.bounds, 1.0f), shape);
    }
    auto content = Inset(spec.bounds, Px(10.0f));
    const D2D1_COLOR_F text_color = spec.state.enabled ? theme_->text : theme_->text_disabled;
    if (!spec.glyph.empty()) {
        const float icon_width = Px(18.0f);
        const D2D1_COLOR_F icon_color = spec.state.selected ? text_color
                                        : MultiplyAlpha(text_color, dark_ ? 0.79f : 0.61f);
        DrawGlyph(spec.glyph,
                  D2D1::RectF(content.left, content.top,
                             content.left + icon_width, content.bottom),
                  icon_color);
        content.left += icon_width + Px(6.0f);
    }
    if (spec.show_close) {
        const float close_width = Px(18.0f);
        const float close_pad = Px(6.0f);
        const D2D1_COLOR_F close_color = spec.state.enabled
                                            ? (dark_ ? HexColor(0xEAEAEA) : HexColor(0x484848))
                                            : theme_->text_disabled;
        DrawGlyphWithFormat(kClose,
                            D2D1::RectF(content.right - close_width - close_pad, content.top,
                                       content.right - close_pad, content.bottom),
                            close_color, MicroIconFormat());
        content.right -= close_width + close_pad + Px(6.0f);
    }
    DrawText(spec.text, content, BodyFormat(), text_color);
    if (spec.state.keyboard_focus) {
        DrawFocusRing(spec.bounds, radius);
    }
}

void Painter::FillHorizontalGradientRect(const D2D1_RECT_F& bounds, float radius, const D2D1_COLOR_F& from,
                                         const D2D1_COLOR_F& to) {
    if (!dc_ || Width(bounds) <= 0.0f || Height(bounds) <= 0.0f) {
        return;
    }
    if (ID2D1LinearGradientBrush* brush = CachedGradient(from, to)) {
        brush->SetStartPoint(D2D1::Point2F(bounds.left, bounds.top));
        brush->SetEndPoint(D2D1::Point2F(bounds.right, bounds.top));
        dc_->FillRoundedRectangle(D2D1::RoundedRect(bounds, radius, radius), brush);
    } else {
        FillRoundedRect(bounds, radius, from);
    }
}

void Painter::DrawMenuSurface(const D2D1_RECT_F& bounds, bool plate_drawn) {
    if (!theme_) {
        return;
    }
    const D2D1_COLOR_F fill = high_contrast_ ? theme_->surface_flyout
                              : ThemePackColorOr("surfaceFlyout", dark_, dark_ ? HexColor(0x2B2B2B) : HexColor(0xF9F9F9));
    const D2D1_COLOR_F border = high_contrast_ ? theme_->stroke_card
                                : ThemePackColorOr("strokeCard", dark_, dark_ ? RgbaF(0xFFFFFF, 0.055f)
                                                                   : RgbaF(0x000000, 0.055f));
    if (!plate_drawn && Glass().Widget(GlassWidget::Menu, bounds, {})) return;
    const float radius = Px(theme_->radius_flyout);
    if (!plate_drawn || high_contrast_) FillRoundedRect(bounds, radius, fill);
    StrokeRoundedRect(bounds, radius, border);
}

void Painter::DrawMenuItem(const MenuItemSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }
    if (spec.heading) {
        // Caption at the icon column's edge, sitting on the group's first row.
        auto caption = spec.bounds;
        caption.left += Px(spec.group_tint ? 14.0f : 16.0f);
        caption.right -= Px(16.0f);
        caption.top += Px(spec.group_tint ? 0.0f : 6.0f);
        if (!spec.shortcut.empty()) {
            auto detail = caption;
            const float width = MeasureTextWidth(compositor_, CaptionFormat(), spec.shortcut);
            detail.left = (std::max)(caption.left, caption.right - width);
            caption.right = detail.left - Px(12.0f);
            DrawText(spec.shortcut, detail, CaptionFormat(), theme_->text_secondary, HorizontalAlignment::Right);
        }
        DrawText(spec.text, caption, CaptionFormat(), theme_->text_secondary);
        if (spec.separator_after) {
            const float y = std::floor(spec.bounds.bottom + Px(2.5f)) + 0.5f;
            const D2D1_COLOR_F sep_color = high_contrast_
                ? theme_->stroke_divider
                : (dark_ ? RgbaF(0xFFFFFF, 0.045f) : RgbaF(0x000000, 0.04f));
            dc_->DrawLine(D2D1::Point2F(spec.bounds.left + Px(20.0f), y),
                          D2D1::Point2F(spec.bounds.right - Px(20.0f), y),
                          ScratchBrush(sep_color), 1.0f);
        }
        return;
    }
    auto item = Inset(spec.bounds, Px(spec.group_tint ? 4.0f : 6.0f));
    item.top = spec.bounds.top + Px(2.0f);
    item.bottom = spec.bounds.bottom - Px(2.0f);
    if (spec.current && spec.state.enabled) {
        // The selected entry (tab list .tr.on): selection fill and a short accent bar at the left edge.
        auto current = spec.state;
        current.selected = true;
        if (!Glass().Widget(GlassWidget::MenuItem, item, current, theme_->fill_selected))
            FillRoundedRect(item, Px(5.0f), theme_->fill_selected);
        const float middle = (item.top + item.bottom) * 0.5f;
        const float half = (std::min)(Px(7.5f), (item.bottom - item.top) * 0.5f - Px(4.0f));
        FillRoundedRect(D2D1::RectF(item.left, middle - half, item.left + Px(3.0f), middle + half), Px(1.5f), theme_->accent);
    }
    if (spec.state.enabled &&
        (spec.state.hovered || spec.state.selected || spec.state.pressed)) {
        D2D1_COLOR_F interaction;
        if (high_contrast_) {
            interaction = spec.state.pressed ? theme_->fill_pressed : theme_->fill_hover;
        } else if (dark_) {
            interaction = spec.state.pressed ? RgbaF(0xFFFFFF, 0.06f)
                                             : RgbaF(0xFFFFFF, 0.08f);
        } else {
            interaction = spec.state.pressed ? RgbaF(0x000000, 0.06f)
                         : spec.state.selected ? Rgba(0x000000, 7) : Rgba(0x000000, 9);
        }
        if (!Glass().Widget(GlassWidget::MenuItem, item, spec.state))
            FillRoundedRect(item, Px(5.0f), interaction);
    }
    const bool hc_highlight = high_contrast_ && spec.state.enabled &&
        (spec.current || spec.state.hovered || spec.state.selected || spec.state.pressed);
    D2D1_COLOR_F foreground = spec.state.enabled ? theme_->text
                                                  : dark_ ? RgbaF(0xFFFFFF, 0.40f)
                                                          : Rgba(0x000000, 112);
    if (spec.state.enabled && spec.state.pressed) {
        foreground = MultiplyAlpha(foreground, 0.70f);
    }
    if (spec.secondary && spec.state.enabled) foreground = theme_->text_secondary;
    if (high_contrast_ && !spec.state.enabled) foreground = theme_->text_disabled;
    if (hc_highlight) foreground = ColorFromRef(GetSysColor(COLOR_HIGHLIGHTTEXT));
    const auto secondary_foreground = hc_highlight ? foreground : theme_->text_secondary;
    // Menu padding is horizontal. Applying it vertically as well leaves only
    // 8-12 px for a 13 px body font at common DPI scales and clips CJK glyphs.
    auto content = item;
    content.left += spec.radio_group ? Px(4.0f) : Px(10.0f);
    const float arrow_right = MenuChevronRight(spec.bounds.right, scale_);
    const float arrow_left = arrow_right - Px(kMenuChevronWidthDip);
    const auto arrow_bounds = D2D1::RectF(arrow_left, content.top, arrow_right, content.bottom);
    if (spec.has_submenu) content.right = arrow_left - Px(kMenuChevronGapDip);
    else content.right -= Px(10.0f);
    content.right -= spec.trailing_reserve;
    if (spec.toggle) {
        auto state = spec.state;
        state.checked = spec.checked;
        const float middle = (content.top + content.bottom) * 0.5f;
        DrawSwitch(D2D1::RectF(content.right - Px(40.0f), middle - Px(10.0f), content.right, middle + Px(10.0f)), L"", state);
        content.right -= Px(52.0f);
    }
    if (spec.radio_group) {
        const float radio_col = Px(12.0f);
        if (spec.radio) {
            const auto center = D2D1::Point2F(content.left + radio_col * 0.5f,
                                             (content.top + content.bottom) * 0.5f);
            dc_->FillEllipse(D2D1::Ellipse(center, Px(3.0f), Px(3.0f)), ScratchBrush(foreground));
        }
        content.left += radio_col;
    }
    // 16 DIP icon column with 14 DIP glyphs: Explorer's icon-to-label ratio
    // (16 px icons, 14 px labels) carried over to the 13 DIP menu labels. The
    // old 20 DIP slot with 16 DIP glyphs read as oversized next to the text.
    const float icon_width = Px(16.0f);
    const auto icon_bounds = D2D1::RectF(content.left, content.top,
                                         content.left + icon_width, content.bottom);
    auto draw_glyph = [&]() {
        const D2D1_COLOR_F glyph_color =
            spec.accent_glyph && spec.state.enabled && !hc_highlight ? theme_->accent : foreground;
        const float glyph_scale = std::clamp(spec.glyph_scale, 0.6f, 1.2f);
        IDWriteTextFormat* iconFormat = MenuIconFormat();
        if (std::abs(glyph_scale - 1.0f) < 0.001f || spec.glyph.empty()) {
            DrawGlyphWithFormat(spec.glyph, icon_bounds, glyph_color, iconFormat);
            return;
        }
        ComPtr<IDWriteTextLayout> glyphLayout;
        const UINT32 length = static_cast<UINT32>(spec.glyph.size());
        if (iconFormat && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
                spec.glyph.data(), length, iconFormat,
                icon_bounds.right - icon_bounds.left,
                icon_bounds.bottom - icon_bounds.top, &glyphLayout)) && glyphLayout.get()) {
            glyphLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            glyphLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            glyphLayout->SetFontSize(iconFormat->GetFontSize() * glyph_scale,
                                     DWRITE_TEXT_RANGE{0, length});
            dc_->DrawTextLayout(D2D1::Point2F(icon_bounds.left, icon_bounds.top),
                                glyphLayout.get(), ScratchBrush(glyph_color),
                                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            DrawGlyphWithFormat(spec.glyph, icon_bounds, glyph_color, iconFormat);
        }
    };
    if (spec.icon_bitmap) {
        // App icon like Explorer's rows: a 16 DIP square centered in the
        // column, dimmed with the label when the row is disabled.
        const float side = (std::min)(icon_width, content.bottom - content.top);
        const float left = std::round(icon_bounds.left + (icon_width - side) * 0.5f);
        const float top = std::round((content.top + content.bottom - side) * 0.5f);
        const auto dest = D2D1::RectF(left, top, left + side, top + side);
        dc_->DrawBitmap(spec.icon_bitmap, &dest, spec.state.enabled ? 1.0f : 0.45f,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    } else if (spec.custom_icon != 0) {
        DrawExtensionIcon(dc_, spec.custom_icon, icon_bounds,
                          spec.accent_glyph && spec.state.enabled && !hc_highlight ? theme_->accent : foreground,
                          theme_, Px(1.35f));
    } else if (spec.vector_icon != StoreIcon::None) {
        DrawStoreIcon(dc_, ScratchBrush(spec.accent_glyph && spec.state.enabled && !hc_highlight ? theme_->accent : foreground),
                      icon_bounds, spec.vector_icon, Px(1.35f));
    } else if (spec.has_swatch) {
        const auto center = D2D1::Point2F((icon_bounds.left + icon_bounds.right) * 0.5f,
                                         (icon_bounds.top + icon_bounds.bottom) * 0.5f);
        DrawTagDotState(center, 5.0f, spec.swatch_color, spec.checked, spec.mixed);
    } else if (spec.pictogram != MenuPictogram::None) {
        DrawPaneLayoutIcon(icon_bounds, spec.pictogram, foreground);
    } else if (spec.radio && !spec.radio_group) {
        const auto center = D2D1::Point2F((icon_bounds.left + icon_bounds.right) * 0.5f,
                                         (icon_bounds.top + icon_bounds.bottom) * 0.5f);
        dc_->FillEllipse(D2D1::Ellipse(center, Px(3.0f), Px(3.0f)), ScratchBrush(foreground));
    } else {
        draw_glyph();
    }
    content.left += icon_width + Px(spec.group_tint ? 10.0f : 8.0f);
    if (spec.has_submenu) {
        // Keep the same geometry and icon on all submenu rows, regardless
        // of the icon and actions on the left side of that row.
        const float side = Px(12.0f);
        const float x = (arrow_bounds.left + arrow_bounds.right - side) * .5f;
        const float y = (arrow_bounds.top + arrow_bounds.bottom - side) * .5f;
        DrawStoreIcon(dc_, ScratchBrush(foreground), D2D1::RectF(x, y, x + side, y + side),
                      StoreIcon::ChevronRight, Px(1.35f));
    }
    // A flyout row may still show its current value before the chevron
    // (the command palette's 名称 ↑ ›): it takes the shortcut column.
    if (!spec.has_submenu && !spec.badge_text.empty()) {
        const float text_w = MeasureTextWidth(
            compositor_->DwriteFactory(), CaptionFormat(), spec.badge_text);
        const float badge_width = std::max(Px(28.0f), std::ceil(text_w) + Px(14.0f));
        // Caption is 12px; CJK line box is ~16–18px. A 18px pill plus 4px
        // inset leaves ~10px and CLIP cuts the strokes.
        const float badge_h = std::max(Px(20.0f), Height(content) - Px(3.0f));
        const float badge_y = content.top + (Height(content) - badge_h) * 0.5f;
        DrawBadge({D2D1::RectF(content.right - badge_width, badge_y,
                               content.right, badge_y + badge_h),
                   spec.badge_text, BadgeKind::Neutral});
        content.right -= badge_width + Px(8.0f);
    } else if (!spec.shortcut.empty()) {
        IDWriteTextFormat* cap = CaptionFormat();
        // Measure the way DrawText renders: LumaText glyphs run wider than
        // the plain DWrite advance, which ellipsized "Ctrl+Shift+N".
        const float measured = MeasureTextWidth(compositor_, cap, spec.shortcut) + Px(4.0f);
        const float min_label = Px(80.0f);
        const float max_shortcut = std::max(Px(24.0f), Width(content) - min_label - Px(8.0f));
        const float shortcut_width = std::clamp(measured, Px(24.0f), max_shortcut);
        auto shortcut_bounds = D2D1::RectF(content.right - shortcut_width, content.top,
                                          content.right, content.bottom);
        float label_right = shortcut_bounds.left - Px(8.0f);
        if (spec.shortcut_inline) {
            const float available = std::max(0.0f, Width(content));
            const float gap = std::min(Px(24.0f), available * 0.25f);
            const float label_width = std::clamp(spec.inline_label_width, 0.0f, available - gap);
            label_right = content.left + label_width;
            shortcut_bounds.left = label_right + gap;
        }
        DWRITE_WORD_WRAPPING old_wrap = DWRITE_WORD_WRAPPING_WRAP;
        DWRITE_TRIMMING old_trim{};
        ComPtr<IDWriteInlineObject> old_sign;
        if (cap) {
            old_wrap = cap->GetWordWrapping();
            cap->GetTrimming(&old_trim, &old_sign);
            cap->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            cap->SetTrimming(&trim, ellipsis_sign_.get());
        }
        DrawText(spec.shortcut, shortcut_bounds,
                 cap, secondary_foreground,
                 spec.shortcut_inline ? HorizontalAlignment::Left : HorizontalAlignment::Right);
        if (cap) {
            cap->SetTrimming(&old_trim, old_sign.get());
            cap->SetWordWrapping(old_wrap);
        }
        content.right = label_right;
    }
    // Long undo labels / Explorer verbs must ellipsize inside the fixed menu
    // width — they must never stretch the flyout. Labels use the 13 DIP
    // nav format, the size the file list draws names in.
    IDWriteTextFormat* body = spec.primary ? SectionFormat() : NavFormat();
    IDWriteInlineObject* sign = nav_ellipsis_sign_.get() ? nav_ellipsis_sign_.get()
                                                         : ellipsis_sign_.get();
    DWRITE_WORD_WRAPPING old_wrap = DWRITE_WORD_WRAPPING_WRAP;
    DWRITE_TRIMMING old_trim{};
    ComPtr<IDWriteInlineObject> old_sign;
    if (body) {
        old_wrap = body->GetWordWrapping();
        body->GetTrimming(&old_trim, &old_sign);
        body->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        body->SetTrimming(&trim, sign);
    }
    bool drawn = false;
    const size_t match_end = static_cast<size_t>(spec.match_start) + spec.match_length;
    IDWriteTextFormat* strong = SectionFormat();
    if (spec.match_length > 0 && match_end <= spec.text.size() && body && strong &&
        !high_contrast_) {
        // Three runs side by side; the label must fit, or it ellipsizes plain.
        const std::wstring_view before = spec.text.substr(0, spec.match_start);
        const std::wstring_view hit = spec.text.substr(spec.match_start, spec.match_length);
        const std::wstring_view after = spec.text.substr(match_end);
        const float w_before = before.empty() ? 0.0f : MeasureTextWidth(compositor_, body, before);
        const float w_hit = MeasureTextWidth(compositor_, strong, hit);
        const float w_after = after.empty() ? 0.0f : MeasureTextWidth(compositor_, body, after);
        if (w_before + w_hit + w_after + Px(2.0f) <= Width(content)) {
            float x = content.left;
            // Each run's box is its padded width; the next run starts at the
            // plain advance, so the bold part sits flush with its neighbours.
            const auto run = [&](std::wstring_view text, IDWriteTextFormat* format, float w) {
                if (text.empty()) return;
                DrawText(text, D2D1::RectF(x, content.top, x + w + Px(6.0f), content.bottom),
                         format, foreground);
                x += RunAdvance(compositor_, format, text);
            };
            run(before, body, w_before);
            run(hit, strong, w_hit);
            run(after, body, w_after);
            drawn = true;
        }
    }
    // With a detail line the label takes the upper part and the caption sits
    // under it; both ellipsize inside the same column.
    auto label = content;
    // Inline detail (tab list): the label keeps its own width, the grey detail follows it.
    D2D1_RECT_F inline_detail{};
    if (!spec.detail.empty() && spec.detail_inline && body) {
        const float label_w = std::ceil(MeasureTextWidth(compositor_, body, spec.text)) + Px(2.0f);
        if (Width(content) - label_w > Px(32.0f)) {
            label.right = label.left + label_w;
            inline_detail = D2D1::RectF(label.right + Px(7.0f), content.top, content.right, content.bottom);
        }
    }
    if (!spec.detail.empty() && !spec.detail_inline) {
        const float middle = (content.top + content.bottom) * 0.5f;
        label.top = middle - Px(spec.group_tint ? 16.0f : 19.0f);
        label.bottom = middle + Px(spec.group_tint ? 2.0f : 1.0f);
    }
    if (!drawn) DrawText(spec.text, label, body, foreground);
    if (body) {
        body->SetTrimming(&old_trim, old_sign.get());
        body->SetWordWrapping(old_wrap);
    }
    if (!spec.detail.empty() && (!spec.detail_inline || inline_detail.right > inline_detail.left)) {
        IDWriteTextFormat* cap = CaptionFormat();
        DWRITE_WORD_WRAPPING cap_wrap = DWRITE_WORD_WRAPPING_WRAP;
        DWRITE_TRIMMING cap_trim{};
        ComPtr<IDWriteInlineObject> cap_sign;
        if (cap) {
            cap_wrap = cap->GetWordWrapping();
            cap->GetTrimming(&cap_trim, &cap_sign);
            cap->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            cap->SetTrimming(&trim, ellipsis_sign_.get());
        }
        auto line = content;
        line.top = label.bottom;
        line.bottom = label.bottom + Px(spec.group_tint ? 16.0f : 18.0f);
        if (spec.detail_inline) line = inline_detail;
        DrawText(spec.detail, line, cap, spec.state.enabled ? secondary_foreground : foreground);
        if (cap) {
            cap->SetTrimming(&cap_trim, cap_sign.get());
            cap->SetWordWrapping(cap_wrap);
        }
    }
    if (spec.separator_after) {
        const float y = std::floor(spec.bounds.bottom + Px(2.5f)) + 0.5f;
        const D2D1_COLOR_F sep_color = high_contrast_
            ? theme_->stroke_divider
            : (dark_ ? RgbaF(0xFFFFFF, 0.045f) : RgbaF(0x000000, 0.04f));
        dc_->DrawLine(D2D1::Point2F(spec.bounds.left + Px(20.0f), y),
                      D2D1::Point2F(spec.bounds.right - Px(20.0f), y),
                      ScratchBrush(sep_color), 1.0f);
    }
}

void Painter::DrawTooltip(const D2D1_RECT_F& bounds, std::wstring_view text) {
    if (!theme_ || !compositor_) {
        return;
    }
    const D2D1_COLOR_F fill = high_contrast_ ? theme_->surface_flyout
                              : ThemePackColorOr("surfaceFlyout", dark_, dark_ ? HexColor(0x2B2B2B) : HexColor(0xF9F9F9));
    const D2D1_COLOR_F border = high_contrast_ ? theme_->stroke_card
                                : dark_ ? ThemePackColorOr("strokeCard", true, HexColor(0x1C1C1C))
                                        : RgbaF(0x000000, 0.06f);
    if (!Glass().Widget(GlassWidget::Tooltip, bounds, {})) {
        const float tip_r = high_contrast_ ? Px(4.0f) : (std::min)(Height(bounds) * 0.5f, Px(12.0f));
        FillRoundedRect(bounds, tip_r, fill);
        StrokeRoundedRect(bounds, tip_r, border);
    }
    DrawText(text, Inset(bounds, Px(8.0f)), CaptionFormat(), theme_->text);
}

void Painter::DrawListRowBackground(const ListRowSpec& spec) {
    if (!theme_) {
        return;
    }
    auto row = spec.bounds;
    row.left += Px(4.0f);
    row.right -= Px(4.0f);
    const float radius = Px(theme_->radius_control);
    const bool glass_row = (spec.state.selected || spec.state.hovered) &&
        Glass().Widget(GlassWidget::MenuItem, row, spec.state,
                       spec.state.selected ? theme_->fill_selected : D2D1_COLOR_F{});
    if (spec.state.selected) {
        if (!glass_row) FillRounded(row, radius, BrushId::Selected);
        FillRoundedAccent(dc_, Brush(BrushId::Accent), row, radius, Px(3.0f),
                          AccentEdge::Left);
    }
    if (spec.state.hovered && !glass_row) {
        FillRounded(row, radius, spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
    }
    if (spec.drop_target) {
        StrokeRounded(row, radius, BrushId::Accent, std::max(2.0f, Px(2.0f)));
    }
    if (spec.state.keyboard_focus) {
        DrawFocusRing(row, radius);
    }
}

void Painter::DrawSidebarItem(const SidebarItemSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }
    // A row plate stays a rounded row, never a stadium, however round the theme.
    const float radius = (std::min)(Px(theme_->radius_flyout), Height(spec.bounds) * 0.375f);
    const bool glass_item = (spec.state.selected || spec.state.hovered || spec.state.pressed) &&
        Glass().Widget(GlassWidget::MenuItem, spec.bounds, spec.state,
                       spec.state.selected ? theme_->fill_selected : D2D1_COLOR_F{});
    if (!glass_item) {
        if (spec.state.selected) {
            if (GlassMode()) {
                FillRoundedRect(spec.bounds, radius, theme_->fill_selected);
                StrokeGlassControlOutline(spec.bounds, radius, WithAlpha(theme_->accent, dark_ ? 0.30f : 0.24f));
            } else {
                FillRoundedRect(spec.bounds, radius,
                                dark_ ? Rgba(0xFFFFFF, 26) : Rgba(0x000000, 20));
            }
        } else if (spec.state.enabled && (spec.state.hovered || spec.state.pressed)) {
            FillRounded(spec.bounds, radius,
                        spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
        }
    }
    if (spec.drop_target) {
        StrokeRounded(spec.bounds, radius, BrushId::Accent, std::max(2.0f, Px(2.0f)));
    }
    if (spec.state.selected && GlassMode() && !high_contrast_ && Width(spec.bounds) > Px(96.0f)) {
        // NavigationView: a drop of accent liquid with a bright rim on the
        // selected row's left edge (the settings nav and sub-navs wear the same).
        const float cy = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
        const float half = (std::min)(Px(8.0f), Height(spec.bounds) * 0.22f);
        const float w = Px(3.0f), x = spec.bounds.left + Px(3.0f), ring = Px(1.25f);  // clear of the icon at +10
        FillRoundedRect(D2D1::RectF(x - ring, cy - half - ring, x + w + ring, cy + half + ring), w * 0.5f + ring,
                        dark_ ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f));
        FillRoundedRect(D2D1::RectF(x, cy - half, x + w, cy + half), w * 0.5f, theme_->accent);
    }
    const D2D1_COLOR_F foreground = !spec.state.enabled ? theme_->text_disabled
        : (spec.accent_text && !high_contrast_ ? theme_->accent : theme_->text);
    const float icon_slot = Px(16.0f * typography::UiChromeScale());
    auto content = spec.bounds;
    content.left += Px(10.0f);
    content.right -= Px(10.0f) + spec.trailing_reserve;
    content.top += Px(4.0f);
    content.bottom -= Px(4.0f);
    if (spec.status_dot) {
        const float r = Px(3.0f);
        DrawTagDot(D2D1::Point2F(content.left + r, (content.top + content.bottom) * 0.5f),
                   r, spec.status_color.a > 0 ? spec.status_color : HexColor(0x94A3B8));
        content.left += Px(10.0f);
    }
    const auto icon_rc = D2D1::RectF(content.left, content.top,
                                    content.left + icon_slot, content.bottom);
    if (spec.tag_dot) {
        DrawTagDot(D2D1::Point2F((icon_rc.left + icon_rc.right) * 0.5f,
                                (icon_rc.top + icon_rc.bottom) * 0.5f),
                   5.0f, spec.tag_color);
    } else if (!spec.skip_glyph && !spec.glyph.empty()) {
        const D2D1_COLOR_F icon_color = spec.icon_color.a > 0.0f ? spec.icon_color : foreground;
        DrawGlyph(spec.glyph, icon_rc, icon_color);
    }
    content.left += icon_slot + Px(8.0f);
    // The trailing count / detail, rolling odometer-style while it changes.
    auto draw_trailing = [&](std::wstring_view now_text, const D2D1_RECT_F& rc) {
        const bool ultra_clear_glass = GlassMode() && !high_contrast_ && glass_veil_alpha_ < 0.36f;
        const D2D1_COLOR_F trailing_ink = ultra_clear_glass
            ? (dark_ ? HexColor(0xFFFFFF, 0.98f) : HexColor(0x06090F, 0.96f))
            : theme_->text_secondary;
        const float p = std::clamp(spec.count_roll, 0.0f, 1.0f);
        if (p >= 1.0f || !dc_) {
            if (ultra_clear_glass && dark_ && !spec.detail.empty() &&
                GlassPerceivedLuma(theme_->bg) > 0.24f && Width(rc) > Px(12.0f)) {
                const float pill_h = std::min(Height(rc), Px(19.0f));
                const float pill_y = rc.top + (Height(rc) - pill_h) * 0.5f;
                const D2D1_RECT_F pill_rc = D2D1::RectF(
                    rc.left - Px(2.0f), pill_y, rc.right + Px(3.0f), pill_y + pill_h);
                const D2D1_COLOR_F pill_fill = RgbaF(0x060A12, 0.42f);
                FillRoundedRect(pill_rc, pill_h * 0.5f, pill_fill);
                StrokeRoundedRect(pill_rc, pill_h * 0.5f, RgbaF(0xFFFFFF, 0.16f));
                const D2D1_RECT_F snapped = typography::SnapVerticalBounds(rc);
                DrawGlassTextShadow(now_text, snapped, CaptionFormat(),
                                    DWRITE_TEXT_ALIGNMENT_TRAILING, trailing_ink);
                DrawText(now_text, rc, CaptionFormat(), trailing_ink,
                         HorizontalAlignment::Right, BlendOver(pill_fill, theme_->bg));
                return;
            }
            DrawText(now_text, rc, CaptionFormat(), trailing_ink, HorizontalAlignment::Right);
            return;
        }
        const float travel = Height(rc) * 0.62f * (spec.count_roll_down ? -1.0f : 1.0f);
        D2D1_RECT_F clip = rc;
        clip.left -= Px(12.0f);
        dc_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        D2D1_COLOR_F out = trailing_ink;
        out.a *= (1.0f - p);
        DrawText(spec.count_prev,
                 D2D1::RectF(rc.left - Px(12.0f), rc.top - travel * p, rc.right, rc.bottom - travel * p),
                 CaptionFormat(), out, HorizontalAlignment::Right);
        D2D1_COLOR_F in = trailing_ink;
        in.a *= p;
        DrawText(now_text,
                 D2D1::RectF(rc.left - Px(12.0f), rc.top + travel * (1.0f - p), rc.right,
                             rc.bottom + travel * (1.0f - p)),
                 CaptionFormat(), in, HorizontalAlignment::Right);
        dc_->PopAxisAlignedClip();
    };
    if (!spec.badge_text.empty()) {
        // The label keeps its width; a long badge (a branch name) gives way and
        // ends in an ellipsis, as the concept's sidebar pill does.
        std::wstring fitted_badge;
        std::wstring_view badge_label = spec.badge_text;
        float badge_width = spec.custom_badge_color
            ? MeasureTagWidth(spec.badge_text) : MeasureBadgeWidth(spec.badge_text);
        if (!spec.custom_badge_color && !spec.suppress_text && compositor_ && NavFormat() && CaptionFormat()) {
            const float label_width = typography::MeasureLine(compositor_, NavFormat(), spec.text);
            const float room = (std::max)(Px(44.0f), Width(content) - label_width - Px(10.0f));
            // A branch with its ahead count ("main \x2191246") drops the count
            // first, so a larger interface font keeps the whole branch name.
            const size_t count_at = spec.badge_text.find(L' ');
            if (badge_width > room && count_at != std::wstring_view::npos && count_at > 0) {
                const std::wstring branch(spec.badge_text.substr(0, count_at));
                const float branch_width = MeasureBadgeWidth(branch);
                if (branch_width <= room) {
                    fitted_badge = branch;
                    badge_label = fitted_badge;
                    badge_width = branch_width;
                }
            }
            if (badge_width > room) {
                const float text_room = room - Px(14.0f);
                size_t lo = 0, hi = spec.badge_text.size();
                while (lo < hi) {
                    const size_t mid = (lo + hi + 1) / 2;
                    std::wstring cand(spec.badge_text.substr(0, mid));
                    cand.push_back(L'\x2026');
                    if (typography::MeasureLine(compositor_, CaptionFormat(), cand) <= text_room) lo = mid;
                    else hi = mid - 1;
                }
                fitted_badge.assign(spec.badge_text.substr(0, lo));
                fitted_badge.push_back(L'\x2026');
                badge_label = fitted_badge;
                badge_width = (std::min)(badge_width, MeasureBadgeWidth(fitted_badge));
            }
        }
        const float badge_height = spec.custom_badge_color
            ? std::min(Px(22.0f), Height(content) - Px(2.0f)) : Height(content);
        const float badge_top = content.top + (Height(content) - badge_height) * 0.5f;
        const auto badge_bounds = D2D1::RectF(content.right - badge_width, badge_top,
                                              content.right, badge_top + badge_height);
        if (scene_glass_ && !high_contrast_) {
            // 液态玻璃：侧栏徽标一律是右对齐的小字（画廊列表里的快捷键/计数那样），不再是胶囊；
            // 在选中玻璃上用绿色强调，其余为次要灰。
            // A tinted tag (e.g. the blue location tag) is lifted or deepened for the glass polarity,
            // as accent text is: raw #1A6FD0 on dark glass over a night wallpaper reads poorly.
            const D2D1_COLOR_F ink = spec.custom_badge_color && spec.badge_color.a > 0.0f ? GlassAccentInk(spec.badge_color, dark_)
                : scene_glass_->OnGlass(badge_bounds) ? (dark_ ? HexColor(0x7CE9BE) : HexColor(0x0A6B47))
                : theme_->text_secondary;
            DrawText(badge_label, badge_bounds, CaptionFormat(), ink, HorizontalAlignment::Right);
        } else if (spec.custom_badge_color && spec.badge_color.a > 0.0f) {
            DrawTag({badge_bounds, spec.badge_text, spec.badge_color});
        } else {
            BadgeSpec badge;
            badge.bounds = badge_bounds;
            badge.text = badge_label;
            badge.kind = BadgeKind::Success;
            // Concentric with the row plate: its corner less the badge's inset.
            badge.corner = (std::max)(Px(4.0f), radius - (badge_top - spec.bounds.top));
            DrawBadge(badge);
        }
        content.right -= badge_width + Px(6.0f);
    } else if (spec.show_count || spec.badge_count > 0) {
        const auto count = std::to_wstring(std::min(spec.badge_count, 99));
        const float count_width = Px(spec.badge_count > 9 ? 22.0f : 14.0f);
        draw_trailing(count, D2D1::RectF(content.right - count_width, content.top, content.right,
                                         content.bottom));
        content.right -= count_width + Px(6.0f);
    }
    if (spec.suppress_text) {
        return;
    }
    const auto draw_label = [&](const D2D1_RECT_F& bounds) {
        if (spec.ellipsize) {
            const auto snapped = typography::SnapVerticalBounds(bounds);
            if (auto* layout = CachedEllipsisLayout(compositor_->DwriteFactory(), NavFormat(),
                    std::wstring(spec.text), Width(snapped), Height(snapped))) {
                if (GlassMode() && dc_ && foreground.a >= 0.35f) {
                    const bool light_ink = GlassPerceivedLuma(foreground) > 0.55f;
                    const GlassTextProtection prot = MakeGlassTextProtection(light_ink, glass_veil_alpha_, true);
                    if (prot.active) {
                        D2D1_COLOR_F sh = prot.color;
                        sh.a *= Clamp01(foreground.a);
                        if (sh.a >= 0.015f) {
                            dc_->DrawTextLayout(D2D1::Point2F(snapped.left, snapped.top + Px(prot.offset_y_dip)),
                                                layout, ScratchBrush(sh), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        }
                    }
                }
                DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top),
                               layout, ScratchBrush(foreground), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                return;
            }
        }
        DrawText(spec.text, bounds, NavFormat(), foreground);
    };
    if (spec.detail.empty() && spec.alias_mark) {
        // 别名: the name, then the mark right after it.
        const float mark = Px(14.0f);
        const float gap = Px(6.0f);
        const float avail = (std::max)(0.0f, Width(content) - mark - gap);
        const float text_w = (std::min)(avail, MeasureTextWidth(compositor_->DwriteFactory(), NavFormat(),
                                                                spec.text) + Px(1.0f));
        draw_label(D2D1::RectF(content.left, content.top, content.left + text_w, content.bottom));
        const float x = std::round(content.left + text_w + gap);
        const float y = std::round((content.top + content.bottom - mark) * 0.5f);
        DrawAliasMark(D2D1::RectF(x, y, x + mark, y + mark));
    } else if (spec.detail.empty()) {
        draw_label(content);
    } else {
        // The name comes first. The trailing detail (a count, or the parent folder that tells two
        // same-named rows apart) takes what is left and ends in "…"; it never pushes the name out
        // or spills past the icon.
        const auto fit = [&](std::wstring_view text, IDWriteTextFormat* format, const D2D1_RECT_F& bounds,
                             const D2D1_COLOR_F& color) {
            if (bounds.right - bounds.left < 1.0f) return;
            const auto snapped = typography::SnapVerticalBounds(bounds);
            if (auto* layout = CachedEllipsisLayout(compositor_->DwriteFactory(), format,
                    std::wstring(text), Width(snapped), Height(snapped))) {
                DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top),
                               layout, ScratchBrush(color), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                return;
            }
            DrawText(text, bounds, format, color);
        };
        const float avail = (std::max)(0.0f, Width(content));
        const float gap = Px(8.0f);
        const float name_width = MeasureTextWidth(compositor_->DwriteFactory(), NavFormat(), spec.text) + Px(1.0f);
        const float detail_full = MeasureTextWidth(compositor_->DwriteFactory(), CaptionFormat(), spec.detail) + Px(1.0f);
        float detail_width = detail_full;
        if (name_width + gap + detail_full > avail) {
            // Short names leave the rest to the detail; long names still keep it readable (up to 40%).
            detail_width = (std::max)(avail - name_width - gap, (std::min)(detail_full, avail * 0.4f));
            detail_width = std::clamp(detail_width, 0.0f, detail_full);
            if (detail_width < Px(28.0f)) detail_width = 0.0f;
        }
        const float name_right = detail_width > 0.0f ? content.right - detail_width - gap : content.right;
        fit(spec.text, NavFormat(), D2D1::RectF(content.left, content.top, name_right, content.bottom), foreground);
        if (detail_width >= detail_full) {
            draw_trailing(spec.detail, D2D1::RectF(content.right - detail_width, content.top,
                                                   content.right, content.bottom));
        } else if (detail_width > 0.0f) {
            fit(spec.detail, CaptionFormat(), D2D1::RectF(content.right - detail_width, content.top,
                                                          content.right, content.bottom), theme_->text_secondary);
        }
    }
}

void Painter::DrawTrayCard(const TrayCardSpec& spec) {
    if (!theme_ || !compositor_) {
        return;
    }
    const float radius = Px(theme_->radius_flyout);
    if (!Glass().Widget(GlassWidget::Card, spec.bounds, spec.state)) {
        FillRounded(spec.bounds, radius, BrushId::Flyout);
        StrokeRounded(spec.bounds, radius,
                      spec.state.enabled && spec.state.hovered ? BrushId::Accent
                                                               : BrushId::StrokeCard);
    }

    auto content = Inset(spec.bounds, Px(10.0f));
    const float icon_width = Px(18.0f);
    DrawGlyphWithBrush(spec.move_intent ? kMoveIntent : kCopyIntent,
                       D2D1::RectF(content.left, content.top,
                                  content.left + icon_width, content.bottom),
                       spec.move_intent ? BrushId::Accent : BrushId::TextSecondary);
    content.left += icon_width + Px(6.0f);

    if (spec.item_count > 0) {
        const float badge_size = Px(22.0f);
        const auto badge = D2D1::RectF(content.right - badge_size,
                                      content.top + (Height(content) - badge_size) * 0.5f,
                                      content.right,
                                      content.top + (Height(content) + badge_size) * 0.5f);
        FillRounded(badge, badge_size * 0.5f, BrushId::Selected);
        DrawTextWithBrush(std::to_wstring(std::min(spec.item_count, 99)), badge,
                          CaptionFormat(), BrushId::Text,
                          HorizontalAlignment::Center);
        content.right -= badge_size + Px(8.0f);
    }
    const float middle = (content.top + content.bottom) * 0.5f;
    DrawTextWithBrush(spec.summary,
                      D2D1::RectF(content.left, content.top, content.right,
                                 spec.detail.empty() ? content.bottom : middle + Px(2.0f)),
                      BodyFormat(), BrushId::Text);
    if (!spec.detail.empty()) {
        DrawTextWithBrush(spec.detail,
                          D2D1::RectF(content.left, middle - Px(1.0f), content.right,
                                     content.bottom),
                          CaptionFormat(), BrushId::TextSecondary);
    }
}

void Painter::DrawProgressBar(const ProgressSpec& spec) {
    if (!theme_) {
        return;
    }
    // A thin capsule: a soft track and a rounded fill with a glass highlight, no knob.
    const float height = std::min(Height(spec.bounds), Px(4.0f));
    const float y = (spec.bounds.top + spec.bounds.bottom - height) * 0.5f;
    const auto track = D2D1::RectF(spec.bounds.left, y, spec.bounds.right, y + height);
    const D2D1_COLOR_F bar_color = spec.error
                                       ? DangerInk(dark_)
                                   : spec.paused
                                       ? WarningInk(dark_)
                                   : spec.muted
                                       ? theme_->text_secondary
                                       : theme_->accent;
    const auto kind = spec.indeterminate ? GlassWidget::Activity : GlassWidget::Progress;
    if (Glass().Widget(kind, track, {}, bar_color, spec.indeterminate ? spec.animation_progress : spec.value)) return;
    const float track_w = Width(track);
    if (!high_contrast_ && track_w > 0.0f && height > 0.0f) {
        const float radius = height * 0.5f;
        FillRoundedRect(track, radius, dark_ ? Rgba(0xFFFFFF, 30) : Rgba(0x000000, 22));
        // A segment narrower than the bar is tall stays a capsule (it squeezes in
        // and out at the ends instead of being cut square).
        auto segment = [&](float left, float right) {
            left = std::max(left, track.left);
            right = std::min(right, track.right);
            if (right - left < 0.5f) return;
            FillRoundedRect(D2D1::RectF(left, track.top, right, track.bottom),
                            std::min(radius, (right - left) * 0.5f), bar_color);
            if (height >= Px(3.0f) && right - left > height * 2.0f) {
                const float shine = std::max(1.0f, height * 0.26f);
                const float top = track.top + height * 0.16f;
                FillRoundedRect(D2D1::RectF(left + radius, top, right - radius, top + shine), shine * 0.5f,
                                Rgba(0xFFFFFF, dark_ ? 56 : 84));
            }
        };
        if (spec.indeterminate) {
            // One segment travels toward the end only (never back), stretching while it
            // moves fast, then a short rest before the next one enters.
            const float cycle = spec.animation_progress - std::floor(spec.animation_progress);
            constexpr float kTravel = 0.86f;
            if (cycle < kTravel) {
                const float t = cycle / kTravel;
                const float eased = t < 0.5f ? 4.0f * t * t * t
                                             : 1.0f - std::pow(2.0f - 2.0f * t, 3.0f) * 0.5f;
                const float length = track_w * (0.22f + 0.12f * std::sin(eased * 3.14159265f));
                const float head = track.left + eased * (track_w + length);
                segment(head - length, head);
            }
        } else {
            const float value = Clamp01(spec.value);
            if (value > 0.0f)
                segment(track.left, track.left + std::max(track_w * value, height));
        }
        return;
    }
    if (spec.indeterminate && !high_contrast_) {
        const float cycle_ms = motion::ProgressLongBar.delay_ms +
                               motion::ProgressLongBar.duration_ms;
        const float cycle = spec.animation_progress - std::floor(spec.animation_progress);
        const float elapsed = cycle * cycle_ms;
        const float short_pos = 1.45f * EvaluateMotion(motion::ProgressShortBar, elapsed);
        const float long_pos = 1.75f * EvaluateMotion(motion::ProgressLongBar, elapsed);
        const auto short_bar = D2D1::RectF(track.left + (short_pos - 0.4f) * Width(track),
                                          track.top,
                                          track.left + short_pos * Width(track), track.bottom);
        const auto long_bar = D2D1::RectF(track.left + (long_pos - 0.6f) * Width(track),
                                         track.top,
                                         track.left + long_pos * Width(track), track.bottom);
        dc_->PushAxisAlignedClip(track, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        FillRoundedRect(short_bar, height * 0.5f, bar_color);
        FillRoundedRect(long_bar, height * 0.5f, bar_color);
        dc_->PopAxisAlignedClip();
    } else {
        const D2D1_COLOR_F track_color = high_contrast_ ? theme_->stroke_divider
                                         : dark_ ? Rgba(0xFFFFFF, 155)
                                                 : Rgba(0x000000, 155);
        dc_->DrawLine(D2D1::Point2F(track.left, y + height * 0.5f),
                      D2D1::Point2F(track.right, y + height * 0.5f),
                      ScratchBrush(track_color), 1.0f);
        const float value = spec.indeterminate ? 0.5f : Clamp01(spec.value);
        const auto bar = D2D1::RectF(track.left, track.top,
                                    track.left + Width(track) * value,
                                    track.bottom);
        if (Width(bar) > 0.0f) {
            FillRoundedRect(bar, height * 0.5f, bar_color);
        }
    }
}

void Painter::DrawProgressRing(const ProgressSpec& spec) {
    if (!theme_ || !dc_) {
        return;
    }
    const float stroke = Px(6.0f);
    const float radius = std::max(0.0f, std::min(Width(spec.bounds), Height(spec.bounds)) * 0.5f
                                         - stroke * 0.5f);
    const auto center = D2D1::Point2F((spec.bounds.left + spec.bounds.right) * 0.5f,
                                     (spec.bounds.top + spec.bounds.bottom) * 0.5f);
    const D2D1_COLOR_F base = spec.error ? theme_->danger
                              : spec.paused ? theme_->text_secondary : theme_->accent;
    const float side = (std::min)(Width(spec.bounds), Height(spec.bounds)) * 0.5f;
    const auto face = D2D1::RectF(center.x - side, center.y - side, center.x + side, center.y + side);
    if (spec.indeterminate && !high_contrast_) {
        if (Glass().Widget(GlassWidget::Spinner, face, {}, base, spec.animation_progress)) return;
        float progress = spec.animation_progress - std::floor(spec.animation_progress);
        float start_angle;
        float span_angle;
        if (progress < 0.5f) {
            const float t = progress * 2.0f;
            start_angle = 450.0f * t;
            span_angle = 180.0f * t;
        } else {
            const float t = (progress - 0.5f) * 2.0f;
            start_angle = 450.0f + 630.0f * t;
            span_angle = 180.0f * (1.0f - t);
        }
        DrawArc(center, radius, 180.0f - start_angle, -span_angle, stroke, base);
    } else {
        Glass().Widget(GlassWidget::Button, face, {});
        const float value = spec.indeterminate ? 0.5f : Clamp01(spec.value);
        const D2D1_COLOR_F track_color = high_contrast_ ? theme_->stroke_divider
                                         : dark_ ? RgbaF(0xFFFFFF, 0.18f)
                                                 : RgbaF(0x000000, 0.12f);
        DrawArc(center, radius, -90.0f, 360.0f, stroke, track_color);
        DrawArc(center, radius, -90.0f, 360.0f * value, stroke, base);
    }
}

void Painter::DrawTagDot(D2D1_POINT_2F center, float radius, const D2D1_COLOR_F& color) {
    if (!theme_ || !dc_) {
        return;
    }
    const float r = Px(radius);
    const auto bounds = D2D1::RectF(center.x - r, center.y - r, center.x + r, center.y + r);
    if (Glass().Widget(GlassWidget::Tag, bounds, {}, color)) return;
    dc_->FillEllipse(D2D1::Ellipse(center, r, r), ScratchBrush(color));
    dc_->DrawEllipse(D2D1::Ellipse(center, r, r), Brush(BrushId::Background), 1.0f);
}

void Painter::DrawTagDotState(D2D1_POINT_2F center, float radius,
                              const D2D1_COLOR_F& color, bool checked, bool mixed,
                              bool hovered) {
    if (hovered && theme_ && dc_) {
        const D2D1_COLOR_F halo = high_contrast_ ? theme_->fill_hover
            : dark_ ? RgbaF(0xFFFFFF, 0.12f) : RgbaF(0x000000, 0.09f);
        const float halo_radius = Px(radius + 4.0f);
        dc_->FillEllipse(D2D1::Ellipse(center, halo_radius, halo_radius), ScratchBrush(halo));
    }

    const float dot_radius = radius + (hovered ? 1.0f : 0.0f);
    DrawTagDot(center, dot_radius, color);
    if ((!checked && !mixed) || !theme_ || !dc_) return;

    const D2D1_COLOR_F outline = high_contrast_ ? theme_->text
        : dark_ ? RgbaF(0xFFFFFF, 0.96f) : RgbaF(0x000000, 0.78f);
    const float outer = Px(dot_radius + 2.0f);
    if (mixed) {
        dc_->DrawEllipse(D2D1::Ellipse(center, outer, outer), ScratchBrush(outline), Px(1.0f));
        const float inner = Px((std::max)(1.0f, dot_radius - 2.0f));
        dc_->DrawEllipse(D2D1::Ellipse(center, inner, inner), ScratchBrush(outline), Px(1.0f));
    } else {
        dc_->DrawEllipse(D2D1::Ellipse(center, outer, outer), ScratchBrush(outline), Px(2.0f));
    }
}

D2D1_RECT_F Painter::ScrollbarThumbRect(const ScrollbarSpec& spec) const noexcept {
    return theme_ ? fluent::ScrollbarThumbRect(spec, scale_, high_contrast_) : D2D1::RectF();
}

D2D1_RECT_F ScrollbarThumbRect(const ScrollbarSpec& spec, float scale,
                              bool high_contrast) noexcept {
    const float length = spec.horizontal ? Width(spec.viewport) : Height(spec.viewport);
    if (!spec.enabled || spec.viewport_extent <= 0.0f ||
        spec.content_extent <= spec.viewport_extent || length <= 0.0f) {
        return D2D1::RectF();
    }
    const float progress = high_contrast ? 1.0f : Clamp01(spec.expand_progress);
    const float width = (2.5f + 2.5f * progress) * scale;
    const float min_thumb = 20.0f * scale;
    const float thumb_length = std::min(length,
        std::max(min_thumb, length * spec.viewport_extent / spec.content_extent));
    const float max_offset = std::max(0.0f, spec.content_extent - spec.viewport_extent);
    const float travel = std::max(0.0f, length - thumb_length);
    const float normalized = max_offset > 0.0f ? Clamp01(spec.offset / max_offset) : 0.0f;
    if (spec.horizontal) {
        const float left = spec.viewport.left + travel * normalized;
        const float bottom = spec.viewport.bottom - 2.5f * scale;
        return D2D1::RectF(left, bottom - width, left + thumb_length, bottom);
    }
    const float top = spec.viewport.top + travel * normalized;
    const float right = spec.viewport.right - 2.5f * scale;
    return D2D1::RectF(right - width, top, right, top + thumb_length);
}

bool ScrollbarHitTest(const ScrollbarSpec& spec, float x, float y) noexcept {
    return spec.enabled && spec.viewport_extent > 0.0f && spec.content_extent > spec.viewport_extent &&
           x >= spec.viewport.left && x < spec.viewport.right &&
           y >= spec.viewport.top && y < spec.viewport.bottom;
}

float ScrollbarGrabOffset(float thumb_start, float thumb_length, float pointer) noexcept {
    return pointer >= thumb_start && pointer < thumb_start + thumb_length
        ? pointer - thumb_start : thumb_length * 0.5f;
}

float ScrollbarDragOffset(float track_start, float track_length, float thumb_length,
                          float max_offset, float pointer, float grab) noexcept {
    if (max_offset <= 0.0f) return 0.0f;
    const float travel = std::max(1.0f, track_length - thumb_length);
    const float along = pointer - track_start - std::min(grab, thumb_length);
    return std::clamp(along * max_offset / travel, 0.0f, max_offset);
}

namespace {

float ApproachFade(float value, float target, uint64_t dt, uint64_t up_ms, uint64_t down_ms) noexcept {
    if (value == target) return value;
    if (value < target) {
        const float step = static_cast<float>(dt) / static_cast<float>(up_ms);
        return std::min(target, value + step);
    }
    const float step = static_cast<float>(dt) / static_cast<float>(down_ms);
    return std::max(target, value - step);
}

} // namespace

void ScrollbarFade::Reveal(uint64_t now) noexcept {
    visible_until_ = std::max(visible_until_, now + kHoldMs);
}

void ScrollbarFade::SetHot(bool hot, uint64_t now) noexcept {
    if (hot_ && !hot) visible_until_ = std::max(visible_until_, now + kHoldMs);
    hot_ = hot;
}

float ScrollbarFade::TargetOpacity(uint64_t now) const noexcept {
    return (keep_visible_ || hot_ || now < visible_until_) ? 1.0f : 0.0f;
}

bool ScrollbarFade::Tick(uint64_t now) noexcept {
    // The first tick after a long idle steps by at most one fade.
    const uint64_t dt = last_tick_ == 0 || now < last_tick_
        ? 0 : std::min<uint64_t>(now - last_tick_, kFadeOutMs);
    last_tick_ = now;
    const float opacity = opacity_ == 0.0f && TargetOpacity(now) > 0.0f && dt == 0
        ? 1.0f  // no time base yet: show at once rather than stall
        : ApproachFade(opacity_, TargetOpacity(now), dt, kFadeInMs, kFadeOutMs);
    const float expand = ApproachFade(expand_, TargetExpand(), dt, kExpandMs, kExpandMs);
    const bool changed = opacity != opacity_ || expand != expand_;
    opacity_ = opacity;
    expand_ = expand;
    return changed;
}

bool ScrollbarFade::Moving(uint64_t now) const noexcept {
    if (opacity_ != TargetOpacity(now) || expand_ != TargetExpand()) return true;
    // Holding: tick fast just before the fade so it starts smoothly.
    constexpr uint64_t kLead = 150;
    return opacity_ > 0.0f && !hot_ && !keep_visible_ && visible_until_ <= now + kLead;
}

namespace {
constexpr float kStepKnobDip = 30.0f;
constexpr float kStepTrackDip = 26.0f;
constexpr float kStepRowDip = 34.0f;
}  // namespace

float StepSliderHeight(float scale) noexcept { return std::round(kStepRowDip * scale); }

float StepSliderStopX(const D2D1_RECT_F& bounds, int stops, float position, float scale) noexcept {
    const float inset = kStepKnobDip * 0.5f * scale;
    const float left = bounds.left + inset;
    const float right = bounds.right - inset;
    if (stops < 2 || right <= left) return (bounds.left + bounds.right) * 0.5f;
    const float last = static_cast<float>(stops - 1);
    return left + (right - left) * std::clamp(position, 0.0f, last) / last;
}

float StepSliderPositionAt(const D2D1_RECT_F& bounds, int stops, float x, float scale) noexcept {
    const float inset = kStepKnobDip * 0.5f * scale;
    const float left = bounds.left + inset;
    const float right = bounds.right - inset;
    if (stops < 2 || right <= left) return 0.0f;
    return Clamp01((x - left) / (right - left)) * static_cast<float>(stops - 1);
}

void Painter::DrawStepSlider(const StepSliderSpec& spec) {
    if (!dc_ || !theme_) return;
    const int count = spec.continuous ? 2 : std::max(spec.stops, 2);
    if (Glass().Widget(GlassWidget::Slider, spec.bounds, spec.state, theme_->accent,
                       spec.position / static_cast<float>(count - 1), count)) {
        if (spec.state.keyboard_focus) DrawFocusRing(spec.bounds, Px(12.0f));
        return;
    }
    if (spec.continuous) {
        // Same thin continuous control as ui_settings_core.cpp: 4 DIP track,
        // 9 DIP outer thumb, 5/6 DIP accent core. Keep the larger hit row.
        const ControlState& state = spec.state;
        const float cy=(spec.bounds.top+spec.bounds.bottom)*0.5f;
        const float left=StepSliderStopX(spec.bounds,2,0,scale_);
        const float right=StepSliderStopX(spec.bounds,2,1,scale_);
        const float x=StepSliderStopX(spec.bounds,2,spec.position,scale_);
        const float track=Px(4),outer=Px(9);
        auto rest=theme_->text;rest.a*=0.16f;
        const auto accent=state.enabled?theme_->accent:theme_->text_disabled;
        FillRoundedRect({left,cy-track/2,right,cy+track/2},track/2,rest);
        if(x>left)FillRoundedRect({left,cy-track/2,x,cy+track/2},track/2,accent);
        dc_->FillEllipse(D2D1::Ellipse({x,cy},outer,outer),ScratchBrush(theme_->surface_card));
        dc_->DrawEllipse(D2D1::Ellipse({x,cy},outer,outer),ScratchBrush(theme_->stroke_card),Px(1));
        const float inner=Px(state.hovered||state.pressed?6.0f:5.0f);
        dc_->FillEllipse(D2D1::Ellipse({x,cy},inner,inner),ScratchBrush(accent));
        if(state.keyboard_focus)dc_->DrawEllipse(D2D1::Ellipse({x,cy},outer+Px(2),outer+Px(2)),ScratchBrush(accent),Px(1));
        return;
    }

    if (!dc_ || !theme_) return;
    const int stops = spec.continuous ? 2 : std::max(spec.stops, 2);
    const ControlState& state = spec.state;
    const float cy = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
    const float track_h = std::round(Px(kStepTrackDip));
    const float track_top = std::round(cy - track_h * 0.5f);
    const D2D1_RECT_F track = D2D1::RectF(std::round(spec.bounds.left), track_top,
                                          std::round(spec.bounds.right), track_top + track_h);
    const float radius = track_h * 0.5f;
    const float knob_x = StepSliderStopX(spec.bounds, stops, spec.position, scale_);
    const float knob_r = Px(kStepKnobDip) * 0.5f;
    D2D1_COLOR_F rest, fill, dot_rest, dot_fill, knob, knob_line;
    if (high_contrast_) {
        rest = theme_->fill_input;
        fill = state.enabled ? theme_->accent : theme_->text_disabled;
        dot_rest = theme_->text;
        dot_fill = theme_->accent_text;
        knob = state.enabled ? theme_->text : theme_->text_disabled;
        knob_line = theme_->stroke_input_bottom;
    } else {
        const AccentShades shades = DeriveAccentShades(theme_->accent);
        rest = dark_ ? Rgba(0xFFFFFF, 20) : Rgba(0x000000, 15);
        fill = !state.enabled ? (dark_ ? Rgba(0xFFFFFF, 41) : Rgba(0x000000, 56))
               : state.pressed ? shades.light2
               : state.hovered ? shades.light1 : theme_->accent;
        dot_rest = dark_ ? Rgba(0xFFFFFF, 77) : Rgba(0x000000, 66);
        dot_fill = theme_->accent_text;
        dot_fill.a *= 0.7f;
        knob = !state.enabled ? (dark_ ? Rgba(0xFFFFFF, 96) : Rgba(0xFFFFFF, 200))
                              : dark_ ? HexColor(0xF3F3F3) : HexColor(0xFFFFFF);
        knob_line = dark_ ? Rgba(0x000000, 40) : Rgba(0x000000, 20);
    }
    FillRoundedRect(track, radius, rest);
    // The accent runs to just past the knob, so the knob sits on its end.
    const float fill_right = std::min(track.right, std::max(track.left + track_h, knob_x + radius));
    FillRoundedRect(D2D1::RectF(track.left, track.top, fill_right, track.bottom), radius, fill);
    const float dot_r = Px(2.5f);
    for (int i = 0; !spec.continuous && i < stops; ++i) {
        const float x = StepSliderStopX(spec.bounds, stops, static_cast<float>(i), scale_);
        if (std::abs(x - knob_x) < knob_r + Px(2.0f)) continue;   // under the knob
        dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), dot_r, dot_r),
                         ScratchBrush(x < knob_x ? dot_fill : dot_rest));
    }
    if (!high_contrast_ && state.enabled) {
        // A soft shadow under the knob; a touch deeper while hovered or held.
        const float deep = state.pressed || state.hovered ? 1.4f : 1.0f;
        for (int i = 3; i >= 1; --i) {
            const float grow = Px(static_cast<float>(i));
            const int alpha = static_cast<int>((dark_ ? 34.0f : 16.0f) * deep / static_cast<float>(i));
            dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob_x, cy + Px(1.0f)), knob_r + grow * 0.5f,
                                           knob_r + grow * 0.5f),
                             ScratchBrush(Rgba(0x000000, alpha)));
        }
    }
    const D2D1_ELLIPSE knob_shape = D2D1::Ellipse(D2D1::Point2F(knob_x, cy), knob_r, knob_r);
    dc_->FillEllipse(knob_shape, ScratchBrush(knob));
    const float stroke = std::max(1.0f, std::round(Px(1.0f)));
    dc_->DrawEllipse(D2D1::Ellipse(knob_shape.point, knob_r - stroke * 0.5f, knob_r - stroke * 0.5f),
                     ScratchBrush(knob_line), stroke);
    if (state.keyboard_focus) {
        DrawFocusRing(D2D1::RectF(knob_x - knob_r, cy - knob_r, knob_x + knob_r, cy + knob_r), knob_r);
    }
}

void Painter::DrawScrollbar(const ScrollbarSpec& spec) {
    if (!theme_) {
        return;
    }
    const auto thumb = ScrollbarThumbRect(spec);
    if (Width(thumb) <= 0.0f || Height(thumb) <= 0.0f) {
        return;
    }
    const float opacity = high_contrast_ ? 1.0f : Clamp01(spec.opacity);
    if (opacity <= 0.0f) {
        return;
    }
    const float progress = high_contrast_ ? 1.0f : Clamp01(spec.expand_progress);
    if (progress > 0.0f) {
        const auto background = spec.horizontal
            ? D2D1::RectF(spec.viewport.left, spec.viewport.bottom - Px(10.0f),
                          spec.viewport.right, spec.viewport.bottom)
            : D2D1::RectF(spec.viewport.right - Px(10.0f), spec.viewport.top,
                          spec.viewport.right, spec.viewport.bottom);
        D2D1_COLOR_F background_color = high_contrast_ ? theme_->surface_flyout
                                            : dark_ ? Rgba(0x2C2C2C, 245)
                                                    : Rgba(0xFCFCFC, 217);
        background_color.a *= progress * opacity;
        FillRoundedRect(background, Px(6.0f), background_color);
    }
    D2D1_COLOR_F foreground = high_contrast_ ? theme_->scrollbar_thumb
                               : dark_ ? Rgba(0xFFFFFF, 139)
                                       : Rgba(0x000000, 114);
    foreground.a *= opacity;
    auto grip = thumb;
    if (Glass().Active()) {
        // Keep the larger drag target, but leave the panel's end caps clear.
        const float pad = (std::min)(11.0f * scale_, Height(thumb) * 0.20f);
        if (Height(thumb) > Width(thumb)) {
            grip.top = (std::max)(grip.top, spec.viewport.top + pad);
            grip.bottom = (std::min)(grip.bottom, spec.viewport.bottom - pad);
        }
    }
    if (!Glass().Widget(GlassWidget::ScrollThumb, grip, {}, foreground))
        FillRoundedRect(thumb, std::min(Width(thumb), Height(thumb)) * 0.5f, foreground);
}

void Painter::DrawBreadcrumbSegment(const BreadcrumbSegmentSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const float radius = Px(theme_->radius_control);
    auto item = spec.bounds;
    const float accessory = (spec.has_separator || spec.has_menu) ? Px(18.0f) : 0.0f;
    item.right -= accessory;
    if (spec.state.enabled && (spec.state.hovered || spec.state.pressed) &&
        !Glass().Widget(GlassWidget::Quiet, item, spec.state)) {
        FillRounded(item, radius,
                    spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
    }

    auto content = Inset(item, Px(8.0f));
    const D2D1_COLOR_F foreground = !spec.state.enabled ? theme_->text_disabled
                                      : spec.current ? theme_->text
                                                     : theme_->text_secondary;
    if (!spec.glyph.empty()) {
        const float icon_width = Px(18.0f);
        DrawGlyph(spec.glyph,
                  D2D1::RectF(content.left, content.top,
                             content.left + icon_width, content.bottom),
                  foreground);
        content.left += icon_width + Px(4.0f);
    }
    DrawText(spec.text, content, BodyFormat(), foreground);

    if (accessory > 0.0f) {
        const auto accessory_bounds = D2D1::RectF(spec.bounds.right - accessory,
                                                  spec.bounds.top, spec.bounds.right,
                                                  spec.bounds.bottom);
        DrawGlyphWithFormat(spec.has_menu ? kChevronDown : kChevronRight,
                            accessory_bounds, foreground, SmallIconFormat());
    }
    if (spec.state.keyboard_focus) {
        DrawFocusRing(item, radius);
    }
}

void Painter::DrawCommandSearchBox(const CommandSearchBoxSpec& spec) {
    if (!theme_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    TextFieldSpec field{};
    field.bounds = spec.bounds;
    field.placeholder = spec.placeholder;
    field.leading_glyph = kSearch;
    field.state = spec.state;
    field.trailing_keycap = spec.keycap;
    field.text = spec.text;
    field.suppress_text = spec.suppress_text;
    field.hosted_edit = spec.hosted_edit;
    DrawTextField(field);
}

void Painter::DrawSplitter(const SplitterSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    if (!spec.state.hovered && !spec.state.pressed) return;

    const float cx = (spec.bounds.left + spec.bounds.right) * 0.5f;
    const float cy = (spec.bounds.top + spec.bounds.bottom) * 0.5f;
    const float line_thickness = Px(8.0f);
    const float handle_length = Px(32.0f);
    const float handle_thickness = Px(4.0f);
    const float handle_radius = Px(2.0f);

    if (spec.state.hovered || spec.state.pressed) {
        const float alpha = spec.state.pressed ? (23.0f / 255.0f) : (15.0f / 255.0f);
        const D2D1_COLOR_F track = dark_ ? RgbaF(0xFFFFFF, alpha) : RgbaF(0x000000, alpha);
        D2D1_RECT_F line;
        if (spec.vertical) {
            line = D2D1::RectF(cx - line_thickness * 0.5f, spec.bounds.top,
                               cx + line_thickness * 0.5f, spec.bounds.bottom);
        } else {
            line = D2D1::RectF(spec.bounds.left, cy - line_thickness * 0.5f,
                               spec.bounds.right, cy + line_thickness * 0.5f);
        }
        FillRoundedRect(line, 0.0f, track);
    }

    const D2D1_COLOR_F grip = high_contrast_ ? theme_->text
        : (dark_ ? HexColor(0x9F9F9F) : HexColor(0x8A8A8A));
    D2D1_RECT_F handle;
    if (spec.vertical) {
        handle = D2D1::RectF(cx - handle_thickness * 0.5f, cy - handle_length * 0.5f,
                             cx + handle_thickness * 0.5f, cy + handle_length * 0.5f);
    } else {
        handle = D2D1::RectF(cx - handle_length * 0.5f, cy - handle_thickness * 0.5f,
                             cx + handle_length * 0.5f, cy + handle_thickness * 0.5f);
    }
    if (!Glass().Widget(GlassWidget::ScrollThumb, handle, spec.state, grip))
        FillRoundedRect(handle, handle_radius, grip);
}

void Painter::DrawSplitButton(const SplitButtonSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const bool enabled = spec.primary_state.enabled && spec.menu_state.enabled;
    const bool pressed = spec.primary_state.pressed || spec.menu_state.pressed;
    const bool hovered = spec.primary_state.hovered || spec.menu_state.hovered;
    const float radius = Px(theme_->radius_control);
    D2D1_COLOR_F fill = !enabled ? MultiplyAlpha(theme_->accent, 0.35f)
                         : pressed ? theme_->accent_pressed
                         : hovered ? theme_->accent_hover : theme_->accent;
    if (high_contrast_ && !enabled) {
        fill = theme_->fill_input;
    }
    const D2D1_COLOR_F foreground = enabled ? theme_->accent_text : theme_->text_disabled;
    if (!Glass().Widget(GlassWidget::Accent, spec.bounds, {enabled, hovered, pressed}, fill)) {
        FillRoundedRect(spec.bounds, radius, fill);
        StrokeRoundedRect(spec.bounds, radius,
                          high_contrast_ ? theme_->stroke_card : MultiplyAlpha(fill, 0.86f));
    }

    const float menu_width = Px(34.0f);
    const float divider_x = spec.bounds.right - menu_width;
    if (spec.menu_state.enabled && (spec.menu_state.hovered || spec.menu_state.pressed)) {
        const auto menu_fill = D2D1::RectF(divider_x, spec.bounds.top + Px(1.0f),
                                           spec.bounds.right - Px(1.0f),
                                           spec.bounds.bottom - Px(1.0f));
        FillRoundedRect(menu_fill, radius,
                        MultiplyAlpha(theme_->accent_text,
                                      spec.menu_state.pressed ? 0.16f : 0.10f));
    }
    dc_->DrawLine(D2D1::Point2F(divider_x, spec.bounds.top + Px(7.0f)),
                  D2D1::Point2F(divider_x, spec.bounds.bottom - Px(7.0f)),
                  ScratchBrush(MultiplyAlpha(foreground, 0.35f)), 1.0f);

    auto content = D2D1::RectF(spec.bounds.left + Px(10.0f), spec.bounds.top,
                               divider_x - Px(8.0f), spec.bounds.bottom);
    if (!spec.glyph.empty()) {
        const float icon_width = Px(18.0f);
        DrawGlyph(spec.glyph,
                  D2D1::RectF(content.left, content.top,
                             content.left + icon_width, content.bottom),
                  foreground);
        content.left += icon_width + Px(5.0f);
    }
    DrawText(spec.text, content, BodyFormat(), foreground);
    DrawGlyphWithFormat(kChevronDown,
                        D2D1::RectF(divider_x, spec.bounds.top, spec.bounds.right,
                                   spec.bounds.bottom),
                        foreground, SmallIconFormat());
    if (spec.primary_state.keyboard_focus || spec.menu_state.keyboard_focus) {
        DrawFocusRing(spec.bounds, radius);
    }
}

void Painter::DrawSegmentedTrack(const D2D1_RECT_F& bounds) {
    if (!theme_ || !dc_) return;
    if (Glass().Widget(GlassWidget::Track, bounds, {})) return;
    if (high_contrast_) {
        FillRoundedRect(bounds, Px(8.0f), theme_->bg);
        StrokeRoundedRect(bounds, Px(8.0f), theme_->stroke_card);
        return;
    }
    // A neutral recess that takes on whatever is under it (card, Mica, acrylic):
    // no tint of its own, so it never reads as a coloured box.
    if (GlassMode()) {
        FillRoundedRect(bounds, Px(8.0f), dark_ ? RgbaF(0xFFFFFF, 0.09f) : RgbaF(0x060A12, 0.075f));
        StrokeRoundedRect(bounds, Px(8.0f), theme_->stroke_divider);
        return;
    }
    FillRoundedRect(bounds, Px(8.0f), dark_ ? Rgba(0xFFFFFF, 15) : Rgba(0x000000, 12));
    StrokeRoundedRect(bounds, Px(8.0f), dark_ ? Rgba(0xFFFFFF, 10) : Rgba(0x000000, 8));
}

// One segment on a shared track (DrawSegmentedTrack): the chosen one is a raised
// plate with a hairline edge and a soft shadow, its label in the accent and semibold;
// the others are plain labels that darken and get a faint wash on hover.
void Painter::DrawTrackSegment(const SegmentedItemSpec& spec) {
    const bool selected = spec.state.selected || spec.state.checked;
    const bool enabled = spec.state.enabled;
    const auto plate = Inset(spec.bounds, Px(3.0f));
    // Liquid glass: the kit track is a pill, so the plate inside it is one too.
    const float radius = Glass().Active() ? 0.5f * (std::min)(Width(plate), Height(plate)) : Px(6.0f);
    if (!spec.suppress_plate && !Glass().Widget(GlassWidget::Segment, plate, spec.state)) {
        if (selected) {
            const float a = enabled ? 1.0f : 0.5f;
            if (GlassMode()) {
                auto fill = dark_ ? RgbaF(0xFFFFFF, 0.15f) : RgbaF(0xFFFFFF, Glass().Active() ? 0.62f : 0.38f);
                fill.a *= a;
                FillRoundedRect(plate, radius, fill);
                auto edge = theme_->stroke_card;
                edge.a *= a;
                StrokeGlassControlOutline(plate, radius, edge);
            } else {
                if (enabled) {
                    FillRoundedRect(D2D1::RectF(plate.left, plate.top + Px(1.0f), plate.right, plate.bottom + Px(1.0f)),
                                    radius, Rgba(0x000000, dark_ ? 70 : 14));
                }
                auto fill = dark_ ? Rgba(0xFFFFFF, 30) : HexColor(0xFFFFFF);
                fill.a *= a;
                FillRoundedRect(plate, radius, fill);
                auto edge = dark_ ? Rgba(0xFFFFFF, 18) : Rgba(0x000000, 18);
                edge.a *= a;
                StrokeRoundedRect(plate, radius, edge);
            }
        } else if (enabled && (spec.state.hovered || spec.state.pressed)) {
            const int alpha = spec.state.pressed ? 16 : 9;
            FillRoundedRect(plate, radius, dark_ ? Rgba(0xFFFFFF, alpha) : Rgba(0x000000, alpha));
        }
    }
    // The chosen label keeps the accent (lifted on dark so it stays readable on the plate).
    const auto accent = Glass().Active() ? MixColor(theme_->accent, HexColor(dark_ ? 0xffffff : 0x00152e),
                                                     dark_ ? 0.62f : 0.32f)
        : GlassMode() ? GlassAccentInk(theme_->accent, dark_)
        : (dark_ ? MixColor(theme_->accent, HexColor(0xFFFFFF), 0.3f) : theme_->accent);
    const D2D1_COLOR_F foreground = !enabled ? theme_->text_disabled
        : selected ? (spec.neutral_selected ? theme_->text : accent)
        : spec.state.hovered || spec.state.pressed ? theme_->text : theme_->text_secondary;
    auto content = Inset(spec.bounds, Px(6.0f));
    if (!spec.glyph.empty()) {
        const float icon_width = spec.text.empty() ? Width(content) : Px(16.0f);
        const float total = spec.text.empty() ? icon_width : Width(content);
        DrawGlyph(spec.glyph, D2D1::RectF(content.left, content.top, content.left + icon_width, content.bottom), foreground);
        content.left += spec.text.empty() ? total : icon_width + Px(6.0f);
    }
    if (!spec.text.empty()) {
        IDWriteTextFormat* const normal = spec.text_format ? spec.text_format : NavFormat();
        IDWriteTextFormat* const chosen = spec.selected_format ? spec.selected_format
                                        : spec.text_format ? spec.text_format : SectionFormat();
        DrawText(spec.text, content, selected && enabled ? chosen : normal, foreground,
                 spec.glyph.empty() ? HorizontalAlignment::Center : HorizontalAlignment::Left);
    }
    if (spec.state.keyboard_focus) DrawFocusRing(spec.bounds, Px(8.0f));
}

void Painter::DrawSegmentedItem(const SegmentedItemSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    if ((spec.shared_track || Glass().Active()) && !high_contrast_) {
        DrawTrackSegment(spec);
        return;
    }
    const float radius = !spec.shared_track && spec.position == SegmentPosition::Middle
                             ? 0.0f : Px(spec.shared_track ? 6.0f : theme_->radius_control);
    D2D1_COLOR_F fill = Rgba(0x000000, 0);
    if (spec.state.selected || spec.state.checked) {
        fill = high_contrast_ ? theme_->fill_selected
                              : dark_ ? Rgba(0xFFFFFF, spec.shared_track ? 40 : 22) : Rgba(0xFFFFFF, 214);
    } else if (spec.state.enabled && (spec.state.hovered || spec.state.pressed)) {
        fill = spec.state.pressed ? theme_->fill_pressed : theme_->fill_hover;
    }
    if (!spec.state.enabled) fill.a *= 0.35f;
    const auto plate = spec.shared_track ? Inset(spec.bounds, Px(3.0f)) : spec.bounds;
    if (!spec.suppress_plate && spec.shared_track && spec.state.enabled &&
        (spec.state.selected || spec.state.checked) && !high_contrast_) {
        const auto shadow=D2D1::RectF(plate.left,plate.top+Px(1),plate.right,plate.bottom+Px(1));
        FillRoundedRect(shadow,radius,Rgba(0x000000,dark_ ? 32 : 18));
    }
    if (!spec.suppress_plate && fill.a > 0.0f) {
        if (radius > 0.0f) {
            FillRoundedRect(plate, radius, fill);
        } else {
            dc_->FillRectangle(plate, ScratchBrush(fill));
        }
    }
    if (!spec.suppress_plate && (!spec.shared_track || spec.state.selected || spec.state.checked)) {
        StrokeRoundedRect(plate, radius,
                          high_contrast_ ? theme_->stroke_card : theme_->stroke_divider);
    }

    const auto accent = spec.shared_track && dark_ && !high_contrast_ ? MixColor(theme_->accent, HexColor(0xFFFFFF), 0.3f) : theme_->accent;
    const bool highlighted = spec.state.selected || spec.state.checked || spec.state.hovered || spec.state.pressed;
    const D2D1_COLOR_F foreground = !spec.state.enabled ? theme_->text_disabled
        : high_contrast_ && highlighted ? ColorFromRef(GetSysColor(COLOR_HIGHLIGHTTEXT))
        : (spec.state.selected || spec.state.checked) ? accent : theme_->text_secondary;
    auto content = Inset(spec.bounds, Px(spec.shared_track ? 3.0f : 6.0f));
    if (!spec.glyph.empty()) {
        const float icon_width = spec.text.empty() ? Width(content) : Px(18.0f);
        DrawGlyph(spec.glyph,
                  D2D1::RectF(content.left, content.top,
                             content.left + icon_width, content.bottom),
                  foreground);
        content.left += spec.text.empty() ? 0.0f : icon_width + Px(4.0f);
    }
    if (!spec.text.empty()) {
        DrawText(spec.text, content, spec.shared_track ? NavFormat() : BodyFormat(), foreground,
                 spec.glyph.empty() ? HorizontalAlignment::Center
                                    : HorizontalAlignment::Left);
    }
    if (spec.state.keyboard_focus) {
        DrawFocusRing(spec.bounds, radius);
    }
}

void Painter::DrawBadge(const BadgeSpec& spec) {
    if (!theme_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    D2D1_COLOR_F background;
    D2D1_COLOR_F foreground;
    D2D1_COLOR_F border = Rgba(0x000000, 0);
    if (spec.use_custom_colors) {
        background = spec.custom_background;
        foreground = spec.custom_foreground;
    } else if (high_contrast_) {
        background = spec.kind == BadgeKind::Neutral || spec.kind == BadgeKind::Keycap
                         ? theme_->fill_input : theme_->accent;
        foreground = spec.kind == BadgeKind::Neutral || spec.kind == BadgeKind::Keycap
                         ? theme_->text : theme_->accent_text;
        border = theme_->stroke_card;
    } else if (GlassMode()) {
        // On ultra-clear glass, pair each semantic tint with a subtle smoked-obsidian
        // (dark) or ice-crystal (light) backing so badges (桌面, Git branch pills)
        // never mix with bright gold/colored wallpapers into muddy low-contrast hues.
        const auto dark_glass_pill = [](const D2D1_COLOR_F& tint) {
            return BlendOver(tint, RgbaF(0xFFFFFF, 0.06f));  // 透亮的色片，不垫黑底
        };
        const auto light_glass_pill = [](const D2D1_COLOR_F& tint) {
            return BlendOver(tint, RgbaF(0xFFFFFF, 0.46f));
        };
        switch (spec.kind) {
        case BadgeKind::Accent: {
            const D2D1_COLOR_F accent = GlassAccentInk(theme_->accent, dark_);
            background = dark_ ? dark_glass_pill(WithAlpha(accent, 0.34f))
                               : light_glass_pill(WithAlpha(accent, 0.18f));
            border = WithAlpha(accent, dark_ ? 0.54f : 0.44f);
            foreground = dark_ ? MixColor(accent, HexColor(0xFFFFFF), 0.88f)
                               : MixColor(accent, HexColor(0x04070D), 0.52f);
            break;
        }
        case BadgeKind::Success:
            background = dark_ ? dark_glass_pill(RgbaF(0x34D399, 0.32f))
                               : light_glass_pill(RgbaF(0x0F9D6E, 0.20f));
            border = dark_ ? RgbaF(0x6EE7B7, 0.54f) : RgbaF(0x086B49, 0.46f);
            foreground = dark_ ? HexColor(0xECFFF6) : HexColor(0x032E1E);
            break;
        case BadgeKind::Warning:
            background = dark_ ? dark_glass_pill(RgbaF(0xFBBF24, 0.32f))
                               : light_glass_pill(RgbaF(0xD97706, 0.20f));
            border = dark_ ? RgbaF(0xFCD34D, 0.54f) : RgbaF(0x9A4504, 0.46f);
            foreground = dark_ ? HexColor(0xFFF9E0) : HexColor(0x4E2202);
            break;
        case BadgeKind::Danger:
            background = dark_ ? dark_glass_pill(RgbaF(0xF87171, 0.32f))
                               : light_glass_pill(RgbaF(0xDC2626, 0.18f));
            border = dark_ ? RgbaF(0xFCA5A5, 0.54f) : RgbaF(0x991616, 0.46f);
            foreground = dark_ ? HexColor(0xFFF0F0) : HexColor(0x660E0E);
            break;
        case BadgeKind::Keycap:
            background = dark_ ? RgbaF(0xFFFFFF, 0.10f) : RgbaF(0xFFFFFF, 0.55f);
            foreground = dark_ ? HexColor(0xFFFFFF, 0.94f) : theme_->text_secondary;
            border = theme_->stroke_card;
            break;
        case BadgeKind::Neutral:
        default:
            background = dark_ ? RgbaF(0xFFFFFF, 0.12f) : RgbaF(0xFFFFFF, 0.50f);
            border = dark_ ? RgbaF(0xFFFFFF, 0.24f) : RgbaF(0x060A12, 0.16f);
            foreground = theme_->text;
            break;
        }
    } else {
        switch (spec.kind) {
        case BadgeKind::Accent:
            background = MultiplyAlpha(theme_->accent, dark_ ? 0.24f : 0.16f);
            foreground = dark_ ? HexColor(0x69B7FF) : HexColor(0x005A9E);
            break;
        case BadgeKind::Success:
            background = MultiplyAlpha(theme_->success, dark_ ? 0.20f : 0.14f);
            foreground = theme_->success;
            break;
        case BadgeKind::Warning:
            background = MultiplyAlpha(theme_->warning, dark_ ? 0.20f : 0.14f);
            foreground = theme_->warning;
            break;
        case BadgeKind::Danger:
            // A theme pack's danger gets the wash Success / Warning use.
            foreground = DangerInk(dark_);
            background = ThemePackSets("danger", dark_)
                ? MultiplyAlpha(foreground, dark_ ? 0.20f : 0.14f)
                : (dark_ ? HexColor(0x4A1F24) : HexColor(0xFDE7E9));
            break;
        case BadgeKind::Keycap:
            background = dark_ ? Rgba(0x000000, 80) : Rgba(0xFFFFFF, 190);
            foreground = theme_->text_secondary;
            border = theme_->stroke_card;
            break;
        case BadgeKind::Neutral:
        default:
            background = dark_ ? Rgba(0xFFFFFF, 18) : Rgba(0x000000, 14);
            foreground = theme_->text_secondary;
            break;
        }
    }
    if (spec.dot) {
        const auto center = D2D1::Point2F((spec.bounds.left + spec.bounds.right) * 0.5f,
                                         (spec.bounds.top + spec.bounds.bottom) * 0.5f);
        const float radius = std::min(Width(spec.bounds), Height(spec.bounds)) * 0.5f;
        dc_->FillEllipse(D2D1::Ellipse(center, radius, radius), ScratchBrush(background));
        if (border.a > 0.0f) {
            dc_->DrawEllipse(D2D1::Ellipse(center, std::max(0.0f, radius - 0.5f),
                                           std::max(0.0f, radius - 0.5f)),
                             ScratchBrush(border), 1.0f, round_stroke_.get());
        }
        return;
    }
    const float radius = spec.corner >= 0.0f ? (std::min)(spec.corner, Height(spec.bounds) * 0.5f)
                                             : Height(spec.bounds) * 0.5f;
    // 玻璃模式：带字的徽标是库的 lg::Badge（一滴着色玻璃）；字由 Pulse 用界面字体清楚地写在玻璃上面，
    // 不放进玻璃底下被边缘折弯（库的叠层字体没有中文，会回退成宋体）。
    if (!high_contrast_ && !spec.text.empty() && Glass().Active() &&
        Glass().Widget(GlassWidget::Count, spec.bounds, {}, background, 0.0f, 0, {})) {
        DrawGlassBadgeText(spec.text, spec.bounds, background);
        return;
    }
    if (!Glass().Widget(GlassWidget::Badge, spec.bounds, {}, background)) {
        FillRoundedRect(spec.bounds, radius, background);
        if (border.a > 0.0f) {
            if (GlassMode()) StrokeGlassControlOutline(spec.bounds, radius, border);
            else StrokeRoundedRect(spec.bounds, radius, border);
        }
    }
    // Horizontal pad only. Vertical inset > ~1.5px clips CJK caption ink
    // (12px font, ~16–18px line box) because DrawText uses CLIP.
    const float pad_x = Px(7.0f);
    const float pad_y = Px(1.5f);
    DrawText(spec.text,
             D2D1::RectF(spec.bounds.left + pad_x, spec.bounds.top + pad_y,
                         spec.bounds.right - pad_x, spec.bounds.bottom - pad_y),
             CaptionFormat(), foreground, HorizontalAlignment::Center,
             BlendOver(background, theme_->bg));
}

// 玻璃徽标上的字：与 PulseGlassControls 的 PaintTagBadge 同一套取色——中性底用正文色，
// 着色底按亮度取近黑或白；字用界面的 Caption 字体，写在玻璃之上。
void Painter::DrawGlassBadgeText(std::wstring_view text, const D2D1_RECT_F& bounds, D2D1_COLOR_F color) {
    const float hi = (std::max)({color.r, color.g, color.b}), lo = (std::min)({color.r, color.g, color.b});
    const float lum = color.r * 0.299f + color.g * 0.587f + color.b * 0.114f;
    const bool neutral = hi - lo < 0.12f;
    const D2D1_COLOR_F ink = neutral ? theme_->text : (lum > 0.72f ? HexColor(0x0B0B0C) : HexColor(0xFFFFFF));
    const D2D1_COLOR_F matte = neutral ? theme_->bg : D2D1_COLOR_F{color.r, color.g, color.b, 1.0f};
    const float pad_x = Px(5.0f);
    DrawText(text, D2D1::RectF(bounds.left + pad_x, bounds.top, bounds.right - pad_x, bounds.bottom),
             CaptionFormat(), ink, HorizontalAlignment::Center, matte);
}

void Painter::InvalidateTypography() noexcept {
    ClearTextLayoutCache();
    body_format_.reset();
    nav_format_.reset();
    section_format_.reset();
    caption_format_.reset();
    small_icon_format_.reset();
    icon_format_.reset();
    menu_icon_format_.reset();
    micro_icon_format_.reset();
    ellipsis_sign_.reset();
    nav_ellipsis_sign_.reset();
    format_scale_ = 0.0f;
}

void Painter::DrawTag(const TagSpec& spec) {
    if (!theme_ || !compositor_ || spec.text.empty() ||
        Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const D2D1_COLOR_F color = spec.color.a > 0.0f ? spec.color : theme_->accent;
    const AccentShades shades = DeriveAccentShades(color);
    D2D1_COLOR_F background;
    D2D1_COLOR_F foreground;
    if (high_contrast_) {
        background = theme_->fill_input;
        foreground = theme_->text;
    } else if (GlassMode()) {
        if (dark_) {
            background = BlendOver(WithAlpha(color, 0.32f), RgbaF(0xFFFFFF, 0.06f));
            foreground = MixColor(color, HexColor(0xFFFFFF), 0.92f);
        } else {
            background = BlendOver(WithAlpha(color, 0.20f), RgbaF(0xFFFFFF, 0.46f));
            foreground = MixColor(color, HexColor(0x04070D), 0.68f);
        }
    } else if (dark_) {
        background = WithAlpha(color, 0.24f);
        foreground = shades.light2;
    } else {
        background = WithAlpha(color, 0.13f);
        foreground = shades.dark2;
    }
    const float radius = Height(spec.bounds) * 0.5f;  // LiquidGlassUI Chip：标签一律胶囊。
    // 玻璃模式：标签（分支、标记）就是库的 lg::Badge——标签色的一滴玻璃，字在玻璃下面被边缘
    // 折弯，由它来画；不再是手画的色片 + 描边。
    if (!high_contrast_ && Glass().Active() &&
        Glass().Widget(GlassWidget::Count, spec.bounds, {}, color, 0.0f, 0, {})) {
        DrawGlassBadgeText(spec.text, spec.bounds, color);
        return;
    }
    if (GlassMode() && Glass().Active()) {
        // Liquid glass: a frosted capsule tinted by the tag colour with a
        // bright rim, flat enough to read as a label rather than a grey button.
        const float cap = Height(spec.bounds) * 0.5f;
        const D2D1_COLOR_F frost = dark_
            ? BlendOver(WithAlpha(color, 0.30f), RgbaF(0xFFFFFF, 0.07f))  // 深色：透亮的色片，不是黑胶囊
            : BlendOver(WithAlpha(color, 0.13f), RgbaF(0xFFFFFF, 0.72f));
        if (!dark_) {
            FillRoundedRect(D2D1::RectF(spec.bounds.left, spec.bounds.top + Px(1.0f),
                                        spec.bounds.right, spec.bounds.bottom + Px(1.0f)),
                            cap, RgbaF(0x1D3C6E, 0.08f));
        }
        FillRoundedRect(spec.bounds, cap, frost);
        const float line = Px(1.0f);
        StrokeRoundedRect(D2D1::RectF(spec.bounds.left + line * 0.5f, spec.bounds.top + line * 0.5f,
                                      spec.bounds.right - line * 0.5f, spec.bounds.bottom - line * 0.5f),
                          std::max(0.0f, cap - line * 0.5f),
                          dark_ ? RgbaF(0xFFFFFF, 0.16f) : RgbaF(0xFFFFFF, 0.92f), line);
        background = frost;
    } else if (!Glass().Widget(GlassWidget::Badge, spec.bounds, {}, background)) {
        FillRoundedRect(spec.bounds, radius, background);
        if (spec.bordered && !high_contrast_) {
            const D2D1_COLOR_F rim = GlassMode()
                ? WithAlpha(dark_ ? MixColor(color, HexColor(0xFFFFFF), 0.32f) : color, 0.44f)
                : WithAlpha(color, dark_ ? 0.38f : 0.30f);
            StrokeRoundedRect(spec.bounds, radius, rim);
        }
    }
    const float pad_x = Px(7.0f);
    const float pad_y = Px(1.5f);
    DrawText(spec.text,
             D2D1::RectF(spec.bounds.left + pad_x, spec.bounds.top + pad_y,
                         spec.bounds.right - pad_x, spec.bounds.bottom - pad_y),
             CaptionFormat(), foreground, HorizontalAlignment::Center,
             BlendOver(background, theme_->bg));
}

float Painter::MeasureButtonWidth(std::wstring_view text, std::wstring_view glyph,
                                  bool drop_down, std::wstring_view keycap) const {
    float width = Px(8.0f) * 2.0f;
    if (!glyph.empty()) width += Px(20.0f) + Px(4.0f);
    if (drop_down) width += Px(16.0f) + Px(4.0f);
    if (!keycap.empty())
        width += typography::MeasureLine(compositor_, CaptionFormat(), keycap) + Px(10.0f) + Px(8.0f);
    width += typography::MeasureLine(compositor_, BodyFormat(), text);
    return std::max(Px(32.0f), std::ceil(width));
}

float Painter::MeasureButtonHeight() const {
    float text_h = BodyFormat() ? BodyFormat()->GetFontSize() * 1.5f : Px(21.0f);
    float luma_w = 0.0f;
    float luma_h = 0.0f;
    if (compositor_ && BodyFormat() &&
        compositor_->MeasureLumaText(L"Ag\x6d4b", BodyFormat(), luma_w, &luma_h) &&
        luma_h > 0.0f) {
        text_h = std::max(text_h, luma_h);
    }
    return std::max(Px(32.0f), std::ceil(text_h + Px(8.0f)));
}

D2D1_RECT_F Painter::FitButtonBounds(D2D1_RECT_F bounds, std::wstring_view text,
                                     std::wstring_view glyph, bool drop_down) const {
    const float width = MeasureButtonWidth(text, glyph, drop_down);
    const float height = MeasureButtonHeight();
    if (Width(bounds) < width) bounds.right = bounds.left + width;
    if (Height(bounds) < height) {
        const float cy = (bounds.top + bounds.bottom) * 0.5f;
        bounds.top = cy - height * 0.5f;
        bounds.bottom = cy + height * 0.5f;
    }
    return bounds;
}

float Painter::MeasureTagWidth(std::wstring_view text) const {
    if (text.empty()) return 0.0f;
    const float text_w = MeasureTextWidth(compositor_, CaptionFormat(), text);
    const float fallback = Px(12.0f) * static_cast<float>(text.size());
    return std::max(Px(28.0f), std::ceil((text_w > 0.0f ? text_w : fallback) + Px(14.0f)));
}

float Painter::MeasureBadgeWidth(std::wstring_view text) const {
    if (text.empty()) return 0.0f;
    const float text_w = MeasureTextWidth(compositor_, CaptionFormat(), text);
    const float fallback = Px(12.0f) * static_cast<float>(text.size());
    return std::max(Px(28.0f), std::ceil((text_w > 0.0f ? text_w : fallback) + Px(14.0f)));
}

float Painter::MeasureMonospaceBadgeWidth(std::wstring_view text) const {
    if (text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (compositor_ && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
        text.data(), static_cast<UINT32>(text.size()), compositor_->SmallFormat(), 100000.0f, 1000.0f, &layout))) {
        layout->SetFontFamilyName(L"Consolas", {0, static_cast<UINT32>(text.size())});
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)))
            return std::max(Px(28.0f), std::ceil(metrics.widthIncludingTrailingWhitespace + Px(14.0f) + 1.0f));
    }
    return std::max(Px(28.0f), Px(14.0f + 12.0f * static_cast<float>(text.size())));
}

float Painter::OmnibarHintReservePx() const {
    const float label = MeasureTextWidth(compositor_, CaptionFormat(), OmnibarHintBadge());
    const float label_w = label > 0.0f ? label : Px(24.0f);
    return Px(8.0f) + Px(8.0f) + Px(16.0f) + Px(6.0f) + label_w + Px(6.0f)
         + MeasureBadgeWidth(kOmnibarHintKey) + Px(6.0f);
}

D2D1_RECT_F Painter::DrawOmnibarHints(const D2D1_RECT_F& field, bool skip_search_glyph) {
    if (!theme_ || Width(field) <= 0.0f || Height(field) <= 0.0f) return {};
    const float reserve = OmnibarHintReservePx();
    if (Width(field) < reserve + Px(48.0f)) return {};

    const float chip_left = field.right - reserve;
    const float chip_right = field.right - Px(8.0f);
    const float chip_top = field.top + Px(3.0f);
    const float chip_bottom = field.bottom - Px(3.0f);
    const D2D1_RECT_F chip = D2D1::RectF(chip_left, chip_top, chip_right, chip_bottom);
    const D2D1_COLOR_F chip_fill = high_contrast_ ? theme_->fill_input
        : dark_ ? Rgba(0xFFFFFF, 18) : Rgba(0x000000, 14);
    FillRoundedRect(chip, Height(chip) * 0.5f, chip_fill);

    float x = chip_left + Px(8.0f);
    const float icon = Px(16.0f);
    const float icon_y = chip_top + (Height(chip) - icon) * 0.5f;
    const D2D1_RECT_F icon_rc = D2D1::RectF(x, icon_y, x + icon, icon_y + icon);
    if (!skip_search_glyph) {
        DrawGlyph(kSearch, icon_rc, theme_->text_secondary);
    }
    x += icon + Px(6.0f);

    const float label = MeasureTextWidth(compositor_, CaptionFormat(), OmnibarHintBadge());
    const float label_w = label > 0.0f ? label : Px(24.0f);
    DrawText(OmnibarHintBadge(),
             D2D1::RectF(x, chip_top, x + label_w, chip_bottom),
             CaptionFormat(), theme_->text_secondary, HorizontalAlignment::Left,
             BlendOver(chip_fill, theme_->bg));
    x += label_w + Px(6.0f);

    const float key_w = MeasureBadgeWidth(kOmnibarHintKey);
    DrawBadge({D2D1::RectF(x, chip_top + Px(1.0f), x + key_w, chip_bottom - Px(1.0f)),
               kOmnibarHintKey, BadgeKind::Keycap});
    return icon_rc;
}

D2D1_RECT_F Painter::ButtonGlyphRect(const D2D1_RECT_F& bounds, bool icon_only) const {
    const float icon = Px(20.0f);
    if (icon_only) {
        const float cx = (bounds.left + bounds.right) * 0.5f;
        const float cy = (bounds.top + bounds.bottom) * 0.5f;
        return D2D1::RectF(cx - icon * 0.5f, cy - icon * 0.5f,
                           cx + icon * 0.5f, cy + icon * 0.5f);
    }
    const float pad_x = Px(8.0f);
    const float pad_y = Px(4.0f);
    return D2D1::RectF(bounds.left + pad_x, bounds.top + pad_y,
                       bounds.left + pad_x + icon, bounds.bottom - pad_y);
}

D2D1_RECT_F Painter::SidebarItemIconRect(const D2D1_RECT_F& bounds, bool status_dot) const {
    float left = bounds.left + Px(10.0f);
    if (status_dot) left += Px(10.0f);
    const float slot = Px(16.0f * typography::UiChromeScale());
    return D2D1::RectF(left, bounds.top + Px(4.0f), left + slot, bounds.bottom - Px(4.0f));
}

D2D1_RECT_F Painter::DriveSidebarItemIconRect(const D2D1_RECT_F& bounds) const {
    const float left = bounds.left + Px(10.0f);
    const float top = bounds.top + Px(6.0f);
    return D2D1::RectF(left, top, left + Px(16.0f), top + Px(18.0f));
}

D2D1_RECT_F Painter::SidebarSectionHeaderIconRect(const D2D1_RECT_F& bounds) const {
    const float left = bounds.left + Px(10.0f);
    const float inset = Px(4.0f);
    return D2D1::RectF(left, bounds.top + inset, left + Px(16.0f), bounds.bottom - inset);
}

D2D1_RECT_F Painter::SidebarSectionHeaderTitleRect(const D2D1_RECT_F& bounds,
                                                   std::wstring_view text, bool has_icon) const {
    // Same layout as DrawSidebarSectionHeader: icon, 6 px gap, then the text.
    const float text_left = has_icon ? SidebarSectionHeaderIconRect(bounds).right + Px(6.0f)
                                     : bounds.left + Px(10.0f);
    const float max_right = bounds.right - Px(60.0f);
    float width = 0.0f;
    if (IDWriteTextLayout* layout = GetTextLayout(compositor_, SectionFormat(), text,
            std::max(1.0f, max_right - text_left), std::max(1.0f, Height(bounds)),
            DWRITE_TEXT_ALIGNMENT_LEADING)) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) width = metrics.width;
    }
    const float right = std::max(text_left, std::min(max_right, text_left + width + Px(8.0f)));
    return D2D1::RectF(bounds.left + Px(2.0f), bounds.top + Px(3.0f), right,
                       bounds.bottom - Px(3.0f));
}

void Painter::DrawSidebarSectionHeader(const SidebarSectionHeaderSpec& spec) {
    if (!theme_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    if (spec.state.enabled && (spec.state.hovered || spec.state.pressed) &&
        !Glass().Widget(GlassWidget::MenuItem, spec.bounds, spec.state)) {
        FillRounded(spec.bounds, Px(theme_->radius_control),
                    spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
    }
    const D2D1_COLOR_F foreground = !spec.state.enabled ? theme_->text_disabled
        : (GlassMode() && !high_contrast_ && glass_veil_alpha_ < 0.36f)
            ? (dark_ ? HexColor(0xFFFFFF, 0.60f) : HexColor(0x1B2638, 0.56f))
            : theme_->text_secondary;
    // Optional leading icon; the embedded vector variant is painted by the
    // caller (skip_glyph), but the text leaves room for it either way.
    const bool has_icon = !spec.glyph.empty();
    const D2D1_RECT_F icon_rc = SidebarSectionHeaderIconRect(spec.bounds);
    if (has_icon && !spec.skip_glyph) {
        DrawGlyphWithFormat(spec.glyph, icon_rc, spec.icon_color.a > 0.0f ? spec.icon_color : foreground,
                            SmallIconFormat());
    }
    const float text_left = has_icon ? icon_rc.right + Px(6.0f)
                                     : spec.bounds.left + Px(10.0f);
    // Disclosure chevron sits at the trailing edge and mirrors collapsed state.
    const float chevron_slot = Px(14.0f);
    const float text_right = spec.bounds.right - (spec.has_trailing_action ? Px(54.0f) : chevron_slot + Px(8.0f));
    const float max_w = std::max(0.0f, text_right - text_left);
    std::wstring fitted;
    std::wstring_view draw_label = spec.text;
    if (max_w > 0.0f && compositor_ && SectionFormat() &&
        typography::MeasureLine(compositor_, SectionFormat(), spec.text) > max_w) {
        size_t lo = 0, hi = spec.text.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            std::wstring cand(spec.text.substr(0, mid));
            cand.push_back(L'\x2026');
            if (typography::MeasureLine(compositor_, SectionFormat(), cand) <= max_w) lo = mid;
            else hi = mid - 1;
        }
        fitted.assign(spec.text.substr(0, lo));
        fitted.push_back(L'\x2026');
        draw_label = fitted;
    }
    DrawText(draw_label,
             D2D1::RectF(text_left, spec.bounds.top, text_right, spec.bounds.bottom),
             SectionFormat(), foreground);
    DrawGlyphWithFormat(spec.expanded ? kChevronDown : kChevronRight,
                        D2D1::RectF(spec.bounds.right - chevron_slot - Px(8.0f), spec.bounds.top,
                                    spec.bounds.right - Px(8.0f), spec.bounds.bottom),
                        foreground, SmallIconFormat());
}

void Painter::DrawDriveSidebarItem(const DriveSidebarItemSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const float radius = Px(theme_->radius_flyout);
    if (!Glass().Widget(GlassWidget::MenuItem, spec.bounds, spec.state,
                        spec.state.selected ? theme_->accent : D2D1_COLOR_F{})) {
        if (spec.state.selected) {
            if (GlassMode()) {
                FillRoundedRect(spec.bounds, radius, theme_->fill_selected);
                StrokeGlassControlOutline(spec.bounds, radius, WithAlpha(theme_->accent, dark_ ? 0.30f : 0.24f));
            } else {
                FillRoundedRect(spec.bounds, radius,
                                dark_ ? Rgba(0xFFFFFF, 18) : Rgba(0x000000, 14));
            }
        } else if (spec.state.enabled && (spec.state.hovered || spec.state.pressed)) {
            FillRounded(spec.bounds, radius,
                        spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
        }
    }
    if (spec.drop_target) {
        StrokeRounded(spec.bounds, radius, BrushId::Accent, std::max(2.0f, Px(2.0f)));
    }
    const D2D1_COLOR_F foreground = spec.state.enabled ? theme_->text
                                                        : theme_->text_disabled;
    auto content = spec.bounds;
    content.left += Px(10.0f);
    content.right -= Px(10.0f);
    content.top += Px(6.0f);
    content.bottom -= Px(8.0f);
    const float icon_slot = Px(16.0f);
    const float text_row = Px(18.0f);
    const D2D1_COLOR_F icon_color = spec.icon_color.a > 0.0f ? spec.icon_color : foreground;
    if (!spec.skip_glyph) {
        DrawGlyph(spec.glyph,
                  D2D1::RectF(content.left, content.top,
                             content.left + icon_slot, content.top + text_row),
                  icon_color);
    }
    const float text_left = content.left + icon_slot + Px(8.0f);
    const CapacityLevel level = CapacityLevelFor(spec.capacity, spec.free_bytes);
    const D2D1_COLOR_F bar_color = spec.bar_color.a > 0.0f ? spec.bar_color : theme_->accent;
    if (spec.total_bytes > 0) {
        // Name and percent, a 6 px bar, then the free and total sizes.
        const std::wstring percent = CapacityPercentText(spec.capacity);
        const float percent_width = MeasureTextWidth(compositor_->DwriteFactory(),
                                                     CaptionFormat(), percent) + Px(6.0f);
        DrawText(spec.name,
                 D2D1::RectF(text_left, content.top, content.right - percent_width,
                            content.top + text_row),
                 NavFormat(), foreground);
        DrawText(percent,
                 D2D1::RectF(content.right - percent_width, content.top, content.right,
                            content.top + text_row),
                 CaptionFormat(), spec.state.enabled ? CapacityInk(level) : theme_->text_disabled,
                 HorizontalAlignment::Right);
        const float bar_top = content.top + text_row + Px(4.0f);
        DrawCapacityBar(D2D1::RectF(text_left, bar_top, content.right, bar_top + Px(6.0f)),
                        spec.capacity, bar_color, 1.0f, spec.free_bytes);
        const float line_top = bar_top + Px(6.0f) + Px(3.0f);
        auto space = DriveTileSpaceText(spec.free_bytes, spec.total_bytes);
        if (MeasureTextWidth(compositor_->DwriteFactory(), CaptionFormat(), space.text) + Px(4.0f) >
            content.right - text_left) {
            const auto free = space.text.substr(space.bold_start, space.bold_length);
            space.text = DriveSidebarDetail(spec.free_bytes, spec.total_bytes);
            const auto start = space.text.find(free);
            space.bold_start = start == std::wstring::npos ? 0 : start;
            if (start == std::wstring::npos) space.bold_length = 0;
        }
        DrawCapacitySpaceLine(space, level,
                              D2D1::RectF(text_left, line_top, content.right, line_top + Px(16.0f)),
                              spec.state.enabled);
        if (spec.state.keyboard_focus) {
            DrawFocusRing(spec.bounds, radius);
        }
        return;
    }
    const float detail_width = MeasureTextWidth(compositor_->DwriteFactory(),
                                                CaptionFormat(), spec.detail) + Px(6.0f);
    DrawText(spec.name,
             D2D1::RectF(text_left, content.top, content.right - detail_width,
                        content.top + text_row),
             NavFormat(), foreground);
    // "76.3G 可用" in the level's colour once the drive is filling up.
    DrawText(spec.detail,
             D2D1::RectF(content.right - detail_width, content.top, content.right,
                        content.top + text_row),
             CaptionFormat(), spec.state.enabled ? CapacityInk(level) : theme_->text_disabled,
             HorizontalAlignment::Right);

    const auto track = D2D1::RectF(text_left, content.bottom - Px(5.0f), content.right,
                                   content.bottom);
    DrawCapacityBar(track, spec.capacity, bar_color, 1.0f, spec.free_bytes);
    if (spec.state.keyboard_focus) {
        DrawFocusRing(spec.bounds, radius);
    }
}

void Painter::DrawCapacitySpaceLine(const DriveSpaceText& space, CapacityLevel level,
                                    const D2D1_RECT_F& bounds, bool enabled) {
    if (!theme_ || !dc_ || !compositor_ || space.text.empty() || Width(bounds) <= 1.0f ||
        Height(bounds) <= 0.0f) {
        return;
    }
    IDWriteTextFormat* format = CaptionFormat();
    IDWriteFactory2* factory = compositor_->DwriteFactory();
    const D2D1_COLOR_F muted = enabled ? theme_->text_secondary : theme_->text_disabled;
    const auto size = static_cast<UINT32>(space.text.size());
    const UINT32 bold_start = (std::min)(static_cast<UINT32>(space.bold_start), size);
    const UINT32 bold_length = (std::min)(static_cast<UINT32>(space.bold_length), size - bold_start);
    ComPtr<IDWriteTextLayout> layout;
    ComPtr<ID2D1SolidColorBrush> strong;
    if (high_contrast_ || !format || !factory || bold_length == 0 ||
        FAILED(factory->CreateTextLayout(space.text.c_str(), size, format, Width(bounds),
                                         Height(bounds), &layout)) || !layout.get() ||
        FAILED(dc_->CreateSolidColorBrush(
            enabled ? (level == CapacityLevel::Critical ? CapacityInk(level) : theme_->text) : muted,
            &strong)) || !strong.get()) {
        DrawText(space.text, bounds, format, muted);
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.widthIncludingTrailingWhitespace > Width(bounds)) {
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        factory->CreateEllipsisTrimmingSign(layout.get(), &ellipsis);
        layout->SetTrimming(&trimming, ellipsis.get());
    }
    const DWRITE_TEXT_RANGE bold{bold_start, bold_length};
    layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, bold);
    // "仅剩 14.7 GB" in red, the words before the size included.
    layout->SetDrawingEffect(strong.get(), level == CapacityLevel::Critical
                                               ? DWRITE_TEXT_RANGE{0, bold_start + bold_length}
                                               : bold);
    const D2D1_RECT_F snapped = typography::SnapVerticalBounds(bounds);
    DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top), layout.get(),
                   ScratchBrush(muted), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Painter::DrawCapacityBar(const D2D1_RECT_F& track, float capacity, D2D1_COLOR_F value_color,
                              float reveal, std::uint64_t free_bytes) {
    if (!theme_ || !dc_ || Width(track) <= 0.0f || Height(track) <= 0.0f) {
        return;
    }
    const float radius = Height(track) * 0.5f;
    const auto groove = [&] {
        // A quiet groove: a faint fill and a hairline, so an empty drive still
        // reads as a track on Mica and on the solid pane alike.
        FillRoundedRect(track, radius, dark_ ? Rgba(0xFFFFFF, 26) : Rgba(0x000000, 19));
        if (!high_contrast_ && Height(track) >= Px(4.0f)) {
            StrokeRoundedRect(track, (std::max)(0.0f, radius - 0.5f),
                              dark_ ? Rgba(0xFFFFFF, 10) : Rgba(0x000000, 9));
        }
    };
    const float value = Clamp01(capacity);
    const float grow = Clamp01(reveal);
    if (value <= 0.0f || grow <= 0.0f) {
        if (!Glass().Widget(GlassWidget::Progress, track, {}, value_color, 0.0f)) groove();
        return;
    }
    // A sliver of use still shows as a round dot rather than vanishing.
    const float full = (std::min)(Width(track), (std::max)(Width(track) * value, Height(track)));
    auto value_rect = track;
    value_rect.right = track.left + full * grow;
    const CapacityLevel level = CapacityLevelFor(value, free_bytes);
    if (high_contrast_) {
        groove();
        FillRoundedRect(value_rect, radius, level == CapacityLevel::Normal ? value_color : theme_->danger);
        return;
    }
    // Lighter at the start, the full tone at the end.
    const auto mix = [](D2D1_COLOR_F a, const D2D1_COLOR_F& b, float t) {
        a.r += (b.r - a.r) * t;
        a.g += (b.g - a.g) * t;
        a.b += (b.b - a.b) * t;
        a.a = 1.0f;
        return a;
    };
    const D2D1_COLOR_F white = HexColor(0xFFFFFF);
    D2D1_COLOR_F from{}, to{};
    switch (level) {
    case CapacityLevel::Warning:
        from = dark_ ? HexColor(0xF2C068) : HexColor(0xE2A04A);
        to = dark_ ? HexColor(0xE0A03A) : HexColor(0xC8811A);
        if (ThemePackSets("warning", dark_)) {  // the pack's warning, lit as Pulse's
            to = WarningInk(dark_);
            from = mix(to, white, dark_ ? 0.22f : 0.26f);
        }
        break;
    case CapacityLevel::Critical:
        from = dark_ ? HexColor(0xFF8A73) : HexColor(0xE5604C);
        to = dark_ ? HexColor(0xE5533F) : HexColor(0xC42B1C);
        if (ThemePackSets("danger", dark_)) {
            to = DangerInk(dark_);
            from = mix(to, white, dark_ ? 0.22f : 0.26f);
        }
        break;
    case CapacityLevel::Normal:
    default:
        // Dark panes lift the accent a step so the bar keeps its contrast.
        to = mix(value_color, white, dark_ ? 0.10f : 0.0f);
        from = mix(value_color, white, dark_ ? 0.32f : 0.24f);
        break;
    }
    if (Glass().Widget(GlassWidget::Progress, track, {}, to, Width(value_rect) / Width(track))) return;
    groove();
    if (ID2D1LinearGradientBrush* brush = CachedGradient(from, to)) {
        // The gradient spans the drive's full fill, so it does not slide while growing.
        brush->SetStartPoint(D2D1::Point2F(track.left, track.top));
        brush->SetEndPoint(D2D1::Point2F(track.left + full, track.top));
        dc_->FillRoundedRectangle(D2D1::RoundedRect(value_rect, radius, radius), brush);
    } else {
        FillRoundedRect(value_rect, radius, to);
    }
    // A faint top highlight between the round ends gives the fill some body.
    if (Height(track) >= Px(6.0f) && Width(value_rect) > 2.0f * radius + 2.0f) {
        const float y = value_rect.top + 0.5f;
        dc_->DrawLine(D2D1::Point2F(value_rect.left + radius, y), D2D1::Point2F(value_rect.right - radius, y),
                      ScratchBrush(dark_ ? Rgba(0xFFFFFF, 40) : Rgba(0xFFFFFF, 72)), 1.0f);
    }
}

void Painter::DrawPaneHeader(const PaneHeaderSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const float sort_width = Px(34.0f);
    const float filter_width = std::min(Px(260.0f), Width(spec.bounds) * 0.38f);
    const auto sort_bounds = D2D1::RectF(spec.bounds.right - sort_width, spec.bounds.top,
                                         spec.bounds.right, spec.bounds.bottom);
    const auto filter_bounds = D2D1::RectF(sort_bounds.left - filter_width - Px(8.0f),
                                           spec.bounds.top + Px(5.0f),
                                           sort_bounds.left - Px(8.0f),
                                           spec.bounds.bottom - Px(5.0f));
    const auto title_bounds = D2D1::RectF(spec.bounds.left + Px(12.0f), spec.bounds.top,
                                          filter_bounds.left - Px(12.0f),
                                          spec.bounds.bottom);
    const float title_width = std::min(Px(150.0f), Width(title_bounds) * 0.45f);
    DrawText(spec.title,
             D2D1::RectF(title_bounds.left, title_bounds.top,
                        title_bounds.left + title_width, title_bounds.bottom),
             BodyFormat(), theme_->text);
    DrawText(spec.summary,
             D2D1::RectF(title_bounds.left + title_width, title_bounds.top,
                        title_bounds.right, title_bounds.bottom),
             CaptionFormat(), theme_->text_secondary);

    TextFieldSpec filter{};
    filter.bounds = filter_bounds;
    filter.text = spec.filter_text;
    filter.placeholder = l10n::Get(l10n::StringId::FilterPlaceholder);
    filter.leading_glyph = kSearch;
    filter.state = spec.filter_state;
    DrawTextField(filter);

    ButtonSpec sort{};
    sort.bounds = Inset(sort_bounds, Px(3.0f));
    sort.glyph = kSort;
    sort.kind = ButtonKind::Transparent;
    sort.state = spec.sort_state;
    sort.icon_only = true;
    DrawButton(sort);
}

void Painter::DrawColumnHeader(const ColumnHeaderSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    if (spec.state.enabled && (spec.state.hovered || spec.state.pressed)) {
        const auto face = Inset(spec.bounds, Px(2.0f));
        if (!Glass().Widget(GlassWidget::MenuItem, face, spec.state))
            FillRounded(face, Px(theme_->radius_control), spec.state.pressed ? BrushId::Pressed : BrushId::Hover);
    }
    auto content = Inset(spec.bounds, Px(10.0f));
    const D2D1_COLOR_F foreground = !spec.state.enabled ? theme_->text_disabled
        : (GlassMode() && !high_contrast_ && glass_veil_alpha_ < 0.36f)
            ? (dark_ ? HexColor(0xFFFFFF, 0.98f) : HexColor(0x06090F, 0.96f))
            : theme_->text_secondary;
    if (spec.sort != SortDirection::None) {
        const float icon_width = Px(16.0f);
        DrawGlyphWithFormat(spec.sort == SortDirection::Ascending ? kChevronUp : kChevronDown,
                            D2D1::RectF(content.right - icon_width, content.top,
                                       content.right, content.bottom),
                            theme_->accent, SmallIconFormat());
        content.right -= icon_width + Px(2.0f);
    }
    DrawText(spec.text, content, CaptionFormat(), foreground, spec.alignment);
    dc_->DrawLine(D2D1::Point2F(spec.bounds.right - 0.5f, spec.bounds.top + Px(7.0f)),
                  D2D1::Point2F(spec.bounds.right - 0.5f, spec.bounds.bottom - Px(7.0f)),
                  Brush(BrushId::Divider), 1.0f);
}

void Painter::DrawFileRowContent(const FileRowContentSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    ListRowSpec row{};
    row.bounds = spec.bounds;
    row.state = spec.state;
    row.cut = spec.cut;
    row.drop_target = spec.drop_target;
    DrawListRowBackground(row);

    const float opacity = ListRowContentOpacity(row);
    const D2D1_COLOR_F foreground = MultiplyAlpha(
        spec.state.enabled ? theme_->text : theme_->text_disabled, opacity);
    const D2D1_COLOR_F secondary = MultiplyAlpha(theme_->text_secondary, opacity);
    auto content = spec.bounds;
    content.left += Px(12.0f);
    content.right -= Px(12.0f);
    const float total = Width(content);
    const float icon_width = Px(20.0f);
    if (spec.adaptive && compositor_ && compositor_->DwriteFactory()) {
        const auto measure = [&](std::wstring_view text) {
            return text.empty() ? 0.0f
                                : typography::MeasureAdvance(compositor_->DwriteFactory(), CaptionFormat(), text) +
                                      Px(2.0f);
        };
        const float gap = Px(16.0f);
        const float size_w = measure(spec.size);
        const float mod_w = measure(spec.modified);
        const float type_w = spec.status.empty() ? measure(spec.type) : measure(spec.status) + Px(20.0f);
        const float name_min = (spec.glyph.empty() ? 0.0f : icon_width + Px(8.0f)) + Px(120.0f);
        bool show_type = type_w > 0.0f, show_mod = mod_w > 0.0f;
        const auto needed = [&] {
            return name_min + (size_w > 0.0f ? size_w + gap : 0.0f) + (show_mod ? mod_w + gap : 0.0f) +
                   (show_type ? type_w + gap : 0.0f);
        };
        if (needed() > total) show_type = false;
        if (needed() > total) show_mod = false;
        float right = content.right;
        if (size_w > 0.0f) {
            DrawText(spec.size, D2D1::RectF(right - size_w, content.top, right, content.bottom), CaptionFormat(),
                     secondary, HorizontalAlignment::Right);
            right -= size_w + gap;
        }
        if (show_type) {
            const auto column = D2D1::RectF(right - type_w, content.top, right, content.bottom);
            if (!spec.status.empty())
                DrawBadge({D2D1::RectF(column.left, content.top + Px(5.0f), column.right, content.bottom - Px(5.0f)),
                           spec.status, spec.status_kind});
            else
                DrawText(spec.type, column, CaptionFormat(), secondary);
            right -= type_w + gap;
        }
        if (show_mod) {
            DrawText(spec.modified, D2D1::RectF(right - mod_w, content.top, right, content.bottom), CaptionFormat(),
                     secondary);
            right -= mod_w + gap;
        }
        float name_left = content.left;
        if (!spec.glyph.empty()) {
            DrawGlyph(spec.glyph, D2D1::RectF(content.left, content.top, content.left + icon_width, content.bottom),
                      foreground);
            name_left += icon_width + Px(8.0f);
        }
        const size_t tags = std::min<size_t>(spec.tag_count, spec.tag_colors.size());
        const float tag_space = tags ? Px(10.0f + static_cast<float>(tags) * 14.0f) : 0.0f;
        for (size_t i = 0; i < tags; ++i) {
            const float x = right + gap - Px(10.0f + static_cast<float>(tags - 1 - i) * 14.0f) - Px(8.0f);
            DrawTagDot(D2D1::Point2F(x, (content.top + content.bottom) * 0.5f), 4.0f, spec.tag_colors[i]);
        }
        // One line with an ellipsis, as in the file list; never wrap into the row below.
        IDWriteTextFormat* body = BodyFormat();
        DWRITE_WORD_WRAPPING old_wrap = DWRITE_WORD_WRAPPING_WRAP;
        DWRITE_TRIMMING old_trim{};
        ComPtr<IDWriteInlineObject> old_sign;
        if (body) {
            old_wrap = body->GetWordWrapping();
            body->GetTrimming(&old_trim, &old_sign);
            body->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            body->SetTrimming(&trim, ellipsis_sign_.get());
        }
        DrawText(spec.name, D2D1::RectF(name_left, content.top, std::max(name_left, right + gap - tag_space - Px(8.0f)),
                                        content.bottom),
                 body, foreground);
        if (body) {
            body->SetTrimming(&old_trim, old_sign.get());
            body->SetWordWrapping(old_wrap);
        }
        return;
    }
    const float name_right = content.left + total * 0.48f;
    const float modified_right = content.left + total * 0.69f;
    const float detail_right = content.left + total * 0.87f;
    DrawGlyph(spec.glyph,
              D2D1::RectF(content.left, content.top,
                         content.left + icon_width, content.bottom),
              foreground);
    DrawText(spec.name,
             D2D1::RectF(content.left + icon_width + Px(8.0f), content.top,
                        name_right - Px(42.0f), content.bottom),
             BodyFormat(), foreground);
    const size_t tag_count = std::min<size_t>(spec.tag_count, spec.tag_colors.size());
    for (size_t i = 0; i < tag_count; ++i) {
        const float x = name_right - Px(10.0f + static_cast<float>(tag_count - 1 - i) * 14.0f);
        DrawTagDot(D2D1::Point2F(x, (content.top + content.bottom) * 0.5f),
                   4.0f, spec.tag_colors[i]);
    }
    DrawText(spec.modified,
             D2D1::RectF(name_right + Px(8.0f), content.top,
                        modified_right - Px(8.0f), content.bottom),
             CaptionFormat(), secondary);
    if (!spec.status.empty()) {
        const auto badge_bounds = D2D1::RectF(modified_right + Px(8.0f),
                                              content.top + Px(5.0f),
                                              detail_right - Px(8.0f),
                                              content.bottom - Px(5.0f));
        DrawBadge({badge_bounds, spec.status, spec.status_kind});
    } else {
        DrawText(spec.type,
                 D2D1::RectF(modified_right + Px(8.0f), content.top,
                            detail_right - Px(8.0f), content.bottom),
                 CaptionFormat(), secondary);
    }
    DrawText(spec.size,
             D2D1::RectF(detail_right + Px(8.0f), content.top,
                        content.right, content.bottom),
             CaptionFormat(), secondary, HorizontalAlignment::Right);
}

void Painter::DrawStagingTrayPanel(const StagingTrayPanelSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    const float radius = Px(theme_->radius_flyout);
    const D2D1_COLOR_F fill = high_contrast_ ? theme_->surface_flyout
                              : GlassMode() ? theme_->fill_input
                              : dark_ ? Rgba(0x0D1422, 220) : Rgba(0xF3F7FD, 245);
    const D2D1_COLOR_F border = spec.state.hovered
                                    ? theme_->accent
                                    : GlassMode() ? theme_->stroke_card
                                    : (dark_ ? RgbaF(0x3B82F6, 0.30f) : RgbaF(0x3B82F6, 0.35f));
    if (!Glass().Widget(GlassWidget::Card, spec.bounds, spec.state)) {
        FillRoundedRect(spec.bounds, radius, fill);
        if (GlassMode() && !spec.state.hovered) StrokeGlassControlOutline(spec.bounds, radius, border);
        else StrokeRoundedRect(spec.bounds, radius, border);
    }
    const auto header = D2D1::RectF(spec.bounds.left + Px(10.0f), spec.bounds.top + Px(6.0f),
                                    spec.bounds.right - Px(10.0f),
                                    spec.bounds.top + Px(28.0f));
    std::wstring count_text;
    if (!spec.count_label.empty()) {
        count_text.assign(spec.count_label.begin(), spec.count_label.end());
    } else if (spec.item_count > 0) {
        count_text = std::to_wstring(std::min(spec.item_count, 99));
    }
    float right = header.right;
    if (!spec.action_text.empty()) {
        // Fill-only pill, same language as toolbar 新建 — no stroke.
        const float action_width = Px(72.0f);
        const D2D1_RECT_F action_rc =
            D2D1::RectF(right - action_width, header.top + Px(1.5f), right,
                        header.bottom - Px(1.5f));
        const auto action_color = spec.action_hovered ? theme_->accent_hover : theme_->accent;
        if (!Glass().Widget(GlassWidget::Accent, action_rc, {true, spec.action_hovered}, action_color))
            FillRoundedRect(action_rc, Height(action_rc) * 0.5f, action_color);
        DrawText(spec.action_text, action_rc, CaptionFormat(), theme_->accent_text,
                 HorizontalAlignment::Center);
        right -= action_width + Px(6.0f);
    }
    if (!count_text.empty()) {
        // Size the badge to the text instead of fixed widths (CJK labels
        // like "4 项" used to clip). Sits left of the action button.
        const float text_w = MeasureTextWidth(
            compositor_ ? compositor_->DwriteFactory() : nullptr, CaptionFormat(), count_text);
        const float badge_width = std::max(Px(28.0f), std::ceil(text_w) + Px(14.0f));
        // The title wins: in a narrow sidebar the count badge is dropped
        // (the stack footer shows "n / N") instead of clipping the title.
        const float title_w = MeasureTextWidth(
            compositor_ ? compositor_->DwriteFactory() : nullptr, BodyFormat(),
            std::wstring(spec.title));
        if (right - badge_width - Px(6.0f) - header.left < title_w + Px(2.0f)) count_text.clear();
    }
    if (!count_text.empty()) {
        const float text_w = MeasureTextWidth(
            compositor_ ? compositor_->DwriteFactory() : nullptr, CaptionFormat(), count_text);
        const float badge_width = std::max(Px(28.0f), std::ceil(text_w) + Px(14.0f));
        // Keep the badge tall enough for the caption line height — shaving
        // more than ~1.5px top/bottom clips CJK ink.
        DrawBadge({D2D1::RectF(right - badge_width, header.top + Px(1.5f), right,
                               header.bottom - Px(1.5f)),
                   count_text, BadgeKind::Accent});
        right -= badge_width + Px(6.0f);
    }
    DrawText(spec.title,
             D2D1::RectF(header.left, header.top, right, header.bottom),
             BodyFormat(), theme_->accent);
    if (spec.expanded && !spec.helper.empty()) {
        const float helper_left = spec.bounds.left + Px(10.0f);
        const float helper_right = spec.bounds.right - Px(10.0f);
        const float helper_width = std::max(0.0f, helper_right - helper_left);
        const float line_height = Px(18.0f);
        std::vector<std::wstring> lines;
        std::wstring line;
        const auto flush_line = [&]() {
            if (!line.empty()) {
                lines.push_back(std::move(line));
                line.clear();
            }
        };
        size_t cursor = 0;
        while (cursor < spec.helper.size()) {
            while (cursor < spec.helper.size() && spec.helper[cursor] == L' ') ++cursor;
            if (cursor >= spec.helper.size()) break;
            const size_t word_start = cursor;
            while (cursor < spec.helper.size() && spec.helper[cursor] != L' ') ++cursor;
            const std::wstring_view word = spec.helper.substr(word_start, cursor - word_start);
            const std::wstring candidate = line.empty()
                ? std::wstring(word) : line + L" " + std::wstring(word);
            if (!line.empty() && MeasureTextWidth(
                    compositor_ ? compositor_->DwriteFactory() : nullptr,
                    CaptionFormat(), candidate) > helper_width) {
                flush_line();
                line.assign(word);
            } else {
                line = candidate;
            }
        }
        flush_line();
        const size_t max_lines = static_cast<size_t>(std::max(
            1.0f, std::floor((Height(spec.bounds) - (header.bottom - spec.bounds.top) - Px(8.0f)) /
                              line_height)));
        if (lines.size() > max_lines) lines.resize(max_lines);
        for (size_t i = 0; i < lines.size(); ++i) {
            DrawText(lines[i],
                     D2D1::RectF(helper_left, header.bottom + static_cast<float>(i) * line_height,
                                 helper_right, header.bottom + static_cast<float>(i + 1) * line_height),
                     CaptionFormat(), theme_->text_secondary);
        }
    }
}

void Painter::DrawStagingItem(const StagingItemSpec& spec) {
    if (!theme_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    D2D1_COLOR_F fill = GlassMode() ? theme_->fill_input
                                    : (dark_ ? Rgba(0x000000, 76) : Rgba(0xFFFFFF, 190));
    if (spec.state.enabled && (spec.state.hovered || spec.state.pressed)) {
        fill = spec.state.pressed ? theme_->fill_pressed : theme_->fill_hover;
    }
    if (!Glass().Widget(GlassWidget::Button, spec.bounds, spec.state))
        FillRoundedRect(spec.bounds, Px(theme_->radius_control), fill);
    const D2D1_COLOR_F foreground = !spec.state.enabled || spec.missing
                                        ? theme_->text_disabled : theme_->text;
    DrawText(spec.name,
             D2D1::RectF(spec.bounds.left + Px(7.0f), spec.bounds.top,
                        spec.bounds.right - Px(28.0f), spec.bounds.bottom),
             BodyFormat(), foreground);
    DrawGlyphWithFormat(kClose,
                        D2D1::RectF(spec.bounds.right - Px(26.0f), spec.bounds.top,
                                   spec.bounds.right - Px(4.0f), spec.bounds.bottom),
                        foreground, MicroIconFormat());
}

void Painter::DrawStatusBar(const StatusBarSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    if (!Glass().Draw(GlassPart::Status, spec.bounds)) {
        dc_->FillRectangle(spec.bounds, ScratchBrush(theme_->status_bg));
        dc_->DrawLine(D2D1::Point2F(spec.bounds.left, spec.bounds.top + 0.5f),
                      D2D1::Point2F(spec.bounds.right, spec.bounds.top + 0.5f),
                      Brush(BrushId::Divider), 1.0f);
    }
    const float third = Width(spec.bounds) / 3.0f;
    float left = spec.bounds.left + Px(10.0f);
    if (spec.ready) {
        const auto center = D2D1::Point2F(left + Px(5.0f),
                                         (spec.bounds.top + spec.bounds.bottom) * 0.5f);
        dc_->FillEllipse(D2D1::Ellipse(center, Px(4.0f), Px(4.0f)),
                         ScratchBrush(dark_ ? HexColor(0x45D7A4) : HexColor(0x107C5A)));
        left += Px(14.0f);
    }
    DrawText(spec.left_text,
             D2D1::RectF(left, spec.bounds.top,
                        spec.bounds.left + third, spec.bounds.bottom),
             CaptionFormat(), theme_->text_secondary);
    DrawText(spec.center_text,
             D2D1::RectF(spec.bounds.left + third, spec.bounds.top,
                        spec.bounds.left + third * 2.0f, spec.bounds.bottom),
             CaptionFormat(), theme_->text_secondary, HorizontalAlignment::Center);
    DrawText(spec.right_text,
             D2D1::RectF(spec.bounds.left + third * 2.0f, spec.bounds.top,
                        spec.bounds.right - Px(10.0f), spec.bounds.bottom),
             CaptionFormat(), theme_->text_secondary, HorizontalAlignment::Right);
}

namespace {
D2D1_COLOR_F InfoMix(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) noexcept {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0f);
}
float InfoLuma(const D2D1_COLOR_F& c) noexcept { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; }

// One tone per kind: the glyph, the text of the main action, the wash and the edge.
struct InfoTone { D2D1_COLOR_F glyph, action, fill, edge; };

InfoTone MakeInfoTone(const Theme& theme, InfoBarKind kind, bool dark, bool high_contrast,
                      const D2D1_COLOR_F& backdrop) noexcept {
    if (high_contrast)
        return {theme.text, theme.accent_text, theme.surface_flyout, theme.stroke_card};
    D2D1_COLOR_F glyph{}, action{};
    switch (kind) {
    case InfoBarKind::Success:
        glyph = action = WithAlpha(theme.success, 1.0f);
        break;
    case InfoBarKind::Warning:
        glyph = WithAlpha(theme.warning, 1.0f);
        action = (!dark && InfoLuma(glyph) > 0.45f)
            ? InfoMix(glyph, HexColor(0x000000), 0.23f) : glyph;
        break;
    case InfoBarKind::Error:
        glyph = action = DangerInk(dark, HexColor(0xFF8F86));
        break;
    case InfoBarKind::Neutral: {
        // A quiet disc: the secondary text tone, eased into the backdrop.
        glyph = InfoMix(backdrop, theme.text_secondary, 0.72f);
        action = theme.text;
        action.a = 1.0f;
        const D2D1_COLOR_F ink = dark ? HexColor(0xFFFFFF) : HexColor(0x000000);
        return {glyph, action, InfoMix(backdrop, ink, dark ? 0.05f : 0.035f),
                InfoMix(backdrop, ink, dark ? 0.11f : 0.10f)};
    }
    case InfoBarKind::Informational:
    default:
        glyph = action = WithAlpha(theme.info, 1.0f);
        break;
    }
    const float fill = dark ? 0.13f : (kind == InfoBarKind::Warning ? 0.12f : 0.08f);
    const float edge = dark ? 0.30f : 0.24f;
    return {glyph, action, InfoMix(backdrop, glyph, fill), InfoMix(backdrop, glyph, edge)};
}
}  // namespace

constexpr float kInfoLead = 12.0f, kInfoGlyph = 16.0f, kInfoGap = 8.0f, kInfoPadY = 8.0f;

InfoBarLayout Painter::LayoutInfoBar(const InfoBarSpec& spec) const {
    InfoBarLayout out{};
    const auto& b = spec.bounds;
    const bool stacked = Height(b) >= Px(56.0f) && !spec.message.empty();
    out.two_line = stacked || (Height(b) >= Px(44.0f) && !spec.message.empty());
    // Two lines in a strip: title and message form one block centred in the
    // bar, with the icon centred on that block and the buttons on the bar's
    // middle. Tying icon and buttons to the title line left the left side
    // hanging and the message running under the buttons.
    const bool block = out.two_line && !stacked;
    const float line_top = stacked ? b.top + Px(10.0f)
        : block ? b.top + (std::max)(Px(4.0f), (Height(b) - Px(40.0f)) * 0.5f) : b.top + Px(6.0f);
    const float line_mid = block ? (b.top + b.bottom) * 0.5f : line_top + Px(10.0f);
    // One icon size and inset for every strip (and InfoNote) so bars of
    // different heights line up; only the roomier stacked card pads more.
    const float lead = stacked ? Px(14.0f) : Px(kInfoLead);
    out.glyph = D2D1::RectF(b.left + lead, line_mid - Px(kInfoGlyph) * 0.5f,
                            b.left + lead + Px(kInfoGlyph), line_mid + Px(kInfoGlyph) * 0.5f);
    const float text_left = out.glyph.right + (stacked ? Px(10.0f) : Px(kInfoGap));
    float right = b.right - Px(4.0f) - Px(spec.trailing_width);
    if (spec.show_close) {
        const float close_right = b.right - Px(spec.close_inset + 2.0f);
        out.close = D2D1::RectF(close_right - Px(24.0f), line_mid - Px(12.0f), close_right, line_mid + Px(12.0f));
        right = (std::min)(right, out.close.left - Px(2.0f));
    }
    for (int i = 1; i >= 0; --i) {
        if (spec.actions[i].empty()) continue;
        const float w = MeasureTextWidth(compositor_, i == 0 ? SectionFormat() : NavFormat(), spec.actions[i]) + Px(18.0f);
        out.actions[i] = D2D1::RectF(right - w, line_mid - Px(12.0f), right, line_mid + Px(12.0f));
        right -= w + Px(2.0f);
    }
    if (!spec.actions[0].empty() || !spec.actions[1].empty()) right -= Px(6.0f);
    right = (std::max)(right, text_left);
    const float title_w = (std::min)(MeasureTextWidth(compositor_, SectionFormat(), spec.title) + Px(1.0f), right - text_left);
    out.title = D2D1::RectF(text_left, line_top, text_left + title_w, line_top + Px(20.0f));
    if (spec.message.empty()) return out;
    if (stacked) {
        out.message = D2D1::RectF(text_left, b.top + Px(32.0f), (std::max)(text_left, b.right - Px(12.0f) - Px(spec.trailing_width)), b.bottom - Px(4.0f));
    } else if (out.two_line) {
        // Both lines end before the buttons, which sit centred beside them.
        out.message = D2D1::RectF(text_left, line_top + Px(20.0f), right, line_top + Px(40.0f));
    } else {
        const float x = spec.title.empty() ? text_left : out.title.right + Px(10.0f);
        out.message = D2D1::RectF((std::min)(x, right), line_top, right, line_top + Px(20.0f));
    }
    return out;
}

float Painter::InfoBarStripHeight(const InfoBarSpec& spec, float width) const {
    if (spec.message.empty()) return Px(32.0f);
    InfoBarSpec probe = spec;
    probe.bounds = D2D1::RectF(0.0f, 0.0f, width, Px(32.0f));
    const InfoBarLayout one = LayoutInfoBar(probe);
    const float need = MeasureTextWidth(compositor_, NavFormat(), spec.message);
    return one.message.right - one.message.left + Px(0.5f) >= need ? Px(32.0f) : Px(50.0f);
}

float Painter::InfoNoteHeight(std::wstring_view text, float width, float trailing) const {
    const float text_w = (std::max)(1.0f, width - Px(kInfoLead + kInfoGlyph + kInfoGap + kInfoLead + trailing));
    return (std::max)(Px(32.0f), MeasureWrappedCaptionHeight(text, text_w) + Px(kInfoPadY) * 2.0f);
}

void Painter::DrawInfoNote(const InfoNoteSpec& spec) {
    const auto& b = spec.bounds;
    if (!theme_ || !dc_ || spec.opacity <= 0.0f || Width(b) <= Px(kInfoLead * 2 + kInfoGlyph) || Height(b) <= 0.0f) return;
    const bool faded = spec.opacity < 0.999f;
    if (faded) {
        dc_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                              D2D1::IdentityMatrix(), spec.opacity), nullptr);
    }
    const D2D1_COLOR_F backdrop = spec.backdrop.a > 0.0f ? spec.backdrop : theme_->bg;
    const InfoTone tone = MakeInfoTone(*theme_, spec.kind, dark_, high_contrast_, backdrop);
    const float radius = Px(6.0f);
    if (!Glass().Widget(GlassWidget::Card, b, {}, tone.fill)) {
        FillRoundedRect(b, radius, tone.fill);
        StrokeRoundedRect(D2D1::RectF(b.left + 0.5f, b.top + 0.5f, b.right - 0.5f, b.bottom - 0.5f), radius - 0.5f, tone.edge);
    }
    const float text_left = b.left + Px(kInfoLead + kInfoGlyph + kInfoGap);
    const float text_right = (std::max)(text_left + 1.0f, b.right - Px(kInfoLead + spec.trailing));
    const float text_w = text_right - text_left;
    // The text block sits centred in the note; the disc follows its first line.
    const float line_h = MeasureWrappedCaptionHeight(L"Ag", Px(400.0f));
    const float text_h = spec.single_line ? line_h : MeasureWrappedCaptionHeight(spec.text, text_w);
    const float avail = Height(b) - Px(kInfoPadY) * 2.0f;
    const float top = b.top + Px(kInfoPadY) + (std::max)(0.0f, (avail - text_h) * 0.5f);
    const float first_mid = text_h > line_h * 1.5f ? top + line_h * 0.5f : (b.top + b.bottom) * 0.5f;
    DrawStatusGlyph(spec.kind, D2D1::RectF(b.left + Px(kInfoLead), first_mid - Px(kInfoGlyph) * 0.5f,
                                           b.left + Px(kInfoLead + kInfoGlyph), first_mid + Px(kInfoGlyph) * 0.5f), backdrop);
    dc_->PushAxisAlignedClip(D2D1::RectF(text_left, b.top + 1.0f, text_right, b.bottom - 1.0f), D2D1_ANTIALIAS_MODE_ALIASED);
    if (!spec.single_line) {
        DrawWrappedCaption(spec.text, D2D1::Point2F(text_left, top), text_w, theme_->text);
    } else {
        ComPtr<IDWriteTextLayout> layout;
        if (compositor_ && compositor_->DwriteFactory() && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
                spec.text.data(), static_cast<UINT32>(spec.text.size()), CaptionFormat(), text_w, line_h, &layout))) {
            layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(compositor_->DwriteFactory()->CreateEllipsisTrimmingSign(layout.get(), &ellipsis))) {
                const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                layout->SetTrimming(&trimming, ellipsis.get());
            }
            DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(text_left, top), layout.get(),
                           ScratchBrush(theme_->text));
        }
    }
    dc_->PopAxisAlignedClip();
    if (faded) dc_->PopLayer();
}

D2D1_COLOR_F Painter::StatusToneColor(InfoBarKind kind) const {
    if (!theme_) return D2D1::ColorF(0, 0, 0, 0);
    return MakeInfoTone(*theme_, kind, dark_, high_contrast_, theme_->bg).glyph;
}

D2D1_COLOR_F Painter::CapacityInk(CapacityLevel level) const {
    if (!theme_) return D2D1::ColorF(0, 0, 0, 0);
    switch (level) {
    case CapacityLevel::Warning:
        return MakeInfoTone(*theme_, InfoBarKind::Warning, dark_, high_contrast_, theme_->bg).action;
    case CapacityLevel::Critical:
        return MakeInfoTone(*theme_, InfoBarKind::Error, dark_, high_contrast_, theme_->bg).action;
    case CapacityLevel::Normal:
    default:
        return theme_->text_secondary;
    }
}

// A solid round glyph with the symbol cut out of it, in the tone of `kind`.
void Painter::DrawStatusGlyph(InfoBarKind kind, const D2D1_RECT_F& rect, D2D1_COLOR_F backdrop) {
    if (!theme_ || !dc_ || Width(rect) <= 0.0f) return;
    EnsureStrokeStyle();
    if (backdrop.a <= 0.0f) backdrop = theme_->bg;
    const InfoTone tone = MakeInfoTone(*theme_, kind, dark_, high_contrast_, backdrop);
    const auto& g = rect;
    const D2D1_POINT_2F c = D2D1::Point2F((g.left + g.right) * 0.5f, (g.top + g.bottom) * 0.5f);
    const float r = (g.right - g.left) * 0.5f;
    dc_->FillEllipse(D2D1::Ellipse(c, r, r), ScratchBrush(tone.glyph));
    const D2D1_COLOR_F cut = high_contrast_ ? theme_->bg : (InfoLuma(tone.glyph) > 0.5f ? HexColor(0x1C1C1C) : HexColor(0xFFFFFF));
    auto* brush = ScratchBrush(cut);
    const float w = (std::max)(1.0f, Px(1.6f));
    const float u = r / 8.0f;
    switch (kind) {
    case InfoBarKind::Success:
        dc_->DrawLine(D2D1::Point2F(c.x - 3.1f * u, c.y + 0.2f * u), D2D1::Point2F(c.x - 1.0f * u, c.y + 2.3f * u), brush, w, round_stroke_.get());
        dc_->DrawLine(D2D1::Point2F(c.x - 1.0f * u, c.y + 2.3f * u), D2D1::Point2F(c.x + 3.1f * u, c.y - 2.1f * u), brush, w, round_stroke_.get());
        break;
    case InfoBarKind::Warning:
        dc_->DrawLine(D2D1::Point2F(c.x, c.y - 3.7f * u), D2D1::Point2F(c.x, c.y + 0.9f * u), brush, w, round_stroke_.get());
        dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y + 3.5f * u), 1.0f * u, 1.0f * u), brush);
        break;
    case InfoBarKind::Error:
        dc_->DrawLine(D2D1::Point2F(c.x - 2.3f * u, c.y - 2.3f * u), D2D1::Point2F(c.x + 2.3f * u, c.y + 2.3f * u), brush, w, round_stroke_.get());
        dc_->DrawLine(D2D1::Point2F(c.x + 2.3f * u, c.y - 2.3f * u), D2D1::Point2F(c.x - 2.3f * u, c.y + 2.3f * u), brush, w, round_stroke_.get());
        break;
    case InfoBarKind::Informational:
    case InfoBarKind::Neutral:
    default:
        dc_->DrawLine(D2D1::Point2F(c.x, c.y - 0.8f * u), D2D1::Point2F(c.x, c.y + 3.5f * u), brush, w, round_stroke_.get());
        dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y - 3.3f * u), 1.0f * u, 1.0f * u), brush);
        break;
    }
}

void Painter::DrawInfoBar(const InfoBarSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }
    EnsureStrokeStyle();
    const D2D1_COLOR_F backdrop = spec.backdrop.a > 0.0f ? spec.backdrop : theme_->bg;
    const InfoTone tone = MakeInfoTone(*theme_, spec.kind, dark_, high_contrast_, backdrop);
    const InfoBarLayout lay = LayoutInfoBar(spec);
    const bool stacked = Height(spec.bounds) >= Px(56.0f) && !spec.message.empty();
    // Liquid glass: the library's InfoBar (frosted panel, a wash of the type
    // colour fading out on the left, a solid glass type bead). Pulse keeps its
    // text, actions and close on top, at the same layout as the hit tests.
    const bool kit_bar = GlassMode() && spec.kind != InfoBarKind::Neutral &&
        Glass().Widget(GlassWidget::InfoBar, spec.bounds, {}, tone.glyph, dark_ ? 1.0f : 0.0f, static_cast<int>(spec.kind));
    // Neutral (compare, status strips): the same frosted panel and radius as
    // the library's InfoBar, with a clear glass bead in place of a type colour.
    const bool neutral_glass = !kit_bar && GlassMode() && !high_contrast_ && spec.kind == InfoBarKind::Neutral &&
        Height(spec.bounds) >= Px(28.0f) && Width(spec.bounds) >= 2.0f * Height(spec.bounds) &&
        Glass().Widget(GlassWidget::InfoBar, spec.bounds, {}, tone.glyph, dark_ ? 1.0f : 0.0f, 4);
    const bool glass_bar = kit_bar || neutral_glass;
    if (!glass_bar && !Glass().Widget(GlassWidget::Card, spec.bounds, {}, tone.fill)) {
        const float radius = stacked ? Px(8.0f) : Px(6.0f);
        FillRoundedRect(spec.bounds, radius, tone.fill);
        const float inset = 0.5f;
        StrokeRoundedRect(D2D1::RectF(spec.bounds.left + inset, spec.bounds.top + inset,
                                      spec.bounds.right - inset, spec.bounds.bottom - inset),
                          radius - inset, tone.edge);
    }
    if (neutral_glass) {
        // The clear bead carries an ink "i" in the zone's text colour.
        const float cx = (lay.glyph.left + lay.glyph.right) * 0.5f, cy = (lay.glyph.top + lay.glyph.bottom) * 0.5f;
        const float u = Px(1.25f);
        ID2D1SolidColorBrush* ink = ScratchBrush(theme_->text);
        dc_->DrawLine(D2D1::Point2F(cx, cy - 0.6f * u), D2D1::Point2F(cx, cy + 4.4f * u), ink, Px(1.9f), round_stroke_.get());
        dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.9f * u), 1.25f * u, 1.25f * u), ink);
    } else if (!kit_bar) DrawStatusGlyph(spec.kind, lay.glyph, backdrop);
    DrawText(spec.title, lay.title, SectionFormat(), theme_->text, HorizontalAlignment::Left, tone.fill);
    if (!spec.message.empty() && lay.message.right > lay.message.left + Px(8.0f)) {
        if (stacked) {
            ComPtr<IDWriteTextLayout> layout;
            if (compositor_ && compositor_->DwriteFactory() && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
                    spec.message.data(), static_cast<UINT32>(spec.message.size()), CaptionFormat(),
                    Width(lay.message), Height(lay.message), &layout))) {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(lay.message.left, lay.message.top),
                               layout.get(), ScratchBrush(theme_->text_secondary), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        } else {
            // One line, cut with an ellipsis rather than wrapped out of sight.
            ComPtr<IDWriteTextLayout> layout;
            if (compositor_ && compositor_->DwriteFactory() && SUCCEEDED(compositor_->DwriteFactory()->CreateTextLayout(
                    spec.message.data(), static_cast<UINT32>(spec.message.size()), NavFormat(),
                    Width(lay.message), Height(lay.message), &layout))) {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(compositor_->DwriteFactory()->CreateEllipsisTrimmingSign(layout.get(), &ellipsis))) {
                    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                    layout->SetTrimming(&trimming, ellipsis.get());
                }
                const D2D1_RECT_F snapped = typography::SnapVerticalBounds(lay.message);
                DrawLayoutText(compositor_, dc_, high_contrast_, D2D1::Point2F(snapped.left, snapped.top), layout.get(),
                               ScratchBrush(theme_->text_secondary), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (spec.actions[i].empty()) continue;
        const auto& r = lay.actions[i];
        if (glass_bar) {
            // The InfoBar's clear glass pill, always present; it swells on hover.
            Glass().Widget(GlassWidget::Button, r, {.hovered = spec.hovered_action == i});
        } else if (spec.hovered_action == i && !Glass().Widget(GlassWidget::Quiet, r, {.hovered = true})) {
            FillRoundedRect(r, Px(4.0f), high_contrast_ ? theme_->fill_hover : InfoMix(tone.fill, tone.glyph, dark_ ? 0.16f : 0.12f));
        }
        DrawText(spec.actions[i], r, i == 0 ? SectionFormat() : NavFormat(),
                 glass_bar ? theme_->text : i == 0 ? tone.action : theme_->text_secondary, HorizontalAlignment::Center, tone.fill);
    }
    if (spec.show_close) {
        if (spec.state.hovered && !Glass().Widget(GlassWidget::Quiet, lay.close, spec.state))
            FillRoundedRect(lay.close, Px(4.0f), high_contrast_ ? theme_->fill_hover : InfoMix(tone.fill, tone.glyph, dark_ ? 0.16f : 0.12f));
        DrawGlyphWithFormat(kClose, lay.close, theme_->text_secondary, MicroIconFormat());
    }
}

void Painter::DrawEmptyState(const EmptyStateSpec& spec) {
    if (!theme_ || !dc_ || Width(spec.bounds) <= 0.0f || Height(spec.bounds) <= 0.0f) {
        return;
    }

    // LiquidGlassUI EmptyState：清透玻璃珠托着图标（IconView Bead，28 + 16 边距），标题用前景色，说明次要色。
    const bool lg_empty = Glass().Active() && !high_contrast_;
    const float icon_size = Px(lg_empty ? 60.0f : 52.0f);
    const float title_height = Px(24.0f);
    const float message_height = spec.message.empty() ? 0.0f : Px(20.0f);
    const float gap = Px(10.0f);
    const float content_height = icon_size + gap + title_height + message_height;
    const float center_x = (spec.bounds.left + spec.bounds.right) * 0.5f;
    const float top = (spec.bounds.top + spec.bounds.bottom - content_height) * 0.5f;
    const D2D1_RECT_F icon_bounds = D2D1::RectF(
        center_x - icon_size * 0.5f, top,
        center_x + icon_size * 0.5f, top + icon_size);

    if (!(lg_empty && Glass().Widget(GlassWidget::Track, icon_bounds, {}, {}, 1.0f, 0, L"bead")) &&
        !Glass().Widget(GlassWidget::Button, icon_bounds, {}))
        FillRoundedRect(icon_bounds, icon_size * 0.5f,
                        high_contrast_ ? theme_->surface_flyout : theme_->fill_hover);
    if (high_contrast_)
        StrokeRoundedRect(icon_bounds, icon_size * 0.5f, theme_->stroke_card);
    DrawGlyph(spec.glyph, icon_bounds, theme_->text_secondary);

    const float text_width = std::min(Width(spec.bounds) - Px(24.0f), Px(240.0f));
    const D2D1_RECT_F title_bounds = D2D1::RectF(
        center_x - text_width * 0.5f, icon_bounds.bottom + gap,
        center_x + text_width * 0.5f, icon_bounds.bottom + gap + title_height);
    DrawText(spec.title, title_bounds, lg_empty ? SectionFormat() : BodyFormat(),
             lg_empty ? theme_->text : theme_->text_secondary, HorizontalAlignment::Center);
    if (!spec.message.empty()) {
        DrawText(spec.message,
                 D2D1::RectF(title_bounds.left, title_bounds.bottom,
                            title_bounds.right, title_bounds.bottom + message_height),
                 CaptionFormat(), lg_empty ? theme_->text_secondary : theme_->text_disabled, HorizontalAlignment::Center);
    }
}

bool Painter::Contains(const D2D1_RECT_F& bounds, float x, float y) noexcept {
    return x >= bounds.left && x < bounds.right && y >= bounds.top && y < bounds.bottom;
}

float Painter::ListRowContentOpacity(const ListRowSpec& spec) noexcept {
    return spec.cut ? 0.55f : 1.0f;
}

} // namespace pulse::ui::fluent
