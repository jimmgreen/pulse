#pragma once

#include <algorithm>
#include <array>
#include <d2d1_1.h>
#include <string_view>
#include <wrl/client.h>

namespace pulse::ui::table_shapes {

inline bool Number(std::wstring_view word, int low, int high, int& value) {
    const bool negative = word.starts_with(L'-');
    if (negative) word.remove_prefix(1);
    if (word.empty() || word.size() > 8 || (negative && low >= 0)) return false;
    int n = 0;
    for (const wchar_t c : word) {
        if (c < L'0' || c > L'9') return false;
        n = n * 10 + (c - L'0');
    }
    value = negative ? -n : n;
    return value >= low && value <= high;
}

inline std::wstring_view Token(std::wstring_view& words) {
    const auto i = words.find(L' ');
    const auto token = words.substr(0, i);
    words.remove_prefix(i == words.npos ? words.size() : i + 1);
    return token;
}

// Accept the original 17 fields, the grouped 23 fields, or two extra
// fields containing rotation centers and bounded vector path commands.
inline bool ReadGeometry(auto& item, const auto& fields) {
    const bool custom = item.kind == L"custom";
    if (fields.size() == 17) return !custom;
    const bool extended = fields.size() == 25;
    for (size_t i = 0; i < 4; ++i)
        if (!Number(fields[i + 17], extended ? -64000000 : 0, extended ? 64000000 : 1000000, item.relative[i]))
            return false;
    int flags = 0, width = 0;
    if (!Number(fields[21], 0, 15, flags) || !Number(fields[22], 0, 20116800, width) ||
        item.relative[0] > item.relative[2] || item.relative[1] > item.relative[3]) return false;
    item.shape_flags = static_cast<unsigned>(flags);
    item.line_width = static_cast<unsigned>(width);
    if (!extended) return !custom;
    auto turns = fields[23], path = fields[24];
    if (turns.empty() || turns.size() > 330 || path.empty() || path.size() > 48100) return false;
    if (turns != L"-") {
        while (!turns.empty()) {
            std::array<int, 3> turn{};
            if (item.rotations.size() == 11 || !Number(Token(turns), -64000000, 64000000, turn[0]) ||
                !Number(Token(turns), -64000000, 64000000, turn[1]) ||
                !Number(Token(turns), -21599999, 21599999, turn[2])) return false;
            item.rotations.push_back(turn);
        }
    }
    if (path == L"-") return !custom;
    if (!custom && item.kind != L"defer") return false;
    unsigned paths = 0;
    bool figure = false, drawn = false;
    while (!path.empty()) {
        const auto code = Token(path);
        if (code.size() != 1 || item.path.size() >= 1025) return false;
        const wchar_t op = code.front();
        std::array<int, 6> args{};
        if (op == L'P') {
            if (!custom || ++paths > 64 || !Number(Token(path), 0, 3, args[0])) return false;
            figure = false;
        } else {
            const int count = op == L'B' || op == L'Q' ? 4 : op == L'C' ? 6 :
                              op == L'M' || op == L'L' ? 2 : op == L'Z' ? 0 : -1;
            if (count < 0) return false;
            for (int i = 0; i < count; ++i)
                if (!Number(Token(path), -64000000, 64000000, args[i])) return false;
            if (op == L'B') {
                if (!item.path.empty() || args[0] > 0 || args[1] > 0 || args[2] < 1000000 || args[3] < 1000000)
                    return false;
            } else if (!paths) return false;
            else if (op == L'M') figure = true;
            else if (!figure) return false;
            else if (op == L'Z') figure = false;
            else drawn = true;
        }
        item.path.push_back({op, args});
    }
    return custom ? drawn : item.path.size() == 1 && item.path.front().op == L'B';
}

struct Placement {
    D2D1_RECT_F box, bounds;
    D2D1::Matrix3x2F rotation = D2D1::Matrix3x2F::Identity();
    D2D1::Matrix3x2F mirror = D2D1::Matrix3x2F::Identity();
};

inline D2D1_POINT_2F Point(D2D1_RECT_F box, int x, int y) {
    return D2D1::Point2F(box.left + (box.right - box.left) * (static_cast<float>(x) / 1000000.f),
                         box.top + (box.bottom - box.top) * (static_cast<float>(y) / 1000000.f));
}

// Rows and column widths may change after the host packet. Resolve all
// centers in current worksheet pixels, rotating the innermost object first.
inline Placement Place(D2D1_RECT_F anchor, const auto& item) {
    Placement p;
    const auto& r = item.relative;
    const auto a = Point(anchor, r[0], r[1]), b = Point(anchor, r[2], r[3]);
    p.box = p.bounds = D2D1::RectF(a.x, a.y, b.x, b.y);
    if (item.shape_flags & 3u)
        p.mirror = D2D1::Matrix3x2F::Scale(item.shape_flags & 1u ? -1.f : 1.f, item.shape_flags & 2u ? -1.f : 1.f,
                                           Point(p.box, 500000, 500000));
    for (auto it = item.rotations.rbegin(); it != item.rotations.rend(); ++it) {
        const auto& t = *it;
        p.rotation = p.rotation * D2D1::Matrix3x2F::Rotation(static_cast<float>(t[2]) / 60000.f,
                                                              Point(anchor, t[0], t[1]));
    }
    const bool overflow = !item.path.empty() && item.path.front().op == L'B';
    if (item.rotations.empty() && !overflow) return p;
    auto lo = a, hi = b;
    if (overflow) {
        const auto& q = item.path.front().args;
        lo = Point(p.box, q[0], q[1]);
        hi = Point(p.box, q[2], q[3]);
    }
    const auto matrix = p.mirror * p.rotation;
    const auto first = matrix.TransformPoint(lo);
    p.bounds = D2D1::RectF(first.x, first.y, first.x, first.y);
    for (const auto corner : {hi, D2D1::Point2F(lo.x, hi.y), D2D1::Point2F(hi.x, lo.y)}) {
        const auto v = matrix.TransformPoint(corner);
        p.bounds.left = (std::min)(p.bounds.left, v.x);
        p.bounds.right = (std::max)(p.bounds.right, v.x);
        p.bounds.top = (std::min)(p.bounds.top, v.y);
        p.bounds.bottom = (std::max)(p.bounds.bottom, v.y);
    }
    return p;
}

struct Transform {
    ID2D1DeviceContext* dc;
    D2D1::Matrix3x2F saved;
    Transform(ID2D1DeviceContext* context, const D2D1::Matrix3x2F& matrix)
        : dc(matrix.IsIdentity() ? nullptr : context) {
        if (!dc) return;
        dc->GetTransform(&saved);
        dc->SetTransform(matrix * saved);
    }
    ~Transform() { if (dc) dc->SetTransform(saved); }
};

inline void DrawPath(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, const auto& path,
                     D2D1_RECT_F box, float weight, const D2D1_COLOR_F& fill, const D2D1_COLOR_F& stroke) {
    Microsoft::WRL::ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory) return;
    size_t pos = path.front().op == L'B' ? 1 : 0;
    while (pos < path.size()) {
        const int flags = path[pos++].args[0];
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geometry;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return;
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        bool open = false;
        while (pos < path.size() && path[pos].op != L'P') {
            const auto& cmd = path[pos++];
            const auto point = [&](size_t i) { return Point(box, cmd.args[i], cmd.args[i + 1]); };
            switch (cmd.op) {
            case L'M':
                if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure(point(0), D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                break;
            case L'L': sink->AddLine(point(0)); break;
            case L'Q': sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(point(0), point(2))); break;
            case L'C': sink->AddBezier(D2D1::BezierSegment(point(0), point(2), point(4))); break;
            case L'Z': sink->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; break;
            }
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) continue;
        if ((flags & 1) && fill.a > 0) {
            brush->SetColor(fill);
            dc->FillGeometry(geometry.Get(), brush);
        }
        if ((flags & 2) && stroke.a > 0) {
            brush->SetColor(stroke);
            dc->DrawGeometry(geometry.Get(), brush, weight);
        }
    }
}

} // namespace pulse::ui::table_shapes
