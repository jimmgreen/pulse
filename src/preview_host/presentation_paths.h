#pragma once

#include "request_cancel.h"
#include <cmath>
#include <cwchar>
#include <d2d1.h>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <wrl/client.h>

namespace pulse::preview::presentation_paths {

using Microsoft::WRL::ComPtr;

// Inherited outlines can be drawn many times from one small layout part.
struct PageBudget {
    size_t paths = 2048, commands = 128u << 10;
};

struct Command {
    enum Kind { Move, Line, Quadratic, Cubic, Clockwise, Counterclockwise, Close } kind = Move;
    D2D1_POINT_2F points[3]{};
};

struct Path {
    bool fill = true, stroke = true;
    std::vector<Command> commands;

    ComPtr<ID2D1Geometry> Outline(ID2D1Factory* factory, D2D1_RECT_F box, PageBudget& budget) const {
        if (!budget.paths || commands.size() > budget.commands || IsCurrentRequestCancelled()) return {};
        --budget.paths;
        budget.commands -= commands.size();
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (!factory || FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return {};
        const float w = box.right - box.left, h = box.bottom - box.top;
        auto pixel = [&](D2D1_POINT_2F p) {
            return D2D1::Point2F(box.left + p.x * w, box.top + p.y * h);
        };
        bool open = false;
        size_t count = 0;
        for (const auto& cmd : commands) {
            if ((count++ & 63) == 0 && IsCurrentRequestCancelled()) return {};
            const auto p = pixel(cmd.points[0]);
            switch (cmd.kind) {
            case Command::Move:
                if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                break;
            case Command::Line: sink->AddLine(p); break;
            case Command::Quadratic:
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(p, pixel(cmd.points[1])));
                break;
            case Command::Cubic:
                sink->AddBezier(D2D1::BezierSegment(p, pixel(cmd.points[1]), pixel(cmd.points[2])));
                break;
            case Command::Clockwise:
            case Command::Counterclockwise:
                sink->AddArc(D2D1::ArcSegment(p, D2D1::SizeF(cmd.points[1].x * w, cmd.points[1].y * h), 0,
                    cmd.kind == Command::Clockwise ? D2D1_SWEEP_DIRECTION_CLOCKWISE :
                                                    D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                    D2D1_ARC_SIZE_SMALL));
                break;
            case Command::Close:
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
                break;
            }
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) return {};
        return path;
    }
};

using Paths = std::vector<Path>;
using ShapePaths = std::shared_ptr<const Paths>;

inline ComPtr<ID2D1Geometry> Mask(ID2D1Factory* factory, const Paths& paths, D2D1_RECT_F box, PageBudget& budget) {
    std::vector<ComPtr<ID2D1Geometry>> outlines;
    std::vector<ID2D1Geometry*> raw;
    for (const auto& path : paths) {
        if (!path.fill) continue;
        auto geometry = path.Outline(factory, box, budget);
        if (!geometry) return {};
        raw.push_back(geometry.Get());
        outlines.push_back(std::move(geometry));
    }
    if (outlines.empty()) return {};
    if (outlines.size() == 1) return outlines.front();
    ComPtr<ID2D1GeometryGroup> group;
    factory->CreateGeometryGroup(D2D1_FILL_MODE_WINDING, raw.data(), static_cast<UINT32>(raw.size()), &group);
    return group;
}

// Read the custGeom subtree in the slide's existing XML pass. Coordinates are
// local to each path, before group scaling, flips and rotations.
class Reader {
public:
    Reader(size_t& used, size_t limit, bool& partial) : used_(used), limit_(limit), partial_(partial) {}

    bool Active() const { return depth_ != 0; }

    ShapePaths Begin(double w, double h) {
        width_ = w;
        height_ = h;
        depth_ = 1;
        commands_ = 0;
        paths_ = std::make_shared<Paths>();
        return paths_;
    }

    void Start(std::wstring_view name, auto attr) {
        ++depth_;
        if (depth_ == 2) list_ = name == L"pathLst";
        if (!list_) return;
        if (depth_ == 3) {
            valid_ = name == L"path" && paths_->size() < 64 && Charge(sizeof(Path));
            if (!valid_) return;
            path_ = {};
            open_ = drawn_ = false;
            const auto w = attr(L"w"), h = attr(L"h");
            w_ = w.empty() ? width_ : Number(w);
            h_ = h.empty() ? height_ : Number(h);
            // A horizontal or vertical freeform can have zero extent in one
            // axis. Its constant coordinate still maps to the shape origin.
            if (w_ == 0 && width_ == 0 && height_ > 0) w_ = 1;
            if (h_ == 0 && height_ == 0 && width_ > 0) h_ = 1;
            const auto fill = attr(L"fill"), stroke = attr(L"stroke");
            path_.fill = fill != L"none";
            path_.stroke = stroke != L"0" && stroke != L"false" && stroke != L"off";
            if (path_.fill && !fill.empty() && fill != L"norm") partial_ = true;
            valid_ = w_ > 0 && h_ > 0 && w_ <= 1e12 && h_ <= 1e12;
        } else if (depth_ == 4 && valid_) {
            expected_ = points_ = 0;
            pending_ = {};
            if (name == L"moveTo") expected_ = 1;
            else if (!open_) valid_ = false;
            else if (name == L"lnTo") { pending_.kind = Command::Line; expected_ = 1; }
            else if (name == L"quadBezTo") { pending_.kind = Command::Quadratic; expected_ = 2; }
            else if (name == L"cubicBezTo") { pending_.kind = Command::Cubic; expected_ = 3; }
            else if (name == L"close") {
                pending_.kind = Command::Close;
                valid_ = Append(pending_);
                open_ = false;
            } else if (name == L"arcTo") {
                valid_ = Arc(Value(attr(L"wR")), Value(attr(L"hR")), Value(attr(L"stAng")), Value(attr(L"swAng")));
            } else valid_ = false;
        } else if (depth_ >= 5 && valid_) {
            if (depth_ != 5 || name != L"pt" || points_ >= expected_) { valid_ = false; return; }
            const double x = Value(attr(L"x")) / w_, y = Value(attr(L"y")) / h_;
            if (!(std::abs(x) <= 32 && std::abs(y) <= 32)) { valid_ = false; return; }
            pending_.points[points_++] = D2D1::Point2F(static_cast<float>(x), static_cast<float>(y));
        }
    }

    void End() {
        if (list_ && depth_ == 4 && valid_ && expected_) {
            valid_ = points_ == expected_ && Append(pending_);
            if (valid_) {
                current_ = pending_.points[points_ - 1];
                open_ = true;
                if (pending_.kind != Command::Move) drawn_ = true;
            }
        } else if (list_ && depth_ == 3) {
            if (valid_ && drawn_) paths_->push_back(std::move(path_));
            else partial_ = true;
        } else if (depth_ == 2) list_ = false;
        if (--depth_ == 0) {
            if (paths_->empty()) partial_ = true;
            paths_.reset();
        }
    }

private:
    bool Charge(size_t size) {
        // Include growth slack for the two vectors and cap work per XML part.
        const size_t cost = size * 2;
        if (cost > remaining_ || cost > limit_ - used_) return false;
        remaining_ -= cost;
        used_ += cost;
        return true;
    }

    bool Append(const Command& command) {
        if (commands_ >= 8192 || !Charge(sizeof(Command))) return false;
        ++commands_;
        path_.commands.push_back(command);
        return true;
    }

    static double Number(const std::wstring& token) {
        if (!token.empty() && token.size() <= 32) {
            wchar_t* end = nullptr;
            const double value = std::wcstod(token.c_str(), &end);
            if (end == token.c_str() + token.size() && std::isfinite(value)) return value;
        }
        return std::numeric_limits<double>::quiet_NaN();
    }

    double Value(const std::wstring& token) const {
        if (token == L"l" || token == L"t") return 0;
        if (token == L"r" || token == L"w") return w_;
        if (token == L"b" || token == L"h") return h_;
        if (token == L"hc" || token == L"wd2") return w_ / 2;
        if (token == L"vc" || token == L"hd2") return h_ / 2;
        if (token == L"cd2") return 10800000;
        if (token == L"cd4") return 5400000;
        if (token == L"3cd4") return 16200000;
        return Number(token);
    }

    bool Arc(double rx, double ry, double start, double sweep) {
        if (!(rx > 0 && ry > 0 && rx <= 32 * w_ && ry <= 32 * h_ &&
              std::abs(start) <= 2147483648.0 && std::abs(sweep) <= 21600000)) return false;
        if (sweep == 0) return true;
        // DrawingML angles describe rays from the center of the ellipse.
        auto offset = [&](double angle) {
            const double theta = angle * (std::numbers::pi / 10800000);
            const double t = std::atan2(rx * std::sin(theta), ry * std::cos(theta));
            return D2D1::Point2F(static_cast<float>(rx * std::cos(t) / w_),
                                  static_cast<float>(ry * std::sin(t) / h_));
        };
        const auto first = offset(start);
        const auto origin = current_;
        Command arc;
        arc.kind = sweep > 0 ? Command::Clockwise : Command::Counterclockwise;
        arc.points[1] = D2D1::Point2F(static_cast<float>(rx / w_), static_cast<float>(ry / h_));
        // A complete ellipse cannot be encoded as a single Direct2D arc.
        const int segments = std::abs(sweep) > 10800000 ? 2 : 1;
        for (int i = 1; i <= segments; ++i) {
            const auto next = offset(start + sweep * i / segments);
            current_ = D2D1::Point2F(origin.x + (next.x - first.x), origin.y + (next.y - first.y));
            if (std::abs(current_.x) > 32 || std::abs(current_.y) > 32) return false;
            arc.points[0] = current_;
            if (!Append(arc)) return false;
        }
        drawn_ = true;
        return true;
    }

    size_t& used_;
    size_t limit_, remaining_ = 4u << 20, commands_ = 0;
    bool& partial_;
    std::shared_ptr<Paths> paths_;
    Path path_;
    Command pending_;
    D2D1_POINT_2F current_{};
    double width_ = 0, height_ = 0, w_ = 0, h_ = 0;
    int depth_ = 0, expected_ = 0, points_ = 0;
    bool list_ = false, valid_ = false, open_ = false, drawn_ = false;
};

} // namespace pulse::preview::presentation_paths
