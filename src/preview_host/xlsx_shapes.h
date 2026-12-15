// DrawingML anchors, group coordinate systems and leaf objects. The host
// never resolves a relationship outside the current workbook package.
#pragma once

#include "xlsx_shape_paths.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::preview::xlsx {

struct Graphic {
    std::array<unsigned, 4> from{}, to{}; // col, row, colOff, rowOff
    static constexpr std::array<int, 4> full{0, 0, 1000000, 1000000};
    std::array<int, 4> box = full; // signed millionths of the outer anchor
    std::wstring rotations, path;
    unsigned flags = 0, line_width = 0; // flips, start/end arrows, width in EMUs
    bool two = false, bold = false;
    std::wstring kind, text;
    std::string image;
    unsigned fill = 0, stroke = 0, ink = 0, size = 1100;
};

inline unsigned DrawingNumber(std::string_view text) {
    if (text.empty()) return 0;
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} ? value : 0;
}

inline unsigned DrawingColor(std::string_view name, std::string_view value, const std::vector<unsigned>& theme) {
    if (name == "srgbClr" && value.size() == 6) {
        unsigned c = 0;
        if (std::from_chars(value.data(), value.data() + value.size(), c, 16).ec == std::errc{})
            return c | 0xFF000000u;
    }
    if (name == "schemeClr") {
        constexpr std::string_view keys[]{"lt1","dk1","lt2","dk2","accent1","accent2","accent3",
                                           "accent4","accent5","accent6","hlink","folHlink"};
        if (value == "tx1") value = "dk1";
        if (value == "bg1") value = "lt1";
        for (size_t i = 0; i < theme.size() && i < 12; ++i)
            if (value == keys[i]) return theme[i] | 0xFF000000u;
    }
    return 0;
}

inline bool IsConnector(std::wstring_view kind) {
    return kind == L"line" || kind.starts_with(L"bentConnector") || kind.starts_with(L"curvedConnector");
}

inline std::wstring DrawingGeometry(std::string_view name) {
    if (name == "straightConnector1" || name == "lineInv") return L"line";
    if (name == "flowChartProcess") return L"rect";
    if (name == "flowChartDecision") return L"diamond";
    if (name == "flowChartTerminator") return L"roundRect";
    if (name == "flowChartConnector") return L"ellipse";
    if (name == "flowChartInputOutput") return L"parallelogram";
    if (name == "flowChartPreparation") return L"hexagon";
    constexpr std::string_view kinds[]{
        "rect", "roundRect", "ellipse", "line", "triangle", "rtTriangle", "diamond", "hexagon", "parallelogram",
        "chevron", "rightArrow", "leftArrow", "upArrow", "downArrow", "leftRightArrow", "upDownArrow",
        "bentConnector2", "bentConnector3", "bentConnector4", "bentConnector5",
        "curvedConnector2", "curvedConnector3", "curvedConnector4", "curvedConnector5"
    };
    for (const auto kind : kinds)
        if (name == kind) return std::wstring(kind.begin(), kind.end());
    return {};
}

// Parent boxes have directed edges. Keeping their signs until we reach a
// leaf mirrors both child positions and connector directions in nested groups.
struct GroupSpace {
    double left = 0, top = 0, right = 1, bottom = 1;
    double x = 0, y = 0, width = 0, height = 0;
    std::wstring rotations;
    bool valid = true;
};

struct DrawingTransform {
    double x = 0, y = 0, width = 0, height = 0;
    double origin_x = 0, origin_y = 0, span_x = 0, span_y = 0;
    bool flip_x = false, flip_y = false, valid = true;
    int angle = 0;

    double Coordinate(std::string_view value) {
        if (value.empty()) return 0;
        int64_t n = 0;
        const auto last = value.data() + value.size();
        const auto result = std::from_chars(value.data(), last, n);
        if (result.ec != std::errc{} || result.ptr != last || n < -27273042329600ll || n > 27273042329600ll)
            valid = false;
        return static_cast<double>(n);
    }

    template<class Reader>
    void Read(Reader& xform, auto& done) {
        using K = typename Reader::Kind;
        flip_x = xform.Attr("flipH") == "1" || xform.Attr("flipH") == "true";
        flip_y = xform.Attr("flipV") == "1" || xform.Attr("flipV") == "true";
        angle = static_cast<int>(std::fmod(Coordinate(xform.Attr("rot")), 21600000.0));
        if (xform.self_closing()) return;
        for (auto k = xform.Next(); k != K::End && !done(); k = xform.Next()) {
            const auto n = xform.name();
            if (k == K::Close && n == "xfrm") break;
            if (k != K::Open) continue;
            if (n == "off") { x = Coordinate(xform.Attr("x")); y = Coordinate(xform.Attr("y")); }
            if (n == "ext") { width = Coordinate(xform.Attr("cx")); height = Coordinate(xform.Attr("cy")); }
            if (n == "chOff") { origin_x = Coordinate(xform.Attr("x")); origin_y = Coordinate(xform.Attr("y")); }
            if (n == "chExt") { span_x = Coordinate(xform.Attr("cx")); span_y = Coordinate(xform.Attr("cy")); }
        }
    }

    GroupSpace Place(const GroupSpace* parent, const Graphic& anchor) const {
        GroupSpace box;
        if (parent) {
            const double dx = (parent->right - parent->left) / parent->width;
            const double dy = (parent->bottom - parent->top) / parent->height;
            box.left = parent->left + (x - parent->x) * dx;
            box.top = parent->top + (y - parent->y) * dy;
            box.right = box.left + width * dx;
            box.bottom = box.top + height * dy;
        } else {
            if (anchor.flags & 1u) std::swap(box.left, box.right);
            if (anchor.flags & 2u) std::swap(box.top, box.bottom);
        }
        // The outer anchor is a coordinate system, not a clipping rectangle.
        for (const double v : {box.left, box.top, box.right, box.bottom})
            if (!std::isfinite(v) || std::abs(v) > 64) { box.valid = false; return box; }
        if (parent) box.rotations = parent->rotations;
        if (angle) {
            // Moving a reflection through a rotation reverses the angle.
            const bool reflected = (box.left > box.right) != (box.top > box.bottom);
            if (!box.rotations.empty()) box.rotations += L' ';
            box.rotations += std::to_wstring(std::lround((box.left + box.right) * 500000.0)) + L' ' +
                             std::to_wstring(std::lround((box.top + box.bottom) * 500000.0)) + L' ' +
                             std::to_wstring(reflected ? -angle : angle);
        }
        if (flip_x) std::swap(box.left, box.right);
        if (flip_y) std::swap(box.top, box.bottom);
        box.x = origin_x;
        box.y = origin_y;
        box.width = span_x ? span_x : width;
        box.height = span_y ? span_y : height;
        return box;
    }
};

inline bool DrawingObject(std::string_view name) {
    return name == "grpSp" || name == "sp" || name == "pic" || name == "cxnSp" || name == "graphicFrame";
}

template<class Reader>
void ReadDrawingObject(Reader& x, const Graphic& anchor, const std::vector<unsigned>& theme,
                       const GroupSpace* parent, unsigned depth, auto& emit, auto& done) {
    using K = typename Reader::Kind;
    if (x.self_closing()) return;
    if (depth > 10) { x.SkipElement(); return; }
    const auto tag = x.name();
    Graphic g = anchor;
    g.flags = 0;
    if (tag == "sp") g.kind = L"rect";
    if (tag == "cxnSp") g.kind = L"line";
    if (tag == "pic") g.kind = L"pic";
    DrawingTransform transform;
    bool chart = false, line = false, text = false, inside_t = false, solid = false;
    bool no_line = false, no_fill = false, inverse = false;
    std::string_view style;
    for (auto k = x.Next(); k != K::End && !done(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == tag) {
                if (g.kind.empty() || !transform.valid) return;
                if (IsConnector(g.kind) && no_line) return;
                auto box = transform.Place(parent, anchor);
                if (!box.valid) return;
                g.rotations = std::move(box.rotations);
                const auto fraction = [](double v) { return static_cast<int>(std::lround(v * 1000000.0)); };
                g.box = {fraction(box.left), fraction(box.top), fraction(box.right), fraction(box.bottom)};
                if (g.box[0] > g.box[2]) { std::swap(g.box[0], g.box[2]); g.flags |= 1u; }
                if (g.box[1] > g.box[3]) { std::swap(g.box[1], g.box[3]); g.flags |= 2u; }
                if (inverse) g.flags ^= 2u;
                const bool flat_x = g.box[0] == g.box[2], flat_y = g.box[1] == g.box[3];
                if ((flat_x || flat_y) && (!IsConnector(g.kind) || (flat_x && flat_y))) return;
                if (!g.text.empty() && g.text.back() >= 0xD800 && g.text.back() <= 0xDBFF) g.text.pop_back();
                emit(std::move(g));
                return;
            }
            if (n == "graphicData") chart = false;
            if (n == "ln") line = false;
            if (n == "solidFill") solid = false;
            if (n == "txBody") text = false;
            if (n == "t") inside_t = false;
            if (n == style) style = {};
        } else if (k == K::Text && inside_t && g.text.size() < 2048) {
            g.text.append(x.Text(), 0, 2048 - g.text.size());
        } else if (k == K::Open) {
            if (n == "xfrm") transform.Read(x, done);
            else if (tag == "grpSp") {
                if (!DrawingObject(n)) continue;
                const auto box = transform.Place(parent, anchor);
                if (!transform.valid || !box.valid || box.width <= 0 || box.height <= 0) x.SkipElement();
                else ReadDrawingObject(x, anchor, theme, &box, depth + 1, emit, done);
            } else if (tag == "graphicFrame") {
                if (n == "graphicData" && !x.self_closing()) {
                    const auto uri = x.Attr("uri");
                    chart = uri == "http://schemas.openxmlformats.org/drawingml/2006/chart" ||
                            uri == "http://purl.oclc.org/ooxml/drawingml/chart";
                } else if (chart && n == "chart" && !x.Attr("id").empty() && x.Attr("id").size() <= 256) {
                    g.kind = L"chart";
                    g.image = x.Attr("id");
                }
            } else if (n == "blip" && !x.Attr("embed").empty() && x.Attr("embed").size() <= 256) {
                g.image = x.Attr("embed");
            } else if (n == "custGeom" && g.kind != L"pic") {
                const double w = transform.width > 0 || anchor.two ? transform.width : anchor.to[2];
                const double h = transform.height > 0 || anchor.two ? transform.height : anchor.to[3];
                g.path = ReadShapePath(x, w, h, done);
                if (!g.path.empty()) g.kind = L"custom";
            } else if (n == "prstGeom" && g.kind != L"pic") {
                const auto kind = x.Attr("prst");
                g.kind = DrawingGeometry(kind);
                inverse = kind == "lineInv";
            } else if (n == "ln" && !text) {
                line = !x.self_closing();
                g.line_width = (std::min)(DrawingNumber(x.Attr("w")), 20116800u);
            } else if (line && (n == "headEnd" || n == "tailEnd")) {
                const auto type = x.Attr("type");
                if (!type.empty() && type != "none") g.flags |= n == "headEnd" ? 4u : 8u;
            } else if (n == "noFill" && !text) {
                if (line) { no_line = true; g.stroke = 0; }
                else { no_fill = true; g.fill = 0; }
            } else if (n == "solidFill") solid = !x.self_closing();
            else if ((n == "lnRef" || n == "fillRef" || n == "fontRef") && !x.self_closing() && x.Attr("idx") != "0")
                style = n;
            else if (n == "txBody") text = !x.self_closing();
            else if (text && n == "p" && !g.text.empty() && g.text.size() < 2048) g.text += L'\n';
            else if (text && n == "t") inside_t = !x.self_closing();
            else if (text && (n == "rPr" || n == "defRPr")) {
                if (const auto sz = DrawingNumber(x.Attr("sz")); sz && sz <= 40900) g.size = sz;
                g.bold |= x.Attr("b") == "1" || x.Attr("b") == "true";
            } else if ((solid || !style.empty()) && (n == "srgbClr" || n == "schemeClr")) {
                const auto c = DrawingColor(n, x.Attr("val"), theme);
                if (text || style == "fontRef") { if (text || !g.ink) g.ink = c; }
                else if (line || style == "lnRef") { if (!no_line && (line || !g.stroke)) g.stroke = c; }
                else if (!no_fill && (solid || !g.fill)) g.fill = c;
            }
        }
    }
}

template<class Reader>
void ReadDrawingAnchor(Reader& x, const std::vector<unsigned>& theme, auto& emit, auto& done) {
    using K = typename Reader::Kind;
    if (x.self_closing()) return;
    const auto tag = x.name();
    Graphic anchor;
    anchor.two = tag == "twoCellAnchor";
    std::array<unsigned, 4>* marker = nullptr;
    unsigned field = 4;
    for (auto k = x.Next(); k != K::End && !done(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == tag) break;
            if (n == "from" || n == "to") marker = nullptr;
            field = 4;
        } else if (k == K::Text && marker && field < 4) {
            const auto value = x.Text();
            if (!value.empty() && value.size() <= 10 && value.front() != L'-')
                (*marker)[field] = std::wcstoul(value.c_str(), nullptr, 10);
        } else if (k == K::Open) {
            if (n == "from") marker = &anchor.from;
            else if (n == "to") marker = &anchor.to;
            else if (marker) field = n == "col" ? 0 : n == "row" ? 1 : n == "colOff" ? 2 : n == "rowOff" ? 3 : 4;
            else if (n == "pos" && tag == "absoluteAnchor") {
                anchor.from[2] = DrawingNumber(x.Attr("x"));
                anchor.from[3] = DrawingNumber(x.Attr("y"));
            } else if (n == "ext" && !anchor.two) {
                anchor.to[2] = DrawingNumber(x.Attr("cx"));
                anchor.to[3] = DrawingNumber(x.Attr("cy"));
            } else if (DrawingObject(n)) {
                if (anchor.two) {
                    for (unsigned axis = 0; axis < 2; ++axis) {
                        if (std::pair{anchor.from[axis], anchor.from[axis + 2]} <=
                            std::pair{anchor.to[axis], anchor.to[axis + 2]}) continue;
                        std::swap(anchor.from[axis], anchor.to[axis]);
                        std::swap(anchor.from[axis + 2], anchor.to[axis + 2]);
                        anchor.flags |= 1u << axis;
                    }
                }
                ReadDrawingObject(x, anchor, theme, nullptr, 0, emit, done);
            }
        }
    }
}

} // namespace pulse::preview::xlsx
