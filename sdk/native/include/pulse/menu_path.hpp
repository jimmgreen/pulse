#pragma once
#include <array>
#include <cstddef>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>

namespace pulse::sdk::menu {

// The public command ABI allows 32 UTF-8 bytes for group, including separators.
// Older hosts show the breadcrumb as one caption. A literal slash stays literal.
inline constexpr std::string_view separator = " \xe2\x80\xba ";
inline constexpr size_t max_bytes = 32;
inline constexpr size_t max_depth = 3;

struct Breadcrumb {
    std::array<std::string_view, max_depth> parts{};
    size_t count = 0;
};

inline bool ValidCaption(std::string_view text) noexcept {
    if (text.empty() || text.size() > max_bytes || text.front() == ' ' || text.back() == ' ' ||
        text.find(separator) != std::string_view::npos) return false;
    for (unsigned char c : text) if (c < 0x20 || c == 0x7f) return false;
    return true;
}

// Borrowed views, valid while group lives. An invalid or plain caption has zero parts.
inline Breadcrumb Split(std::string_view group) noexcept {
    if (group.size() > max_bytes) return {};
    Breadcrumb result;
    while (result.count < max_depth) {
        const auto end = group.find(separator);
        auto label = group.substr(0, end);
        if (!ValidCaption(label)) return {};
        result.parts[result.count++] = label;
        if (end == std::string_view::npos) return result.count >= 2 ? result : Breadcrumb{};
        group.remove_prefix(end + separator.size());
    }
    return {};
}

// Pass to Command(...).Group(menu::Path({"Tools", "Convert"}), true).
// Throws before command registration on malformed or oversized paths.
inline std::string Path(std::initializer_list<std::string_view> parts) {
    if (parts.size() < 2 || parts.size() > max_depth) throw std::invalid_argument("menu depth");
    std::string out;
    for (auto part : parts) {
        if (!ValidCaption(part)) throw std::invalid_argument("menu caption");
        if (!out.empty()) out.append(separator);
        if (out.size() + part.size() > max_bytes) throw std::invalid_argument("menu group exceeds 32 bytes");
        out.append(part);
    }
    return out;
}

} // namespace pulse::sdk::menu
