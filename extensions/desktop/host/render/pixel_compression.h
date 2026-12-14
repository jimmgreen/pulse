// The Windows codec operates on byte buffers. Keep handle lifetimes local
// to the calling thread and validate the exact decoded size.
#pragma once

#include <windows.h>
#include <compressapi.h>

#pragma comment(lib, "cabinet.lib")

namespace pulse::desktop::render {

inline DWORD CompressPixels(const void* pixels, size_t bytes, BYTE* dst, size_t limit, size_t& written) noexcept {
    COMPRESSOR_HANDLE encoder = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &encoder)) return GetLastError();
    const BOOL ok = Compress(encoder, const_cast<void*>(pixels), bytes, dst, limit, &written);
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    CloseCompressor(encoder);
    return error;
}

inline bool DecompressPixels(BYTE* packed, size_t size, void* pixels, size_t bytes) noexcept {
    DECOMPRESSOR_HANDLE decoder = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &decoder)) return false;
    SIZE_T written = 0;
    const BOOL ok = Decompress(decoder, packed, size, pixels, bytes, &written);
    CloseDecompressor(decoder);
    return ok && written == bytes;
}

}  // namespace pulse::desktop::render
