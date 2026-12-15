#pragma once
#include <cstddef>

namespace pulse::app {
// Debounce broad scans more than a direct lookup. No filesystem calls on edit.
constexpr unsigned SearchInputDelay(bool content, size_t characters, bool indexed) {
    if (!content || indexed) return characters <= 1 ? 45u : 20u;
    return characters <= 1 ? 120u : 75u;
}
} // namespace pulse::app
