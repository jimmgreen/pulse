#include "pulse_glass_style.h"

#ifdef PULSE_NATIVE_GLASS_UI
#include "ui_view_model.h"
#include "pulse_glass_controls.h"
#include "fluent_components.h"
#include "FluentTokens.h"
#include <d2d1_3.h>
#include <wrl/client.h>
#include <lg/GlassHost.h>
#include <lg/GlassPaint.h>
#include <lg/Shader.h>
#include <algorithm>
#include <cmath>
#include <string_view>

namespace pulse::ui {
namespace {

enum class Finish { Classic, Clear, Regular, Frosted };

// A process-local option for the experimental build. Never persist a theme change.
Finish SelectedFinish() {
    static const Finish value = [] {
        wchar_t buffer[24]{};
        const auto n = GetEnvironmentVariableW(L"PULSE_GLASS_UI", buffer, ARRAYSIZE(buffer));
        if (!n || n >= ARRAYSIZE(buffer)) return Finish::Regular;
        const std::wstring_view name(buffer, n);
        if (name == L"classic" || name == L"0") return Finish::Classic;
        if (name == L"clear") return Finish::Clear;
        if (name == L"frosted") return Finish::Frosted;
        return Finish::Regular;
    }();
    return value;
}

struct Host final : lg::GlassHost {
    void Paint(lg::Painter& painter, const lg::Rect& bounds, const lg::Theme& theme) {
        Arrange(bounds);
        Prepare(painter, theme);
        Draw(painter, theme);
    }
};

// lg uses DIP transforms and grayscale text. The next Pulse draw may be inside
// an animated or clipped element and must see exactly the incoming D2D state.
class PaintScope {
public:
    PaintScope(lg::Painter& painter, ID2D1DeviceContext2* dc, float scale)
        : painter_(painter), dc_(dc), text_mode_(dc->GetTextAntialiasMode()) {
        dc_->GetTransform(&transform_);
        dc_->GetDpi(&dpi_x_, &dpi_y_);
        // Kit shaders sample target pixels from the transform. Search instead
        // stores its scale in the device DPI. Move that scale into the matrix
        // for this draw, including the caller's translated origin.
        const float sx = dpi_x_ / 96.0f, sy = dpi_y_ / 96.0f;
        if (dpi_x_ != 96 || dpi_y_ != 96) dc_->SetDpi(96, 96);
        painter_.BeginFrame(dc_, scale * sx);
        dc_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * transform_ *
                          D2D1::Matrix3x2F::Scale(sx, sy));
    }
    ~PaintScope() {
        painter_.EndFrame();
        if (dpi_x_ != 96 || dpi_y_ != 96) dc_->SetDpi(dpi_x_, dpi_y_);
        dc_->SetTransform(transform_);
        dc_->SetTextAntialiasMode(text_mode_);
    }
private:
    lg::Painter& painter_;
    ID2D1DeviceContext2* dc_;
    D2D1_TEXT_ANTIALIAS_MODE text_mode_;
    D2D1_MATRIX_3X2_F transform_{};
    float dpi_x_ = 96, dpi_y_ = 96;
};

lg::Rect ToDip(D2D1_RECT_F rect, float scale) {
    return {rect.left / scale, rect.top / scale,
            (rect.right - rect.left) / scale, (rect.bottom - rect.top) / scale};
}

struct Surface {
    float radius;
    float light;
    float dark;
    bool lens;
};

Surface SurfaceFor(GlassPart part) {
    switch (part) {
    case GlassPart::Pane:       return {25, 0.80f, 0.77f, true};
    case GlassPart::Inspector:  return {23, 0.63f, 0.67f, true};
    case GlassPart::Tab:        return {22, 0.62f, 0.60f, true};
    case GlassPart::Navigation: return {24, 0.28f, 0.36f, true};
    case GlassPart::Field:      return {25, 0.43f, 0.46f, true};
    case GlassPart::Selected:   return {23, 0.62f, 0.50f, true};
    case GlassPart::Command:    return {22, 0.49f, 0.47f, true};
    case GlassPart::Shelf:      return {20, 0.43f, 0.50f, true};
    case GlassPart::Status:     return {22, 0.39f, 0.51f, true};
    case GlassPart::Flyout:     return {22, 0.90f, 0.94f, true};
    case GlassPart::Sidebar:    return {26, 0.43f, 0.57f, true};
    case GlassPart::Toolbar:    return {28, 0.38f, 0.51f, true};
    case GlassPart::File:       return {17, 0.46f, 0.36f, false};
    case GlassPart::Hover:      return {17, 0.29f, 0.14f, false};
    }
    return {};
}

void StyleTheme(Theme& theme, bool dark) {
    const auto rgb = [dark](UINT32 light, UINT32 night, float a = 1.0f) {
        return D2D1::ColorF(dark ? night : light, a);
    };
    theme.bg = rgb(0xe1eeff, 0x142238);
    theme.surface_sheet = rgb(0xe9f2ff, 0x192942);
    theme.surface_card = rgb(0xf7fbff, 0x1b2b43);
    theme.surface_title = rgb(0xd6e8fa, 0x14233c);
    theme.surface_flyout = rgb(0xf3f8ff, 0x1a2a41);
    theme.text = rgb(0x12243d, 0xf2f7ff);
    theme.text_secondary = rgb(0x405470, 0xd3e0f5);
    theme.text_disabled = rgb(0x60728c, 0x99adc8);
    theme.fill_hover = rgb(0xffffff, 0xa3caff, dark ? 0.13f : 0.57f);
    theme.fill_pressed = rgb(0x5397ed, 0x5fa9ff, 0.23f);
    theme.fill_selected = theme.accent;
    theme.fill_selected.a = dark ? 0.33f : 0.20f;
    theme.list_selected_start = theme.fill_selected;
    theme.list_selected_end = theme.fill_selected;
    theme.list_selected_end.a *= 0.79f;
    theme.list_selected_outline = theme.accent;
    theme.list_selected_outline.a = 0.62f;
    theme.stroke_card = rgb(0x587ead, 0xd9edff, dark ? 0.22f : 0.20f);
    theme.stroke_divider = rgb(0x315580, 0xc9ddfa, 0.14f);
    theme.header_bg = rgb(0xeef6ff, 0x233550, 0.46f);
    theme.header_sep = theme.stroke_divider;
    theme.tab_bg = theme.surface_sheet;
    theme.tab_active_bg = theme.surface_card;
    theme.hover_bg = theme.fill_hover;
    theme.selection_bg = theme.fill_selected;
    theme.fill_input = rgb(0xffffff, 0x102039, 0.53f);
    theme.fill_input_hover = rgb(0xffffff, 0x172b48, 0.72f);
    theme.address_bg = theme.fill_input;
    theme.radius_control = 13.0f;
    theme.radius_flyout = 21.0f;
}
} // namespace

void ApplyGlassWindowTheme(Theme& theme, bool dark) { StyleTheme(theme, dark); }

struct PulseGlassStyle::State {
    Microsoft::WRL::ComPtr<ID2D1DeviceContext2> dc;
    lg::Painter painter;
    Host host;
    lg::StackPanel& owner = host.Add<lg::StackPanel>();
    std::unique_ptr<PulseGlassControls> controls;
    lg::Theme theme{};
    float scale = 1.0f;
    bool dark = false;
    bool configured = false;
    bool host_backdrop = false;
    bool painted = false;
    bool refracting = false;
    bool existing_glass = false;
    bool controls_ready = false;
    lg::Material material;
    lg::Color accent = lg::Color::Hex(0x237ff4);
};

void PulseGlassStyle::Begin(ID2D1DeviceContext* dc, const WindowViewModel& vm, Theme& theme,
                            float scale, bool embedded, bool high_contrast) {
    BeginControls(dc, vm.dark, scale, embedded || high_contrast || vm.safe_mode);
    if (!state_) return;
    auto& s = *state_;
    s.accent = {theme.accent.r, theme.accent.g, theme.accent.b, theme.accent.a};
    s.existing_glass = vm.window_effect == WindowEffect::LiquidGlass;
    // A custom wallpaper or live window owns the pixels under our controls.
    // The choice of backdrop must never select a different layout.
    s.host_backdrop = vm.background_image.empty() &&
        (vm.window_effect == WindowEffect::MicaAlt || vm.window_effect == WindowEffect::None);
    if (s.host_backdrop) StyleTheme(theme, vm.dark);
}

void PulseGlassStyle::BeginControls(ID2D1DeviceContext* dc, bool dark, float scale, bool high_contrast) {
    if (!dc || scale <= 0 || high_contrast || SelectedFinish() == Finish::Classic || ActiveThemePalette()) {
        Reset();
        return;
    }
    if (!state_ || state_->dc.Get() != dc) {
        Microsoft::WRL::ComPtr<ID2D1DeviceContext2> context;
        if (FAILED(dc->QueryInterface(IID_PPV_ARGS(&context)))) {
            Reset();
            return;
        }
        state_ = std::make_shared<State>();
        state_->dc = std::move(context);
    }
    auto& s = *state_;
    s.scale = scale;
    s.painted = false;
    s.refracting = false;
    s.controls_ready = false;
    s.existing_glass = false;
    // Standalone control hosts can draw their own backdrop.
    s.host_backdrop = true;
    if (!s.configured || s.dark != dark) {
        s.configured = true;
        s.dark = dark;
        s.theme = lg::rt::MakeGlassTheme(dark);
        // Static, defocused daylight and moonlight from the desktop kit. Its
        // glass host samples the same scene for all lenses in the window.
        auto shader = lg::SaplingsBackdrop(dark);
        shader.grain = 0.023f;
        s.host.BackdropColor(s.theme.bg).BackdropShader(shader);
        const auto finish = SelectedFinish();
        s.material = finish == Finish::Clear ? lg::Material::Clear()
                   : finish == Finish::Frosted ? lg::Material::Frosted() : lg::Material::Regular();
    }
}

bool PulseGlassStyle::Widget(GlassWidget kind, D2D1_RECT_F rect, const fluent::ControlState& state,
                             D2D1_COLOR_F color, float position, int stops, std::wstring_view label) {
    if (!state_ || rect.right <= rect.left || rect.bottom <= rect.top) return false;
    auto& s = *state_;
    if (!s.controls) s.controls = std::make_unique<PulseGlassControls>(s.owner);
    float scale = s.scale;
    const float h = rect.bottom - rect.top;
    // Layout and hit tests stay in Pulse pixels. Scale uniformly so the
    // library's circular caps and optical normals survive fractional DPI.
    if (kind == GlassWidget::Check || kind == GlassWidget::Radio) scale = h / 18.0f;
    if (kind == GlassWidget::Tag) scale = h / 36.0f;
    if (kind == GlassWidget::Field) scale = h / 32.0f;
    if (kind == GlassWidget::Search) scale = h / 48.0f;
    if (kind == GlassWidget::Chip) scale = h / 24.0f;
    if (kind == GlassWidget::Count) scale = h / 22.0f;
    if (kind == GlassWidget::Segmented) scale = h / 36.0f;
    if (kind == GlassWidget::Segment) scale = h / 26.0f;
    if (kind == GlassWidget::Switch) scale = (rect.right - rect.left) / (137.0f * 22.0f / 60.0f);
    if (kind == GlassWidget::Slider) scale = std::min(scale, h / 25.0f);
    if (kind == GlassWidget::Progress || kind == GlassWidget::Activity) scale = std::min(scale, h / 6.0f);
    if (kind == GlassWidget::Spinner) scale = h / 34.0f;
    if (scale <= 0.0f) return false;
    const bool use_host = kind != GlassWidget::Menu || !state.selected;
    const bool prepare_host = use_host && !s.painted && !s.controls_ready;
    const auto target_size = prepare_host ? s.dc->GetSize() : D2D1_SIZE_F{};
    PaintScope scope(s.painter, s.dc.Get(), scale);
    if (prepare_host) {
        // Detached popup and live desktop targets already have their own
        // pixels. Initialise the host's sampling source without covering them.
        const auto size = target_size;
        if (size.width <= 0 || size.height <= 0) return false;
        s.dc->PushAxisAlignedClip(D2D1::RectF(0, 0, 0, 0), D2D1_ANTIALIAS_MODE_ALIASED);
        s.host.Paint(s.painter, {0, 0, size.width / scale, size.height / scale}, s.theme);
        s.dc->PopAxisAlignedClip();
        s.controls_ready = true;
    }
    if (kind == GlassWidget::Menu || kind == GlassWidget::Tooltip) position /= scale;
    return s.controls->Paint(s.painter, s.theme, s.material, kind, ToDip(rect, scale), state,
                             {color.r, color.g, color.b, color.a}, position, stops, label);
}

bool PulseGlassStyle::DrawBackdrop(D2D1_RECT_F bounds) {
    if (!state_ || !state_->host_backdrop || bounds.right <= bounds.left || bounds.bottom <= bounds.top) return false;
    auto& s = *state_;
    PaintScope scope(s.painter, s.dc.Get(), s.scale);
    s.host.Paint(s.painter, ToDip(bounds, s.scale), s.theme);
    s.painted = true;
    return true;
}

bool PulseGlassStyle::Workspace() const noexcept { return Active(); }

bool PulseGlassStyle::Refracting() const noexcept {
    return state_ && state_->refracting;
}

bool PulseGlassStyle::Draw(GlassPart part, D2D1_RECT_F rect, bool hot, float alpha) {
    if (!state_ || alpha <= 0.0f) return false;
    auto& s = *state_;
    const lg::Rect box = ToDip(rect, s.scale);
    if (!(box.w >= 4.0f && box.h >= 4.0f)) return false;
    const Surface style = SurfaceFor(part);
    const float r = std::min(style.radius, 0.5f * std::min(box.w, box.h));
    const bool panel = part == GlassPart::Pane || part == GlassPart::Inspector;
    const bool selected = part == GlassPart::Selected || part == GlassPart::File;
    const bool dark = s.dark;
    const bool trim = s.existing_glass && panel;
    const float amount = std::clamp(alpha, 0.0f, 1.0f);
    const float weight = s.material.tint / 0.82f;
    const float color_alpha = amount * std::clamp((dark ? style.dark : style.light) * weight +
                                                   (hot ? 0.10f : 0.0f), 0.0f, 0.98f);
    using C = lg::Color;
    PaintScope scope(s.painter, s.dc.Get(), s.scale);
    if (!trim && part != GlassPart::File && part != GlassPart::Hover) {
        const lg::Rect shadow{box.x, box.y + 1.5f, box.w, box.h};
        s.painter.FillRoundedRect(shadow, r, C::Hex(0x102b51, amount * (dark ? 0.15f : 0.07f)));
    }
    if (s.painted && style.lens) {
        lg::GlassPaint glass;
        glass.shape = {box, r};
        glass.dark = dark;
        glass.alpha = amount;
        glass.material = s.material;
        if (panel) {
            // Use the rounded lens contour for the full panel and its rim.
            glass.material.tint *= 0.58f;
            glass.material.shadow = 0.28f;
            glass.rest_height = std::min(box.h, 56.0f);
        } else {
            glass.material.tint *= 0.41f;
            glass.material.shadow = 0.36f;
            glass.rest_height = std::min(box.h, 40.0f);
        }
        if (lg::PaintGlass(s.painter, s.owner, glass)) s.refracting = true;
    }
    if (!trim) {
        auto top = C::Hex(dark ? 0x243244u : 0xffffffu);
        auto bottom = C::Hex(dark ? 0x101926u : 0xf4f9ffu);
        const float a = s.painted && style.lens ? color_alpha * 0.83f : color_alpha;
        if (part == GlassPart::Hover && dark) {
            top = C::Hex(0xadcfff);
            bottom = C::Hex(0x639bde);
        }
        if (selected) {
            const float highlight = dark ? 0.24f : 0.68f;
            top = {std::lerp(s.accent.r, 1.0f, highlight), std::lerp(s.accent.g, 1.0f, highlight),
                   std::lerp(s.accent.b, 1.0f, highlight), 1.0f};
            bottom = s.accent;
        }
        top.a = a;
        bottom.a = a * (panel ? 0.96f : 0.81f);
        s.painter.FillRoundedRectLinear(box, r, top, bottom);
    }
    const float line = 1.0f / s.scale;
    const lg::Rect inset{box.x + line * 0.5f, box.y + line * 0.5f, box.w - line, box.h - line};
    const float rim = part == GlassPart::Hover ? amount * 0.42f : amount;
    s.painter.StrokeRoundedRect(inset, std::max(0.0f, r - line * 0.5f),
        C::Hex(0xffffff, rim * (dark ? 0.20f : 0.70f)), line);
    if (part != GlassPart::Hover) {
        s.painter.DrawInnerLight(box, r, C::Hex(0xffffff, amount * (dark ? 0.21f : 0.74f)),
                                 C::Hex(0x284f8e, amount * (dark ? 0.19f : 0.12f)));
    }
    return true;
}

} // namespace pulse::ui
#endif
