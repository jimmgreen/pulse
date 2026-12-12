#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <d2d1_1.h>
#include <string_view>
#include <wrl/client.h>

namespace pulse::ui::office {

inline bool Connector(std::wstring_view kind) {
    return kind == L"line" || (kind.size() == 14 && kind.starts_with(L"bentConnector") &&
           kind.back() >= L'2' && kind.back() <= L'5') ||
           (kind.size() == 16 && kind.starts_with(L"curvedConnector") && kind.back() >= L'2' && kind.back() <= L'5');
}

inline bool Shape(std::wstring_view kind) {
    return Connector(kind) || kind == L"rect" || kind == L"roundRect" || kind == L"ellipse" ||
           kind == L"triangle" || kind == L"rtTriangle" || kind == L"diamond" || kind == L"hexagon" ||
           kind == L"parallelogram" || kind == L"chevron" || kind == L"rightArrow" || kind == L"leftArrow" ||
           kind == L"upArrow" || kind == L"downArrow" || kind == L"leftRightArrow" || kind == L"upDownArrow";
}

inline void DrawShape(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, std::wstring_view kind,
                      D2D1_RECT_F box, unsigned flags, float weight, const D2D1_COLOR_F& fill,
                      const D2D1_COLOR_F& stroke) {
    const float w = box.right - box.left, h = box.bottom - box.top;
    if (w < 0 || h < 0 || (w == 0 && h == 0)) return;
    const auto point = [&](float x, float y) {
        return D2D1::Point2F(box.left + w * (flags & 1 ? 1 - x : x), box.top + h * (flags & 2 ? 1 - y : y));
    };
    if (kind == L"rect" || kind == L"roundRect" || kind == L"ellipse") {
        const float r = kind == L"roundRect" ? (std::min)(w, h) / 6 : 0;
        const auto rounded = D2D1::RoundedRect(box, r, r);
        const auto ellipse = D2D1::Ellipse(point(.5f, .5f), w / 2, h / 2);
        if (fill.a > 0) {
            brush->SetColor(fill);
            if (kind == L"ellipse") dc->FillEllipse(ellipse, brush);
            else dc->FillRoundedRectangle(rounded, brush);
        }
        if (stroke.a > 0) {
            brush->SetColor(stroke);
            if (kind == L"ellipse") dc->DrawEllipse(ellipse, brush, weight);
            else dc->DrawRoundedRectangle(rounded, brush, weight);
        }
        return;
    }
    Microsoft::WRL::ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;
    const auto path = [&](bool close, const auto& emit) {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> shape;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&shape)) || FAILED(shape->Open(&sink))) return;
        emit(sink.Get());
        sink->EndFigure(close ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) return;
        if (close && fill.a > 0) {
            brush->SetColor(fill);
            dc->FillGeometry(shape.Get(), brush);
        }
        if (stroke.a > 0) {
            brush->SetColor(stroke);
            dc->DrawGeometry(shape.Get(), brush, weight);
        }
    };
    if (Connector(kind)) {
        std::array<D2D1_POINT_2F, 6> p{};
        size_t n = 0;
        const auto add = [&](float x, float y) {
            const auto a = point(x, y);
            if (!n || p[n - 1].x != a.x || p[n - 1].y != a.y) p[n++] = a;
        };
        add(0, 0);
        if (kind != L"line" && w > 0 && h > 0) {
            switch (kind.back()) {
            case L'2': add(1, 0); break;
            case L'3': add(.5f, 0); add(.5f, 1); break;
            case L'4': add(.5f, 0); add(.5f, .5f); add(1, .5f); break;
            case L'5': add(.25f, 0); add(.25f, .5f); add(.75f, .5f); add(.75f, 1); break;
            }
        }
        add(1, 1);
        if (n < 2) return;
        path(false, [&](ID2D1GeometrySink* sink) {
            sink->BeginFigure(p[0], D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t i = 1; i < n; ++i) {
                if (kind.starts_with(L"curved") && i + 1 < n) {
                    const auto end = D2D1::Point2F((p[i].x + p[i + 1].x) * .5f, (p[i].y + p[i + 1].y) * .5f);
                    sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(p[i], end));
                } else sink->AddLine(p[i]);
            }
        });
        const auto arrow = [&](D2D1_POINT_2F tip, D2D1_POINT_2F from) {
            const float dx = tip.x - from.x, dy = tip.y - from.y;
            const float length = std::hypot(dx, dy);
            if (length <= .01f) return;
            const float k = (std::min)(length * .7f, weight * 4 + 3) / length;
            const auto side = [&](float sign) {
                return D2D1::Point2F(tip.x - k * (dx + sign * dy), tip.y - k * (dy - sign * dx));
            };
            brush->SetColor(stroke);
            dc->DrawLine(tip, side(.48f), brush, weight);
            dc->DrawLine(tip, side(-.48f), brush, weight);
        };
        if (flags & 4) arrow(p[0], p[1]);
        if (flags & 8) arrow(p[n - 1], p[n - 2]);
        return;
    }
    path(true, [&](ID2D1GeometrySink* sink) {
        const auto polygon = [&](std::initializer_list<D2D1_POINT_2F> points) {
            bool first = true;
            for (auto p : points) {
                if (kind == L"leftArrow" || kind == L"upArrow") p.x = 1 - p.x;
                if (kind == L"upArrow" || kind == L"downArrow" || kind == L"upDownArrow") std::swap(p.x, p.y);
                if (first) sink->BeginFigure(point(p.x, p.y), D2D1_FIGURE_BEGIN_FILLED);
                else sink->AddLine(point(p.x, p.y));
                first = false;
            }
        };
        if (kind == L"diamond") polygon({{.5f,0},{1,.5f},{.5f,1},{0,.5f}});
        else if (kind == L"triangle") polygon({{.5f,0},{1,1},{0,1}});
        else if (kind == L"rtTriangle") polygon({{0,0},{1,1},{0,1}});
        else if (kind == L"hexagon") polygon({{.25f,0},{.75f,0},{1,.5f},{.75f,1},{.25f,1},{0,.5f}});
        else if (kind == L"parallelogram") polygon({{.25f,0},{1,0},{.75f,1},{0,1}});
        else if (kind == L"chevron") polygon({{0,0},{.7f,0},{1,.5f},{.7f,1},{0,1},{.3f,.5f}});
        else if (kind == L"leftRightArrow" || kind == L"upDownArrow")
            polygon({{0,.5f},{.25f,0},{.25f,.25f},{.75f,.25f},{.75f,0},{1,.5f},{.75f,1},
                     {.75f,.75f},{.25f,.75f},{.25f,1}});
        else polygon({{0,.25f},{.65f,.25f},{.65f,0},{1,.5f},{.65f,1},{.65f,.75f},{0,.75f}});
    });
}

} // namespace pulse::ui::office
