#pragma once

#include <cstdint>

namespace pulse::preview {

// The top range of the 16-bit worksheet continuation token addresses groups
// of drawing anchors. Row continuations and drawing continuations are independent.
inline constexpr uint32_t kDrawingChunkBase = 0xf000u;
inline constexpr uint32_t kDrawingBatch = 8;
inline constexpr uint32_t kInitialDrawings = 16;
inline constexpr uint32_t kSheetDrawingLimit = 4096;

} // namespace pulse::preview
