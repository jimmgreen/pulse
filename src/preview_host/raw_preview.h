#pragma once

#include "preview_properties.h"
#include "../common/raw_container.h"
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::preview {

struct RawExtractedPreview {
    enum class Kind { None, Jpeg, Rgb8 } kind = Kind::None;
    std::vector<uint8_t> bytes;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t effective_orientation = 1;
    uint32_t container_orientation = 1;
    bool jpeg_is_progressive = false;
    bool jpeg_needs_coefficients = false;
    bool has_small_fallback = false;
    raw_container::RawJpegCandidate fallback_jpeg{};
};

// Inspects RAW container headers and reads ONLY the optimal embedded preview
// slice (or returns false if no adequate embedded preview exists). Even on
// false, container_orientation, source_width/source_height, and
// has_small_fallback / fallback_jpeg are populated when container metadata was
// parsed cleanly.
bool ExtractRawPreview(const std::wstring& path, UINT cap, bool allow_small_preview,
                       RawExtractedPreview& out);

// Reads an already-located JPEG slice from `path` with full sharing.
bool ReadRawJpegSlice(const std::wstring& path, const raw_container::RawJpegCandidate& cand,
                      std::vector<uint8_t>& out);

// Converts an extracted 24bpp RGB preview slice into top-down 32bpp PBGRA,
// scales down to fit `cap` x `cap` (never enlarging), and applies
// `preview.effective_orientation`.
bool DecodeRawRgbPreview(const RawExtractedPreview& preview, UINT cap, std::vector<uint8_t>& out,
                         UINT& width, UINT& height, UINT& stride);

// Extracts RAW image dimensions, timestamp, camera, lens, and exposure rows
// directly from container/EXIF headers without Shell COM or subprocesses.
bool ReadRawProperties(const std::wstring& path, bool rich, std::vector<PreviewPropertyValue>& rows,
                       size_t max_rows);

}  // namespace pulse::preview
