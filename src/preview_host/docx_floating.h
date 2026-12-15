#pragma once

#include "docx_layout.h"
#include <cmath>

namespace pulse::preview::docx_layout {

inline std::wstring DrawingRgb(uint32_t color) {
    if (color > 0xffffff) return {};
    std::wstring result(6, L'0');
    for (size_t i = result.size(); i; color >>= 4) result[--i] = L"0123456789ABCDEF"[color & 15u];
    return result;
}

inline std::optional<double> VmlNumber(std::wstring_view value) {
    if (value.empty() || value.size() > 15) return {};
    const bool negative = value.front() == L'-';
    if (negative || value.front() == L'+') value.remove_prefix(1);
    bool dot = false, digit = false;
    double number = 0, scale = 1;
    for (wchar_t c : value) {
        if (c == L'.' && !dot) { dot = true; continue; }
        if (c < L'0' || c > L'9') return {};
        digit = true;
        number = number * 10 + (c - L'0');
        if (dot) scale *= 10;
    }
    if (!digit) return {};
    return (negative ? -number : number) / scale;
}

inline std::wstring VmlRounded(double value, bool offset = false) {
    if (!std::isfinite(value) || std::abs(value) > 100000000) return {};
    const auto rounded = std::lround(value);
    return offset || rounded > 0 ? std::to_wstring(rounded) : std::wstring{};
}

inline std::wstring_view VmlPart(std::wstring_view& list, wchar_t separator) {
    const auto field = list.substr(0, list.find(separator));
    list.remove_prefix(field.size() + (field.size() < list.size() ? 1 : 0));
    return field;
}

inline void VmlInset(Drawing& drawing, std::wstring text) {
    std::erase(text, L' ');
    std::wstring_view list = text;
    for (auto* inset : {&drawing.inset_l, &drawing.inset_t, &drawing.inset_r, &drawing.inset_b}) {
        if (list.empty()) break;
        *inset = VmlLength(VmlPart(list, L','), true);
    }
}

// Coordinate units are local to the nearest v:group. A group's frame is
// already in document EMUs. No descendant needs to walk its ancestors.
struct VmlGroup {
    size_t depth = 0;
    Drawing frame;
    double ox = 0, oy = 0, sx = 0, sy = 0;

    void Coordinates(std::wstring origin, std::wstring size) {
        std::erase(origin, L' ');
        std::erase(size, L' ');
        std::wstring_view point = origin, extent = size;
        ox = VmlNumber(VmlPart(point, L',')).value_or(0);
        oy = VmlNumber(point).value_or(0);
        sx = VmlNumber(VmlPart(extent, L',')).value_or(0);
        sy = VmlNumber(extent).value_or(0);
    }
};

struct VmlAxis {
    std::wstring_view start, length, mso_percent;

    void Resolve(std::wstring& offset, std::wstring& span, std::wstring& percent, std::wstring& relative,
                 const VmlGroup* parent, bool horizontal) const {
        const double origin = !parent ? 0 : (horizontal ? parent->ox : parent->oy);
        const double units = !parent ? 0 : (horizontal ? parent->sx : parent->sy);
        const double base = parent ? VmlNumber(horizontal ? parent->frame.x : parent->frame.y).value_or(0) : 0;
        const double extent = parent ? VmlNumber(horizontal ? parent->frame.cx : parent->frame.cy).value_or(0) : 0;
        const auto fraction = [&](std::wstring_view value, bool position) -> std::optional<double> {
            if (value.ends_with(L'%')) {
                if (auto n = VmlNumber(value.substr(0, value.size() - 1))) return *n / 100;
            } else if (units > 0) {
                if (auto n = VmlNumber(value)) return (*n - (position ? origin : 0)) / units;
            }
            return {};
        };
        offset = VmlLength(start, true);
        if (parent) {
            if (auto part = fraction(start, true); part && extent > 0) offset = VmlRounded(base + extent * *part, true);
            else if (auto absolute = VmlNumber(offset)) offset = VmlRounded(base + *absolute, true);
            else if (start.empty()) offset = horizontal ? parent->frame.x : parent->frame.y;
        }
        span = VmlLength(length);
        auto part = fraction(length, false);
        if (const auto n = VmlNumber(mso_percent); n && *n > 0) part = *n / 1000;
        if (!part || *part <= 0) { relative.clear(); return; }
        if (extent > 0) span = VmlRounded(extent * *part);
        if (!parent) {
            percent = VmlRounded(*part * 100000);
            if (relative.empty()) relative = L"margin";
        } else {
            const auto& frame = parent->frame;
            if (auto n = VmlNumber(horizontal ? frame.percent_w : frame.percent_h)) {
                percent = VmlRounded(*part * *n);
                relative = horizontal ? frame.relative_w : frame.relative_h;
            } else relative.clear();
        }
    }
};

inline void VmlStyle(Drawing& drawing, std::wstring_view style, const VmlGroup* parent) {
    drawing = {};
    if (style.size() > 8192) return;
    if (parent) {
        const auto& frame = parent->frame;
        drawing.rel_h = frame.rel_h;
        drawing.rel_v = frame.rel_v;
        drawing.align_h = frame.align_h;
        drawing.align_v = frame.align_v;
        drawing.wrap = frame.wrap;
        drawing.side = frame.side;
        drawing.dist_l = frame.dist_l;
        drawing.dist_t = frame.dist_t;
        drawing.dist_r = frame.dist_r;
        drawing.dist_b = frame.dist_b;
    }
    bool anchored = parent != nullptr;
    VmlAxis x, y;
    while (!style.empty()) {
        auto value = VmlPart(style, L';');
        const auto name = VmlPart(value, L':');
        if (value.empty()) continue;
        if (name == L"position") anchored = value == L"absolute" || value == L"relative";
        else if (name == L"width") x.length = value;
        else if (name == L"height") y.length = value;
        else if (name == L"margin-left" || (name == L"left" && x.start.empty())) x.start = value;
        else if (name == L"margin-top" || (name == L"top" && y.start.empty())) y.start = value;
        else if (name == L"mso-width-percent") x.mso_percent = value;
        else if (name == L"mso-height-percent") y.mso_percent = value;
        else if (name == L"mso-width-relative") drawing.relative_w = Keyword(value);
        else if (name == L"mso-height-relative") drawing.relative_h = Keyword(value);
        else if (name == L"mso-position-horizontal-relative")
            drawing.rel_h = value == L"text" ? L"column" : Keyword(value);
        else if (name == L"mso-position-vertical-relative")
            drawing.rel_v = value == L"text" ? L"paragraph" : Keyword(value);
        else if (name == L"mso-position-horizontal" && value != L"absolute") drawing.align_h = Keyword(value);
        else if (name == L"mso-position-vertical" && value != L"absolute") drawing.align_v = Keyword(value);
        else if (name == L"mso-wrap-style") drawing.VmlWrap(value);
        else if (name == L"mso-wrap-distance-left") drawing.dist_l = VmlLength(value, true);
        else if (name == L"mso-wrap-distance-top") drawing.dist_t = VmlLength(value, true);
        else if (name == L"mso-wrap-distance-right") drawing.dist_r = VmlLength(value, true);
        else if (name == L"mso-wrap-distance-bottom") drawing.dist_b = VmlLength(value, true);
        else if (name == L"z-index" && value.starts_with(L'-')) drawing.behind = L"1";
        else if (name == L"v-text-anchor") {
            if (value.starts_with(L"middle") || value == L"center") drawing.vertical = L"ctr";
            else if (value.starts_with(L"bottom")) drawing.vertical = L"b";
            else if (value.starts_with(L"top")) drawing.vertical = L"t";
        }
    }
    x.Resolve(drawing.x, drawing.cx, drawing.percent_w, drawing.relative_w, parent, true);
    y.Resolve(drawing.y, drawing.cy, drawing.percent_h, drawing.relative_h, parent, false);
    if (!anchored && drawing.wrap.empty()) drawing.wrap = L"inline";
}

}  // namespace pulse::preview::docx_layout
