// metafile_raster.cpp — GDI+ rendering of WMF/EMF previews.
//
// Metafiles sit outside the other two preview paths: WIC only decodes them when
// its metafile codec is installed (absent on some machines, which surfaced as an
// "image-decode-failed" preview), and the shell exposes no thumbnail provider
// for them.
//
// They are played through GDI+ rather than plain GDI: Office clip art is usually
// EMF+ stored inside an EMF container, and PlayEnhMetaFile silently skips the
// EMF+ records, which produced a blank page. GDI+ is the one renderer that
// covers plain WMF, plain EMF and EMF+ alike.
#include "metafile_raster.h"

#include "../common/path_utils.h"
#include <objbase.h>
#include <shlwapi.h>
#include <wrl/client.h>

// gdiplus.h expects min/max as callable names, while windows.h brought the
// macros in; std::max stays available through the parenthesised form below.
#undef min
#undef max
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>

#include <cmath>

namespace pulse::preview {
namespace {

// Refuse absurd declared extents instead of allocating for them.
constexpr UINT kMaxDeclaredEdge = 32768;

// Started once per process, on first use: the host only needs GDI+ when a
// metafile is actually opened. The token is intentionally never shut down.
bool EnsureGdiplus() {
    static const bool ready = [] {
        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR token = 0;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    return ready;
}

bool RenderMetafile(Gdiplus::Metafile& source, UINT max_edge, bool transparent, bool render_at_target,
                    std::vector<unsigned char>& pixels, UINT& width, UINT& height, UINT& stride,
                    UINT& source_width, UINT& source_height, std::wstring* error) {
    const auto fail = [error](const wchar_t* text) {
        if (error) *error = text;
        return false;
    };
    if (source.GetLastStatus() != Gdiplus::Ok) return fail(L"metafile-load-failed");

    UINT declared_w = source.GetWidth();
    UINT declared_h = source.GetHeight();
    // Placeable WMFs declare logical units per inch, not screen pixels. Keep
    // the nominal (and grid) size that GDI+ used for its flattened bitmap.
    Gdiplus::MetafileHeader header{};
    if (source.GetMetafileHeader(&header) == Gdiplus::Ok && header.IsWmfPlaceable()) {
        HDC screen = GetDC(nullptr);
        const double dpi_x = screen ? GetDeviceCaps(screen, LOGPIXELSX) : 96.0;
        const double dpi_y = screen ? GetDeviceCaps(screen, LOGPIXELSY) : 96.0;
        if (screen) ReleaseDC(nullptr, screen);
        const double w = declared_w * dpi_x / header.GetDpiX();
        const double h = declared_h * dpi_y / header.GetDpiY();
        if (!(w > 0.0 && w <= kMaxDeclaredEdge && h > 0.0 && h <= kMaxDeclaredEdge))
            return fail(L"metafile-extent-missing");
        declared_w = (std::max)(1u, static_cast<UINT>(w + 0.5));
        declared_h = (std::max)(1u, static_cast<UINT>(h + 0.5));
    }
    if (declared_w == 0 || declared_h == 0 ||
        declared_w > kMaxDeclaredEdge || declared_h > kMaxDeclaredEdge)
        return fail(L"metafile-extent-missing");

    const UINT longest = (std::max)(declared_w, declared_h);
    const double scale = render_at_target || longest > max_edge
        ? static_cast<double>(max_edge) / longest : 1.0;
    const UINT out_width = (std::max)(1u, static_cast<UINT>(declared_w * scale + 0.5));
    const UINT out_height = (std::max)(1u, static_cast<UINT>(declared_h * scale + 0.5));

    // Render directly into the top-down, premultiplied BGRA buffer uploaded
    // by D2D. Avoid a second full bitmap and a LockBits copy at high zoom.
    const UINT pitch = out_width * 4;
    std::vector<unsigned char> buffer(static_cast<size_t>(pitch) * out_height);
    Gdiplus::Bitmap target(out_width, out_height, static_cast<INT>(pitch),
                           PixelFormat32bppPARGB, buffer.data());
    if (target.GetLastStatus() != Gdiplus::Ok) return fail(L"metafile-surface-failed");

    {
        Gdiplus::Graphics graphics(&target);
        if (graphics.GetLastStatus() != Gdiplus::Ok) return fail(L"metafile-surface-failed");
        graphics.SetCompositingMode(transparent ? Gdiplus::CompositingModeSourceOver :
                                                 Gdiplus::CompositingModeSourceCopy);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        // Standalone files have a white page. Embedded art must leave the
        // underlying text, grid or slide visible outside its painted strokes.
        if (!transparent) graphics.Clear(Gdiplus::Color(255, 255, 255, 255));
        if (graphics.DrawImage(&source, Gdiplus::Rect(0, 0,
                static_cast<INT>(out_width), static_cast<INT>(out_height))) != Gdiplus::Ok)
            return fail(L"metafile-render-failed");
    }

    pixels.swap(buffer);
    stride = pitch;
    width = out_width;
    height = out_height;
    source_width = declared_w;
    source_height = declared_h;
    return true;
}

} // namespace

bool RasterizeMetaFile(const std::wstring& path, UINT max_edge,
                       std::vector<unsigned char>& pixels,
                       UINT& width, UINT& height, UINT& stride,
                       UINT& source_width, UINT& source_height,
                       std::wstring* error, bool render_at_target) {
    pixels.clear();
    if (max_edge == 0) max_edge = 1024;
    if (!EnsureGdiplus()) {
        if (error) *error = L"metafile-no-gdiplus";
        return false;
    }
    const auto shell_path = path::StripExtendedPathPrefix(path);
    Gdiplus::Metafile source(shell_path.c_str());
    const bool embedded = shell_path.find(L"\\Pulse\\QuickLook\\") != std::wstring::npos;
    return RenderMetafile(source, max_edge, embedded, render_at_target, pixels, width, height, stride,
                          source_width, source_height, error);
}

bool RasterizeSlideMetafile(std::span<const unsigned char> bytes, UINT edge,
                            std::vector<unsigned char>& pixels, UINT& width, UINT& height, UINT& stride) {
    if (bytes.empty() || bytes.size() > (32u << 20) || !edge || edge > 4096 || !EnsureGdiplus()) return false;
    // GDI+ fails loading these metafiles from a memory-backed IWICStream.
    // Keep a seekable shell stream alive through the last playback operation.
    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    if (!stream) return false;
    Gdiplus::Metafile source(stream.Get());
    UINT source_width = 0, source_height = 0;
    return RenderMetafile(source, edge, true, true, pixels, width, height, stride,
                          source_width, source_height, nullptr);
}

} // namespace pulse::preview
