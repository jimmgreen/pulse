#pragma once

#include <cstdint>
#include <string_view>

namespace pulse::preview {

// The top range of the 16-bit worksheet continuation token addresses groups
// of drawing anchors. Row continuations and drawing continuations are independent.
inline constexpr uint32_t kDrawingChunkBase = 0xf000u;
inline constexpr uint32_t kDrawingBatch = 8;
inline constexpr uint32_t kInitialDrawings = 16;
inline constexpr uint32_t kSheetDrawingLimit = 4096;

// Match only names emitted by the document image cache. Both the payload
// reader and the deferred image drawer must accept the same set of formats.
inline bool IsSheetImageName(std::wstring_view name) {
    if (name.size() <= 17 ||
        name.substr(0, 16).find_first_not_of(L"0123456789abcdef") != std::wstring_view::npos) return false;
    const auto ext = name.substr(16);
    return ext == L".png" || ext == L".jpg" || ext == L".gif" || ext == L".bmp" ||
           ext == L".webp" || ext == L".emf" || ext == L".wmf";
}

} // namespace pulse::preview
