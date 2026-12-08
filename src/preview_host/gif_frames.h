#pragma once
#include "gif_decoder.h"
#include "preview_file_utils.h"
#include <windows.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pulse::preview {
inline bool DecodeGifFrame(const std::wstring& path, DWORD attrs, UINT pixels,
    uint32_t frame_index, std::vector<uint8_t>& out, UINT& width, UINT& height, UINT& stride,
    uint32_t& frame_count, uint32_t& delay_ms, uint32_t& loop_count,
    UINT& source_width, UINT& source_height, std::wstring* error = nullptr) {
    if (IsOfflinePlaceholder(attrs)) return false;
    GifFrame frame;
    if (!DecodeGifCached(path, pixels, frame_index, frame, pixels)) {
        if (error) {
            const bool budget = frame.error == L"gif-canvas-budget" ||
                                frame.error == L"gif-frame-bounds" ||
                                frame.error == L"gif-memory-budget" ||
                                frame.error == L"gif-file-budget";
            *error = budget ? L"gif-resource-limit" : frame.error;
        }
        return false;
    }
    out = std::move(frame.pixels);
    width = frame.width;
    height = frame.height;
    stride = frame.stride;
    frame_count = frame.count;
    delay_ms = frame.delay;
    loop_count = frame.loops;
    source_width = frame.source_width;
    source_height = frame.source_height;
    return true;
}
}
