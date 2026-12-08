// weather_icons.cpp - Weather condition icons in the style of SF Symbols' multicolour set, as macOS
// Weather draws them: full round shapes (a fat crescent, puffy clouds on a capsule base, capsule sun
// rays), soft top-to-bottom gradients, and a thin cut-out gap where a cloud passes in front of the
// sun or moon, or a bolt drops out of a cloud, instead of shapes simply stacked on top of each other.
#include "host/render/widget_painters.h"

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <tuple>

namespace pulse::desktop::render {

WeatherGlyphKind WeatherGlyphFromWmo(int code, bool is_day) noexcept {
    using K = WeatherGlyphKind;
    if (code == 0) return is_day ? K::Sun : K::Moon;
    if (code <= 2) return is_day ? K::PartlyDay : K::PartlyNight;
    if (code == 3) return K::Cloud;
    if (code == 45 || code == 48) return K::Fog;
    if (code >= 51 && code <= 57) return K::Drizzle;
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return K::Rain;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return K::Snow;
    if (code >= 95) return K::Thunder;
    return K::Cloud;
}

namespace {

using Microsoft::WRL::ComPtr;
using WxIconKind = WeatherGlyphKind;

constexpr float kPi = 3.14159265358979323846f;

WxIconKind WxIconFromWmo(int code, bool is_day) noexcept { return WeatherGlyphFromWmo(code, is_day); }

D2D1_COLOR_F Hex(uint32_t rgb, float a = 1.0f) noexcept {
    return D2D1::ColorF(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a);
}

ComPtr<ID2D1Geometry> Combine(ID2D1Factory* f, ID2D1Geometry* a, ID2D1Geometry* b, D2D1_COMBINE_MODE mode) {
    if (!a) return b;
    if (!b) return a;
    ComPtr<ID2D1PathGeometry> out;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(f->CreatePathGeometry(&out)) || FAILED(out->Open(&sink))) return a;
    if (FAILED(a->CombineWithGeometry(b, mode, nullptr, sink.Get())) || FAILED(sink->Close())) return a;
    return out;
}

ComPtr<ID2D1Geometry> Circle(ID2D1Factory* f, float cx, float cy, float r) {
    ComPtr<ID2D1EllipseGeometry> g;
    f->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), &g);
    return g;
}

ComPtr<ID2D1Geometry> RoundRect(ID2D1Factory* f, const D2D1_RECT_F& r, float rad,
                                const D2D1_MATRIX_3X2_F* xf = nullptr) {
    ComPtr<ID2D1RoundedRectangleGeometry> g;
    if (FAILED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, rad, rad), &g))) return {};
    if (!xf) return g;
    ComPtr<ID2D1TransformedGeometry> t;
    if (FAILED(f->CreateTransformedGeometry(g.Get(), xf, &t))) return {};
    return t;
}

// cloud.fill: a small puff and a big puff over a capsule base. `grow` swells every part evenly, for
// the gap the cloud cuts into whatever sits behind it.
ComPtr<ID2D1Geometry> CloudGeometry(ID2D1Factory* f, float cx, float cy, float s, float grow = 0.0f) {
    auto base = RoundRect(f, D2D1::RectF(cx - 0.42f * s - grow, cy + 0.02f * s - grow, cx + 0.42f * s + grow,
                                         cy + 0.30f * s + grow),
                          0.14f * s + grow);
    auto g = Combine(f, Circle(f, cx - 0.17f * s, cy + 0.05f * s, 0.19f * s + grow).Get(),
                     Circle(f, cx + 0.07f * s, cy - 0.05f * s, 0.26f * s + grow).Get(), D2D1_COMBINE_MODE_UNION);
    return Combine(f, g.Get(), base.Get(), D2D1_COMBINE_MODE_UNION);
}

// sun.max.fill: a disc and eight capsule rays.
ComPtr<ID2D1Geometry> SunGeometry(ID2D1Factory* f, float cx, float cy, float s) {
    auto g = Circle(f, cx, cy, 0.215f * s);
    const float rw = 0.088f * s, r0 = 0.315f * s, r1 = 0.46f * s;
    for (int i = 0; i < 8; ++i) {
        const D2D1_MATRIX_3X2_F rot = D2D1::Matrix3x2F::Rotation(45.0f * static_cast<float>(i), D2D1::Point2F(cx, cy));
        g = Combine(f, g.Get(), RoundRect(f, D2D1::RectF(cx - rw * 0.5f, cy - r1, cx + rw * 0.5f, cy - r0), rw * 0.5f, &rot).Get(),
                    D2D1_COMBINE_MODE_UNION);
    }
    return g;
}

// moon.fill: a fat crescent opening to the upper right.
ComPtr<ID2D1Geometry> MoonGeometry(ID2D1Factory* f, float cx, float cy, float s) {
    return Combine(f, Circle(f, cx, cy, 0.34f * s).Get(), Circle(f, cx + 0.22f * s, cy - 0.18f * s, 0.285f * s).Get(),
                   D2D1_COMBINE_MODE_EXCLUDE);
}

// A four-point sparkle (the stars of moon.stars.fill): concave sides that meet in sharp points.
ComPtr<ID2D1Geometry> SparkleGeometry(ID2D1Factory* f, float cx, float cy, float r) {
    ComPtr<ID2D1PathGeometry> p;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(f->CreatePathGeometry(&p)) || FAILED(p->Open(&sk))) return {};
    const float k = r * 0.16f; // how far the sides bow in
    sk->BeginFigure(D2D1::Point2F(cx, cy - r), D2D1_FIGURE_BEGIN_FILLED);
    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx + k, cy - k), D2D1::Point2F(cx + r, cy)));
    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx + k, cy + k), D2D1::Point2F(cx, cy + r)));
    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx - k, cy + k), D2D1::Point2F(cx - r, cy)));
    sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(cx - k, cy - k), D2D1::Point2F(cx, cy - r)));
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    sk->Close();
    return p;
}

ComPtr<ID2D1Geometry> BoltGeometry(ID2D1Factory* f, float cx, float cy, float s) {
    ComPtr<ID2D1PathGeometry> p;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(f->CreatePathGeometry(&p)) || FAILED(p->Open(&sk))) return {};
    const D2D1_POINT_2F pts[] = {
        {cx + 0.05f * s, cy + 0.08f * s}, {cx - 0.13f * s, cy + 0.31f * s}, {cx - 0.01f * s, cy + 0.31f * s},
        {cx - 0.07f * s, cy + 0.49f * s}, {cx + 0.14f * s, cy + 0.24f * s}, {cx + 0.02f * s, cy + 0.24f * s},
    };
    sk->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    sk->AddLines(pts + 1, 5);
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    sk->Close();
    return p;
}

// The shape grown by `w` all round (its outline widened, merged back in): what a shape in front cuts
// out of the one behind it.
ComPtr<ID2D1Geometry> Grown(ID2D1Factory* f, ID2D1Geometry* g, float w, ID2D1StrokeStyle* round) {
    if (!g) return {};
    ComPtr<ID2D1PathGeometry> wide;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(f->CreatePathGeometry(&wide)) || FAILED(wide->Open(&sk))) return g;
    if (FAILED(g->Widen(w * 2.0f, round, nullptr, sk.Get())) || FAILED(sk->Close())) return g;
    return Combine(f, g, wide.Get(), D2D1_COMBINE_MODE_UNION);
}

struct Painter {
    ID2D1Factory* f;
    ID2D1DeviceContext* dc;
    ID2D1SolidColorBrush* solid;

    // Fills with a top-to-bottom gradient across the shape's own bounds.
    void Fill(ID2D1Geometry* g, D2D1_COLOR_F top, D2D1_COLOR_F bottom) const {
        if (!g) return;
        D2D1_RECT_F b{};
        if (FAILED(g->GetBounds(nullptr, &b)) || b.bottom <= b.top) return;
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, top}, {1.0f, bottom}};
        ComPtr<ID2D1GradientStopCollection> col;
        ComPtr<ID2D1LinearGradientBrush> lg;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &col)) &&
            SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, b.top), D2D1::Point2F(0.0f, b.bottom)), col.Get(), &lg))) {
            dc->FillGeometry(g, lg.Get());
            return;
        }
        solid->SetColor(top);
        dc->FillGeometry(g, solid);
    }

    // The sun's disc glows from a warm centre out to a deeper rim; the rays take the rim colour.
    void FillSun(ID2D1Geometry* g, float cx, float cy, float s, D2D1_COLOR_F core, D2D1_COLOR_F rim) const {
        if (!g) return;
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, core}, {0.42f, rim}, {1.0f, rim}};
        ComPtr<ID2D1GradientStopCollection> col;
        ComPtr<ID2D1RadialGradientBrush> rg;
        if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &col)) &&
            SUCCEEDED(dc->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx - 0.05f * s, cy - 0.06f * s), D2D1::Point2F(),
                                                    0.5f * s, 0.5f * s),
                col.Get(), &rg))) {
            dc->FillGeometry(g, rg.Get());
            return;
        }
        solid->SetColor(rim);
        dc->FillGeometry(g, solid);
    }
};

struct WxPalette {
    D2D1_COLOR_F sun_core, sun_rim, moon_top, moon_bottom, star, cloud_top, cloud_bottom, storm_top, storm_bottom,
        drop_top, drop_bottom, snow, bolt_top, bolt_bottom, fog;
};

WxPalette PaletteFor(bool light_ink) noexcept {
    if (light_ink) { // white ink: the icon sits on a dark or saturated sky
        return {Hex(0xFFEA6E), Hex(0xFFC21A), Hex(0xFFFFFF), Hex(0xDDE3F2), Hex(0xFFFFFF, 0.95f),
                Hex(0xFFFFFF), Hex(0xDCE4F2), Hex(0xEEF2F8), Hex(0xB4C2D8), Hex(0x7AD4FF), Hex(0x2FA2FF),
                Hex(0xFFFFFF), Hex(0xFFE45C), Hex(0xFFAE00), Hex(0xFFFFFF, 0.88f)};
    }
    return {Hex(0xFFD54A), Hex(0xFFA20A), Hex(0xA4B4DC), Hex(0x6C80B4), Hex(0x8C9DCA),
            Hex(0xCCD5E4), Hex(0x9AA9C3), Hex(0xAEBBD0), Hex(0x7A8AA6), Hex(0x55B8FF), Hex(0x0A7CFF),
            Hex(0x7FA8DC), Hex(0xFFD23F), Hex(0xFF9500), Hex(0x8E9BB2)};
}

} // namespace

void DrawTahoeWeatherIcon(ID2D1Factory* factory,
                          ID2D1DeviceContext* dc,
                          ID2D1SolidColorBrush* brush,
                          ID2D1StrokeStyle* round_stroke,
                          const D2D1_RECT_F& rect,
                          int wmo_code,
                          bool is_day,
                          bool dark_ink_light) {
    if (!factory || !dc || !brush) return;
    const float s = std::min(rect.right - rect.left, rect.bottom - rect.top);
    if (s <= 2.0f) return;
    const float cx = (rect.left + rect.right) * 0.5f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    const WxPalette pal = PaletteFor(dark_ink_light);
    const Painter paint{factory, dc, brush};
    ComPtr<ID2D1StrokeStyle> round;
    factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                           D2D1_LINE_JOIN_ROUND),
                               nullptr, 0, &round);
    ID2D1StrokeStyle* caps = round ? round.Get() : round_stroke;
    const float gap = std::max(0.9f, 0.05f * s); // the cut-out ring where one shape passes in front of another

    // Precipitation and fog hang under a cloud lifted into the top of the box.
    auto lines_under_cloud = [&](float x_step, auto&& draw_one) {
        for (int i = -1; i <= 1; ++i) draw_one(cx + static_cast<float>(i) * x_step, i);
    };

    switch (WxIconFromWmo(wmo_code, is_day)) {
    case WxIconKind::Sun:
        paint.FillSun(SunGeometry(factory, cx, cy, s).Get(), cx, cy, s, pal.sun_core, pal.sun_rim);
        break;
    case WxIconKind::Moon: {
        const float mx = cx - 0.07f * s, my = cy + 0.05f * s;
        paint.Fill(MoonGeometry(factory, mx, my, 0.96f * s).Get(), pal.moon_top, pal.moon_bottom);
        if (s >= 16.0f) { // moon.stars.fill: two sparkles where the crescent opens
            brush->SetColor(pal.star);
            if (auto a = SparkleGeometry(factory, cx + 0.27f * s, cy - 0.27f * s, 0.10f * s)) dc->FillGeometry(a.Get(), brush);
            if (auto b = SparkleGeometry(factory, cx + 0.39f * s, cy + 0.01f * s, 0.065f * s)) dc->FillGeometry(b.Get(), brush);
        }
        break;
    }
    case WxIconKind::PartlyDay:
    case WxIconKind::PartlyNight: {
        const bool day = WxIconFromWmo(wmo_code, is_day) == WxIconKind::PartlyDay;
        const float bx = cx - 0.15f * s, by = cy - 0.16f * s;
        const float ccx = cx + 0.08f * s, ccy = cy + 0.10f * s, cs = 0.80f * s;
        auto cloud = CloudGeometry(factory, ccx, ccy, cs);
        auto cut = CloudGeometry(factory, ccx, ccy, cs, gap);
        if (day) {
            auto sun = Combine(factory, SunGeometry(factory, bx, by, 0.72f * s).Get(), cut.Get(), D2D1_COMBINE_MODE_EXCLUDE);
            paint.FillSun(sun.Get(), bx, by, 0.72f * s, pal.sun_core, pal.sun_rim);
        } else {
            auto moon = Combine(factory, MoonGeometry(factory, bx + 0.02f * s, by + 0.02f * s, 0.74f * s).Get(), cut.Get(),
                                D2D1_COMBINE_MODE_EXCLUDE);
            paint.Fill(moon.Get(), pal.moon_top, pal.moon_bottom);
        }
        paint.Fill(cloud.Get(), pal.cloud_top, pal.cloud_bottom);
        break;
    }
    case WxIconKind::Cloud:
        paint.Fill(CloudGeometry(factory, cx, cy + 0.02f * s, s).Get(), pal.cloud_top, pal.cloud_bottom);
        break;
    case WxIconKind::Fog: {
        paint.Fill(CloudGeometry(factory, cx, cy - 0.13f * s, 0.86f * s).Get(), pal.cloud_top, pal.cloud_bottom);
        brush->SetColor(pal.fog);
        const float h = std::max(1.4f, 0.075f * s);
        for (const auto [x0, x1, y] : {std::tuple{-0.36f, 0.30f, 0.29f}, std::tuple{-0.24f, 0.38f, 0.42f}}) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + x0 * s, cy + y * s - h * 0.5f, cx + x1 * s,
                                                                   cy + y * s + h * 0.5f),
                                                       h * 0.5f, h * 0.5f),
                                     brush);
        }
        break;
    }
    case WxIconKind::Drizzle:
    case WxIconKind::Rain:
    case WxIconKind::Snow:
    case WxIconKind::Thunder: {
        const WxIconKind ic = WxIconFromWmo(wmo_code, is_day);
        const float ccy = cy - 0.15f * s;
        auto cloud = CloudGeometry(factory, cx, ccy, 0.90f * s);
        if (ic == WxIconKind::Thunder) {
            auto bolt = BoltGeometry(factory, cx, cy, s);
            // The bolt drops out of the cloud: it cuts a gap into the cloud's underside.
            auto cut_cloud = Combine(factory, cloud.Get(), Grown(factory, bolt.Get(), gap, caps).Get(),
                                     D2D1_COMBINE_MODE_EXCLUDE);
            paint.Fill(cut_cloud.Get(), pal.storm_top, pal.storm_bottom);
            paint.Fill(bolt.Get(), pal.bolt_top, pal.bolt_bottom);
            if (bolt && caps) { // soften the bolt's corners
                brush->SetColor(pal.bolt_top);
                dc->DrawGeometry(bolt.Get(), brush, std::max(0.6f, 0.03f * s), caps);
            }
            break;
        }
        paint.Fill(cloud.Get(), pal.cloud_top, pal.cloud_bottom);
        if (ic == WxIconKind::Rain) {
            const float w = std::max(1.3f, 0.085f * s);
            lines_under_cloud(0.19f * s, [&](float x, int) {
                const D2D1_GRADIENT_STOP st[] = {{0.0f, pal.drop_top}, {1.0f, pal.drop_bottom}};
                ComPtr<ID2D1GradientStopCollection> col;
                ComPtr<ID2D1LinearGradientBrush> lg;
                const D2D1_POINT_2F a{x + 0.045f * s, cy + 0.21f * s}, b{x - 0.045f * s, cy + 0.40f * s};
                if (SUCCEEDED(dc->CreateGradientStopCollection(st, 2, &col)) &&
                    SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), col.Get(), &lg))) {
                    dc->DrawLine(a, b, lg.Get(), w, caps);
                } else {
                    brush->SetColor(pal.drop_bottom);
                    dc->DrawLine(a, b, brush, w, caps);
                }
            });
        } else if (ic == WxIconKind::Drizzle) {
            brush->SetColor(pal.drop_bottom);
            const float r = std::max(0.85f, 0.05f * s);
            lines_under_cloud(0.19f * s, [&](float x, int) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.03f * s, cy + 0.24f * s), r, r), brush);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x - 0.03f * s, cy + 0.38f * s), r, r), brush);
            });
        } else {
            brush->SetColor(pal.snow);
            if (s >= 26.0f) { // six-armed flakes once there is room for them
                const float arm = 0.07f * s, w = std::max(1.0f, 0.04f * s);
                lines_under_cloud(0.20f * s, [&](float x, int i) {
                    const float y = cy + (i == 0 ? 0.36f : 0.27f) * s;
                    for (int k = 0; k < 3; ++k) {
                        const float a = kPi / 2.0f + static_cast<float>(k) * kPi / 3.0f;
                        const float dx = std::cos(a) * arm, dy = std::sin(a) * arm;
                        dc->DrawLine(D2D1::Point2F(x - dx, y - dy), D2D1::Point2F(x + dx, y + dy), brush, w, caps);
                    }
                });
            } else {
                const float r = std::max(1.0f, 0.062f * s);
                lines_under_cloud(0.19f * s, [&](float x, int i) {
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy + (i == 0 ? 0.37f : 0.28f) * s), r, r), brush);
                });
            }
        }
        break;
    }
    }
}

} // namespace pulse::desktop::render
