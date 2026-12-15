#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace pulse::preview {
bool DecodeGzip(std::span<uint8_t> input, size_t max_bytes, std::vector<uint8_t>& output);
bool DecodeWuffsRaster(std::span<uint8_t> input, std::wstring_view ext, unsigned cap,
    std::vector<uint8_t>& pixels, unsigned& width, unsigned& height, unsigned& stride,
    unsigned& source_width, unsigned& source_height);
}
