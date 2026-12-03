// shell_bitmap.h - Shell thumbnail bitmaps (IThumbnailProvider, the
// thumbnail cache, IShellItemImageFactory) as top-down premultiplied BGRA.
#pragma once

#include <windows.h>
#include <thumbcache.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pulse::preview {

// What the alpha byte of a Shell bitmap means is read from the pixels; the
// provider's WTS_ALPHATYPE label does not settle it. Explorer's photo
// provider labels transparent WebP and PNG thumbnails WTSAT_RGB yet returns
// their straight alpha, and what the invisible pixels hold is up to the
// encoder: white for Photoshop, black for cwebp. Honouring the label showed
// those areas white or black instead of transparent.
//  - An all-zero alpha plane is an opaque bitmap (a plain 32bpp DIB).
//  - Premultiplied pixels never exceed their alpha, so a colour channel above
//    it marks straight alpha; that bitmap is premultiplied here.
//  - Anything else is already premultiplied (or opaque) and kept.
// Reading straight pixels as premultiplied added them onto the background:
// washed-out or white thumbnails.
inline void NormalizeShellAlpha(std::vector<uint8_t>& px) {
    bool any_alpha = false, straight = false;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const uint8_t a = px[i + 3];
        if (a) any_alpha = true;
        if (px[i] > a || px[i + 1] > a || px[i + 2] > a) straight = true;
    }
    if (!any_alpha) {
        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
        return;
    }
    if (!straight) return;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const uint32_t a = px[i + 3];
        if (a == 255) continue;
        for (size_t c = 0; c < 3; ++c)
            px[i + c] = static_cast<uint8_t>((px[i + c] * a + 127u) / 255u);
    }
}

// Any HBITMAP - DIB section or device bitmap, any depth - copied top-down as
// 32bpp and normalized as above (the alpha type label is accepted but not
// trusted). Bitmaps over 16384 px on a side are refused.
inline bool ShellBitmapToPbgra(HBITMAP bitmap, WTS_ALPHATYPE /*label*/, std::vector<uint8_t>& out,
                               UINT& width, UINT& height, UINT& stride) {
    out.clear();
    if (!bitmap) return false;
    DIBSECTION dib{};
    const int obj_size = GetObjectW(bitmap, sizeof(dib), &dib);
    const BITMAP& info = dib.dsBm;
    if (obj_size < static_cast<int>(sizeof(BITMAP)) || info.bmWidth <= 0 || info.bmHeight == 0)
        return false;
    const LONG w = info.bmWidth;
    const LONG h = info.bmHeight < 0 ? -info.bmHeight : info.bmHeight;
    if (w > 16384 || h > 16384) return false;
    const size_t row_bytes = static_cast<size_t>(w) * 4;
    const size_t total_bytes = row_bytes * static_cast<size_t>(h);
    // GetObject normalizes DIBSECTION.biHeight to positive even for top-down
    // DIBs. Let GDI perform the conversion; copying bmBits based on that sign
    // flips cached Shell thumbnails when the provider returns a top-down DIB.
    BITMAPINFO header{};
    header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    header.bmiHeader.biWidth = w;
    header.bmiHeader.biHeight = -h;   // top-down
    header.bmiHeader.biPlanes = 1;
    header.bmiHeader.biBitCount = 32;
    header.bmiHeader.biCompression = BI_RGB;
    out.resize(total_bytes);
    HDC dc = CreateCompatibleDC(nullptr);
    const int rows = dc ? GetDIBits(dc, bitmap, 0, static_cast<UINT>(h), out.data(), &header,
                                    DIB_RGB_COLORS) : 0;
    if (dc) DeleteDC(dc);
    if (rows != h) {
        out.clear();
        return false;
    }
    NormalizeShellAlpha(out);
    width = static_cast<UINT>(w);
    height = static_cast<UINT>(h);
    stride = static_cast<UINT>(row_bytes);
    return true;
}

// A Shell cache hit marked LOWQUALITY may be smaller than the selected-file
// preview. Ask once at the requested edge; never replace usable cached pixels
// with a failed or smaller result. Grid and cache-only reads stay cache-only on hit.
template<class Extract>
inline bool CopyCachedShellPreview(HBITMAP cached, WTS_ALPHATYPE cached_alpha, WTS_CACHEFLAGS flags,
                                   UINT requested, bool refine, Extract&& extract, std::vector<uint8_t>& out,
                                   UINT& width, UINT& height, UINT& stride) {
    if (refine && cached && requested && (flags & WTS_LOWQUALITY)) {
        struct OwnedBitmap {
            HBITMAP value = nullptr;
            ~OwnedBitmap() { if (value) DeleteObject(value); }
        } fresh;
        WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
        if (extract(requested, fresh.value, alpha) && fresh.value) {
            const auto edge = [](HBITMAP bitmap) -> UINT {
                BITMAP b{};
                if (!GetObjectW(bitmap, sizeof(b), &b) || b.bmWidth <= 0 || b.bmWidth > 16384 ||
                    !b.bmHeight || b.bmHeight < -16384 || b.bmHeight > 16384) return 0;
                const LONG h = b.bmHeight < 0 ? -b.bmHeight : b.bmHeight;
                return static_cast<UINT>(b.bmWidth > h ? b.bmWidth : h);
            };
            const auto cached_edge = edge(cached), fresh_edge = edge(fresh.value);
            // The cache API can scale a LOWQUALITY entry to the target edge.
            const bool sharper = fresh_edge > cached_edge || (fresh_edge == cached_edge && fresh_edge >= requested);
            if (fresh_edge && sharper &&
                ShellBitmapToPbgra(fresh.value, alpha, out, width, height, stride)) return true;
        }
    }
    return ShellBitmapToPbgra(cached, cached_alpha, out, width, height, stride);
}

} // namespace pulse::preview
