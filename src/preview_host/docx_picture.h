#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::preview::docx_layout {

struct PictureTransform {
    int left = 0, top = 0, right = 0, bottom = 0, angle = 0, flips = 0;

    static int Percentage(std::wstring_view value) {
        if (value.empty() || value.size() > 14) return 0;
        const bool negative = value.front() == L'-';
        if (negative || value.front() == L'+') value.remove_prefix(1);
        const bool spelled = value.ends_with(L'%');
        if (spelled) value.remove_suffix(1);
        // Transitional files generally use thousandths of a percent. Strict
        // producers can instead specify a decimal percentage such as 12.5%.
        int64_t number = 0, scale = 1;
        bool point = false;
        for (const auto c : value) {
            if (spelled && c == L'.' && !point) { point = true; continue; }
            if (c < L'0' || c > L'9') return 0;
            number = number * 10 + (c - L'0');
            if (point) scale *= 10;
        }
        if (spelled) number = (number * 1000 + scale / 2) / scale;
        if (number > 1000000) return 0;
        return static_cast<int>(negative ? -number : number);
    }

    void Source(const auto& xml) {
        left = Percentage(xml.Attr(L"l"));
        top = Percentage(xml.Attr(L"t"));
        right = Percentage(xml.Attr(L"r"));
        bottom = Percentage(xml.Attr(L"b"));
        if (left >= 100000 || right >= 100000 || left + right >= 100000) left = right = 0;
        if (top >= 100000 || bottom >= 100000 || top + bottom >= 100000) top = bottom = 0;
    }

    void Orientation(const auto& xml) {
        const auto on = [](std::wstring_view value) {
            return value == L"1" || value == L"true" || value == L"on";
        };
        flips = (on(xml.Attr(L"flipH")) ? 1 : 0) | (on(xml.Attr(L"flipV")) ? 2 : 0);
        const auto rotation = xml.Attr(L"rot");
        angle = 0;
        if (rotation.empty() || rotation.size() > 11) return;
        std::wstring_view digits = rotation;
        const bool negative = digits.front() == L'-';
        if (negative || digits.front() == L'+') digits.remove_prefix(1);
        constexpr int turn = 360 * 60000;
        int value = 0;
        for (const auto c : digits) {
            if (c < L'0' || c > L'9') return;
            value = (value * 10 + (c - L'0')) % turn;
        }
        angle = negative && value ? turn - value : value;
    }

    bool active() const { return left || top || right || bottom || angle || flips; }
    void Append(std::wstring& out) const {
        for (int n : {left, top, right, bottom, angle, flips}) out += L'\t' + std::to_wstring(n);
    }
};

}  // namespace pulse::preview::docx_layout
