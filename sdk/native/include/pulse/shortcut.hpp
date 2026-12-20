#pragma once
#include "commands.h"
#include <optional>
#include <string_view>

namespace pulse::sdk {

enum class ShortcutModifier : uint32_t {
    None = 0, Ctrl = PULSE_COMMAND_CTRL, Shift = PULSE_COMMAND_SHIFT, Alt = PULSE_COMMAND_ALT
};
constexpr ShortcutModifier operator|(ShortcutModifier left, ShortcutModifier right) noexcept {
    return static_cast<ShortcutModifier>(static_cast<uint32_t>(left) | static_cast<uint32_t>(right));
}

struct CommandShortcut {
    uint32_t key = 0;
    ShortcutModifier modifiers = ShortcutModifier::None;

    constexpr bool Valid() const noexcept {
        const auto bits = static_cast<uint32_t>(modifiers);
        if ((bits & ~7u) != 0) return false;
        if (!key) return !bits; // explicit clear
        if (key >= 0x70 && key <= 0x87) return true; // VK_F1..VK_F24
        return ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) &&
               (bits & (PULSE_COMMAND_CTRL | PULSE_COMMAND_ALT)) != 0;
    }
};

// A single owner-window chord. No keyboard hooks or global registrations.
// Accept ASCII Ctrl/Shift/Alt in any order, followed by a letter, digit or F1..F24.
inline constexpr std::optional<CommandShortcut> ParseShortcut(std::string_view text) noexcept {
    if (text.empty() || text.size() > 64) return std::nullopt;
    const auto upper = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; };
    const auto matches = [upper](std::string_view token, std::string_view word) {
        if (token.size() != word.size()) return false;
        for (size_t i = 0; i < word.size(); ++i) if (upper(token[i]) != word[i]) return false;
        return true;
    };
    uint32_t mask = 0;
    for (;;) {
        const auto plus = text.find('+');
        auto token = text.substr(0, plus);
        while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
        while (!token.empty() && token.back() == ' ') token.remove_suffix(1);
        if (token.empty()) return std::nullopt;
        if (plus != text.npos) {
            uint32_t bit = 0;
            if (matches(token, "CTRL")) bit = PULSE_COMMAND_CTRL;
            else if (matches(token, "ALT")) bit = PULSE_COMMAND_ALT;
            else if (matches(token, "SHIFT")) bit = PULSE_COMMAND_SHIFT;
            if (!bit || (mask & bit)) return std::nullopt;
            mask |= bit;
            text.remove_prefix(plus + 1);
            continue;
        }
        CommandShortcut result{0, static_cast<ShortcutModifier>(mask)};
        if (token.size() == 1) {
            const char key = upper(token.front());
            if (!(key >= 'A' && key <= 'Z') && !(key >= '0' && key <= '9')) return std::nullopt;
            result.key = static_cast<uint32_t>(key);
        } else {
            if (token.size() > 3 || upper(token.front()) != 'F' || token[1] == '0') return std::nullopt;
            uint32_t index = 0;
            for (const char digit : token.substr(1)) {
                if (digit < '0' || digit > '9') return std::nullopt;
                index = index * 10 + static_cast<uint32_t>(digit - '0');
            }
            result.key = 0x70u + index - 1;
        }
        if (!result.Valid()) return std::nullopt;
        return result;
    }
}
} // namespace pulse::sdk
