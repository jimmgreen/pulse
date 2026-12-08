#pragma once
// The window chrome outside the file list is four bands: tabs, address,
// favorites and command. They share one top-to-bottom order; every band except
// the one in the title bar can yield its left edge to the sidebar. Yielding
// bands must form a bottom-contiguous run: a band may yield only when every
// band below it does.
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::app {

enum class ChromeBand : int { Address = 0, Favorites = 1, Command = 2, Tabs = 3, Count = 4 };
inline constexpr int kChromeBandCount = 4;
// Baseline look: tabs in the title bar, then address, command, favorites.
inline constexpr std::array<int, kChromeBandCount> kDefaultChromeBandOrder{3, 0, 2, 1};
inline constexpr int kDefaultChromeBandYield = 0;

inline const wchar_t* ChromeBandId(ChromeBand band) {
    switch (band) {
        case ChromeBand::Address: return L"address";
        case ChromeBand::Favorites: return L"favorites";
        case ChromeBand::Command: return L"command";
        case ChromeBand::Tabs: return L"tabs";
        default: return L"";
    }
}
inline ChromeBand ChromeBandFromId(std::wstring_view id) {
    if (id == L"address") return ChromeBand::Address;
    if (id == L"favorites") return ChromeBand::Favorites;
    if (id == L"command") return ChromeBand::Command;
    if (id == L"tabs") return ChromeBand::Tabs;
    return ChromeBand::Count;
}
inline int ChromeBandBit(ChromeBand band) { return 1 << static_cast<int>(band); }

// Old configs have only the three rows; Tabs goes back to the top so the
// saved order keeps looking the same after the fourth band is added.
inline std::vector<int> NormalizeChromeBandOrder(const std::vector<std::wstring>& ids) {
    std::vector<int> out;
    out.reserve(kChromeBandCount);
    for (const auto& id : ids) {
        const ChromeBand band = ChromeBandFromId(id);
        if (band == ChromeBand::Count) continue;
        const int value = static_cast<int>(band);
        if (std::find(out.begin(), out.end(), value) == out.end()) out.push_back(value);
    }
    for (int band : kDefaultChromeBandOrder)
        if (std::find(out.begin(), out.end(), band) == out.end()) {
            if (band == static_cast<int>(ChromeBand::Tabs)) out.insert(out.begin(), band);
            else out.push_back(band);
        }
    out.resize(kChromeBandCount);
    return out;
}

inline std::vector<int> NormalizeChromeBandOrder(const std::vector<int>& bands) {
    std::vector<int> out;
    out.reserve(kChromeBandCount);
    for (int band : bands) {
        if (band < 0 || band >= kChromeBandCount) continue;
        if (std::find(out.begin(), out.end(), band) == out.end()) out.push_back(band);
    }
    for (int band : kDefaultChromeBandOrder)
        if (std::find(out.begin(), out.end(), band) == out.end()) {
            if (band == static_cast<int>(ChromeBand::Tabs)) out.insert(out.begin(), band);
            else out.push_back(band);
        }
    out.resize(kChromeBandCount);
    return out;
}

// The top band never yields; a band below a non-yielding band cannot yield either.
inline int NormalizeChromeBandYield(const std::vector<int>& order, int mask) {
    mask &= (1 << kChromeBandCount) - 1;
    bool blocked = false;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const int bit = 1 << *it;
        if (blocked) mask &= ~bit;
        else if (!(mask & bit)) blocked = true;
    }
    // 标题栏那一段不让位；标签条搬到下面之后和其他行一样可让位。
    if (!order.empty()) mask &= ~(1 << order.front());
    return mask;
}

} // namespace pulse::app
