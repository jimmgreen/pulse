// svg_path_icon.cpp — SVG path data -> D2D geometry for dialog icons.
#include "svg_path_icon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>

namespace pulse::ui {
namespace {

// Minimal SVG path parser: M L H V C S Q Z and A, absolute and relative,
// implicit command repetition and packed numbers ("-4.9.7").
class PathParser {
public:
    PathParser(const char* d, ID2D1GeometrySink* sink) : s_(d), sink_(sink) {}

    void Run() {
        char cmd = 0;
        for (;;) {
            SkipSeparators();
            if (!*s_) break;
            if (IsCommand(*s_)) cmd = *s_++;
            else if (cmd == 'M') cmd = 'L';   // implicit lineto after moveto
            else if (cmd == 'm') cmd = 'l';
            if (!cmd) break;
            const bool rel = cmd >= 'a' && cmd <= 'z';
            switch (cmd) {
            case 'M': case 'm': {
                float x, y;
                if (!Num(x) || !Num(y)) return;
                if (rel) { x += cx_; y += cy_; }
                Begin(x, y);
                break;
            }
            case 'L': case 'l': {
                float x, y;
                if (!Num(x) || !Num(y)) return;
                if (rel) { x += cx_; y += cy_; }
                Line(x, y);
                break;
            }
            case 'H': case 'h': {
                float x;
                if (!Num(x)) return;
                Line(rel ? cx_ + x : x, cy_);
                break;
            }
            case 'V': case 'v': {
                float y;
                if (!Num(y)) return;
                Line(cx_, rel ? cy_ + y : y);
                break;
            }
            case 'C': case 'c': {
                float x1, y1, x2, y2, x, y;
                if (!Num(x1) || !Num(y1) || !Num(x2) || !Num(y2) || !Num(x) || !Num(y)) return;
                if (rel) { x1 += cx_; y1 += cy_; x2 += cx_; y2 += cy_; x += cx_; y += cy_; }
                Cubic(x1, y1, x2, y2, x, y);
                break;
            }
            case 'S': case 's': {
                float x2, y2, x, y;
                if (!Num(x2) || !Num(y2) || !Num(x) || !Num(y)) return;
                if (rel) { x2 += cx_; y2 += cy_; x += cx_; y += cy_; }
                const bool smooth = last_ == 'C' || last_ == 'S';
                const float x1 = smooth ? 2.0f * cx_ - c2x_ : cx_;
                const float y1 = smooth ? 2.0f * cy_ - c2y_ : cy_;
                Cubic(x1, y1, x2, y2, x, y);
                break;
            }
            case 'Q': case 'q': {
                float x1, y1, x, y;
                if (!Num(x1) || !Num(y1) || !Num(x) || !Num(y)) return;
                if (rel) { x1 += cx_; y1 += cy_; x += cx_; y += cy_; }
                EnsureFigure();
                sink_->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(x1, y1), D2D1::Point2F(x, y)));
                cx_ = x; cy_ = y;
                break;
            }
            case 'A': case 'a': {
                float rx, ry, rot, large, sweep, x, y;
                if (!Num(rx) || !Num(ry) || !Num(rot) || !Flag(large) || !Flag(sweep) || !Num(x) || !Num(y)) return;
                if (rel) { x += cx_; y += cy_; }
                EnsureFigure();
                D2D1_ARC_SEGMENT arc{};
                arc.point = D2D1::Point2F(x, y);
                arc.size = D2D1::SizeF(std::fabs(rx), std::fabs(ry));
                arc.rotationAngle = rot;
                arc.sweepDirection = sweep != 0.0f ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE;
                arc.arcSize = large != 0.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
                sink_->AddArc(arc);
                cx_ = x; cy_ = y;
                break;
            }
            case 'Z': case 'z':
                if (open_) {
                    sink_->EndFigure(D2D1_FIGURE_END_CLOSED);
                    open_ = false;
                }
                cx_ = sx_; cy_ = sy_;
                break;
            default:
                return;
            }
            last_ = static_cast<char>(cmd & ~0x20);
        }
        if (open_) sink_->EndFigure(D2D1_FIGURE_END_OPEN);
    }

private:
    static bool IsCommand(char c) {
        switch (c) {
        case 'M': case 'm': case 'L': case 'l': case 'H': case 'h': case 'V': case 'v':
        case 'C': case 'c': case 'S': case 's': case 'Q': case 'q': case 'A': case 'a':
        case 'Z': case 'z':
            return true;
        default:
            return false;
        }
    }
    void SkipSeparators() {
        while (*s_ == ' ' || *s_ == ',' || *s_ == '\t' || *s_ == '\n' || *s_ == '\r') ++s_;
    }
    bool Num(float& out) {
        SkipSeparators();
        const char* start = s_;
        if (*s_ == '-' || *s_ == '+') ++s_;
        bool dot = false, digits = false;
        while ((*s_ >= '0' && *s_ <= '9') || (*s_ == '.' && !dot)) {
            if (*s_ == '.') dot = true; else digits = true;
            ++s_;
        }
        if (*s_ == 'e' || *s_ == 'E') {
            ++s_;
            if (*s_ == '-' || *s_ == '+') ++s_;
            while (*s_ >= '0' && *s_ <= '9') ++s_;
        }
        if (!digits) { s_ = start; return false; }
        out = std::strtof(start, nullptr);
        return true;
    }
    bool Flag(float& out) {   // arc flags may be packed without separators: "0 01"
        SkipSeparators();
        if (*s_ != '0' && *s_ != '1') return false;
        out = *s_ == '1' ? 1.0f : 0.0f;
        ++s_;
        return true;
    }
    void Begin(float x, float y) {
        if (open_) sink_->EndFigure(D2D1_FIGURE_END_OPEN);
        sink_->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
        open_ = true;
        cx_ = sx_ = x; cy_ = sy_ = y;
    }
    void EnsureFigure() { if (!open_) Begin(cx_, cy_); }
    void Line(float x, float y) {
        EnsureFigure();
        sink_->AddLine(D2D1::Point2F(x, y));
        cx_ = x; cy_ = y;
    }
    void Cubic(float x1, float y1, float x2, float y2, float x, float y) {
        EnsureFigure();
        sink_->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), D2D1::Point2F(x, y)));
        c2x_ = x2; c2y_ = y2;
        cx_ = x; cy_ = y;
    }

    const char* s_;
    ID2D1GeometrySink* sink_;
    bool open_ = false;
    char last_ = 0;
    float cx_ = 0, cy_ = 0, sx_ = 0, sy_ = 0, c2x_ = 0, c2y_ = 0;
};

struct Cache {
    ID2D1Factory* factory = nullptr;
    ID2D1StrokeStyle* stroke = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    ID2D1DeviceContext* brush_dc = nullptr;
    std::unordered_map<const char*, ID2D1PathGeometry*> svg;

    void Release() {
        for (auto& kv : svg) if (kv.second) kv.second->Release();
        svg.clear();
        if (stroke) { stroke->Release(); stroke = nullptr; }
        if (brush) { brush->Release(); brush = nullptr; }
        if (brush_dc) { brush_dc->Release(); brush_dc = nullptr; }
        if (factory) { factory->Release(); factory = nullptr; }
    }
    ~Cache() { Release(); }
    uint64_t used = 0;
};

// One cache per D2D factory, so windows with their own factory (the main window,
// the batch rename dialog) don't evict each other every frame.
constexpr size_t kCacheSlots = 3;
std::array<Cache, kCacheSlots>& Caches() {
    static std::array<Cache, kCacheSlots> caches;
    return caches;
}

} // namespace

void ReleaseSvgParts() { for (auto& c : Caches()) c.Release(); }

namespace {

// Picks the cache bound to dc's factory (claiming the least recently used
// slot for a new factory) and makes sure stroke + brush exist.
Cache* Prepare(ID2D1DeviceContext* dc, D2D1_COLOR_F color) {
    static uint64_t tick = 0;
    ID2D1Factory* factory = nullptr;
    dc->GetFactory(&factory);
    if (!factory) return nullptr;
    auto& caches = Caches();
    Cache* hit = nullptr;
    for (auto& slot : caches) if (slot.factory == factory) hit = &slot;
    if (hit) {
        factory->Release();
    } else {
        hit = &caches[0];
        for (auto& slot : caches) if (slot.used < hit->used) hit = &slot;
        hit->Release();
        hit->factory = factory;   // keeps the reference GetFactory added
    }
    Cache& c = *hit;
    c.used = ++tick;
    if (!c.stroke) {
        const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        c.factory->CreateStrokeStyle(props, nullptr, 0, &c.stroke);
    }
    if (c.brush_dc != dc) {
        if (c.brush) { c.brush->Release(); c.brush = nullptr; }
        if (c.brush_dc) { c.brush_dc->Release(); c.brush_dc = nullptr; }
        if (FAILED(dc->CreateSolidColorBrush(color, &c.brush))) return nullptr;
        c.brush_dc = dc;   // held so a recycled address can't match a dead context
        dc->AddRef();
    }
    return c.stroke ? &c : nullptr;
}

ID2D1PathGeometry* SvgGeometry(Cache& c, const char* d) {
    auto it = c.svg.find(d);
    if (it != c.svg.end()) return it->second;
    ID2D1PathGeometry* path = nullptr;
    if (FAILED(c.factory->CreatePathGeometry(&path))) return nullptr;
    ID2D1GeometrySink* sink = nullptr;
    if (FAILED(path->Open(&sink))) { path->Release(); return nullptr; }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    PathParser(d, sink).Run();
    const HRESULT hr = sink->Close();
    sink->Release();
    if (FAILED(hr)) { path->Release(); return nullptr; }
    c.svg.emplace(d, path);
    return path;
}

} // namespace

void DrawSvgParts(ID2D1DeviceContext* dc, const SvgPart* parts, size_t count, float view,
                  const D2D1_RECT_F& box, D2D1_COLOR_F color) {
    if (!dc || !parts || view <= 0.0f || color.a <= 0.0f) return;
    Cache* cache = Prepare(dc, color);
    if (!cache) return;
    Cache& c = *cache;
    const float size = (std::min)(box.right - box.left, box.bottom - box.top);
    if (size <= 0.0f) return;
    const float k = size / view;
    D2D1_MATRIX_3X2_F saved;
    dc->GetTransform(&saved);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(box.left, box.top) * saved);
    for (size_t i = 0; i < count; ++i) {
        ID2D1PathGeometry* g = SvgGeometry(c, parts[i].d);
        if (!g) continue;
        c.brush->SetColor(D2D1::ColorF(color.r, color.g, color.b, color.a * parts[i].opacity));
        if (parts[i].fill) dc->FillGeometry(g, c.brush);
        else dc->DrawGeometry(g, c.brush, parts[i].stroke, c.stroke);
    }
    dc->SetTransform(saved);
}

} // namespace pulse::ui
