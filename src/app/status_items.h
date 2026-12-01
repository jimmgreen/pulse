// status_items.h - Which built-in items the status bar shows (v5 备用区 · 状态栏):
// a comma list of ids, "-id" switched off. The bar draws its items in a fixed
// order, so the list is always written in that order.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::app {

// ai Pulse 助手 chip, count 项目数 (with a split pane's 左栏 / 右栏 label),
// git the Git chip, sel 选中数, undo 撤销 / 历史. Bit i of a mask = kStatusItemIds[i].
inline constexpr std::array<std::wstring_view, 5> kStatusItemIds{L"ai", L"count", L"git", L"sel", L"undo"};
inline constexpr std::wstring_view kStatusItemsDefault = L"ai,count,git,sel,undo";

// Bits of the items switched off. Unknown ids are ignored and an id that is
// not listed is shown, so a spec from an older build keeps every item.
inline uint32_t StatusItemsHiddenMask(std::wstring_view spec) noexcept {
    uint32_t hidden = 0;
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t comma = spec.find(L',', start);
        std::wstring_view part = spec.substr(start, comma == std::wstring_view::npos ? std::wstring_view::npos : comma - start);
        while (!part.empty() && part.front() == L' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == L' ') part.remove_suffix(1);
        const bool off = !part.empty() && part.front() == L'-';
        if (off) part.remove_prefix(1);
        for (size_t i = 0; i < kStatusItemIds.size(); ++i)
            if (part == kStatusItemIds[i]) hidden = off ? (hidden | (1u << i)) : (hidden & ~(1u << i));
        if (comma == std::wstring_view::npos) break;
        start = comma + 1;
    }
    return hidden;
}

inline std::wstring FormatStatusItems(uint32_t hidden) {
    std::wstring out;
    for (size_t i = 0; i < kStatusItemIds.size(); ++i) {
        if (!out.empty()) out += L',';
        if ((hidden >> i) & 1u) out += L'-';
        out += kStatusItemIds[i];
    }
    return out;
}

inline std::wstring NormalizeStatusItems(std::wstring_view spec) { return FormatStatusItems(StatusItemsHiddenMask(spec)); }

} // namespace pulse::app
