#pragma once
#include "FluentTokens.h"
#include "theme_look.h"
#include "pulse_glass_style.h"
#include <d2d1_1.h>
#include <wrl/client.h>
#include <algorithm>

namespace pulse::ui {
// Shared by the main file pane and file picker. Brushes live for one draw pass.
class FileItemSelectionPainter {
public:
    FileItemSelectionPainter(ID2D1DeviceContext* dc, const Theme& theme, float scale,
                             bool active, bool high_contrast, bool outline,
                             bool split_mode = false, PulseGlassStyle* glass = nullptr, bool icon_grid = false)
        : dc_(dc), theme_(theme), glass_(high_contrast ? nullptr : glass), scale_(scale), active_(active),
          outline_(split_mode ? (active || high_contrast) : outline),
          split_mode_(split_mode), glass_grid_(icon_grid && glass_ && glass_->Active()),
          style_(high_contrast ? LookSelection::Bar : CurrentLookSelection()) {
        const bool dark = 0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f;
        const D2D1_COLOR_F accent_ink = (!high_contrast && dark)
            ? MixColor(theme.accent, HexColor(0xFFFFFF), 0.28f) : theme.accent;
        const D2D1_COLOR_F fill_color = split_mode && !high_contrast
            ? (active ? WithAlpha(accent_ink, dark ? 0.22f : 0.13f)
                      : (dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.075f)
                              : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f)))
            : (active ? theme.fill_selected : theme.fill_selected_inactive);
        const D2D1_COLOR_F stroke_color = split_mode && !high_contrast
            ? WithAlpha(accent_ink, dark ? 0.38f : 0.28f)
            : (active ? theme.list_selected_outline : WithAlpha(theme.text, 0.30f));
        dc_->CreateSolidColorBrush(fill_color, &fill_);
        dc_->CreateSolidColorBrush(split_mode ? accent_ink : theme.accent, &accent_);
        dc_->CreateSolidColorBrush(stroke_color, &outline_brush_);
        dc_->CreateSolidColorBrush(theme.fill_hover, &hover_);
        // 选中样式 描边: an accent ring instead of the fill (dimmed while inactive).
        if (style_ == LookSelection::Outline) {
            dc_->CreateSolidColorBrush(active ? WithAlpha(accent_ink, 0.85f) : WithAlpha(theme.text, 0.30f), &ring_);
            // The ring stands on a faint accent ground, as the 效果图 draws 描边.
            dc_->CreateSolidColorBrush(active ? WithAlpha(accent_ink, dark ? 0.12f : 0.08f)
                                              : WithAlpha(theme.text, dark ? 0.06f : 0.04f), &ring_fill_);
        }
        if (active && !high_contrast && !split_mode && style_ == LookSelection::Bar && !(glass_ && glass_->Active())) {
            const D2D1_GRADIENT_STOP stops[] = {{0, theme.list_selected_start}, {1, theme.list_selected_end}};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
            if (SUCCEEDED(dc_->CreateGradientStopCollection(stops, 2, &collection)))
                dc_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {1, 0}), collection.Get(), &gradient_);
        }
    }
    D2D1_RECT_F Bounds(D2D1_RECT_F cell) const noexcept {
        // A grid photo starts 4 DIP inside its tile. Leave a little room
        // around the artwork for the rim without changing its size or target.
        const float dx = (glass_grid_ ? 1.0f : 4.0f) * scale_;
        return {cell.left + dx, cell.top + scale_,
                (std::max)(cell.left + dx, cell.right - dx),
                (std::max)(cell.top + scale_, cell.bottom - scale_)};
    }
    // Match the interior of Selected(), including the horizontal gradient.
    D2D1_COLOR_F SelectionFillAt(D2D1_RECT_F cell, float x) const noexcept {
        if (ring_ && ring_fill_) return ring_fill_->GetColor();
        if (!gradient_) return fill_ ? fill_->GetColor() : D2D1_COLOR_F{};
        const auto sel = Bounds(cell);
        const float t = std::clamp((x - sel.left) / (std::max)(1.f, sel.right - sel.left), 0.f, 1.f);
        const auto a = theme_.list_selected_start, b = theme_.list_selected_end;
        return WithAlpha(MixColor(a, b, t), a.a + (b.a - a.a) * t);
    }
    // The spring already targets the inset selection bounds. Never inset its
    // sample a second time or let a hover shadow bleed into adjacent rows.
    void HoverPlate(D2D1_RECT_F plate) const {
        if (glass_ && glass_->Draw(GlassPart::Hover, plate, true)) return;
        const float radius = theme_.radius_control * scale_;
        if (hover_) dc_->FillRoundedRectangle(D2D1::RoundedRect(plate, radius, radius), hover_.Get());
    }
    // bar: the accent bar at the left edge (off where an item check box marks the row).
    void Selected(D2D1_RECT_F cell, bool bar = true) const {
        const auto sel = Bounds(cell);
        const bool liquid = glass_ && glass_->Active();
        const float radius = liquid ? (std::min)({17.0f * scale_, 0.5f * (sel.bottom - sel.top), 0.5f * (sel.right - sel.left)})
                                    : (split_mode_ ? 6.0f : theme_.radius_control) * scale_;
        const auto rr = D2D1::RoundedRect(sel, radius, radius);
        if (style_ == LookSelection::Outline && ring_) {
            if (ring_fill_) dc_->FillRoundedRectangle(rr, ring_fill_.Get());
            const float half = 0.75f * scale_;
            const float in_r = (std::max)(0.0f, radius - half);
            dc_->DrawRoundedRectangle(D2D1::RoundedRect({sel.left + half, sel.top + half,
                sel.right - half, sel.bottom - half}, in_r, in_r), ring_.Get(), 1.5f * scale_);
            return;
        }
        if (style_ == LookSelection::Fill) bar = false;
        const bool glass = glass_ && (active_ ? glass_->Draw(GlassPart::File, sel)
                                             : glass_->Draw(GlassPart::Hover, sel));
        if (!glass) {
            if (gradient_) {
                gradient_->SetStartPoint({sel.left, 0}); gradient_->SetEndPoint({sel.right, 0});
                dc_->FillRoundedRectangle(rr, gradient_.Get());
            } else if (fill_) dc_->FillRoundedRectangle(rr, fill_.Get());
        }
        if (outline_ && outline_brush_ && sel.right - sel.left > 2 * scale_) {
            const float half = 0.5f * scale_;
            const float in_r = (std::max)(0.0f, radius - half);
            dc_->DrawRoundedRectangle(D2D1::RoundedRect({sel.left + half, sel.top + half,
                sel.right - half, sel.bottom - half}, in_r, in_r), outline_brush_.Get(), scale_);
        }
        if (bar && active_ && accent_) {
            // The glass selection still honours Bar vs Fill. Keep the mark
            // short, centred and inside the leading edge of the curved lens.
            if (glass) {
                const float h = (std::min)(14.0f * scale_, (sel.bottom - sel.top) * 0.36f);
                const float y = (sel.top + sel.bottom - h) * 0.5f;
                const float x = sel.left + (glass_grid_ ? 0.5f : 3.0f) * scale_;   // 圆弧内侧，又不碰展开箭头
                if (sel.right - sel.left > 8.0f * scale_)
                    dc_->FillRoundedRectangle(D2D1::RoundedRect({x, y, x + 2.0f * scale_, y + h},
                        scale_, scale_), accent_.Get());
                return;
            }
            if (split_mode_) {
                const float height = (std::max)(8.0f * scale_, sel.bottom - sel.top - 12.0f * scale_);
                const float y = (sel.top + sel.bottom - height) * 0.5f;
                dc_->FillRoundedRectangle(D2D1::RoundedRect({sel.left + 0.5f * scale_, y,
                    sel.left + 3.5f * scale_, y + height}, 1.5f * scale_, 1.5f * scale_), accent_.Get());
            } else {
                const float height = (std::min)(18 * scale_, (std::max)(0.0f, sel.bottom - sel.top - 8 * scale_));
                const float y = (sel.top + sel.bottom - height) * 0.5f;
                dc_->FillRoundedRectangle(D2D1::RoundedRect({sel.left + scale_, y,
                    sel.left + 3 * scale_, y + height}, scale_, scale_), accent_.Get());
            }
        }
    }
private:
    ID2D1DeviceContext* dc_;
    const Theme& theme_;
    PulseGlassStyle* glass_;
    float scale_;
    bool active_, outline_, split_mode_ = false, glass_grid_ = false;
    LookSelection style_ = LookSelection::Bar;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> fill_, accent_, outline_brush_, hover_, ring_, ring_fill_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradient_;
};
}
