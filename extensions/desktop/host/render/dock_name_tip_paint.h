#pragma once

#include <algorithm>
#include <d2d1.h>
#include <wrl/client.h>
#include <cstdint>

namespace pulse::desktop::render {

inline constexpr float kDockTipHeight = 24.f;
inline float DockNameTipWidth(float text_w, float canvas_w) noexcept {
    return std::clamp(text_w + 22.f, 44.f, std::clamp(canvas_w - 16.f, 44.f, 220.f));
}

inline float DockNameTipNotch(float offset, float span, uint8_t position) noexcept {
    const float inset = position ? 7.f : kDockTipHeight * 0.48f + 4.f;
    return std::clamp(offset, inset, span - inset);
}

// The desktop image export and the live hit-transparent popup share the exact bubble outline.
inline D2D1_RECT_F DockNameTipBody(float cx, float cy, float size, float canvas_w, float canvas_h,
                                   uint8_t dock_position, float text_w) noexcept {
    const float tip_w = DockNameTipWidth(text_w, canvas_w);
    const float tip_h = kDockTipHeight;
    float tip_left = 0.0f, tip_top = 0.0f, tip_right = 0.0f, tip_bottom = 0.0f;
    if (dock_position == 1) {
        // Left Dock: tooltip pops cleanly to the right of the hovered icon
        const float icon_right = cx + size * 0.5f;
        tip_left = std::clamp(icon_right + 12.0f, 8.0f, std::max(8.0f, canvas_w - tip_w - 8.0f));
        tip_right = tip_left + tip_w;
        tip_top = std::clamp(cy - tip_h * 0.5f, 8.0f, std::max(8.0f, canvas_h - tip_h - 8.0f));
        tip_bottom = tip_top + tip_h;
    } else if (dock_position == 2) {
        // Right Dock: tooltip pops cleanly to the left of the hovered icon
        const float icon_left = cx - size * 0.5f;
        tip_right = std::clamp(icon_left - 12.0f, tip_w + 8.0f, std::max(tip_w + 8.0f, canvas_w - 8.0f));
        tip_left = tip_right - tip_w;
        tip_top = std::clamp(cy - tip_h * 0.5f, 8.0f, std::max(8.0f, canvas_h - tip_h - 8.0f));
        tip_bottom = tip_top + tip_h;
    } else {
        // Bottom Dock: tooltip floats centered above the hovered icon
        const float icon_top = cy - size * 0.5f;
        tip_bottom = std::max(tip_h + 3.0f, icon_top - 12.0f);
        tip_top = tip_bottom - tip_h;
        tip_left = std::clamp(cx - tip_w * 0.5f, 8.0f, std::max(8.0f, canvas_w - tip_w - 8.0f));
        tip_right = tip_left + tip_w;
    }

    return {tip_left, tip_top, tip_right, tip_bottom};
}

inline void PaintDockNameTipBody(ID2D1Factory* factory, ID2D1RenderTarget* dc, ID2D1SolidColorBrush* br,
                                 const D2D1_RECT_F& body, float cx, float cy, uint8_t dock_position,
                                 float a) noexcept {
    using Microsoft::WRL::ComPtr;
    const float tip_left = body.left, tip_top = body.top, tip_right = body.right, tip_bottom = body.bottom;
    const float tip_rad = (tip_bottom - tip_top) * 0.48f;
    constexpr float arrow_h = 5.5f;
    // One outline for capsule + pointer notch: filling the pieces separately overlapped two translucent
    // fills (dark seam at the notch base) and the hairline crossed the notch.
    const D2D1_ROUNDED_RECT capsule =
        D2D1::RoundedRect(D2D1::RectF(tip_left, tip_top, tip_right, tip_bottom), tip_rad, tip_rad);
    ComPtr<ID2D1Geometry> shape;
    if (factory) {
        ComPtr<ID2D1RoundedRectangleGeometry> rr;
        ComPtr<ID2D1PathGeometry> tri;
        if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(capsule, &rr)) && rr &&
            SUCCEEDED(factory->CreatePathGeometry(&tri)) && tri) {
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(tri->Open(&sk)) && sk) {
                // The notch base sits 3 DIP inside the capsule so the union has no hairline gap.
                if (dock_position == 1) {
                    const float ay = tip_top + DockNameTipNotch(cy - tip_top, tip_bottom - tip_top, dock_position);
                    sk->BeginFigure(D2D1::Point2F(tip_left + 3.0f, ay - 5.5f), D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine(D2D1::Point2F(tip_left + 3.0f, ay + 5.5f));
                    sk->AddLine(D2D1::Point2F(tip_left - arrow_h, ay));
                } else if (dock_position == 2) {
                    const float ay = tip_top + DockNameTipNotch(cy - tip_top, tip_bottom - tip_top, dock_position);
                    sk->BeginFigure(D2D1::Point2F(tip_right - 3.0f, ay - 5.5f), D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine(D2D1::Point2F(tip_right - 3.0f, ay + 5.5f));
                    sk->AddLine(D2D1::Point2F(tip_right + arrow_h, ay));
                } else {
                    const float arrow_x = tip_left + DockNameTipNotch(cx - tip_left, tip_right - tip_left, dock_position);
                    sk->BeginFigure(D2D1::Point2F(arrow_x - 5.5f, tip_bottom - 3.0f), D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine(D2D1::Point2F(arrow_x + 5.5f, tip_bottom - 3.0f));
                    sk->AddLine(D2D1::Point2F(arrow_x, tip_bottom + arrow_h));
                }
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (SUCCEEDED(sk->Close())) {
                    ComPtr<ID2D1PathGeometry> merged;
                    ComPtr<ID2D1GeometrySink> msk;
                    if (SUCCEEDED(factory->CreatePathGeometry(&merged)) && merged &&
                        SUCCEEDED(merged->Open(&msk)) && msk &&
                        SUCCEEDED(rr->CombineWithGeometry(tri.Get(), D2D1_COMBINE_MODE_UNION, nullptr, msk.Get())) &&
                        SUCCEEDED(msk->Close())) {
                        shape = merged;
                    }
                }
            }
        }
        if (!shape && rr) shape = rr;
    }

    // Soft ambient shadow: a few faint, widening strokes of the same outline nudged 1 DIP down
    // fade out over ~4.5 DIP instead of the old hard-edged offset slab.
    if (shape) {
        D2D1_MATRIX_3X2_F saved{};
        dc->GetTransform(&saved);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, 1.0f) * saved);
        static constexpr float kShadowWidth[] = {9.0f, 6.5f, 4.0f, 2.0f};
        for (const float w : kShadowWidth) {
            br->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.035f * a));
            dc->DrawGeometry(shape.Get(), br, w);
        }
        dc->SetTransform(saved);
    }

    // Dark frosted glass tooltip pill (exact liquid_dock.cpp:1560), notch included.
    br->SetColor(D2D1::ColorF(0.09f, 0.10f, 0.14f, 0.84f * a));
    if (shape) {
        dc->FillGeometry(shape.Get(), br);
    } else {
        dc->FillRoundedRectangle(capsule, br);
    }

    // Specular hairline that follows the notch instead of cutting across it.
    br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * a));
    if (shape) {
        dc->DrawGeometry(shape.Get(), br, 0.75f);
    } else {
        dc->DrawRoundedRectangle(capsule, br, 0.75f);
    }
}

} // namespace pulse::desktop::render
