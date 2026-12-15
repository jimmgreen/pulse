// Convert DrawingML's local path coordinates into bounded, numeric commands.
// No workbook formula evaluator or external part is involved.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <numbers>
#include <string>
#include <string_view>

namespace pulse::preview::xlsx {

struct ShapePath {
    std::wstring commands;
    std::map<std::string_view, double> guides;
    double w = 0, h = 0, x = 0, y = 0;
    std::array<int, 4> extent{0, 0, 1000000, 1000000};
    unsigned count = 0;
    bool valid = true;

    double Value(std::string_view s) {
        if (s == "l" || s == "t") return 0;
        if (s == "r" || s == "w") return w;
        if (s == "b" || s == "h") return h;
        if (s == "hc" || s == "wd2") return w / 2;
        if (s == "vc" || s == "hd2") return h / 2;
        if (s == "cd2") return 10800000;
        if (s == "cd4") return 5400000;
        if (s == "3cd4") return 16200000;
        if (s == "cd8") return 2700000;
        if (!s.empty() && s.size() <= 64) {
            if (const auto it = guides.find(s); it != guides.end()) return it->second;
            double v = 0;
            const auto result = std::from_chars(s.data(), s.data() + s.size(), v);
            if (result.ec == std::errc{} && result.ptr == s.data() + s.size() && std::abs(v) <= 2.73e13)
                return v;
        }
        valid = false;
        return 0;
    }

    void Command(wchar_t code) {
        if (++count > 1024) { valid = false; return; }
        if (!commands.empty()) commands += L' ';
        commands += code;
    }

    void Point(double px, double py) {
        x = px;
        y = py;
        const double u = px / w, v = py / h;
        if (!(std::abs(u) <= 64 && std::abs(v) <= 64)) { valid = false; return; }
        const int a = static_cast<int>(std::lround(u * 1000000)), b = static_cast<int>(std::lround(v * 1000000));
        extent[0] = (std::min)(extent[0], a);
        extent[1] = (std::min)(extent[1], b);
        extent[2] = (std::max)(extent[2], a);
        extent[3] = (std::max)(extent[3], b);
        commands += L' ' + std::to_wstring(a) + L' ' + std::to_wstring(b);
    }

    // DrawingML supplies ray angles, while an ellipse's Bezier parametrization
    // uses eccentric angles. Split the sweep at most every quarter turn.
    void Arc(double rx, double ry, double angle, double sweep) {
        if (!valid || rx <= 0 || ry <= 0 || std::abs(sweep) > 21600000) { valid = false; return; }
        if (!sweep) return;
        constexpr double pi = std::numbers::pi;
        const auto param = [&](double units) {
            const double a = units * (pi / 10800000.0);
            return std::atan2(rx * std::sin(a), ry * std::cos(a));
        };
        double t = param(angle);
        double delta = param(angle + sweep) - t;
        if (std::abs(sweep) == 21600000) delta = std::copysign(2 * pi, sweep);
        else if ((delta < 0) != (sweep < 0)) delta += std::copysign(2 * pi, sweep);
        const int n = (std::max)(1, static_cast<int>(std::ceil(std::abs(delta) * 2 / pi)));
        const double step = delta / n, k = 4.0 / 3.0 * std::tan(step / 4);
        const double cx = x - rx * std::cos(t), cy = y - ry * std::sin(t);
        for (int i = 0; i < n && valid; ++i) {
            Command(L'C');
            Point(x - k * rx * std::sin(t), y + k * ry * std::cos(t));
            t += step;
            const double end_x = cx + rx * std::cos(t), end_y = cy + ry * std::sin(t);
            Point(end_x + k * rx * std::sin(t), end_y - k * ry * std::cos(t));
            Point(end_x, end_y);
        }
    }
};

template<class Reader>
std::wstring ReadShapePath(Reader& xml, double width, double height, auto& done) {
    using K = typename Reader::Kind;
    if (xml.self_closing()) return {};
    ShapePath p;
    p.w = width > 0 ? width : 1;
    p.h = height > 0 ? height : 1;
    bool path = false, figure = false, drawn = false;
    unsigned points = 0, paths = 0;
    for (auto k = xml.Next(); k != K::End && !done(); k = xml.Next()) {
        const auto name = xml.name();
        if (k == K::Close && name == "custGeom") {
            if (!p.valid || !drawn || path || points || p.commands.size() > 48000) return {};
            const auto& b = p.extent;
            if (b[0] < 0 || b[1] < 0 || b[2] > 1000000 || b[3] > 1000000) {
                std::wstring bounds = L"B";
                for (const auto v : b) bounds += L' ' + std::to_wstring(v);
                p.commands.insert(0, bounds + L' ');
            }
            return std::move(p.commands);
        }
        if (!p.valid) continue;
        if (k == K::Close && name == "path") {
            path = figure = false;
            if (points) p.valid = false;
        }
        if (k != K::Open) continue;
        if (!path && name == "gd") {
            const auto id = xml.Attr("name"), f = xml.Attr("fmla");
            if (id.empty() || id.size() > 64 || p.guides.size() >= 128 || !f.starts_with("val ")) continue;
            const double v = p.Value(f.substr(4));
            if (p.valid) p.guides[id] = v;
            p.valid = true; // an unused unsupported guide does not invalidate the path
        } else if (name == "path") {
            if (path || ++paths > 64 || xml.self_closing()) { p.valid = false; continue; }
            path = true;
            p.w = xml.Attr("w").empty() ? (width > 0 ? width : 1) : p.Value(xml.Attr("w"));
            p.h = xml.Attr("h").empty() ? (height > 0 ? height : 1) : p.Value(xml.Attr("h"));
            if (p.w <= 0 || p.h <= 0) { p.valid = false; continue; }
            const bool fill = xml.Attr("fill") != "none";
            const bool stroke = xml.Attr("stroke") != "false" && xml.Attr("stroke") != "0";
            p.Command(L'P');
            p.commands += L' ' + std::to_wstring((fill ? 1 : 0) | (stroke ? 2 : 0));
        } else if (!path) continue;
        else if (name == "pt" && points) {
            p.Point(p.Value(xml.Attr("x")), p.Value(xml.Attr("y")));
            --points;
        } else if (points) p.valid = false;
        else if (name == "moveTo") { p.Command(L'M'); points = 1; figure = true; }
        else if (!figure) p.valid = false;
        else if (name == "close") { p.Command(L'Z'); figure = false; }
        else {
            if (name == "lnTo") { p.Command(L'L'); points = 1; }
            else if (name == "quadBezTo") { p.Command(L'Q'); points = 2; }
            else if (name == "cubicBezTo") { p.Command(L'C'); points = 3; }
            else if (name == "arcTo")
                p.Arc(p.Value(xml.Attr("wR")), p.Value(xml.Attr("hR")),
                      p.Value(xml.Attr("stAng")), p.Value(xml.Attr("swAng")));
            else p.valid = false;
            drawn = true;
        }
    }
    return {};
}

} // namespace pulse::preview::xlsx
