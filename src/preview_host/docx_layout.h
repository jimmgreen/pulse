// Optional, non-text layout records for the Word reader. Keep units in the
// original document coordinate system until the viewport and DPI are known.
#pragma once

#include "doc_payload.h"
#include <algorithm>
#include <optional>

namespace pulse::preview::docx_layout {

inline std::optional<int> Twips(std::wstring_view value, bool signed_value = false) {
    const bool negative = signed_value && value.starts_with(L'-');
    if (negative) value.remove_prefix(1);
    if (value.empty() || value.size() > 6) return {};
    int n = 0;
    for (const wchar_t c : value) {
        if (c < L'0' || c > L'9') return {};
        n = n * 10 + c - L'0';
    }
    if (n > 31680) return {};
    return negative ? -n : n;
}

inline void Field(std::wstring& out, std::optional<int> value) {
    out += L'\t';
    if (value) out += std::to_wstring(*value);
}

struct Paragraph {
    unsigned flags = 4, mask = 0;  // keepNext, keepLines, widowControl (on by default)
    std::optional<int> before, after, line, rule;

    void Apply(const Paragraph& other) {
        flags = (flags & ~other.mask) | (other.flags & other.mask);
        mask |= other.mask;
        if (other.before) before = other.before;
        if (other.after) after = other.after;
        if (other.line) line = other.line;
        if (other.rule) rule = other.rule;
    }

    bool Read(const auto& x) {
        const auto& name = x.name();
        if (name == L"spacing") {
            if (auto n = Twips(x.Attr(L"before"))) before = n;
            if (auto n = Twips(x.Attr(L"after"))) after = n;
            if (auto n = Twips(x.Attr(L"line"))) line = n;
            const auto mode = x.Attr(L"lineRule");
            if (mode == L"auto") rule = 0;
            else if (mode == L"exact") rule = 1;
            else if (mode == L"atLeast") rule = 2;
            return true;
        }
        const unsigned bit = name == L"keepNext" ? 1u : name == L"keepLines" ? 2u :
                             name == L"widowControl" ? 4u : 0u;
        if (!bit) return false;
        const auto value = x.Attr(L"val");
        mask |= bit;
        if (value == L"0" || value == L"off" || value == L"false") flags &= ~bit;
        else flags |= bit;
        return true;
    }

    bool specified() const { return mask || before || after || line || rule; }

    std::wstring Record(bool first, bool last) const {
        std::wstring out = L"L\tpara\t" + std::to_wstring(last ? flags : (flags & ~1u));
        Field(out, first ? before : std::optional<int>(0));
        Field(out, last ? after : std::optional<int>(0));
        Field(out, line);
        Field(out, rule.value_or(0));
        out += L'\n';
        return out;
    }
};

struct Page {
    std::optional<int> width, height, left, top, right, bottom, header, footer;
    // Bit pairs 0-1, 2-3 and 4-5 retain the previous section's header/footer
    // for default, first and even pages. Bits 6 and 7 enable first/even pages.
    int type = 0, flags = 0;
    std::optional<int> number_start;

    bool Read(const auto& x) {
        if (x.name() == L"type") {
            const auto value = x.Attr(L"val");
            type = value == L"continuous" ? 1 : value == L"nextPage" ? 2 : value == L"evenPage" ? 3 :
                   value == L"oddPage" ? 4 : value == L"nextColumn" ? 5 : 0;
            return type != 0;
        }
        if (x.name() == L"pgSz") {
            const auto w = Twips(x.Attr(L"w")), h = Twips(x.Attr(L"h"));
            if (w && *w) width = w;
            if (h && *h) height = h;
            return w.value_or(0) || h.value_or(0);
        }
        if (x.name() != L"pgMar") return false;
        bool present = false;
        const auto read = [&](std::optional<int>& field, std::wstring_view name, bool allow_negative = false) {
            if (auto n = Twips(x.Attr(name), allow_negative)) {
                field = n;
                present = true;
            }
        };
        read(left, L"left");
        read(top, L"top", true);
        read(right, L"right");
        read(bottom, L"bottom", true);
        read(header, L"header");
        read(footer, L"footer");
        return present;
    }

    std::wstring Record(uint32_t section) const {
        std::wstring out = L"L\tpage";
        for (auto v : {width, height, left, top, right, bottom}) Field(out, v);
        out += L'\t' + std::to_wstring(section);
        Field(out, type);
        Field(out, header);
        Field(out, footer);
        Field(out, flags);
        Field(out, number_start);
        out += L'\n';
        return out;
    }
};

inline std::wstring Coordinate(std::wstring_view value, bool offset = false) {
    auto digits = value;
    if (offset && digits.starts_with(L'-')) digits.remove_prefix(1);
    if (digits.empty() || digits.size() > 14 || digits.find_first_not_of(L"0123456789") != digits.npos ||
        (!offset && digits.find_first_not_of(L'0') == digits.npos)) return {};
    return std::wstring(value);
}

inline std::wstring Keyword(std::wstring_view value) {
    if (value.size() > 24 || !std::all_of(value.begin(), value.end(), [](wchar_t c) {
            return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
        })) return {};
    return std::wstring(value);
}

// Word's VML fallback writes fixed-point CSS lengths. Unitless values in
// grouped shapes are local coordinates, so only a unitless zero is portable.
inline std::wstring VmlLength(std::wstring_view value, bool offset = false) {
    if (offset && value == L"0") return L"0";
    if (value.size() < 3 || value.size() > 14) return {};
    const auto unit = value.substr(value.size() - 2);
    const int emus = unit == L"pt" ? 12700 : unit == L"in" ? 914400 : unit == L"cm" ? 360000 :
                     unit == L"mm" ? 36000 : unit == L"pc" ? 152400 : unit == L"px" ? 9525 : 0;
    if (!emus) return {};
    value.remove_suffix(2);
    const bool negative = offset && value.starts_with(L'-');
    if (negative) value.remove_prefix(1);
    int64_t number = 0, divisor = 1;
    bool decimal = false, any = false;
    for (wchar_t c : value) {
        if (c == L'.' && !decimal) {
            decimal = true;
            continue;
        }
        if (c < L'0' || c > L'9') return {};
        any = true;
        number = 10 * number + c - L'0';
        if (decimal) divisor *= 10;
    }
    const auto result = (number * emus + divisor / 2) / divisor;
    if (!any || (!offset && !result) || result > 100000000) return {};
    return std::to_wstring(negative ? -result : result);
}

struct Drawing {
    std::wstring cx, cy, x, y, rel_h, rel_v, align_h, align_v, wrap;
    bool simple = false;

    void VmlWrap(std::wstring_view value) {
        if (value == L"square") wrap = L"wrapSquare";
        else if (value == L"topandbottom" || value == L"topAndBottom") wrap = L"wrapTopAndBottom";
        else if (value == L"tight") wrap = L"wrapTight";
        else if (value == L"through") wrap = L"wrapThrough";
        else if (value == L"none") wrap = L"wrapNone";
    }

    void Vml(std::wstring_view style) {
        *this = {};
        if (style.size() > 8192) return;
        bool anchored = false;
        while (!style.empty()) {
            const auto item = style.substr(0, style.find(L';'));
            style.remove_prefix(item.size() + (item.size() < style.size() ? 1 : 0));
            const auto colon = item.find(L':');
            if (colon == item.npos) continue;
            const auto name = item.substr(0, colon), value = item.substr(colon + 1);
            if (name == L"position") anchored = value == L"absolute" || value == L"relative";
            else if (name == L"width") cx = VmlLength(value);
            else if (name == L"height") cy = VmlLength(value);
            else if (name == L"margin-left" || (name == L"left" && x.empty())) x = VmlLength(value, true);
            else if (name == L"margin-top" || (name == L"top" && y.empty())) y = VmlLength(value, true);
            else if (name == L"mso-position-horizontal-relative")
                rel_h = value == L"text" ? L"column" : Keyword(value);
            else if (name == L"mso-position-vertical-relative")
                rel_v = value == L"text" ? L"paragraph" : Keyword(value);
            else if (name == L"mso-position-horizontal" && value != L"absolute") align_h = Keyword(value);
            else if (name == L"mso-position-vertical" && value != L"absolute") align_v = Keyword(value);
            else if (name == L"mso-wrap-style") VmlWrap(value);
        }
        if (!anchored && wrap.empty()) wrap = L"inline";
    }

    void Position(auto& xml, bool horizontal) {
        if (xml.self_closing()) return;
        if (simple) { xml.SkipElement(); return; }
        (horizontal ? rel_h : rel_v) = Keyword(xml.Attr(L"relativeFrom"));
        const size_t level = xml.depth();
        for (XmlPull::Kind k; (k = xml.Next()) != XmlPull::Eof && xml.depth() >= level;) {
            if (k != XmlPull::Open || xml.self_closing()) continue;
            const bool align = xml.name() == L"align";
            if (!align && xml.name() != L"posOffset") { xml.SkipElement(); continue; }
            const size_t depth = xml.depth();
            while ((k = xml.Next()) != XmlPull::Eof && xml.depth() >= depth) {
                if (k != XmlPull::Text) continue;
                if (align) (horizontal ? align_h : align_v) = Keyword(xml.text());
                else (horizontal ? x : y) = Coordinate(xml.text(), true);
            }
        }
    }

    std::wstring Record() const {
        if (cx.empty() && cy.empty() && x.empty() && y.empty() && align_h.empty() && align_v.empty()) return {};
        std::wstring out = L"L\tfloat";
        for (const auto* part : {&cx, &cy, &x, &y, &rel_h, &rel_v, &align_h, &align_v, &wrap}) {
            out += L'\t';
            out += *part;
        }
        out += L'\n';
        return out;
    }
};

}  // namespace pulse::preview::docx_layout
