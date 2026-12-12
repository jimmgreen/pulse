#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <d2d1.h>
#include <initializer_list>
#include <numbers>
#include <string_view>
#include <vector>
#include <wrl/client.h>

namespace pulse::preview::presentation_geometry {

using Microsoft::WRL::ComPtr;

enum class Shape {
    Rectangle, Rounded, Ellipse, Line, Capsule, Triangle, RightTriangle, Diamond, Pentagon, Hexagon,
    Octagon, Parallelogram, Trapezoid, Chevron, HomePlate, Plus, Heart, Ring, Left, Right, Up, Down,
    LeftRight, UpDown, Star4, Star5, Star6, Star8, Star10, Star12, Star16
};

inline Shape Preset(std::wstring_view name, Shape fallback) {
    struct Entry { std::wstring_view name; Shape shape; };
    static constexpr Entry presets[] = {
        {L"rect", Shape::Rectangle}, {L"roundRect", Shape::Rounded}, {L"ellipse", Shape::Ellipse},
        {L"line", Shape::Line}, {L"straightConnector1", Shape::Line}, {L"triangle", Shape::Triangle},
        {L"rtTriangle", Shape::RightTriangle}, {L"diamond", Shape::Diamond}, {L"pentagon", Shape::Pentagon},
        {L"hexagon", Shape::Hexagon}, {L"octagon", Shape::Octagon}, {L"parallelogram", Shape::Parallelogram},
        {L"trapezoid", Shape::Trapezoid}, {L"chevron", Shape::Chevron}, {L"homePlate", Shape::HomePlate},
        {L"plus", Shape::Plus}, {L"heart", Shape::Heart}, {L"donut", Shape::Ring},
        {L"rightArrow", Shape::Right}, {L"leftArrow", Shape::Left}, {L"upArrow", Shape::Up},
        {L"downArrow", Shape::Down}, {L"leftRightArrow", Shape::LeftRight}, {L"upDownArrow", Shape::UpDown},
        {L"star4", Shape::Star4}, {L"star5", Shape::Star5}, {L"star6", Shape::Star6},
        {L"star8", Shape::Star8}, {L"star10", Shape::Star10}, {L"star12", Shape::Star12},
        {L"star16", Shape::Star16}, {L"flowChartDecision", Shape::Diamond},
        {L"flowChartTerminator", Shape::Capsule}, {L"flowChartInputOutput", Shape::Parallelogram},
        {L"flowChartConnector", Shape::Ellipse}, {L"flowChartPreparation", Shape::Hexagon}
    };
    for (const auto& entry : presets) if (entry.name == name) return entry.shape;
    return fallback;
}

// The same local geometry is used for vector outlines and image clipping.
// Rotation, reflection and group transforms are applied by the render target.
inline ComPtr<ID2D1Geometry> Outline(ID2D1Factory* factory, Shape shape, D2D1_RECT_F r) {
    const float w = r.right - r.left, h = r.bottom - r.top;
    if (!factory || w <= 0 || h <= 0 || shape == Shape::Rectangle || shape == Shape::Line) return {};
    const float short_side = (std::min)(w, h);
    auto xy = [&](float x, float y) { return D2D1::Point2F(r.left + x * w, r.top + y * h); };
    if (shape == Shape::Rounded || shape == Shape::Capsule) {
        const float radius = shape == Shape::Capsule ? short_side / 2 : short_side / 6;
        ComPtr<ID2D1RoundedRectangleGeometry> rounded;
        factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, radius, radius), &rounded);
        return rounded;
    }
    if (shape == Shape::Ellipse || shape == Shape::Ring) {
        ComPtr<ID2D1EllipseGeometry> outer, inner;
        if (FAILED(factory->CreateEllipseGeometry(D2D1::Ellipse(xy(.5f, .5f), w / 2, h / 2), &outer))) return {};
        if (shape == Shape::Ellipse) return outer;
        if (FAILED(factory->CreateEllipseGeometry(D2D1::Ellipse(xy(.5f, .5f),
                w / 2 - short_side / 4, h / 2 - short_side / 4), &inner))) return {};
        ID2D1Geometry* paths[] = {outer.Get(), inner.Get()};
        ComPtr<ID2D1GeometryGroup> group;
        factory->CreateGeometryGroup(D2D1_FILL_MODE_ALTERNATE, paths, 2, &group);
        return group;
    }

    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return {};
    auto polygon = [&](std::initializer_list<D2D1_POINT_2F> vertices) {
        bool first = true;
        for (auto p : vertices) {
            if (shape == Shape::Left) p.x = 1 - p.x;
            else if (shape == Shape::Up) p = {p.y, 1 - p.x};
            else if (shape == Shape::Down || shape == Shape::UpDown) std::swap(p.x, p.y);
            if (first) sink->BeginFigure(xy(p.x, p.y), D2D1_FIGURE_BEGIN_FILLED);
            else sink->AddLine(xy(p.x, p.y));
            first = false;
        }
    };
    const float dx = short_side / w, dy = short_side / h;
    switch (shape) {
    case Shape::Triangle: polygon({{.5f, 0}, {1, 1}, {0, 1}}); break;
    case Shape::RightTriangle: polygon({{0, 0}, {1, 1}, {0, 1}}); break;
    case Shape::Diamond: polygon({{.5f, 0}, {1, .5f}, {.5f, 1}, {0, .5f}}); break;
    case Shape::Pentagon: polygon({{.5f, 0}, {1, .382f}, {.809f, 1}, {.191f, 1}, {0, .382f}}); break;
    case Shape::Hexagon: {
        const float a = dx * .25f;
        polygon({{a, 0}, {1 - a, 0}, {1, .5f}, {1 - a, 1}, {a, 1}, {0, .5f}});
        break;
    }
    case Shape::Octagon: {
        const float a = dx * .2929f, b = dy * .2929f;
        polygon({{a, 0}, {1 - a, 0}, {1, b}, {1, 1 - b}, {1 - a, 1}, {a, 1}, {0, 1 - b}, {0, b}});
        break;
    }
    case Shape::Parallelogram: polygon({{dx / 4, 0}, {1, 0}, {1 - dx / 4, 1}, {0, 1}}); break;
    case Shape::Trapezoid: polygon({{dx / 4, 0}, {1 - dx / 4, 0}, {1, 1}, {0, 1}}); break;
    case Shape::Chevron: polygon({{0, 0}, {1 - dx / 2, 0}, {1, .5f}, {1 - dx / 2, 1}, {0, 1}, {dx / 2, .5f}}); break;
    case Shape::HomePlate: polygon({{0, 0}, {1 - dx / 2, 0}, {1, .5f}, {1 - dx / 2, 1}, {0, 1}}); break;
    case Shape::Plus: {
        const float a = dx / 4, b = dy / 4;
        polygon({{a, 0}, {1 - a, 0}, {1 - a, b}, {1, b}, {1, 1 - b}, {1 - a, 1 - b},
                 {1 - a, 1}, {a, 1}, {a, 1 - b}, {0, 1 - b}, {0, b}, {a, b}});
        break;
    }
    case Shape::Left: case Shape::Right: case Shape::Up: case Shape::Down: {
        const float a = 1 - (shape == Shape::Up || shape == Shape::Down ? dy : dx) / 2;
        polygon({{0, .25f}, {a, .25f}, {a, 0}, {1, .5f}, {a, 1}, {a, .75f}, {0, .75f}});
        break;
    }
    case Shape::LeftRight: case Shape::UpDown: {
        const float a = (shape == Shape::UpDown ? dy : dx) * .35f;
        polygon({{0, .5f}, {a, 0}, {a, .25f}, {1 - a, .25f}, {1 - a, 0}, {1, .5f},
                 {1 - a, 1}, {1 - a, .75f}, {a, .75f}, {a, 1}});
        break;
    }
    case Shape::Heart: {
        // DrawingML defines two mirrored cubic curves with controls outside the box.
        constexpr float dx1 = 49.f / 48, dx2 = 10.f / 48;
        sink->BeginFigure(xy(.5f, .25f), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddBezier(D2D1::BezierSegment(xy(.5f + dx2, -1.f / 3), xy(.5f + dx1, .25f), xy(.5f, 1)));
        sink->AddBezier(D2D1::BezierSegment(xy(.5f - dx1, .25f), xy(.5f - dx2, -1.f / 3), xy(.5f, .25f)));
        break;
    }
    case Shape::Star4: case Shape::Star5: case Shape::Star6: case Shape::Star8:
    case Shape::Star10: case Shape::Star12: case Shape::Star16: {
        constexpr int counts[] = {4, 5, 6, 8, 10, 12, 16};
        const int points = counts[static_cast<int>(shape) - static_cast<int>(Shape::Star4)];
        const float inner = points <= 5 ? .382f : .62f;
        const float step = std::numbers::pi_v<float> / static_cast<float>(points);
        const float x_scale = points % 4 ? std::cos(step * (points % 2 ? .5f : 1.f)) : 1.f;
        const float bottom = points % 2 ? std::cos(step) : 1.f;
        sink->BeginFigure(xy(.5f, 0), D2D1_FIGURE_BEGIN_FILLED);
        for (int i = 1; i < points * 2; ++i) {
            const float t = static_cast<float>(i) * step, radius = i % 2 ? inner : 1.f;
            sink->AddLine(xy(.5f + .5f * radius * std::sin(t) / x_scale, (1 - radius * std::cos(t)) / (1 + bottom)));
        }
        break;
    }
    default: return {};
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return {};
    return path;
}

struct GradientStop {
    uint32_t rgb = 0;
    float position = 0, opacity = 1, tint = 0, shade = 1;
};

struct Gradient {
    static constexpr size_t kLimit = 32;
    std::vector<GradientStop> stops;
    float angle = 0, cx = 0.5f, cy = 0.5f;
    bool scaled = false, radial = false;

    static float Linear(float c) {
        return c <= .04045f ? c / 12.92f : std::pow((c + .055f) / 1.055f, 2.4f);
    }
    static float Srgb(float c) {
        return c <= .0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.f / 2.4f) - .055f;
    }

    ComPtr<ID2D1Brush> Brush(ID2D1RenderTarget* rt, const D2D1_RECT_F& box, auto resolve) const {
        const float w = box.right - box.left, h = box.bottom - box.top;
        if (stops.size() < 2 || stops.size() > kLimit || w <= 0 || h <= 0) return {};
        // Approximate Office's eased linear-light ramp in sRGB. Sample only
        // between explicit stops, retaining duplicates for sharp transitions.
        constexpr UINT32 samples = 16;
        std::array<D2D1_GRADIENT_STOP, kLimit + samples> colors{};
        UINT32 count = 0;
        for (const auto& src : stops) {
            if (!(src.position >= 0 && src.position <= 1) ||
                (count && src.position < colors[count - 1].position)) return {};
            auto color = D2D1::ColorF(resolve(src.rgb), src.opacity);
            for (auto* channel : {&color.r, &color.g, &color.b})
                *channel = *channel * src.shade * (1 - src.tint) + src.tint;
            if (count > 0) {
                const auto& prev = colors[count - 1];
                const float span = src.position - prev.position;
                // The spans sum to at most one. Each gets fewer than span*samples extra stops.
                const int steps = static_cast<int>(std::ceil(span * samples));
                if (steps > 1) {
                    const auto& a = prev.color;
                    const float r = Linear(a.r), g = Linear(a.g), b = Linear(a.b);
                    const float dr = Linear(color.r) - r, dg = Linear(color.g) - g, db = Linear(color.b) - b;
                    for (int i = 1; i < steps; ++i) {
                        const float t = static_cast<float>(i) / static_cast<float>(steps);
                        const float mix = t * t * (3 - 2 * t);
                        colors[count++] = {prev.position + t * span,
                            D2D1::ColorF(Srgb(r + mix * dr), Srgb(g + mix * dg), Srgb(b + mix * db),
                                         a.a + t * (color.a - a.a))};
                    }
                }
            }
            colors[count++] = {src.position, color};
        }
        ComPtr<ID2D1GradientStopCollection> collection;
        if (FAILED(rt->CreateGradientStopCollection(colors.data(), count,
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &collection))) return {};
        const auto center = D2D1::Point2F(box.left + w * cx, box.top + h * cy);
        if (radial) {
            const auto props = D2D1::RadialGradientBrushProperties(center, D2D1::Point2F(),
                w * (std::max)(cx, 1 - cx), h * (std::max)(cy, 1 - cy));
            ComPtr<ID2D1RadialGradientBrush> brush;
            rt->CreateRadialGradientBrush(props, collection.Get(), &brush);
            return brush;
        }
        const float t = angle * (std::numbers::pi_v<float> / 180.0f);
        float x = std::cos(t), y = std::sin(t);
        if (scaled) {
            const float length = std::hypot(x * w, y * h);
            if (!(length > 0) || !std::isfinite(length)) return {};
            x *= w / length;
            y *= h / length;
        }
        const float half = (w * std::abs(x) + h * std::abs(y)) * .5f;
        auto props = D2D1::LinearGradientBrushProperties(D2D1::Point2F(center.x - x * half, center.y - y * half),
                                                        D2D1::Point2F(center.x + x * half, center.y + y * half));
        ComPtr<ID2D1LinearGradientBrush> brush;
        rt->CreateLinearGradientBrush(props, collection.Get(), &brush);
        return brush;
    }
};

} // namespace pulse::preview::presentation_geometry
