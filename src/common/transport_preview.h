#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace pulse::preview {
// .ts/.mts are also TypeScript. A suffix alone is never a media verdict.
inline constexpr bool IsAmbiguousTransportPath(std::wstring_view path) {
    const auto dot = path.find_last_of(L'.');
    if (dot == path.npos) return false;
    const auto ext = path.substr(dot);
    const auto lower = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c; };
    return (ext.size() == 3 && lower(ext[1]) == L't' && lower(ext[2]) == L's') ||
           (ext.size() == 4 && lower(ext[1]) == L'm' && lower(ext[2]) == L't' && lower(ext[3]) == L's');
}
inline bool HasTransportPacketHeaders(std::span<const uint8_t> head) {
    const auto packets = [&](size_t offset, size_t stride) {
        if (head.size() < 3 * stride) return false;
        // Plain TypeScript can coincidentally contain three aligned ASCII Gs.
        bool binary = false;
        for (auto b : head.first(3 * stride))
            if (b < 8 || b >= 128) { binary = true; break; }
        if (!binary) return false;
        for (size_t i = 0; i < 3; ++i) {
            const auto at = offset + i * stride;
            // sync byte, then a valid adaptation-field control (00 is reserved).
            if (at + 4 > head.size() || head[at] != 0x47 || !(head[at + 3] & 0x30)) return false;
        }
        return true;
    };
    return packets(0, 188) || packets(4, 192);
}
}
