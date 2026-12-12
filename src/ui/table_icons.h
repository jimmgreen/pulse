#pragma once

#include "../common/worksheet_icons.h"
#include <d2d1_1.h>
#include <wrl/client.h>
#include <algorithm>
#include <initializer_list>

namespace pulse::ui {

struct TableIcon {
    // Build each outline at most once for all visible cells in this pane.
    struct Paths {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> arrow, diamond, triangle, star;
    };

    preview::WorksheetIcon set = preview::WorksheetIcon::None;
    uint8_t level = 0;
    bool show_value = true;

    float Inset(float scale) const {
        return show_value && set != preview::WorksheetIcon::NoIcons ? 21.f * scale : 0.f;
    }

    // All coordinates below are relative to a 16-unit square. Keep symbols
    // vector-based at every DPI, including the unfilled parts of a rating.
    void Paint(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, Paths& paths, D2D1_RECT_F box,
               float scale, bool dark_background) const {
        using Set = preview::WorksheetIcon;
        const unsigned count = preview::WorksheetIconCount(set);
        const float edge = (std::min)({16.f * scale, box.right - box.left, box.bottom - box.top - 2.f});
        if (edge < 4.f || level >= count || set == Set::NoIcons) return;
        const auto old = brush->GetColor();
        const float unit = edge / 16.f;
        const float x = show_value ? box.left : .5f * (box.left + box.right - edge);
        const float y = .5f * (box.top + box.bottom - edge);
        const auto point = [&](float u, float v) { return D2D1::Point2F(x + u * unit, y + v * unit); };
        const auto rect = [&](float l, float t, float r, float b) {
            return D2D1::RectF(x + l * unit, y + t * unit, x + r * unit, y + b * unit);
        };
        const auto ink = [&](unsigned rgb) { brush->SetColor(D2D1::ColorF(rgb)); };
        const auto stroke = [&](float x1, float y1, float x2, float y2, float width) {
            dc->DrawLine(point(x1, y1), point(x2, y2), brush, width * unit);
        };
        const auto disk = [&](float r) { return D2D1::Ellipse(point(8, 8), r * unit, r * unit); };
        const auto polygon = [&](auto& path, std::initializer_list<D2D1_POINT_2F> outline,
                                 float u = 1.f, float v = 0.f) {
            if (!path) {
                Microsoft::WRL::ComPtr<ID2D1Factory> factory;
                Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                dc->GetFactory(&factory);
                if (!factory || FAILED(factory->CreatePathGeometry(&path))) return;
                if (FAILED(path->Open(&sink))) { path.Reset(); return; }
                sink->BeginFigure(*outline.begin(), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLines(outline.begin() + 1, static_cast<UINT32>(outline.size() - 1));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (FAILED(sink->Close())) { path.Reset(); return; }
            }
            D2D1::Matrix3x2F saved;
            dc->GetTransform(&saved);
            const auto center = point(8, 8);
            dc->SetTransform(D2D1::Matrix3x2F(unit * u, unit * v, -unit * v, unit * u, center.x, center.y) * saved);
            dc->FillGeometry(path.Get(), brush);
            dc->SetTransform(saved);
        };
        const auto rim = dark_background ? 0xe3eaf0u : 0x415160u;
        const auto gray = dark_background ? 0xd4dde4u : 0x5a6573u;
        const auto green = dark_background ? 0x49d284u : 0x159752u;
        const auto red = dark_background ? 0xff6767u : 0xd83136u;
        const auto amber = dark_background ? 0xffcf52u : 0xe8a313u;
        const auto hue = (level == 0 ? red : level + 1u == count ? green : amber);
        switch (set) {
        case Set::Arrows3: case Set::Arrows4: case Set::Arrows5:
        case Set::ArrowsGray3: case Set::ArrowsGray4: case Set::ArrowsGray5: {
            const bool mono = set == Set::ArrowsGray3 || set == Set::ArrowsGray4 || set == Set::ArrowsGray5;
            ink(mono ? gray : hue);
            const int direction = count == 3 ? level * 2 : count == 4 && level > 1 ? level + 1 : level;
            constexpr float turn = .70710678f;
            constexpr float dx[]{0, turn, 1, turn, 0}, dy[]{1, turn, 0, -turn, -1};
            polygon(paths.arrow, {{-7,-1.8f}, {0,-1.8f}, {0,-5.5f}, {7.5f,0}, {0,5.5f}, {0,1.8f}, {-7,1.8f}},
                    dx[direction], dy[direction]);
            break;
        }
        case Set::Symbols3: case Set::PlainSymbols3: {
            const bool solid = set == Set::Symbols3;
            if (solid) {
                ink(hue);
                dc->FillEllipse(disk(7.5f), brush);
            }
            ink(solid ? (level == 1 ? 0x483500u : 0xffffffu) : hue);
            if (level == 2) {
                stroke(3.5f, 8.f, 7, 11.5f, 2.2f);
                stroke(6.f, 11.5f, 12.5f, 4.5f, 2.2f);
            } else if (level == 1) {
                stroke(8, 3, 8, 9.25f, 2.4f);
                stroke(8, 10.8f, 8, 13, 2.4f);
            } else {
                stroke(4.5f, 4.5f, 11.5f, 11.5f, 2.2f);
                stroke(11.5f, 4.5f, 4.5f, 11.5f, 2.2f);
            }
            break;
        }
        case Set::Flags3:
            ink(rim);
            stroke(2.5f, 1.f, 2.5f, 15.5f, 1.5f);
            ink(hue);
            dc->FillRectangle(rect(3, 1.5f, 8.5f, 9), brush);
            dc->FillRectangle(rect(8.5f, 3, 14.5f, 10.5f), brush);
            break;
        case Set::Signs3:
            ink(hue);
            if (!level) polygon(paths.diamond, {{0,-7.5f}, {7.5f,0}, {0,7.5f}, {-7.5f,0}});
            else if (level == 1) polygon(paths.triangle, {{0,-7.5f}, {7.5f,6.5f}, {-7.5f,6.5f}});
            else dc->FillEllipse(disk(7), brush);
            break;
        case Set::Stars3: {
            const auto star = [&] {
                polygon(paths.star, {{0,-7.8f}, {2.3f,-2.5f}, {7.9f,-2.2f}, {3.7f,1.6f}, {4.9f,7},
                                     {0,4.1f}, {-4.9f,7}, {-3.7f,1.6f}, {-7.9f,-2.2f}, {-2.3f,-2.5f}});
            };
            ink(level == 2 ? 0xf6ae12 : dark_background ? 0xa2aab4 : 0xb1b9c3);
            star();
            if (level == 1) {
                dc->PushAxisAlignedClip(rect(0, 0, 8, 16), D2D1_ANTIALIAS_MODE_ALIASED);
                ink(0xf6ae12);
                star();
                dc->PopAxisAlignedClip();
            }
            break;
        }
        case Set::Triangles3:
            ink(hue);
            if (level == 1) dc->FillRectangle(rect(1, 6.5f, 15, 9.5f), brush);
            else polygon(paths.triangle, {{0,-7.5f}, {7.5f,6.5f}, {-7.5f,6.5f}}, level ? 1.f : -1.f);
            break;
        case Set::Boxes5:
            ink(rim);
            dc->DrawRectangle(rect(1, 1, 15, 15), brush, 1.1f * unit);
            for (unsigned i = 0; i < 4; ++i) {
                const float u = i == 1 || i == 2 ? 8.5f : 2.f;
                const float v = i > 1 ? 8.5f : 2.f;
                const auto part = rect(u, v, u + 5.5f, v + 5.5f);
                ink(i < level ? (dark_background ? 0x6ac899u : 0x278552u) :
                               (dark_background ? 0x3b4653u : 0xe1e7ecu));
                dc->FillRectangle(part, brush);
            }
            break;
        case Set::Rating4: case Set::Rating5:
            for (unsigned i = 0; i < 4; ++i) {
                const bool active = i < level + 5u - count;
                const auto bar = rect(.5f + i * 4, 11.5f - i * 3.25f, 3.25f + i * 4, 15.f);
                ink(active ? rim : gray);
                if (active) dc->FillRectangle(bar, brush);
                else dc->DrawRectangle(bar, brush, .7f * unit);
            }
            break;
        case Set::Quarters5: {
            constexpr float parts[][4]{{8,0,16,8},{8,8,16,16},{0,8,8,16},{0,0,8,8}};
            ink(0xffffff);
            dc->FillEllipse(disk(7), brush);
            ink(0x303841);
            for (unsigned i = 0; i < level; ++i) {
                const auto& p = parts[i];
                dc->PushAxisAlignedClip(rect(p[0], p[1], p[2], p[3]), D2D1_ANTIALIAS_MODE_ALIASED);
                dc->FillEllipse(disk(7), brush);
                dc->PopAxisAlignedClip();
            }
            ink(rim);
            dc->DrawEllipse(disk(7), brush, 1.15f * unit);
            break;
        }
        case Set::TrafficLights3: case Set::RimmedLights3: case Set::TrafficLights4: case Set::RedToBlack4: {
            const bool frame = set == Set::RimmedLights3;
            if (frame) {
                ink(0x343942);
                dc->FillRoundedRectangle(D2D1::RoundedRect(rect(0, 0, 16, 16), 3 * unit, 3 * unit), brush);
            }
            constexpr unsigned shades[]{0x262626, 0x808080, 0xf49aa5, 0xe52121};
            ink(set == Set::RedToBlack4 ? shades[level] :
                set == Set::TrafficLights4 ? (!level ? 0x262626 : level == 1 ? red : hue) : hue);
            dc->FillEllipse(disk(frame ? 5.6f : 7.f), brush);
            ink(frame ? 0xffffffu : rim);
            dc->DrawEllipse(disk(frame ? 5.6f : 7.f), brush, .8f * unit);
            break;
        }
        default: break;
        }
        brush->SetColor(old);
    }
};

} // namespace pulse::ui
