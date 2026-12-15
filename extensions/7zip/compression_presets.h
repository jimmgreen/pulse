#pragma once
#include <charconv>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace pulse::seven_zip::presets {
using States = std::map<std::string, std::string>;

// This allow-list deliberately excludes names, paths, secret fields and vault
// indices. The numeric portion is versioned by the preset file's magic.
struct Field { const char* key; char max; };
inline constexpr Field fields[] = {
    {"format", '5'}, {"level", '5'}, {"batch", '1'}, {"volume", '5'}, {"unit", '1'}, {"zipmethod", '1'},
    {"solid", 0}, {"protect", 0}, {"names", 0}, {"verify", 0}
};
inline std::string Encode(const States& state) {
    std::string value;
    for (const auto& [key, max] : fields) {
        const auto& field = state.at(key);
        if (max) {
            if (field.size() != 1 || field.front() < '0' || field.front() > max) return {};
            value += field;
        } else value += field == "true" ? '1' : '0';
    }
    if (state.at("volume") == "5") value += state.at("amount");
    return value;
}
inline bool Decode(std::string_view value, States& out) {
    for (const auto& [key, max] : fields) {
        if (value.empty() || value.front() < '0' || value.front() > (max ? max : '1')) return false;
        out[key] = max ? std::string(1, value.front()) : (value.front() == '1' ? "true" : "false");
        value.remove_prefix(1);
    }
    if (out["volume"] == "5") {
        uint64_t n = 0;
        const auto r = std::from_chars(value.data(), value.data() + value.size(), n);
        if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || !n ||
            n > static_cast<uint64_t>(INT64_MAX) >> (out["unit"] == "1" ? 30 : 20)) return false;
    } else if (!value.empty()) return false;
    out["amount"] = value;
    return true;
}
inline size_t Index(const States& state) {
    const auto it = state.find("preset");
    if (it == state.end()) return 0;
    const auto& value = it->second;
    size_t selected = 0;
    const auto r = std::from_chars(value.data(), value.data() + value.size(), selected);
    return r.ec == std::errc{} && r.ptr == value.data() + value.size() ? selected : SIZE_MAX;
}
} // namespace pulse::seven_zip::presets
