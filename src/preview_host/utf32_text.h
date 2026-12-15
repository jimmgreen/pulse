#pragma once
#include "../ipc/preview_protocol.h"
#include <span>

namespace pulse::preview {

inline ipc::PreviewTextEncoding Utf32Bom(std::span<const uint8_t> bytes) {
    if (bytes.size() >= 4 && bytes[0] == 0xFF && bytes[1] == 0xFE && !bytes[2] && !bytes[3])
        return ipc::PreviewTextEncoding::Utf32Le;
    if (bytes.size() >= 4 && !bytes[0] && !bytes[1] && bytes[2] == 0xFE && bytes[3] == 0xFF)
        return ipc::PreviewTextEncoding::Utf32Be;
    return ipc::PreviewTextEncoding::Unknown;
}

// The first slice has already consumed its BOM. Return source bytes, since
// a supplementary code point occupies two UTF-16 units but just one UTF-32 unit.
inline size_t AppendUtf32Slice(std::span<const uint8_t> bytes, ipc::PreviewTextEncoding utf32,
                               bool truncated, std::wstring& text, size_t max_chars) {
    const bool le = utf32 == ipc::PreviewTextEncoding::Utf32Le;
    text.reserve(bytes.size() / 4);
    size_t i = 0;
    for (; i + 3 < bytes.size(); i += 4) {
        uint32_t cp = 0;
        for (size_t j = 0; j < 4; ++j) cp = (cp << 8) | bytes[i + (le ? 3 - j : j)];
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (text.size() + (cp > 0xFFFF ? 2u : 1u) > max_chars) return i;
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            text.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
            cp = 0xDC00 + (cp & 0x3FF);
        }
        text.push_back(static_cast<wchar_t>(cp));
    }
    if (i < bytes.size() && !truncated && text.size() < max_chars) {
        text.push_back(static_cast<wchar_t>(0xFFFD));
        return bytes.size();
    }
    return i;
}

inline void AppendUtf32(std::span<const uint8_t> bytes, ipc::PreviewTextEncoding utf32, bool truncated,
                        std::wstring& text) {
    if (bytes.size() >= 4) AppendUtf32Slice(bytes.subspan(4), utf32, truncated, text, text.max_size());
}

} // namespace pulse::preview
