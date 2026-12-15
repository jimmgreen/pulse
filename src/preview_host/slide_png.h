#pragma once

#include "request_cancel.h"
#include <cstddef>
#include <cstdint>
#include <vector>
#include <wincodec.h>
#include <wrl/client.h>

namespace pulse::preview::slide_png {

extern "C" int pulse_preview_png_bgra(const uint8_t* pixels, size_t bytes, uint32_t width, uint32_t height,
                                      uint32_t stride, int (*cancelled)(),
                                      int (*write)(void*, const uint8_t*, size_t), void* context);

inline bool TryEncode(IWICBitmap* bitmap, UINT width, UINT height, std::vector<unsigned char>& output) {
    Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
    UINT stride = 0, bytes = 0;
    BYTE* pixels = nullptr;
    if (FAILED(bitmap->Lock(nullptr, WICBitmapLockRead, &lock)) || FAILED(lock->GetStride(&stride)) ||
        FAILED(lock->GetDataPointer(&bytes, &pixels)) || !pixels)
        return false;

    // The encoder and both callbacks run synchronously on the request thread.
    return pulse_preview_png_bgra(pixels, bytes, width, height, stride,
        []() noexcept -> int { return IsCurrentRequestCancelled() ? 1 : 0; },
        [](void* context, const uint8_t* data, size_t size) noexcept -> int {
            if (!size || size > (72u << 20) || IsCurrentRequestCancelled()) return 0;
            try {
                static_cast<std::vector<unsigned char>*>(context)->assign(data, data + size);
                return 1;
            } catch (...) {
                return 0;
            }
        }, &output) != 0;
}

}  // namespace pulse::preview::slide_png
