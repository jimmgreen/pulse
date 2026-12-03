#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::preview {
// Decode the first Netpbm/PFM image, or a supported uncompressed DPX element.
// Input and requested output are bounded independently. Outputs change only on success.
bool DecodePortableRaster(const std::wstring& path, std::wstring_view ext, UINT cap, std::vector<uint8_t>& pixels,
    UINT& width, UINT& height, UINT& stride, UINT& source_width, UINT& source_height);
}
