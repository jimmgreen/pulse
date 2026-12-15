#include "folder_thumbnail.h"
#include "shell_bitmap.h"
#include "shared_image_file.h"
#include "../common/fast_bmp_thumb.h"
#include "../common/folder_card_pictures.h"
#include "../common/folder_card_atlas.h"
#include "../fs/cloud_state.h"
#include <objidl.h>
#include <gdiplus.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "preview_codec_utils.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace pulse::preview {
namespace {
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
constexpr DWORD kSkip = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
    FILE_ATTRIBUTE_REPARSE_POINT | ::pulse::fs::kCloudPlaceholderAttrs;
constexpr uint64_t kCacheLimit = 64ull * 1024 * 1024;
#ifdef PULSE_FOLDER_THUMBNAIL_TESTING
thread_local DWORD test_budget_ms = 450;
thread_local unsigned test_completed_pictures = ~0u;
#endif
struct Entry { std::wstring name; WIN32_FIND_DATAW data{}; int rank = 2; };
struct Picture { std::vector<uint8_t> data; UINT width = 0, height = 0; std::wstring label; };
struct DiagnosticTrace;
thread_local DiagnosticTrace* active_trace = nullptr;
struct DiagnosticTrace {
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER start{}, frequency{};
    DiagnosticTrace* previous = active_trace;
    DiagnosticTrace() {
        wchar_t path[32768]{};
        const DWORD length = GetEnvironmentVariableW(L"PULSE_TEST_FOLDER_BACKEND_TRACE", path, 32768);
        if (length && length < 32768) {
            file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            QueryPerformanceFrequency(&frequency); QueryPerformanceCounter(&start);
        }
        active_trace = this;
    }
    ~DiagnosticTrace() {
        Log("request_end"); active_trace = previous;
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    void Log(const char* stage, uint64_t detail = 0) const {
        if (file == INVALID_HANDLE_VALUE || !frequency.QuadPart) return;
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        const double ms = double(now.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
        char line[192];
        const int count = std::snprintf(line, sizeof(line), "pid=%lu request=%lld ms=%.3f stage=%s detail=%llu\r\n",
            GetCurrentProcessId(), start.QuadPart, ms, stage, static_cast<unsigned long long>(detail));
        if (count > 0 && count < static_cast<int>(sizeof(line))) {
            DWORD written = 0; WriteFile(file, line, static_cast<DWORD>(count), &written, nullptr);
        }
    }
};
void Trace(const char* stage, uint64_t detail = 0) { if (active_trace) active_trace->Log(stage, detail); }
std::mutex g_gdiplus_mutex;
ULONG_PTR g_gdiplus_token = 0;
bool EnsureGdiPlusStarted() {
    std::lock_guard lock(g_gdiplus_mutex);
    if (g_gdiplus_token) return true;
    Trace("gdi_start_begin");
    Gdiplus::GdiplusStartupInput input;
    const auto status = Gdiplus::GdiplusStartup(&g_gdiplus_token, &input, nullptr);
    Trace("gdi_start_end", status);
    return status == Gdiplus::Ok && g_gdiplus_token != 0;
}
struct ExplorerFolderCacheState {
    bool hit = false;
    unsigned misses = 0;
};
std::mutex g_folder_explorer_mutex;
std::unordered_map<std::wstring, ExplorerFolderCacheState> g_folder_explorer_states;
std::wstring FolderCacheKey(const std::wstring& file_path) {
    const size_t slash = file_path.find_last_of(L"\\/");
    std::wstring dir = slash == std::wstring::npos ? std::wstring() : file_path.substr(0, slash);
    if (!dir.empty()) CharLowerBuffW(dir.data(), static_cast<DWORD>(dir.size()));
    return dir;
}
struct FindHandle { HANDLE value; ~FindHandle() { if (value != INVALID_HANDLE_VALUE) FindClose(value); } };
uint64_t HashBytes(uint64_t hash, const void* bytes, size_t size) {
    const auto* p = static_cast<const uint8_t*>(bytes);
    for (size_t i = 0; i < size; ++i) { hash ^= p[i]; hash *= 1099511628211ull; }
    return hash;
}
uint64_t HashText(uint64_t hash, const std::wstring& text) {
    return HashBytes(hash, text.data(), text.size() * sizeof(wchar_t));
}
std::wstring Extension(const std::wstring& path) {
    auto pos = path.find_last_of(L'.');
    std::wstring ext = pos == std::wstring::npos ? L"" : path.substr(pos);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return ext;
}
int Rank(const std::wstring& name) { return ::pulse::FolderCardPictureRank(name); }
bool LocalFolder(std::wstring path, WIN32_FILE_ATTRIBUTE_DATA& info) {
    const std::wstring original = path;
    if (path.starts_with(L"\\\\?\\UNC\\")) return false;
    if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    const std::wstring root = path.substr(0, 3);
    const UINT type = GetDriveTypeW(root.c_str());
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) return false;
    // Reject ancestor junctions as well: a local-looking path can lead to a share.
    for (size_t end = 3; ; ) {
        const auto prefix = std::wstring(L"\\\\?\\") + path.substr(0, end);
        const DWORD attrs = GetFileAttributesW(prefix.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | ::pulse::fs::kCloudPlaceholderAttrs))) return false;
        if (end >= path.size()) break;
        end = path.find_first_of(L"\\/", end + 1);
        if (end == std::wstring::npos) end = path.size();
    }
    return GetFileAttributesExW(original.c_str(), GetFileExInfoStandard, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
bool Pixels(IWICImagingFactory* factory, IWICBitmapSource* source, UINT cap, Picture& out) {
    Trace("pixels_begin");
    UINT w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || !w || !h || uint64_t(w) * h > 64000000) return false;
    const double scale = std::min(1.0, double(cap) / std::max(w, h));
    out.width = std::max(1u, UINT(w * scale)); out.height = std::max(1u, UINT(h * scale));
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(source,
        out.width, out.height, WICBitmapInterpolationModeFant))) return false;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) || FAILED(converter->Initialize(scaler.Get(),
        GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    out.data.resize(size_t(out.width) * out.height * 4);
    Trace("copy_pixels_begin", uint64_t(w) * h);
    const HRESULT copied = converter->CopyPixels(nullptr, out.width * 4, static_cast<UINT>(out.data.size()), out.data.data());
    Trace("copy_pixels_end", static_cast<uint32_t>(copied));
    return SUCCEEDED(copied);
}
bool CachedPicture(IWICImagingFactory* factory, IThumbnailCache*& cache_slot, bool& cache_attempted,
                   const std::wstring& path, UINT cap, Picture& out, bool extract = false, bool force = false) {
    const std::wstring dir_key = FolderCacheKey(path);
    if (!extract && !force) {
        std::lock_guard lock(g_folder_explorer_mutex);
        const auto it = g_folder_explorer_states.find(dir_key);
        if (it != g_folder_explorer_states.end() && !it->second.hit && it->second.misses >= 2) return false;
    }
    ComPtr<IShellItem> item;
    Trace("shell_item_begin");
    const HRESULT item_status = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item));
    Trace("shell_item_end", static_cast<uint32_t>(item_status));
    if (FAILED(item_status)) return false;
    if (!cache_slot && !cache_attempted) {
        cache_attempted = true;
        Trace("shell_cache_create_begin");
        const HRESULT cache_status = CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&cache_slot));
        Trace("shell_cache_create_end", static_cast<uint32_t>(cache_status));
        if (FAILED(cache_status)) cache_slot = nullptr;
    }
    if (!cache_slot) return false;
    ComPtr<ISharedBitmap> shared;
    WTS_CACHEFLAGS flags{}; WTS_THUMBNAILID id{};
    Trace("shell_get_begin", force ? 2 : extract ? 1 : 0);
    const HRESULT thumbnail_status = cache_slot->GetThumbnail(item.Get(), cap,
        force ? WTS_FORCEEXTRACTION : (extract ? WTS_EXTRACT : WTS_INCACHEONLY), &shared, &flags, &id);
    Trace("shell_get_end", static_cast<uint32_t>(thumbnail_status));
    bool made = false;
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(thumbnail_status) && shared &&
        SUCCEEDED(shared->GetSharedBitmap(&bitmap)) && bitmap) {
        WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
        if (FAILED(shared->GetFormat(&alpha))) alpha = WTSAT_UNKNOWN;
        // Straight-alpha cache entries labelled ARGB were read as premultiplied
        // (washed-out pictures); shell_bitmap.h settles what the alpha means.
        std::vector<uint8_t> pbgra;
        UINT width = 0, height = 0, stride = 0;
        ComPtr<IWICBitmap> source;
        made = ShellBitmapToPbgra(bitmap, alpha, pbgra, width, height, stride) &&
            SUCCEEDED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA,
                stride, static_cast<UINT>(pbgra.size()), pbgra.data(), &source)) &&
            Pixels(factory, source.Get(), cap, out);
    }
    if (!extract && !force) {
        std::lock_guard lock(g_folder_explorer_mutex);
        if (g_folder_explorer_states.size() > 256) g_folder_explorer_states.clear();
        auto& st = g_folder_explorer_states[dir_key];
        if (made) { st.hit = true; st.misses = 0; }
        else ++st.misses;
    }
    return made;
}
bool ReadPicture(IWICImagingFactory* factory, const std::wstring& path, UINT cap, Picture& out,
                 bool portrait_only = false) {
    const std::wstring ext = Extension(path);
    if (ext == L".bmp" || ext == L".dib") {
        std::vector<uint8_t> pbgra;
        uint32_t w = 0, h = 0, stride = 0, sw = 0, sh = 0;
        if (DecodeFastBmpThumbnailFile(path, cap, pbgra, w, h, stride, sw, sh) && stride == w * 4) {
            out.data = std::move(pbgra);
            out.width = w;
            out.height = h;
            return true;
        }
    }
    pulse::preview::SharedImageFile file;  // outlives the decoder
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    Trace("wic_decoder_begin");
    const HRESULT decoded = pulse::preview::CreateSharedDecoder(factory, path,
        WICDecodeMetadataCacheOnDemand, file, &decoder);
    Trace("wic_decoder_end", static_cast<uint32_t>(decoded));
    if (FAILED(decoded)) return false;
    Trace("wic_frame_begin");
    const HRESULT framed = decoder->GetFrame(0, &frame);
    Trace("wic_frame_end", static_cast<uint32_t>(framed));
    if (FAILED(framed)) return false;
    unsigned orientation = 1;
    if (portrait_only) {
        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
        ComPtr<IWICMetadataQueryReader> metadata;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
            for (const auto* key : {L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}"}) {
                PROPVARIANT value{};
                const bool valid = SUCCEEDED(metadata->GetMetadataByName(key, &value)) &&
                    value.vt == VT_UI2 && value.uiVal >= 1 && value.uiVal <= 8;
                if (valid) orientation = value.uiVal;
                PropVariantClear(&value);
                if (valid) break;
            }
        }
        if (orientation >= 5) std::swap(w, h);
        if (h <= w) return false;
        ComPtr<IWICBitmapSource> thumbnail;
        UINT tw = 0, th = 0;
        // A cropped/square embedded thumbnail cannot stand in for the full photo.
        if (orientation == 1 && SUCCEEDED(frame->GetThumbnail(&thumbnail)) &&
            SUCCEEDED(thumbnail->GetSize(&tw, &th)) && tw && th > tw &&
            tw * static_cast<double>(h) >= th * static_cast<double>(w) * 0.98 &&
            tw * static_cast<double>(h) <= th * static_cast<double>(w) * 1.02 &&
            Pixels(factory, thumbnail.Get(), cap, out)) return true;
        if (!Pixels(factory, frame.Get(), cap, out)) return false;
        uint32_t stride = out.width * 4;
        return orientation == 1 || ApplyExifOrientationPbgra(out.data, out.width, out.height, stride, orientation);
    }
    ComPtr<IWICBitmapSource> thumbnail;
    if (SUCCEEDED(frame->GetThumbnail(&thumbnail)) && Pixels(factory, thumbnail.Get(), cap, out)) return true;
    return Pixels(factory, frame.Get(), cap, out);
}
fs::path CacheDirectory() {
    wchar_t root[32768];
    const DWORD count = GetEnvironmentVariableW(L"LOCALAPPDATA", root, static_cast<DWORD>(std::size(root)));
    if (!count || count >= std::size(root)) return {};
    return fs::path(root) / L"Pulse" / L"FolderThumbnails";
}
struct CacheHeader { uint64_t magic = 0x32544d4854465055ull, signature = 0, created = 0; uint32_t size = 0, bytes = 0; };
uint64_t Now() { FILETIME time{}; GetSystemTimeAsFileTime(&time); return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime; }
bool LoadCache(const fs::path& file, uint64_t signature, UINT cap, std::vector<uint8_t>& out, bool& negative,
               bool allow_portrait) {
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    CacheHeader h;
    DWORD read = 0;
    bool ok = ReadFile(handle, &h, sizeof(h), &read, nullptr) && read == sizeof(h) &&
        h.magic == CacheHeader{}.magic && h.signature == signature && h.size == cap &&
        (!h.bytes || h.bytes == cap * cap * 4 || (allow_portrait && h.bytes == cap * (cap - 1) * 4));
    if (ok && !h.bytes) {
        negative = true;
        const uint64_t now = Now();
        ok = now >= h.created && now - h.created < 10ull * 10000000;
    } else if (ok) {
        out.resize(h.bytes);
        DWORD total = 0;
        while (total < h.bytes) {
            DWORD chunk = 0;
            if (!ReadFile(handle, out.data() + total, h.bytes - total, &chunk, nullptr) || !chunk) {
                ok = false;
                break;
            }
            total += chunk;
        }
    }
    CloseHandle(handle);
    if (!ok) out.clear();
    return ok;
}
void SaveCache(const fs::path& file, uint64_t signature, UINT cap, const std::vector<uint8_t>& out) {
    Trace("cache_save_begin", out.size());
    std::error_code ec; fs::create_directories(file.parent_path(), ec); if (ec) return;
    auto temporary = file; temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    CacheHeader h; h.signature = signature; h.created = Now(); h.size = cap; h.bytes = static_cast<uint32_t>(out.size());
    std::vector<uint8_t> payload(sizeof(h) + out.size());
    std::memcpy(payload.data(), &h, sizeof(h));
    if (!out.empty()) std::memcpy(payload.data() + sizeof(h), out.data(), out.size());
    bool wrote_ok = false;
    HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        size_t offset = 0;
        wrote_ok = true;
        while (offset < payload.size()) {
            const DWORD want = static_cast<DWORD>(std::min<size_t>(payload.size() - offset, 1u << 20));
            DWORD written = 0;
            if (!WriteFile(handle, payload.data() + offset, want, &written, nullptr) || written != want) {
                wrote_ok = false;
                break;
            }
            offset += written;
        }
        CloseHandle(handle);
    }
    if (!wrote_ok || !MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) fs::remove(temporary, ec);
    Trace("cache_write_end");
    static std::atomic<uint32_t> save_count{0};
    if ((++save_count & 63u) != 1u) {
        Trace("cache_save_end", 0);
        return;
    }
    struct Old { fs::path path; fs::file_time_type time; uint64_t size; };
    std::vector<Old> files; uint64_t total = 0;
    for (fs::directory_iterator it(file.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != L".ftc" && it->path().extension() != L".tmp") continue;
        const auto size = it->file_size(ec); if (ec) break;
        const auto time = it->last_write_time(ec); if (ec) break;
        total += size; files.push_back({it->path(), time, size});
    }
    std::sort(files.begin(), files.end(), [](const Old& a, const Old& b) { return a.time < b.time; });
    size_t remaining = files.size();
    for (const auto& old : files) {
        if (total <= kCacheLimit && remaining <= 2048) break;
        if (fs::remove(old.path, ec)) { total -= old.size; --remaining; }
    }
    Trace("cache_save_end", files.size());
}
void Rounded(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float radius) {
    const float d = radius * 2;
    path.AddArc(x,y,d,d,180,90); path.AddArc(x+w-d,y,d,d,270,90);
    path.AddArc(x+w-d,y+h-d,d,d,0,90); path.AddArc(x,y+h-d,d,d,90,90); path.CloseFigure();
}
void TypeLabel(Gdiplus::Graphics& g, const std::wstring& label, float width, const Gdiplus::Color& color) {
    // GDI+ named-font construction enumerates fonts on a fresh host. Render this
    // tiny opaque header with GDI grayscale antialiasing, then composite normally.
    struct LabelSurface {
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = nullptr;
        HFONT font = nullptr;
        HGDIOBJ old_bitmap = nullptr, old_font = nullptr;
        ~LabelSurface() {
            if (old_font) SelectObject(dc, old_font);
            if (old_bitmap) SelectObject(dc, old_bitmap);
            if (font) DeleteObject(font);
            if (bitmap) DeleteObject(bitmap);
            if (dc) DeleteDC(dc);
        }
    } surface;
    if (!surface.dc) return;
    const INT bitmap_width = static_cast<INT>(width * 2);
    constexpr INT bitmap_height = 60;
    BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = bitmap_width; info.bmiHeader.biHeight = -bitmap_height;
    info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
    void* memory = nullptr;
    surface.bitmap = CreateDIBSection(surface.dc, &info, DIB_RGB_COLORS, &memory, nullptr, 0);
    if (!surface.bitmap || !memory) return;
    surface.old_bitmap = SelectObject(surface.dc, surface.bitmap);
    auto* pixels = static_cast<uint32_t*>(memory);
    const uint32_t background = 0xff000000u | (uint32_t(color.GetR()) << 16) |
        (uint32_t(color.GetG()) << 8) | color.GetB();
    std::fill_n(pixels, size_t(bitmap_width) * bitmap_height, background);
    Trace("font_begin");
    surface.font = CreateFontW(-32, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    Trace("font_end", surface.font != nullptr);
    if (!surface.font) return;
    surface.old_font = SelectObject(surface.dc, surface.font);
    SetBkMode(surface.dc, TRANSPARENT); SetTextColor(surface.dc, RGB(255, 255, 255));
    RECT rect{14, 10, bitmap_width, bitmap_height};
    Trace("text_begin");
    DrawTextW(surface.dc, label.c_str(), static_cast<int>(label.size()), &rect, DT_SINGLELINE | DT_TOP | DT_NOPREFIX);
    GdiFlush();
    Trace("text_end");
    // GDI does not preserve alpha. This is an opaque colored header, so every
    // pixel must have full alpha, including the grayscale-antialiased glyphs.
    for (size_t i = 0; i < size_t(bitmap_width) * bitmap_height; ++i) pixels[i] |= 0xff000000u;
    Gdiplus::Bitmap image(bitmap_width, bitmap_height, bitmap_width * 4, PixelFormat32bppPARGB,
        static_cast<BYTE*>(memory));
    g.DrawImage(&image, Gdiplus::RectF(3, 3, width, 30), 0.0f, 0.0f,
        static_cast<float>(bitmap_width), static_cast<float>(bitmap_height), Gdiplus::UnitPixel);
}
void Card(Gdiplus::Graphics& g, Picture& pic, float x, float y, float w, float h, float angle) {
    const auto state = g.Save();
    g.TranslateTransform(x+w/2, y+h); g.RotateTransform(angle); g.TranslateTransform(-w/2,-h);
    Gdiplus::GraphicsPath shadow, paper; Rounded(shadow,0,2,w,h,4); Rounded(paper,0,0,w,h,4);
    Gdiplus::SolidBrush shade(Gdiplus::Color(65,0,0,0)), white(Gdiplus::Color(255,255,255));
    g.FillPath(&shade,&shadow); g.FillPath(&white,&paper);
    const float border = 3;
    if (!pic.data.empty()) {
        Gdiplus::Bitmap image(static_cast<INT>(pic.width), static_cast<INT>(pic.height),
            static_cast<INT>(pic.width * 4), PixelFormat32bppPARGB, pic.data.data());
        const float dw = w-border*2, dh = h-border*2;
        const float scale = std::max(dw / static_cast<float>(pic.width), dh / static_cast<float>(pic.height));
        const float sw = dw / scale, sh = dh / scale;
        g.DrawImage(&image, Gdiplus::RectF(border,border,dw,dh), (static_cast<float>(pic.width)-sw)/2, (static_cast<float>(pic.height)-sh)/2, sw,sh,Gdiplus::UnitPixel);
    } else {
        const uint64_t color = HashText(1469598103934665603ull, pic.label);
        const Gdiplus::Color accent_color(255, BYTE(45+color%65), BYTE(100+(color>>8)%70), BYTE(145+(color>>16)%70));
        Gdiplus::SolidBrush accent(accent_color);
        g.FillRectangle(&accent, border,border,w-border*2,30.0f);
        TypeLabel(g, pic.label, w-border*2, accent_color);
        Gdiplus::SolidBrush line(Gdiplus::Color(220,224,229));
        for (int i=0; i<4; ++i) g.FillRectangle(&line,12.0f,43.0f+static_cast<float>(i)*12.0f,w-24.0f-(i==3?25.0f:0),3.0f);
    }
    g.Restore(state);
}
// Rounded convex polygon; each corner is a quadratic curve emitted as a cubic.
void RoundedPolygon(Gdiplus::GraphicsPath& path, const Gdiplus::PointF* points, int count, float radius) {
    const auto Toward = [radius](const Gdiplus::PointF& from, const Gdiplus::PointF& corner) {
        const float dx = from.X - corner.X, dy = from.Y - corner.Y;
        const float length = std::sqrt(dx * dx + dy * dy);
        return Gdiplus::PointF(corner.X + dx / length * radius, corner.Y + dy / length * radius);
    };
    Gdiplus::PointF previous_end;
    for (int i = 0; i < count; ++i) {
        const auto& corner = points[i];
        const auto start = Toward(points[(i + count - 1) % count], corner);
        const auto end = Toward(points[(i + 1) % count], corner);
        if (i) path.AddLine(previous_end, start);
        path.AddBezier(start,
            Gdiplus::PointF(start.X + (corner.X - start.X) * 2 / 3, start.Y + (corner.Y - start.Y) * 2 / 3),
            Gdiplus::PointF(end.X + (corner.X - end.X) * 2 / 3, end.Y + (corner.Y - end.Y) * 2 / 3), end);
        previous_end = end;
    }
    path.CloseFigure();
}
// Upright card sized to the picture: 3:4 to 16:10 inside max_w x max_h (border included).
void FitCard(const Picture& pic, float max_w, float max_h, float& w, float& h) {
    constexpr float border = 6;
    const float ratio = pic.data.empty() ? 124.0f / 104.0f :
        std::clamp(static_cast<float>(pic.width) / static_cast<float>(pic.height), 0.75f, 1.6f);
    float iw = max_w - border, ih = iw / ratio;
    if (ih > max_h - border) { ih = max_h - border; iw = ih * ratio; }
    w = iw + border; h = ih + border;
}
bool Render(std::vector<Picture>& pictures, UINT cap, bool single, std::vector<uint8_t>& out) {
    if (!EnsureGdiPlusStarted()) return false;
    out.assign(size_t(cap)*cap*4, 0);
    Gdiplus::Bitmap bitmap(static_cast<INT>(cap),static_cast<INT>(cap),static_cast<INT>(cap*4),PixelFormat32bppPARGB,out.data());
    Gdiplus::Graphics g(&bitmap); g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.ScaleTransform(static_cast<float>(cap)/256.0f, static_cast<float>(cap)/256.0f);
    // Ground shadow: a radial falloff, since GDI+ has no blur.
    Gdiplus::GraphicsPath ground; ground.AddEllipse(10.0f, 212.0f, 236.0f, 24.0f);
    Gdiplus::PathGradientBrush ground_brush(&ground);
    ground_brush.SetCenterColor(Gdiplus::Color(56,0,0,0));
    Gdiplus::Color ground_edge(0,0,0,0); INT edge_count = 1;
    ground_brush.SetSurroundColors(&ground_edge, &edge_count);
    g.FillPath(&ground_brush,&ground);
    Gdiplus::GraphicsPath back;
    back.AddArc(26,50,24,24,180,90); back.AddLine(38,50,92,50);
    back.AddBezier(92.0f,50.0f,96.0f,50.0f,99.0f,51.4f,102.0f,54.0f); back.AddLine(102,54,114,64);
    back.AddLine(114,64,218,64); back.AddArc(206,64,24,24,270,90);
    back.AddLine(230,76,230,214); back.AddLine(230,214,26,214); back.CloseFigure();
    Gdiplus::LinearGradientBrush back_brush(Gdiplus::Point(0,50),Gdiplus::Point(0,214),Gdiplus::Color(233,174,43),Gdiplus::Color(210,147,15));
    g.FillPath(&back_brush,&back);
    // Cards stand upright; their bottoms tuck 8 units behind the front leaf.
    const float top = single ? 146.0f : 152.0f, bottom = top + 8.0f;
    if (!single) {
        if (pictures.size()>2) Card(g,pictures[2],120,bottom-22-124,96,124,0);
        if (pictures.size()>1) Card(g,pictures[1],40,bottom-12-124,96,124,0);
    }
    float w = 0, h = 0;
    FitCard(pictures[0], single ? 176.0f : 150.0f, single ? 132.0f : 128.0f, w, h);
    Card(g,pictures[0],128-w/2,bottom-h,w,h,0);
    Gdiplus::LinearGradientBrush pocket(Gdiplus::PointF(0,top-30),Gdiplus::PointF(0,top+1),
        Gdiplus::Color(0,110,60,0),Gdiplus::Color(87,110,60,0));
    g.FillRectangle(&pocket,26.0f,top-30,204.0f,31.0f);
    // Front leaf opened toward the viewer: the top edge is wider than the bottom.
    const Gdiplus::PointF leaf[] = {{10,top},{246,top},{230,222},{26,222}};
    Gdiplus::GraphicsPath front; RoundedPolygon(front,leaf,4,11);
    Gdiplus::LinearGradientBrush front_brush(Gdiplus::PointF(0,top-0.5f),Gdiplus::PointF(0,222.5f),
        Gdiplus::Color(255,235,176),Gdiplus::Color(246,180,42));
    const Gdiplus::Color front_colors[] = {Gdiplus::Color(255,235,176),Gdiplus::Color(255,218,110),Gdiplus::Color(246,180,42)};
    const Gdiplus::REAL front_stops[] = {0.0f,0.07f,1.0f};
    front_brush.SetInterpolationColors(front_colors,front_stops,3);
    g.FillPath(&front_brush,&front);
    Gdiplus::Pen highlight(Gdiplus::Color(242,255,250,228),1.4f); g.DrawLine(&highlight,21.0f,top+1.4f,235.0f,top+1.4f);
    Gdiplus::Pen outline(Gdiplus::Color(46,150,90,0),1.0f); g.DrawPath(&outline,&front);
    g.Flush(Gdiplus::FlushIntentionSync); return g.GetLastStatus() == Gdiplus::Ok;
}
// Folder card style: the first picture, cropped to the card (5:4), fills the
// top four fifths; below it, in the left quarter, a blurred copy for the
// frosted flap. MainRenderer::DrawFolderCard builds the glass card from the
// two (bitmap brushes, no live blur). The gap rows repeat the cover's last
// row, so sampling at the card's bottom edge never bleeds.
bool RenderCard(Picture& pic, UINT cap, std::vector<uint8_t>& out, bool allow_portrait) {
    if (pic.data.empty() || !pic.width || !pic.height || cap < 32 || !EnsureGdiPlusStarted()) return false;
    const INT side = static_cast<INT>(cap);
    const bool portrait = allow_portrait && pic.height > pic.width;
    const INT rows = side - (portrait ? 1 : 0);
    const INT cover_h = static_cast<INT>(folder_card_atlas::CoverRows(cap));
    const INT mini_top = static_cast<INT>(folder_card_atlas::MiniTop(cap));
    const INT mini_w = static_cast<INT>(folder_card_atlas::MiniWidth(cap)), mini_h = rows - mini_top;
    Gdiplus::Bitmap image(static_cast<INT>(pic.width), static_cast<INT>(pic.height),
        static_cast<INT>(pic.width * 4), PixelFormat32bppPARGB, pic.data.data());
    const float pw = static_cast<float>(pic.width), ph = static_cast<float>(pic.height);
    const float fit = std::max(static_cast<float>(side) / pw, static_cast<float>(cover_h) / ph);
    const float sw = static_cast<float>(side) / fit, sh = static_cast<float>(cover_h) / fit;
    const float sx = (pw - sw) / 2, sy = (ph - sh) / 2;
    out.assign(size_t(cap) * rows * 4, 0);
    {
        Gdiplus::Bitmap bitmap(side, rows, side * 4, PixelFormat32bppPARGB, out.data());
        Gdiplus::Graphics g(&bitmap);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        Gdiplus::ImageAttributes wrap; wrap.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
        if (portrait) {
            // Keep the whole image. The margins leave the folder silhouette
            // and tab visible and keep the image clear of the rounded bottom.
            const float dst_h = cover_h * 0.72f, dst_w = dst_h * pw / ph;
            const float left = (side - dst_w) * 0.5f, top = cover_h * 0.15f;
            g.DrawImage(&image, Gdiplus::RectF(left, top, dst_w, dst_h),
                        0.0f, 0.0f, pw, ph, Gdiplus::UnitPixel, &wrap);
        } else {
            g.DrawImage(&image, Gdiplus::RectF(0.0f, 0.0f, static_cast<float>(side), static_cast<float>(cover_h)),
                        sx, sy, sw, sh, Gdiplus::UnitPixel, &wrap);
        }
        // A free blur: the picture shrunk to 24x19, stretched back bilinearly.
        Gdiplus::Bitmap tiny(24, 19, PixelFormat32bppPARGB);
        {
            Gdiplus::Graphics t(&tiny);
            t.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
            t.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            t.DrawImage(&image, Gdiplus::RectF(0.0f, 0.0f, 24.0f, 19.0f), sx, sy, sw, sh, Gdiplus::UnitPixel, &wrap);
        }
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
        g.DrawImage(&tiny, Gdiplus::Rect(0, mini_top, mini_w, mini_h), 0, 0, 24, 19, Gdiplus::UnitPixel, &wrap);
        g.Flush(Gdiplus::FlushIntentionSync);
        if (g.GetLastStatus() != Gdiplus::Ok) return false;
    }
    for (INT y = cover_h; y < mini_top; ++y)
        std::copy_n(out.data() + size_t(cover_h - 1) * cap * 4, size_t(cap) * 4, out.data() + size_t(y) * cap * 4);
    return true;
}
} // namespace

bool DecodeFolderThumbnail(const std::wstring& path, UINT pixels, std::vector<uint8_t>& bgra,
    UINT& width, UINT& height, UINT& stride, bool single, bool force_refresh, bool card,
    const std::wstring& cover, bool portrait_atlas) {
    portrait_atlas = card && portrait_atlas;
    SetLastError(ERROR_SUCCESS);
    bool timed_out = false;
    struct ResultError {
        bool& timed_out;
        ~ResultError() { SetLastError(timed_out ? ERROR_TIMEOUT : ERROR_SUCCESS); }
    } result_error{timed_out};
    DiagnosticTrace trace;
    Trace("request_begin", HashText(1469598103934665603ull, path));
    const auto Timeout = [&]() { Trace("budget_timeout"); timed_out = true; return false; };
    bgra.clear(); width = height = stride = 0;
    WIN32_FILE_ATTRIBUTE_DATA directory{};
    Trace("local_folder_begin");
    if (!LocalFolder(path, directory)) return false;
    Trace("local_folder_end");
    const UINT cap = std::clamp(pixels, 32u, 512u);
    [[maybe_unused]] unsigned completed_pictures = 0;
#ifdef PULSE_FOLDER_THUMBNAIL_TESTING
    const ULONGLONG deadline = GetTickCount64() + test_budget_ms;
#else
    const ULONGLONG deadline = GetTickCount64() + 450;
#endif
    const auto Expired = [&]() {
#ifdef PULSE_FOLDER_THUMBNAIL_TESTING
        if (completed_pictures >= test_completed_pictures) return true;
#endif
        return GetTickCount64() >= deadline;
    };
    std::vector<Entry> entries;
    // 封面图片: the picture the user chose is the only candidate (it may live
    // anywhere local); a missing, hidden or non-picture file fails like an
    // empty folder, and the UI draws its texture card.
    std::wstring source = path;
    if (card && !cover.empty()) {
        const fs::path picture(cover);
        WIN32_FILE_ATTRIBUTE_DATA parent{};
        if (!LocalFolder(picture.parent_path().wstring(), parent)) return false;
        WIN32_FIND_DATAW data{};
        FindHandle one{FindFirstFileExW(picture.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0)};
        if (one.value == INVALID_HANDLE_VALUE || (data.dwFileAttributes & (kSkip | FILE_ATTRIBUTE_DIRECTORY)) ||
            Rank(data.cFileName) >= 2) return false;
        entries.push_back({data.cFileName, data, Rank(data.cFileName)});
        source = picture.parent_path().wstring();
    } else {
        FindHandle find{INVALID_HANDLE_VALUE};
        WIN32_FIND_DATAW data{};
        Trace("enumerate_begin");
        find.value = FindFirstFileExW((fs::path(path)/L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
        if (find.value == INVALID_HANDLE_VALUE) return false;
        unsigned visited = 0;
        do {
            if (++visited > 200) break;
            if (Expired()) return Timeout();
            if (data.dwFileAttributes & (kSkip | FILE_ATTRIBUTE_DIRECTORY)) continue;
            entries.push_back({data.cFileName, data, Rank(data.cFileName)});
        } while (FindNextFileW(find.value, &data));
        Trace("enumerate_end", entries.size());
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            if (a.rank != b.rank) return a.rank < b.rank;
            return CompareStringOrdinal(a.name.c_str(),-1,b.name.c_str(),-1,TRUE) == CSTR_LESS_THAN;
        });
    }
    uint64_t key = HashText(1469598103934665603ull, path);
    key = HashBytes(key, &cap, sizeof(cap)); key = HashBytes(key, &single, sizeof(single));
    constexpr unsigned style = 6; key = HashBytes(key, &style, sizeof(style));
    if (card) { const unsigned card_style = portrait_atlas ? 4 : 2; key = HashBytes(key, &card_style, sizeof(card_style)); }
    if (card && !cover.empty()) key = HashText(key, cover);
    uint64_t signature = HashBytes(key, &directory.ftLastWriteTime, sizeof(FILETIME));
    for (const auto& entry : entries) {
        signature = HashText(signature, entry.name);
        signature = HashBytes(signature, &entry.data.ftLastWriteTime, sizeof(FILETIME));
        signature = HashBytes(signature, &entry.data.nFileSizeHigh, sizeof(DWORD));
        signature = HashBytes(signature, &entry.data.nFileSizeLow, sizeof(DWORD));
    }
    const auto root = CacheDirectory();
    const auto cache_file = root / (std::to_wstring(key)+L".ftc");
    bool negative = false;
    Trace("cache_load_begin");
    if (!force_refresh && !root.empty() && LoadCache(cache_file, signature, cap, bgra, negative, portrait_atlas)) {
        Trace("cache_load_hit", negative);
        if (negative) return false;
        width = cap; stride = cap * 4; height = static_cast<UINT>(bgra.size() / stride); return true;
    }
    Trace("cache_load_miss");
    bgra.clear();
    IWICImagingFactory* const factory = codec_utils::SharedWicFactory();
    Trace("wic_factory_begin");
    if (!factory) return false;
    Trace("wic_factory_end");
    std::vector<Picture> pictures;
    const size_t count = single || card ? 1 : 3;
    const UINT card_cap = card ? cap : std::clamp<UINT>((cap * (single ? 176u : 150u) + 255u) / 256u, 32u, cap);
    ComPtr<IThumbnailCache> thumb_cache;
    IThumbnailCache* raw_thumb_cache = nullptr;
    bool thumb_cache_attempted = false;
    bool video_extraction_attempted = false;
    unsigned candidate_index = 0;
    for (const auto& entry : entries) {
        if (pictures.size() >= count) break;
        if (card && entry.rank >= 2) break;  // a card shows a picture or nothing (sorted by rank)
        if (Expired()) return Timeout();
        Trace("candidate_begin", (uint64_t(candidate_index++) << 32) | static_cast<unsigned>(entry.rank));
        Picture picture;
        const auto file = (fs::path(source)/entry.name).wstring();
        if (entry.rank < 2) {
            const std::wstring ext = Extension(entry.name);
            const bool fast_local_bmp = entry.rank == 0 && (ext == L".bmp" || ext == L".dib") &&
                !entry.data.nFileSizeHigh && entry.data.nFileSizeLow <= 32 * 1024 * 1024;
            // Shell cached thumbnails may already have cropped the picture.
            // For the negotiated layout, detect/decode a bounded portrait first,
            // based on the frame's dimensions after EXIF rotation.
            bool made = portrait_atlas && entry.rank == 0 && !fast_local_bmp &&
                !entry.data.nFileSizeHigh && entry.data.nFileSizeLow <= 32 * 1024 * 1024 &&
                ReadPicture(factory, file, card_cap, picture, true);
            if (!made && Expired()) return Timeout();
            if (!made && !force_refresh && !fast_local_bmp)
                made = CachedPicture(factory, raw_thumb_cache, thumb_cache_attempted, file, card_cap, picture);
            if (!thumb_cache && raw_thumb_cache) thumb_cache.Attach(raw_thumb_cache);
            if (!made && Expired()) return Timeout();
            if (!made && entry.rank == 0 && !entry.data.nFileSizeHigh && entry.data.nFileSizeLow <= 32*1024*1024)
                made = ReadPicture(factory, file, card_cap, picture);
            if (!made && Expired()) return Timeout();
            if (!made && entry.rank == 1 && !video_extraction_attempted) {
                video_extraction_attempted = true;
                made = CachedPicture(factory, raw_thumb_cache, thumb_cache_attempted, file, card_cap, picture, true, force_refresh);
                if (!thumb_cache && raw_thumb_cache) thumb_cache.Attach(raw_thumb_cache);
            }
            if (!made && Expired()) return Timeout();
            if (!made) continue;
        } else {
            picture.label = Extension(entry.name); if (!picture.label.empty()) picture.label.erase(0,1);
            if (picture.label.empty()) picture.label=L"FILE";
            picture.label.resize(std::min(size_t(5),picture.label.size()));
            std::transform(picture.label.begin(),picture.label.end(),picture.label.begin(),[](wchar_t c){return static_cast<wchar_t>(towupper(c));});
        }
        pictures.push_back(std::move(picture));
        ++completed_pictures;
        Trace("candidate_complete", pictures.size());
    }
    Trace("render_begin", pictures.size());
    const bool made = !pictures.empty() &&
        (card ? RenderCard(pictures[0], cap, bgra, portrait_atlas) : Render(pictures,cap,single,bgra));
    Trace("render_end", made);
    if (!made) bgra.clear();
    if (!root.empty()) SaveCache(cache_file,signature,cap,bgra);
    if (made) { width = cap; stride = cap * 4; height = static_cast<UINT>(bgra.size() / stride); }
    return made;
}
void ShutdownFolderThumbnailResources() noexcept {
    std::lock_guard lock(g_gdiplus_mutex);
    if (g_gdiplus_token) {
        Gdiplus::GdiplusShutdown(g_gdiplus_token);
        g_gdiplus_token = 0;
    }
}
#ifdef PULSE_FOLDER_THUMBNAIL_TESTING
void SetFolderThumbnailBudgetForTest(DWORD budget_ms, unsigned completed_pictures) {
    test_budget_ms = budget_ms;
    test_completed_pictures = completed_pictures;
}
#endif
} // namespace pulse::preview
