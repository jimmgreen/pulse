#include "compound_file.h"
#include "../common/office_preview_policy.h"
#include "legacy_word_document.h"
#include "presentation_document.h"
#include "office_sheet_model.h"
#include "pbgra_blend.h"
#include "preview_decoders.h"
#include "gif_decoder.h"
#include "decode_budget.h"
#include "../ipc/preview_protocol.h"
#include "../common/preview_extensions.h"
#include "../common/transport_preview.h"
#include "../common/shell_id.h"
#include "archive_listing.h"
#include "archive_member.h"
#include "content_sniff.h"
#include "doc_payload.h"
#include "docx_document.h"
#include "email_document.h"
#include "epub_document.h"
#include "app_package_document.h"
#include "html_document.h"
#include "sqlite_document.h"
#include "dwg_thumb.h"
#include "folder_listing.h"
#include "markdown_document.h"
#include "notebook_document.h"
#include "font_raster.h"
#include "icc_profile.h"
#include "image_frames.h"
#include "rich_preview_serialization.h"
#include "image_pack.h"
#include "../common/image_pack_protocol.h"
#include "jpeg_dc_preview.h"
#include "jpeg_embedded_preview.h"
#include "tiff_reduce.h"
#include "utf32_text.h"
#include "raw_pack.h"
#include "raw_preview.h"
#include "media_pack.h"
#include "metafile_raster.h"
#include "office_doc_model.h"
#include "office_sketch.h"
#include "pdf_raster.h"
#include "preview_file_utils.h"
#include "request_cancel.h"
#include "text_stream_index.h"
#include "shared_image_file.h"
#include "portable_raster.h"
#include "psd_raster.h"
#include "shell_bitmap.h"
#include "svg_fallback.h"
#include "svg_raster.h"
#include "table_document.h"
#include "tree_document.h"
#include "../common/fast_bmp_thumb.h"
#include "zip_entry.h"
#include <shobjidl.h>
#include <shlobj.h>
#include <shlguid.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <thumbcache.h>
#include <wincodec.h>
#include "preview_codec_utils.h"
// The Media Foundation headers of this SDK do not build at the project's
// NTDDI_WIN10_NI (MFVideoSphericalFormat); audio_waveform.cpp sets 8.1 too.
#pragma push_macro("NTDDI_VERSION")
#undef NTDDI_VERSION
#define NTDDI_VERSION 0x06030000
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#pragma pop_macro("NTDDI_VERSION")
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <emmintrin.h>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Media Foundation's GUIDs only; its DLLs are loaded on first use (see Mf()).
#pragma comment(lib, "mfuuid.lib")

using namespace pulse;
using Microsoft::WRL::ComPtr;
using preview::ExtensionOf;
using preview::IsOfflinePlaceholder;
using preview::ShellPath;

namespace {

struct PreviewThreadComCache {
    ComPtr<IThumbnailCache> thumb_cache;
    ~PreviewThreadComCache() {
        APTTYPE apt_type{};
        APTTYPEQUALIFIER apt_qual{};
        if (SUCCEEDED(CoGetApartmentType(&apt_type, &apt_qual))) {
            Release();
        } else {
            thumb_cache.Detach();
        }
    }
    void Release() noexcept {
        thumb_cache.Reset();
        preview::codec_utils::ReleaseSharedWicFactory();
    }
};
thread_local PreviewThreadComCache g_thread_com_cache;

IWICImagingFactory* CachedWicFactory() {
    return preview::codec_utils::SharedWicFactory();
}

IThumbnailCache* CachedThumbnailCache() {
    if (!g_thread_com_cache.thumb_cache) {
        CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&g_thread_com_cache.thumb_cache));
    }
    return g_thread_com_cache.thumb_cache.Get();
}

bool IsOneOf(std::wstring_view extension,
             std::initializer_list<std::wstring_view> values) {
    return std::find(values.begin(), values.end(), extension) != values.end();
}

bool IsKnownText(std::wstring_view extension) {
    return pulse::preview::IsTextExtension(extension);
}

bool IsDirectImage(std::wstring_view extension) {
    return pulse::preview::IsImageExtension(extension);
}

bool IsKnownShellPreview(std::wstring_view extension) {
    return IsOneOf(extension, {
        L".pdf", L".doc", L".docx", L".xls",
        L".xlsx", L".ppt", L".pptx", L".odt", L".ods", L".odp", L".mp4",
        L".mkv", L".mov", L".avi", L".webm", L".wmv", L".m4v", L".dwg",
        L".dxf", L".step", L".stp", L".iges", L".igs",
        // Office variants and WPS / OpenDocument: shell provider when one is
        // installed, otherwise the sketch.
        L".docm", L".xlsm", L".pptm", L".ppsx", L".pps", L".wps", L".et", L".dps", L".odg"
    });
}

// Formats outside the built-in lists (PSD, AI, RAW, fonts...) get a thumbnail
// when a shell handler is registered for them, exactly as Explorer decides:
// IThumbnailProvider, or the legacy IExtractImage many third-party packs use.
// Looked up once per extension; the host serves requests on one thread.
bool HasShellThumbnailHandler(const std::wstring& extension) {
    static std::unordered_map<std::wstring, bool> cache;
    if (extension.empty()) return false;
    if (const auto it = cache.find(extension); it != cache.end()) return it->second;
    static constexpr const wchar_t* kHandlers[] = {
        L"{e357fccd-a995-4576-b01f-234630154e96}", // IThumbnailProvider
        L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}", // IExtractImage
    };
    bool found = false;
    for (const wchar_t* handler : kHandlers) {
        wchar_t clsid[128]{};
        DWORD chars = ARRAYSIZE(clsid);
        if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_SHELLEXTENSION,
                                        extension.c_str(), handler, clsid, &chars)) &&
            clsid[0] != L'\0') {
            found = true;
            break;
        }
    }
    cache.emplace(extension, found);
    return found;
}

bool ReadPrefix(const std::wstring& path, DWORD limit, std::vector<uint8_t>& bytes,
                uint64_t& file_size) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    const bool sized = GetFileSizeEx(file, &size) != 0;
    file_size = sized ? static_cast<uint64_t>(size.QuadPart) : 0;
    bytes.resize(static_cast<size_t>((std::min)(file_size, static_cast<uint64_t>(limit))));
    DWORD read = 0;
    const bool ok = bytes.empty() ||
        (ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) != 0);
    CloseHandle(file);
    if (!ok) { bytes.clear(); return false; }
    bytes.resize(read);
    return true;
}

bool LooksBinary(const std::vector<uint8_t>& bytes) {
    if (preview::Utf32Bom(bytes) != ipc::PreviewTextEncoding::Unknown) return false;
    if (bytes.size() >= 2 && ((bytes[0] == 0xFF && bytes[1] == 0xFE) ||
                             (bytes[0] == 0xFE && bytes[1] == 0xFF))) return false;
    size_t controls = 0;
    for (uint8_t c : bytes) {
        if (c == 0) return true;
        if (c < 0x09 || (c > 0x0D && c < 0x20)) ++controls;
    }
    return !bytes.empty() && controls * 20 > bytes.size();
}

bool DecodeText(const std::vector<uint8_t>& bytes, std::wstring& text, bool& truncated,
                ipc::PreviewTextEncoding* encoding = nullptr) {
    if (encoding) *encoding = ipc::PreviewTextEncoding::Utf8;
    if (bytes.empty()) { text.clear(); return true; }
    size_t offset = 0;
    const auto utf32 = preview::Utf32Bom(bytes);
    if (utf32 != ipc::PreviewTextEncoding::Unknown) {
        if (encoding) *encoding = utf32;
        preview::AppendUtf32(bytes, utf32, truncated, text);
    } else if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        if (encoding) *encoding = ipc::PreviewTextEncoding::Utf16Le;
        offset = 2;
        text.reserve((bytes.size() - offset) / 2);
        for (size_t i = offset; i + 1 < bytes.size(); i += 2)
            text.push_back(static_cast<wchar_t>(bytes[i] | (bytes[i + 1] << 8)));
    } else if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        if (encoding) *encoding = ipc::PreviewTextEncoding::Utf16Be;
        offset = 2;
        text.reserve((bytes.size() - offset) / 2);
        for (size_t i = offset; i + 1 < bytes.size(); i += 2)
            text.push_back(static_cast<wchar_t>((bytes[i] << 8) | bytes[i + 1]));
    } else {
        if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
            offset = 3;
            if (encoding) *encoding = ipc::PreviewTextEncoding::Utf8Bom;
        }
        const char* raw = reinterpret_cast<const char*>(bytes.data() + offset);
        int raw_size = static_cast<int>(bytes.size() - offset);
        if (truncated && raw_size > 0) {
            // A byte budget may cut a valid UTF-8 character. Exclude only an
            // incomplete final sequence; the remaining prefix still undergoes
            // strict validation before choosing UTF-8 over the system encoding.
            int lead = raw_size - 1;
            while (lead > 0 && (static_cast<unsigned char>(raw[lead]) & 0xC0) == 0x80) --lead;
            const auto c = static_cast<unsigned char>(raw[lead]);
            const int width = c >= 0xC2 && c <= 0xDF ? 2 :
                c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 1;
            if (raw_size - lead < width) raw_size = lead;
        }
        if (!raw_size) { text.clear(); return true; }
        int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, raw_size,
                                        nullptr, 0);
        UINT code_page = CP_UTF8;
        DWORD flags = MB_ERR_INVALID_CHARS;
        if (chars <= 0) {
            code_page = CP_ACP;
            flags = 0;
            if (encoding) *encoding = ipc::PreviewTextEncoding::Ansi;
            chars = MultiByteToWideChar(code_page, flags, raw, raw_size, nullptr, 0);
        }
        if (chars <= 0) return false;
        text.resize(chars);
        MultiByteToWideChar(code_page, flags, raw, raw_size, text.data(), chars);
    }
    for (wchar_t& c : text) {
        if (c < 0x20 && c != L'\r' && c != L'\n' && c != L'\t') c = L'\xFFFD';
    }
    constexpr size_t kMaxChars = 12000;
    if (text.size() > kMaxChars) {
        text.resize(kMaxChars);
        truncated = true;
    }
    if (truncated && !text.empty() && text.back() >= 0xD800 && text.back() <= 0xDBFF)
        text.pop_back();
    return true;
}

std::wstring MakeHex(const std::vector<uint8_t>& bytes) {
    return preview::rich_serialization::FormatHexDump(bytes.data(), bytes.size());
}

bool GetTextStamp(const std::wstring& path, preview::TextStreamStamp& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    stamp.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    stamp.write_low = data.ftLastWriteTime.dwLowDateTime;
    stamp.write_high = data.ftLastWriteTime.dwHighDateTime;
    return true;
}

preview::TextStreamIndex g_stream_index;

size_t TrimIncompleteUtf8Tail(const uint8_t* raw, size_t len) {
    if (len == 0) return 0;
    size_t lead = len - 1;
    while (lead > 0 && (raw[lead] & 0xC0u) == 0x80u) --lead;
    const uint8_t c = raw[lead];
    const size_t width = c >= 0xC2 && c <= 0xDF ? 2 :
        c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 1;
    return (len - lead < width) ? lead : len;
}

bool ReadTextStreamSlice(const std::wstring& path, uint64_t offset, DWORD max_bytes,
                         bool align_paragraph, ipc::PreviewTextEncoding encoding,
                         std::wstring& text_out, uint64_t& next_offset_out,
                         uint64_t& file_size_out, bool& eof_out) {
    text_out.clear();
    next_offset_out = offset;
    file_size_out = 0;
    eof_out = true;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart < 0) { CloseHandle(file); return false; }
    file_size_out = static_cast<uint64_t>(sz.QuadPart);
    if (offset >= file_size_out) { CloseHandle(file); return true; }
    LARGE_INTEGER seek{};
    seek.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, seek, nullptr, FILE_BEGIN)) { CloseHandle(file); return false; }
    const DWORD want = static_cast<DWORD>((std::min<uint64_t>)(file_size_out - offset, max_bytes));
    std::vector<uint8_t> raw(want);
    DWORD got = 0;
    const BOOL ok = ReadFile(file, raw.data(), want, &got, nullptr);
    CloseHandle(file);
    if (!ok) return false;
    raw.resize(got);
    eof_out = (offset + got) >= file_size_out;
    size_t use = raw.size();
    if (!eof_out && use > 0) {
        if (align_paragraph && use > 256) {
            // Prefer cutting at a blank line (\n\n or \r\n\r\n) so Markdown blocks stay intact.
            size_t cut = 0;
            for (size_t i = use - 1; i >= 2; --i) {
                if (raw[i] == '\n' && (raw[i - 1] == '\n' || (raw[i - 1] == '\r' && i >= 2 && raw[i - 2] == '\n'))) {
                    cut = i + 1;
                    break;
                }
            }
            if (cut >= use / 4) {
                use = cut;
            } else {
                size_t nl = use;
                while (nl > 0 && raw[nl - 1] != '\n') --nl;
                if (nl >= use / 4) use = nl;
            }
        } else if (use > 64) {
            size_t nl = use;
            while (nl > 0 && raw[nl - 1] != '\n') --nl;
            if (nl >= use / 2) use = nl;
        }
        if (encoding == ipc::PreviewTextEncoding::Utf8 || encoding == ipc::PreviewTextEncoding::Utf8Bom) {
            use = TrimIncompleteUtf8Tail(raw.data(), use);
        }
    }
    if (use == 0) { eof_out = true; return true; }
    const UINT cp = encoding == ipc::PreviewTextEncoding::Ansi ? CP_ACP : CP_UTF8;
    DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int chars = MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(raw.data()),
                                    static_cast<int>(use), nullptr, 0);
    UINT actual_cp = cp;
    if (chars <= 0 && cp == CP_UTF8) {
        actual_cp = CP_ACP;
        flags = 0;
        chars = MultiByteToWideChar(actual_cp, flags, reinterpret_cast<const char*>(raw.data()),
                                    static_cast<int>(use), nullptr, 0);
    }
    if (chars <= 0) return false;
    text_out.resize(static_cast<size_t>(chars));
    MultiByteToWideChar(actual_cp, flags, reinterpret_cast<const char*>(raw.data()),
                        static_cast<int>(use), text_out.data(), chars);
    for (wchar_t& c : text_out) {
        if (c < 0x20 && c != L'\r' && c != L'\n' && c != L'\t') c = L'\xFFFD';
    }
    next_offset_out = offset + use;
    eof_out = next_offset_out >= file_size_out;
    return true;
}

bool MakeTextOrHex(const std::wstring& path, DWORD attrs, ipc::PreviewContentKind& kind,
                   std::wstring& text, uint32_t& bytes_read, bool& truncated,
                   ipc::PreviewTextEncoding* encoding = nullptr) {
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) || IsOfflinePlaceholder(attrs)) return false;
    const bool known_text = IsKnownText(ExtensionOf(path));
    std::vector<uint8_t> bytes;
    uint64_t file_size = 0;
    const DWORD initial = known_text ? 32u * 1024u : 256u;
    if (!ReadPrefix(path, initial, bytes, file_size)) return false;
    if (!known_text && LooksBinary(bytes)) {
        kind = ipc::PreviewContentKind::Hex;
        text = MakeHex(bytes);
        bytes_read = static_cast<uint32_t>(bytes.size());
        truncated = file_size > bytes.size();
        return true;
    }
    if (!known_text && file_size > bytes.size()) {
        if (!ReadPrefix(path, 32u * 1024u, bytes, file_size)) return false;
    }
    truncated = file_size > bytes.size();
    ipc::PreviewTextEncoding local_enc = ipc::PreviewTextEncoding::Utf8;
    if (LooksBinary(bytes) || !DecodeText(bytes, text, truncated, &local_enc)) return false;
    if (encoding) *encoding = local_enc;
    kind = ipc::PreviewContentKind::Text;
    bytes_read = static_cast<uint32_t>(bytes.size());
    if (truncated && (local_enc == ipc::PreviewTextEncoding::Utf8 ||
                      local_enc == ipc::PreviewTextEncoding::Utf8Bom ||
                      local_enc == ipc::PreviewTextEncoding::Ansi)) {
        // Record exact consumed byte offset so stream continuation appends seamlessly without gaps.
        const UINT cp = local_enc == ipc::PreviewTextEncoding::Ansi ? CP_ACP : CP_UTF8;
        const int consumed = text.empty() ? 0 :
            WideCharToMultiByte(cp, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        const uint64_t bom = local_enc == ipc::PreviewTextEncoding::Utf8Bom ? 3ull : 0ull;
        if (consumed > 0) {
            preview::TextStreamStamp stamp{};
            GetTextStamp(path, stamp);
            const uint64_t end_off = (std::min<uint64_t>)(file_size, bom + static_cast<uint64_t>(consumed));
            g_stream_index.RecordBootstrap(path, stamp, false, local_enc, bom, end_off, end_off >= file_size);
            bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(end_off, 0xFFFFFFFFull));
        }
    }
    return true;
}

} // namespace

// Matrix/TRC RGB profiles (nearly all RGB ones) are converted to sRGB in
// place by icc::MatrixToSrgb, several times faster than the colour
// transform ToSrgb uses for the others.
static bool ConvertMatrixProfile(IWICImagingFactory* factory, IWICBitmapSource* source,
                                 const preview::icc::MatrixToSrgb& matrix, ComPtr<IWICBitmapSource>& out) {
    ComPtr<IWICFormatConverter> converter;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICBitmapLock> lock;
    UINT width = 0, height = 0, stride = 0, size = 0;
    BYTE* pixels = nullptr;
    if (FAILED(source->GetSize(&width, &height)) || !width || !height ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)) ||
        FAILED(factory->CreateBitmapFromSource(converter.Get(), WICBitmapCacheOnLoad, &bitmap)))
        return false;
    const WICRect all{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    if (FAILED(bitmap->Lock(&all, WICBitmapLockRead | WICBitmapLockWrite, &lock)) ||
        FAILED(lock->GetStride(&stride)) || FAILED(lock->GetDataPointer(&size, &pixels)) || !pixels ||
        stride < width * 4 || size < static_cast<size_t>(stride) * (height - 1) + width * 4)
        return false;
    for (UINT y = 0; y < height; ++y) matrix.Apply(pixels + static_cast<size_t>(stride) * y, width);
    lock.Reset();
    out = bitmap;
    return true;
}

// Embedded ICC profiles: a picture tagged with a profile other than sRGB
// (Adobe RGB, Display P3, ProPhoto, a press CMYK, a gray dot gain) is
// converted to sRGB, the space previews are shown in; plain values showed
// Adobe RGB and P3 photos washed out and ProPhoto ones far off. Untagged and
static bool FindNonSrgbProfile(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame,
                               ComPtr<IWICColorContext>& profile_out, preview::icc::Space& space_out,
                               std::vector<unsigned char>& bytes_out) {
    namespace icc = preview::icc;
    profile_out.Reset();
    space_out = icc::Space::Other;
    UINT count = 0;
    if (!factory || !frame || FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0 || count > 8)
        return false;
    ComPtr<IWICColorContext> contexts[8];
    IWICColorContext* raw[8]{};
    for (UINT i = 0; i < count; ++i) {
        if (FAILED(factory->CreateColorContext(&contexts[i]))) return false;
        raw[i] = contexts[i].Get();
    }
    if (FAILED(frame->GetColorContexts(count, raw, &count))) return false;
    for (UINT i = 0; i < count; ++i) {
        WICColorContextType type{};
        UINT size = 0;
        if (FAILED(raw[i]->GetType(&type)) || type != WICColorContextProfile ||
            FAILED(raw[i]->GetProfileBytes(0, nullptr, &size)) || size < 132 || size > icc::kProfileLimit) continue;
        bytes_out.resize(size);
        if (FAILED(raw[i]->GetProfileBytes(size, bytes_out.data(), &size))) continue;
        const icc::Space space = icc::ColourSpace(bytes_out.data(), bytes_out.size());
        if (space == icc::Space::Other || icc::IsSrgb(bytes_out.data(), bytes_out.size())) return false;
        profile_out = raw[i];
        space_out = space;
        return true;
    }
    return false;
}

// Color-managed conversion: JPEG, PNG and TIFF pictures tagged with Display
// P3, Adobe RGB, ProPhoto RGB or CMYK have their colours brought to sRGB.
// sRGB-tagged pictures skip this and come out byte-identical. It runs on the
// already scaled picture, held in memory first, so the JPEG decoder keeps
// decoding at reduced size and the transform reads each pixel once.
static bool ToSrgb(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame, IWICBitmapSource* source,
                   ComPtr<IWICBitmapSource>& out) {
    namespace icc = preview::icc;
    ComPtr<IWICColorContext> profile;
    icc::Space space = icc::Space::Other;
    std::vector<unsigned char> bytes;
    if (!FindNonSrgbProfile(factory, frame, profile, space, bytes)) return false;
    // Gray and CMYK profiles need the matching channels, which carry no
    // alpha: anything else (a CMYK frame the scaler already turned into RGB,
    // gray with transparency) keeps its plain values.
    WICPixelFormatGUID format{};
    if (FAILED(source->GetPixelFormat(&format))) return false;
    if (space == icc::Space::Cmyk && !IsEqualGUID(format, GUID_WICPixelFormat32bppCMYK) &&
        !IsEqualGUID(format, GUID_WICPixelFormat64bppCMYK)) return false;
    if (space == icc::Space::Gray) {
        ComPtr<IWICComponentInfo> info;
        ComPtr<IWICPixelFormatInfo2> format_info;
        UINT channels = 0;
        BOOL transparent = TRUE;
        if (FAILED(factory->CreateComponentInfo(format, &info)) || FAILED(info.As(&format_info)) ||
            FAILED(format_info->GetChannelCount(&channels)) ||
            FAILED(format_info->SupportsTransparency(&transparent)) || channels != 1 || transparent) return false;
    }
    if (space == icc::Space::Rgb) {
        icc::MatrixToSrgb matrix;
        if (matrix.Init(bytes.data(), bytes.size()) && ConvertMatrixProfile(factory, source, matrix, out)) return true;
    }
    const WICPixelFormatGUID device = space == icc::Space::Cmyk ? GUID_WICPixelFormat32bppCMYK
        : space == icc::Space::Gray ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat32bppBGRA;
    ComPtr<IWICColorContext> srgb;
    ComPtr<IWICFormatConverter> converter;
    ComPtr<IWICBitmap> held;
    ComPtr<IWICColorTransform> transform;
    if (FAILED(factory->CreateColorContext(&srgb)) || FAILED(srgb->InitializeFromExifColorSpace(1)) ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, device, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)) ||
        FAILED(factory->CreateBitmapFromSource(converter.Get(), WICBitmapCacheOnLoad, &held)) ||
        FAILED(factory->CreateColorTransformer(&transform)) ||
        FAILED(transform->Initialize(held.Get(), profile.Get(), srgb.Get(), GUID_WICPixelFormat32bppBGRA)))
        return false;
    out = transform;
    return true;
}

static bool NeedsColorManagement(IWICImagingFactory* factory, IWICBitmapFrameDecode* frame) noexcept {
    try {
        ComPtr<IWICColorContext> profile;
        preview::icc::Space space = preview::icc::Space::Other;
        std::vector<unsigned char> bytes;
        return FindNonSrgbProfile(factory, frame, profile, space, bytes);
    } catch (...) {
        return true;
    }
}

static bool DecodeImage(const std::wstring& path, DWORD attrs, UINT pixels,
                        std::vector<uint8_t>& out, UINT& width, UINT& height, UINT& stride,
                        UINT& source_width, UINT& source_height,
                        const std::vector<unsigned char>* embedded = nullptr,
                        uint32_t frame_index = 0, uint32_t* frame_count = nullptr,
                        unsigned orientation_override = 0,
                        bool grid_fast = false,
                        const preview::JpegProbeSummary* jpeg_probe = nullptr,
                        uint64_t embedded_pixel_limit = 0) {
    if (IsOfflinePlaceholder(attrs)) return false;
    preview::SharedImageFile file;  // outlives the decoder
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICBitmapFlipRotator> rotation, reflection;
    ComPtr<IWICFormatConverter> converter;
    ComPtr<IWICStream> stream;
    if (!factory) return false;
    if (embedded) {
        if (embedded->empty() || embedded->size() > MAXDWORD || FAILED(factory->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(embedded->data()), static_cast<DWORD>(embedded->size()))) ||
            FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) return false;
    } else if (FAILED(preview::CreateSharedDecoder(factory.Get(), path, WICDecodeMetadataCacheOnDemand,
                                                   file, &decoder))) return false;
    if (frame_count) {
        UINT count = 0;
        if (FAILED(decoder->GetFrameCount(&count)) || !count) return false;
        *frame_count = count;
        frame_index = (std::min)(frame_index, count - 1);
    }
    if (FAILED(decoder->GetFrame(frame_index, &frame))) return false;

    UINT sourceWidth = 0, sourceHeight = 0;
    if (FAILED(frame->GetSize(&sourceWidth, &sourceHeight)) ||
        sourceWidth == 0 || sourceHeight == 0) return false;
    if (embedded_pixel_limit && uint64_t(sourceWidth) * sourceHeight > embedded_pixel_limit) return false;
    IWICBitmapSource* source = frame.Get();
    unsigned orientation = 1;
    GUID container{};
    // DNG is TIFF-structured: Orientation sits in IFD0 just like a TIFF's
    // (an iPhone ProRAW portrait otherwise shows lying on its side).
    if (SUCCEEDED(decoder->GetContainerFormat(&container)) &&
        (IsEqualGUID(container, GUID_ContainerFormatJpeg) || IsEqualGUID(container, GUID_ContainerFormatTiff) ||
         IsEqualGUID(container, GUID_ContainerFormatAdng))) {
        ComPtr<IWICMetadataQueryReader> metadata;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
            PROPVARIANT value{};
            const auto key = IsEqualGUID(container, GUID_ContainerFormatJpeg)
                ? L"/app1/ifd/{ushort=274}" : L"/ifd/{ushort=274}";
            if (SUCCEEDED(metadata->GetMetadataByName(key, &value)) && value.vt == VT_UI2 &&
                value.uiVal >= 1 && value.uiVal <= 8) orientation = value.uiVal;
            PropVariantClear(&value);
        }
    }
    // A camera's embedded preview carries no orientation of its own.
    if (orientation_override >= 1 && orientation_override <= 8) orientation = orientation_override;
    const bool jpeg = IsEqualGUID(container, GUID_ContainerFormatJpeg);
    // A bounded embedded cover is not itself the file at path. Budget for
    // coefficients rather than probing the surrounding audio container.
    bool jpeg_inspected = embedded_pixel_limit != 0;
    bool jpeg_is_progressive = false;
    bool jpeg_needs_coefficients = embedded_pixel_limit != 0;
    if (jpeg) {
        if (jpeg_probe && jpeg_probe->valid) {
            jpeg_inspected = true;
            jpeg_is_progressive = jpeg_probe->is_progressive;
            jpeg_needs_coefficients = jpeg_probe->needs_coefficients;
        } else if (!embedded &&
                   (preview::decode_budget_session ||
                    (frame_index == 0 && (std::max)(sourceWidth, sourceHeight) / 8 >= pixels))) {
            jpeg_inspected = preview::JpegInspectFile(path, jpeg_is_progressive, jpeg_needs_coefficients);
        } else if (embedded && !embedded_pixel_limit) {
            preview::JpegHeaderInfo hdr;
            if (preview::ParseJpegHeader(embedded->data(), embedded->size(), hdr)) {
                jpeg_inspected = true;
                jpeg_is_progressive = hdr.is_progressive;
                jpeg_needs_coefficients = hdr.non_baseline_sof;
            }
        }
    }
    uint64_t tiff_estimate = 0;
    const bool reduced_candidate = preview::decode_budget_session && !embedded && frame_index == 0 && IsEqualGUID(container, GUID_ContainerFormatTiff) &&
        preview::EstimateReducedTiffMemory(path, pixels, tiff_estimate);
    if (preview::decode_budget_session) {
        if (jpeg) {
            const bool* prechecked = jpeg_inspected ? &jpeg_needs_coefficients : nullptr;
            preview::RequireDecodeMemory(preview::EstimateJpegMemory(frame.Get(), path, sourceWidth, sourceHeight, pixels, true, prechecked));
        }
        else if (reduced_candidate) preview::RequireDecodeMemory(tiff_estimate);
        else {
            ComPtr<IWICBitmapDecoderInfo> info;
            CLSID codec{};
            const bool builtin_png = IsEqualGUID(container, GUID_ContainerFormatPng) &&
                SUCCEEDED(decoder->GetDecoderInfo(&info)) && SUCCEEDED(info->GetCLSID(&codec)) &&
                IsEqualGUID(codec, CLSID_WICPngDecoder);
            const auto rows = builtin_png && !embedded_pixel_limit ? preview::PngRowEstimate(path, pixels) : 0;
            preview::RequireDecodeMemory(rows ? rows : preview::DecodeEstimate(uint64_t(sourceWidth) * sourceHeight, 20, pixels));
        }
    }
    // Scale first, straight off the frame: the JPEG decoder then decodes at
    // 1/2, 1/4 or 1/8 (IWICBitmapSourceTransform) instead of full size. A
    // flip-rotator in front of the scaler made every scaler pass re-decode
    // the whole frame, so a 12 MP portrait phone photo (Exif orientation 6)
    // took over 30 s and held up every preview queued behind it.
    // Progressive JPEG: WIC cannot scale it in the DCT domain and decodes
    // every scan at full size (about 4 s for 100 MP). When the 1/8 picture is
    // still at least as large as asked for, the DC scan alone is enough.
    ComPtr<IWICBitmap> dc_bitmap;
    pulse::preview::JpegDcPicture dc;
    if (jpeg && frame_index == 0 && (std::max)(sourceWidth, sourceHeight) / 8 >= pixels &&
        (embedded || !jpeg_inspected || jpeg_is_progressive)) {
        const bool made = embedded
            ? pulse::preview::DecodeProgressiveJpegDc(embedded->data(), embedded->size(), pixels, dc) ==
                  pulse::preview::JpegDcStatus::Made
            : pulse::preview::DecodeProgressiveJpegDcFile(path, pixels, dc);
        if (made && dc.source_width == sourceWidth && dc.source_height == sourceHeight &&
            dc.pixels.size() <= MAXUINT &&
            SUCCEEDED(factory->CreateBitmapFromMemory(dc.width, dc.height,
                dc.channels == 1 ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat24bppBGR,
                dc.stride, static_cast<UINT>(dc.pixels.size()), dc.pixels.data(), &dc_bitmap)))
            source = dc_bitmap.Get();
    }
    if (preview::decode_budget_session && jpeg && !dc_bitmap) {
        const bool* prechecked = jpeg_inspected ? &jpeg_needs_coefficients : nullptr;
        preview::RequireDecodeMemory(preview::EstimateJpegMemory(frame.Get(), path, sourceWidth, sourceHeight, pixels, false, prechecked));
    }
    // Large TIFF: WIC decodes it on one thread at full size (about 2 s for
    // 100 MP). Strips and tiles decode in parallel straight into a picture
    // shrunk by an integer factor; the scaler below makes the exact size.
    ComPtr<IWICBitmap> reduced_bitmap;
    pulse::preview::TiffReduced reduced;
    if (!embedded && frame_index == 0 && IsEqualGUID(container, GUID_ContainerFormatTiff) &&
        (std::max)(sourceWidth, sourceHeight) / 2 >= pixels &&
        pulse::preview::ReduceTiffFile(path, pixels, reduced) &&
        reduced.source_width == sourceWidth && reduced.source_height == sourceHeight &&
        reduced.pixels.size() <= MAXUINT) {
        const GUID& format = reduced.channels == 1 ? GUID_WICPixelFormat8bppGray
            : reduced.channels == 3 ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppPBGRA;
        if (SUCCEEDED(factory->CreateBitmapFromMemory(reduced.width, reduced.height, format, reduced.stride,
                static_cast<UINT>(reduced.pixels.size()), reduced.pixels.data(), &reduced_bitmap)))
            source = reduced_bitmap.Get();
    }
    if (preview::decode_budget_session && reduced_candidate && !reduced_bitmap)
        preview::RequireDecodeMemory(preview::DecodeEstimate(uint64_t(sourceWidth) * sourceHeight, 20, pixels));
    const bool quarter_turn = orientation >= 5;
    source_width = quarter_turn ? sourceHeight : sourceWidth;
    source_height = quarter_turn ? sourceWidth : sourceHeight;
    const UINT longest = (std::max)(sourceWidth, sourceHeight);
    if (longest > pixels) {
        const double ratio = static_cast<double>(pixels) / longest;
        const UINT scaledWidth = (std::max)(1u, static_cast<UINT>(sourceWidth * ratio + 0.5));
        const UINT scaledHeight = (std::max)(1u, static_cast<UINT>(sourceHeight * ratio + 0.5));
        static constexpr GUID kContainerFormatWebp{
            0xe094b0e2, 0x67f2, 0x45b3, {0xb0, 0xea, 0x11, 0x53, 0x37, 0xca, 0x7c, 0xf3}};
        const bool webp = IsEqualGUID(container, kContainerFormatWebp);
        if ((grid_fast || (embedded && jpeg)) && (jpeg || webp) && !dc_bitmap && !reduced_bitmap &&
            !NeedsColorManagement(factory.Get(), frame.Get())) {
            // The scaler sizes are in raw decoder coordinates; EXIF is applied below.
            const UINT raw_scaled_w = scaledWidth;
            const UINT raw_scaled_h = scaledHeight;
            WICPixelFormatGUID src_fmt{};
            ComPtr<IWICBitmapSourceTransform> xform;
            UINT dct_w = raw_scaled_w;
            UINT dct_h = raw_scaled_h;
            const bool fmt_supported = [&] {
                if (FAILED(frame->GetPixelFormat(&src_fmt)) || FAILED(frame.As(&xform))) return false;
                if (jpeg) {
                    return IsEqualGUID(src_fmt, GUID_WICPixelFormat24bppBGR) ||
                        IsEqualGUID(src_fmt, GUID_WICPixelFormat8bppGray);
                }
                WICPixelFormatGUID probe = GUID_WICPixelFormat32bppPBGRA;
                return SUCCEEDED(xform->GetClosestPixelFormat(&probe)) &&
                    IsEqualGUID(probe, GUID_WICPixelFormat32bppPBGRA);
            }();
            if (fmt_supported &&
                SUCCEEDED(xform->GetClosestSize(&dct_w, &dct_h)) &&
                dct_w >= raw_scaled_w && dct_h >= raw_scaled_h &&
                dct_w <= sourceWidth && dct_h <= sourceHeight &&
                (grid_fast || (dct_w == raw_scaled_w && dct_h == raw_scaled_h) ||
                 ((dct_w % raw_scaled_w) == 0 && (dct_h % raw_scaled_h) == 0)) &&
                uint64_t(dct_w) * dct_h <= (4096ull * 4096ull)) {
                const uint64_t tmp_stride64 = uint64_t(dct_w) * 4u;
                const uint64_t tmp_bytes64 = tmp_stride64 * dct_h;
                if (tmp_stride64 <= MAXUINT && tmp_bytes64 <= MAXUINT) {
                    thread_local std::vector<uint8_t> dct_buf;
                    dct_buf.resize(static_cast<size_t>(tmp_bytes64));
                    WICPixelFormatGUID dst_fmt = jpeg
                        ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat32bppPBGRA;
                    if (SUCCEEDED(xform->CopyPixels(nullptr, dct_w, dct_h, &dst_fmt,
                            WICBitmapTransformRotate0, static_cast<UINT>(tmp_stride64),
                            static_cast<UINT>(tmp_bytes64), dct_buf.data()))) {
                        if (jpeg) {
                            // Opaque 24bpp BGR / 8bpp Gray decoded to 32bpp BGRA: set A=0xFF.
                            uint8_t* ptr = dct_buf.data();
                            size_t nbytes = dct_buf.size();
                            size_t pos = 0;
                            const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
                            for (; pos + 16u <= nbytes; pos += 16u) {
                                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + pos));
                                _mm_storeu_si128(reinterpret_cast<__m128i*>(ptr + pos), _mm_or_si128(v, alpha_mask));
                            }
                            for (size_t i = pos + 3u; i < nbytes; i += 4u) ptr[i] = 0xFFu;
                        }
                        bool scaled_ok = false;
                        UINT out_w = raw_scaled_w;
                        UINT out_h = raw_scaled_h;
                        UINT out_stride = out_w * 4u;
                        if (dct_w == raw_scaled_w && dct_h == raw_scaled_h) {
                            out.swap(dct_buf);
                            scaled_ok = true;
                        } else if (pulse::preview::DownsamplePbgraExactArea(
                                       dct_buf.data(), dct_w, dct_h, static_cast<uint32_t>(tmp_stride64),
                                       raw_scaled_w, raw_scaled_h, out)) {
                            scaled_ok = true;
                        }
                        if (dct_buf.capacity() > (4u << 20)) std::vector<uint8_t>{}.swap(dct_buf);
                        if (scaled_ok &&
                            pulse::preview::ApplyExifOrientationPbgra(out, out_w, out_h, out_stride, orientation)) {
                            width = out_w;
                            height = out_h;
                            stride = out_stride;
                            return true;
                        }
                        out.clear();
                    } else if (dct_buf.capacity() > (4u << 20)) {
                        std::vector<uint8_t>{}.swap(dct_buf);
                    }
                }
            }
        }
        const WICBitmapInterpolationMode scaler_mode =
            (grid_fast && (jpeg || dc_bitmap || reduced_bitmap))
                ? WICBitmapInterpolationModeLinear
                : WICBitmapInterpolationModeFant;
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(source, scaledWidth, scaledHeight, scaler_mode))) return false;
        source = scaler.Get();
    }
    if (embedded && jpeg && orientation != 1 &&
        !dc_bitmap && !reduced_bitmap && !NeedsColorManagement(factory.Get(), frame.Get())) {
        if (SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
            SUCCEEDED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(converter->GetSize(&width, &height)) && width > 0 && height > 0) {
            stride = width * 4;
            out.resize(static_cast<size_t>(stride) * height);
            if (SUCCEEDED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(out.size()), out.data())) &&
                pulse::preview::ApplyExifOrientationPbgra(out, width, height, stride, orientation)) {
                return true;
            }
            out.clear();
            width = height = stride = 0;
        }
    }
    ComPtr<IWICBitmap> upright;
    if (orientation != 1) {
        // Turned in memory, on the already small picture.
        WICBitmapTransformOptions transform = WICBitmapTransformRotate0;
        switch (orientation) {
        case 2: transform = WICBitmapTransformFlipHorizontal; break;
        case 3: transform = WICBitmapTransformRotate180; break;
        case 4: transform = WICBitmapTransformFlipVertical; break;
        case 5: case 6: case 7: transform = WICBitmapTransformRotate90; break;
        case 8: transform = WICBitmapTransformRotate270; break;
        }
        if (FAILED(factory->CreateBitmapFromSource(source, WICBitmapCacheOnLoad, &upright))) return false;
        source = upright.Get();
        if (FAILED(factory->CreateBitmapFlipRotator(&rotation)) ||
            FAILED(rotation->Initialize(source, transform))) return false;
        source = rotation.Get();
        // Make transform order explicit for the two diagonal reflections.
        if (orientation == 5 || orientation == 7) {
            if (FAILED(factory->CreateBitmapFlipRotator(&reflection)) ||
                FAILED(reflection->Initialize(source, orientation == 5
                    ? WICBitmapTransformFlipHorizontal : WICBitmapTransformFlipVertical))) return false;
            source = reflection.Get();
        }
    }
    ComPtr<IWICBitmapSource> managed;
    if (ToSrgb(factory.Get(), frame.Get(), source, managed)) source = managed.Get();
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)) ||
        FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0) return false;
    stride = width * 4;
    out.resize(static_cast<size_t>(stride) * height);
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(out.size()),
                                     out.data()))) {
        out.clear();
        return false;
    }
    return true;
}

static bool MetadataUInt(IWICMetadataQueryReader* reader, const wchar_t* name,
                         uint32_t& value) {
    if (!reader) return false;
    PROPVARIANT pv{}; PropVariantInit(&pv);
    const HRESULT hr = reader->GetMetadataByName(name, &pv);
    bool ok = SUCCEEDED(hr);
    if (ok) {
        if (pv.vt == VT_UI1) value = pv.bVal;
        else if (pv.vt == VT_UI2) value = pv.uiVal;
        else if (pv.vt == VT_UI4) value = pv.ulVal;
        else if (pv.vt == VT_I4 && pv.lVal >= 0) value = static_cast<uint32_t>(pv.lVal);
        else ok = false;
    }
    PropVariantClear(&pv);
    return ok;
}


// alpha_type: the provider's label; see shell_bitmap.h for how it is read.
static bool HbitmapToBgra(HBITMAP bitmap, bool own, std::vector<uint8_t>& out,
                          UINT& width, UINT& height, UINT& stride,
                          WTS_ALPHATYPE alpha_type = WTSAT_UNKNOWN) {
    const bool ok = preview::ShellBitmapToPbgra(bitmap, alpha_type, out, width, height, stride);
    if (own) DeleteObject(bitmap);
    return ok;
}

static bool FromThumbnailProvider(IShellItem* item, UINT pixels, HBITMAP& bitmap,
                                  WTS_ALPHATYPE& alpha) {
    alpha = WTSAT_UNKNOWN;
    ComPtr<IThumbnailProvider> provider;
    if (FAILED(item->BindToHandler(nullptr, BHID_ThumbnailHandler, IID_PPV_ARGS(&provider))))
        return false;
    return SUCCEEDED(provider->GetThumbnail(pixels, &bitmap, &alpha)) && bitmap;
}

static bool FromThumbnailCache(IShellItem* item, UINT pixels, bool cache_only,
                               ComPtr<ISharedBitmap>& shared_out, HBITMAP& bitmap,
                               WTS_ALPHATYPE& alpha, WTS_CACHEFLAGS* quality = nullptr) {
    shared_out.Reset();
    bitmap = nullptr;
    alpha = WTSAT_UNKNOWN;
    ComPtr<IThumbnailCache> cache = CachedThumbnailCache();
    if (!cache) return false;
    const WTS_FLAGS flags = cache_only
        ? static_cast<WTS_FLAGS>(WTS_INCACHEONLY | WTS_SCALETOREQUESTEDSIZE)
        : static_cast<WTS_FLAGS>(WTS_EXTRACT | WTS_SCALETOREQUESTEDSIZE);
    ComPtr<ISharedBitmap> shared;
    WTS_CACHEFLAGS cacheFlags{};
    if (FAILED(cache->GetThumbnail(item, pixels, flags, &shared, &cacheFlags, nullptr)) || !shared)
        return false;
    HBITMAP shared_bitmap = nullptr;
    if (FAILED(shared->GetSharedBitmap(&shared_bitmap)) || !shared_bitmap) return false;
    if (FAILED(shared->GetFormat(&alpha))) alpha = WTSAT_UNKNOWN;
    if (quality) *quality = cacheFlags;
    shared_out = std::move(shared);
    bitmap = shared_bitmap;
    return true;
}

enum class ShellThumbnailMode { Standard, CacheOnly, SelectedFile };

// CacheOnly: answer from Explorer's thumbnail cache or not at all - never
// runs a provider, so it cannot stall the host.
static bool MakeShellThumbnail(const std::wstring& path, DWORD attrs, UINT pixels,
                               std::vector<uint8_t>& out, UINT& width, UINT& height,
                               UINT& stride, ShellThumbnailMode mode = ShellThumbnailMode::Standard) {
    const bool cache_only = mode == ShellThumbnailMode::CacheOnly;
    // A cloud placeholder may still have a picture in Explorer's thumbnail
    // cache (made before it was freed, or put there by the sync engine).
    // Asking the cache reads no content; any provider would make the sync
    // engine download the file, so placeholders only ever get the cache.
    if (IsOfflinePlaceholder(attrs) && (!cache_only || (attrs & FILE_ATTRIBUTE_DIRECTORY))) return false;
    const std::wstring shell_path = ShellPath(path);
    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(shell_path.c_str(), nullptr, IID_PPV_ARGS(&item))))
        return false;
    const bool isDirectory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    HBITMAP bitmap = nullptr;
    WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;

    if (isDirectory) {
        ComPtr<IShellItemImageFactory> factory;
        if (FAILED(item.As(&factory))) return false;
        const SIZE size{static_cast<LONG>(pixels), static_cast<LONG>(pixels)};
        if (FAILED(factory->GetImage(size,
                SIIGBF_BIGGERSIZEOK | SIIGBF_ICONONLY, &bitmap)) || !bitmap)
            return false;
        return HbitmapToBgra(bitmap, true, out, width, height, stride);
    }

    ComPtr<ISharedBitmap> cached_shared;
    WTS_CACHEFLAGS quality{};
    if (FromThumbnailCache(item.Get(), pixels, true, cached_shared, bitmap, alpha, &quality) && bitmap)
        return preview::CopyCachedShellPreview(bitmap, alpha, quality, pixels, mode == ShellThumbnailMode::SelectedFile,
            [&](UINT edge, HBITMAP& fresh, WTS_ALPHATYPE& label) { return FromThumbnailProvider(item.Get(), edge, fresh, label); },
            out, width, height, stride);
    bitmap = nullptr;
    if (cache_only) return false;
    bool own_bitmap = false;
    if (!bitmap && FromThumbnailProvider(item.Get(), pixels, bitmap, alpha))
        own_bitmap = true;
    else if (!bitmap && !FromThumbnailCache(item.Get(), pixels, false, cached_shared, bitmap, alpha))
        bitmap = nullptr;
    if (!bitmap) {
        alpha = WTSAT_UNKNOWN;
        ComPtr<IShellItemImageFactory> factory;
        if (SUCCEEDED(item.As(&factory))) {
            const SIZE size{static_cast<LONG>(pixels), static_cast<LONG>(pixels)};
            const SIIGBF flags = static_cast<SIIGBF>(
                SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT | SIIGBF_THUMBNAILONLY);
            if (SUCCEEDED(factory->GetImage(size, flags, &bitmap))) own_bitmap = (bitmap != nullptr);
            else bitmap = nullptr;
        }
    }
    if (!bitmap) return false;
    return HbitmapToBgra(bitmap, own_bitmap, out, width, height, stride, alpha);
}

// ---- Content decoders -------------------------------------------------------
// One entry per format family, tried in kDecoders order (see preview_router.h).
// accepts() holds the cheap checks; run() returns Next when the file could not
// be read natively so the shell thumbnail and text/hex paths still get it.

using preview::DecodeRequest;
using preview::DecodeResult;
using preview::DecodeStep;

static DecodeStep MadeBitmap(DecodeResult& r) {
    r.kind = ipc::PreviewContentKind::Bitmap;
    return DecodeStep::Made;
}

static bool ShellThumbnailInto(const DecodeRequest& q, DecodeResult& r,
                               ShellThumbnailMode mode = ShellThumbnailMode::Standard) {
    return MakeShellThumbnail(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride, mode);
}

static bool CachedShellThumbnailInto(const DecodeRequest& q, DecodeResult& r) {
    return ShellThumbnailInto(q, r, ShellThumbnailMode::CacheOnly);
}

static void ClearBitmap(DecodeResult& r) {
    r.pixels.clear();
    r.width = r.height = r.stride = r.source_width = r.source_height = 0;
}

static bool DwgHeaderThumbnailInto(const DecodeRequest& q, DecodeResult& r) {
    ClearBitmap(r);
    return preview::ExtractDwgThumbnail(q.path, q.cap, r.pixels, r.width, r.height,
        r.stride, r.source_width, r.source_height, nullptr);
}

static bool TextOrHexInto(const DecodeRequest& q, DecodeResult& r) {
    return MakeTextOrHex(q.path, q.request.attrs, r.kind, r.text, r.bytes_read, r.truncated,
                         &r.text_encoding);
}

// ---- Image extras: animated WebP / APNG, icon sizes, missing codecs --------

static bool ReadFileBytes(const std::wstring& path, size_t max_bytes, std::vector<uint8_t>& out) {
    out.clear();
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
              static_cast<uint64_t>(size.QuadPart) <= max_bytes;
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        size_t done = 0;
        while (ok && done < out.size()) {
            DWORD n = 0;
            const DWORD want = static_cast<DWORD>((std::min<size_t>)(out.size() - done, 1u << 24));
            ok = ReadFile(file, out.data() + done, want, &n, nullptr) && n > 0;
            done += n;
        }
    }
    CloseHandle(file);
    if (!ok) out.clear();
    return ok;
}

// PBGRA canvas -> the reply, shrunk to fit the requested size.
static bool FitCanvas(IWICImagingFactory* factory, std::vector<uint8_t>& canvas, UINT cw, UINT ch,
                      UINT pixels, std::vector<uint8_t>& out, UINT& width, UINT& height, UINT& stride) {
    const UINT longest = (std::max)(cw, ch);
    if (longest <= pixels) {
        out = canvas;
        width = cw; height = ch; stride = cw * 4;
        return true;
    }
    const double ratio = static_cast<double>(pixels) / longest;
    width = (std::max)(1u, static_cast<UINT>(cw * ratio + 0.5));
    height = (std::max)(1u, static_cast<UINT>(ch * ratio + 0.5));
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppPBGRA, cw * 4,
                                               static_cast<UINT>(canvas.size()), canvas.data(), &bitmap)) ||
        FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(bitmap.Get(), width, height, WICBitmapInterpolationModeFant)))
        return false;
    stride = width * 4;
    out.resize(static_cast<size_t>(stride) * height);
    return SUCCEEDED(scaler->CopyPixels(nullptr, stride, static_cast<UINT>(out.size()), out.data()));
}

static bool FramePixels(IWICImagingFactory* factory, IWICBitmapSource* frame, std::vector<uint8_t>& pixels,
                        UINT& width, UINT& height) {
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
        FAILED(converter->GetSize(&width, &height)) || !width || !height || width > 16384 || height > 16384)
        return false;
    preview::RequireDecodeMemory(preview::DecodeEstimate(uint64_t(width) * height, 20, 1024));
    pixels.resize(static_cast<size_t>(width) * height * 4);
    return SUCCEEDED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()));
}

// These are complete frames, not deltas that need a compositing canvas.
static bool CopyCompleteFrame(IWICImagingFactory* factory, IWICBitmapSource* frame, UINT edge, DecodeResult& r) {
    ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h || w > 16384 || h > 16384 ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    preview::RequireDecodeMemory(preview::DecodeEstimate(uint64_t(w) * h, 20, 1024));
    r.source_width = w; r.source_height = h;
    IWICBitmapSource* source = converter.Get();
    ComPtr<IWICBitmapScaler> scaler;
    if ((std::max)(w, h) > edge) {
        const double ratio = static_cast<double>(edge) / (std::max)(w, h);
        w = (std::max)(1u, static_cast<UINT>(w * ratio + 0.5));
        h = (std::max)(1u, static_cast<UINT>(h * ratio + 0.5));
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(converter.Get(), w, h, WICBitmapInterpolationModeFant))) return false;
        source = scaler.Get();
    }
    r.width = w; r.height = h; r.stride = w * 4;
    r.pixels.resize(static_cast<size_t>(r.stride) * h);
    return SUCCEEDED(source->CopyPixels(nullptr, r.stride, static_cast<UINT>(r.pixels.size()), r.pixels.data()));
}

// Animated WebP: the system decoder (Windows 10 1809+) hands out whole
// composed frames with their duration. false for still pictures.
static bool DecodeWebpFrame(const std::wstring& path, UINT pixels, uint32_t frame_index, DecodeResult& r,
                            uint32_t& frame_count, uint32_t& delay_ms, uint32_t& loop_count) {
    preview::SharedImageFile file;  // outlives the decoder
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    ComPtr<IWICBitmapDecoder> decoder;
    if (!factory ||
        FAILED(preview::CreateSharedDecoder(factory.Get(), path, WICDecodeMetadataCacheOnDemand, file, &decoder)))
        return false;
    UINT count = 0;
    if (FAILED(decoder->GetFrameCount(&count)) || count < 2) return false;
    frame_index = (std::min)(frame_index, count - 1);
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(frame_index, &frame))) return false;
    if (!CopyCompleteFrame(factory.Get(), frame.Get(), pixels, r)) return false;
    delay_ms = 100;
    ComPtr<IWICMetadataQueryReader> reader;
    uint32_t value = 0;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&reader)) && reader &&
        MetadataUInt(reader.Get(), L"/ANMF/FrameDuration", value) && value > 10)
        delay_ms = (std::min)(value, 60000u);
    loop_count = 0;
    ComPtr<IWICMetadataQueryReader> top;
    if (SUCCEEDED(decoder->GetMetadataQueryReader(&top)) && top && MetadataUInt(top.Get(), L"/ANIM/LoopCount", value))
        loop_count = value;
    frame_count = count;
    return true;
}

// Scan chunk headers without reading large ancillary payloads before IDAT.
static bool HasApngControl(const std::wstring& path, uint32_t& declared_frames) {
    declared_frames = 0;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    uint8_t head[8]{};
    DWORD n = 0;
    bool found = false;
    const auto be32 = [](const uint8_t* p) { return (static_cast<uint32_t>(p[0]) << 24) |
        (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3]; };
    if (ReadFile(file, head, 8, &n, nullptr) && n == 8 && head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G' &&
        head[4] == 13 && head[5] == 10 && head[6] == 26 && head[7] == 10) {
        for (size_t chunks = 0; chunks < 8192; ++chunks) {
            if (!ReadFile(file, head, 8, &n, nullptr) || n != 8) break;
            const uint32_t length = be32(head);
            const std::string_view type(reinterpret_cast<const char*>(head + 4), 4);
            if (type == "acTL") {
                found = true;  // Malformed animation control still requires an explicit fallback warning.
                uint8_t control[8]{};
                if (length == 8 && ReadFile(file, control, 8, &n, nullptr) && n == 8) {
                    declared_frames = be32(control);
                }
                break;
            }
            if (type == "IDAT" || type == "IEND") break;
            LARGE_INTEGER skip{};
            skip.QuadPart = static_cast<LONGLONG>(length) + 4;
            if (!SetFilePointerEx(file, skip, nullptr, FILE_CURRENT)) break;
        }
    }
    CloseHandle(file);
    return found;
}

// APNG: frames are rebuilt as standalone PNGs for WIC and composed here. The
// canvas of the last request is kept, so playing forward costs one frame.
namespace {
struct ApngState {
    std::mutex lock;
    std::wstring path;
    uint64_t size = 0, modified = 0;
    std::vector<uint8_t> file;
    preview::ApngInfo info;
    bool valid = false;
    std::wstring failure_reason;
    uint32_t next = 0;             // frames composed into canvas
    std::vector<uint8_t> canvas;   // what frame next-1 shows
    std::vector<uint8_t> saved;    // changed rectangle before frame next-1 (dispose 2)
};
ApngState g_apng;

void ReleaseApngPixels(ApngState& state) {
    std::vector<uint8_t>().swap(state.file);
    std::vector<uint8_t>().swap(state.canvas);
    std::vector<uint8_t>().swap(state.saved);
}

void RetireApngForDifferentImage(const std::wstring& path) {
    std::lock_guard guard(g_apng.lock);
    if (g_apng.path.empty() || g_apng.path == path) return;
    // A new image can bypass DecodeApngFrame (static PNG acceleration, JPEG).
    // Retire the previous animation here while keeping the decoder host warm.
    ReleaseApngPixels(g_apng);
    g_apng.info = {};
    g_apng.path.clear();
    g_apng.failure_reason.clear();
    g_apng.valid = false;
    g_apng.next = 0;
}
}

static bool DecodeApngFrame(const std::wstring& path, UINT pixels, uint32_t frame_index, DecodeResult& r,
                            uint32_t& frame_count, uint32_t& delay_ms, uint32_t& loop_count) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    const uint64_t size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    const uint64_t modified = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                              data.ftLastWriteTime.dwLowDateTime;
    std::lock_guard guard(g_apng.lock);
    ApngState& st = g_apng;
    const auto publish = [&](bool fallback) {
        const auto& reason = st.failure_reason.empty() ? st.info.incomplete_reason : st.failure_reason;
        const uint32_t loaded = fallback ? 1u : static_cast<uint32_t>(st.info.frames.size());
        r.text = preview::MakeImageFramesPayload(fallback ? L"static-fallback" : L"animation", loaded,
            st.info.declared_frames, fallback ? 0 : (std::min)(frame_index, loaded - 1), reason);
        if (!reason.empty()) {
            r.error = L"image-preview-incomplete:" + reason;
            r.truncated = true;
        }
    };
    if (st.path != path || st.size != size || st.modified != modified) {
        st.path = path; st.size = size; st.modified = modified;
        st.valid = false; st.next = 0;
        ReleaseApngPixels(st); st.info = {};
        st.failure_reason.clear();
        uint32_t declared = 0;
        if (!HasApngControl(path, declared)) return false;
        st.info.declared_frames = declared;
        if (size > 96u * 1024u * 1024u) st.failure_reason = L"file-limit";
        else if (!ReadFileBytes(path, 96u * 1024u * 1024u, st.file)) st.failure_reason = L"read-failed";
        else if (!preview::ParseApng(st.file, st.info)) st.failure_reason =
            st.info.incomplete_reason.empty() ? L"malformed" : st.info.incomplete_reason;
        else if (static_cast<uint64_t>(st.info.width) * st.info.height > 4096u * 4096u)
            st.failure_reason = L"canvas-limit";
        if (!st.failure_reason.empty()) {
            if (!st.info.declared_frames) st.info.declared_frames = declared;
            st.file.clear();
            st.file.shrink_to_fit();
        } else st.valid = true;
    }
    if (!st.valid) {
        if (!st.failure_reason.empty()) publish(true);
        return false;
    }
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    if (!factory) {
        st.failure_reason = L"decode-failed";
        publish(true);
        return false;
    }
    const auto& frames = st.info.frames;
    const UINT cw = st.info.width, ch = st.info.height;
    frame_index = (std::min)(frame_index, static_cast<uint32_t>(frames.size() - 1));
    if (st.next == 0 || frame_index + 1 < st.next) {
        st.next = 0;
        st.canvas.assign(static_cast<size_t>(cw) * ch * 4, 0);
        st.saved.clear();
    }
    auto clear_rect = [&](const preview::ApngFrame& f) {
        for (uint32_t y = f.y; y < f.y + f.height; ++y)
            std::fill(st.canvas.begin() + (static_cast<size_t>(y) * cw + f.x) * 4,
                      st.canvas.begin() + (static_cast<size_t>(y) * cw + f.x + f.width) * 4, uint8_t{0});
    };
    while (st.next <= frame_index) {
        if (st.next > 0) {
            const preview::ApngFrame& prev = frames[st.next - 1];
            if (prev.dispose == 1) clear_rect(prev);
            else if (prev.dispose == 2 && st.saved.size() == static_cast<size_t>(prev.width) * prev.height * 4) {
                for (uint32_t y = 0; y < prev.height; ++y)
                    std::memcpy(st.canvas.data() + (static_cast<size_t>(prev.y + y) * cw + prev.x) * 4,
                        st.saved.data() + static_cast<size_t>(y) * prev.width * 4,
                        static_cast<size_t>(prev.width) * 4);
            }
        }
        const preview::ApngFrame& f = frames[st.next];
        if (f.dispose == 2) {
            st.saved.resize(static_cast<size_t>(f.width) * f.height * 4);
            for (uint32_t y = 0; y < f.height; ++y)
                std::memcpy(st.saved.data() + static_cast<size_t>(y) * f.width * 4,
                    st.canvas.data() + (static_cast<size_t>(f.y + y) * cw + f.x) * 4,
                    static_cast<size_t>(f.width) * 4);
        } else st.saved.clear();
        const std::vector<uint8_t> png = preview::BuildApngFramePng(st.file, st.info, st.next);
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        std::vector<uint8_t> px;
        UINT fw = 0, fh = 0;
        if (png.empty() || FAILED(factory->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png.data()), static_cast<DWORD>(png.size()))) ||
            FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) || !FramePixels(factory.Get(), frame.Get(), px, fw, fh)) {
            st.next = 0;  // start over next time
            st.failure_reason = L"decode-failed";
            st.valid = false;
            publish(true);
            return false;
        }
        const UINT w = (std::min)(fw, f.width), h = (std::min)(fh, f.height);
        for (UINT y = 0; y < h; ++y) {
            uint8_t* dst = &st.canvas[(static_cast<size_t>(f.y + y) * cw + f.x) * 4];
            const uint8_t* src = &px[static_cast<size_t>(y) * fw * 4];
            if (f.blend == 0) std::copy(src, src + static_cast<size_t>(w) * 4, dst);
            else preview::BlendPbgraSpan(dst, src, w);
        }
        ++st.next;
    }
    frame_count = static_cast<uint32_t>(frames.size());
    delay_ms = frames[frame_index].delay_ms;
    loop_count = st.info.plays;
    r.source_width = cw;
    r.source_height = ch;
    if (!FitCanvas(factory.Get(), st.canvas, cw, ch, pixels, r.pixels, r.width, r.height, r.stride)) {
        frame_count = 1; delay_ms = loop_count = 0;
        st.failure_reason = L"decode-failed";
        publish(true);
        return false;
    }
    st.failure_reason.clear();
    publish(false);
    return true;
}

// .ico / .cur: one directory entry (frame_index 0 = the largest, k = entry
// k-1) and the list of sizes as text for the window's size pills.
static bool DecodeIconEntry(const std::wstring& path, UINT pixels, uint32_t frame_index, DecodeResult& r) {
    preview::File file;
    std::vector<preview::IconEntry> entries;
    std::vector<uint8_t> selected_file;
    size_t selected = 0;
    if (!file.Open(path) || file.Size() > (32u << 20) ||
        !preview::ReadIconSelection(static_cast<size_t>(file.Size()),
            [&](size_t off, uint8_t* dst, size_t n) { return file.ReadAt(off, dst, n); },
            frame_index, entries, selected, selected_file)) return false;
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (!factory ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(selected_file.data(), static_cast<DWORD>(selected_file.size()))) ||
        FAILED(factory->CreateDecoder(GUID_ContainerFormatIco, nullptr, &decoder)) ||
        FAILED(decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        !CopyCompleteFrame(factory.Get(), frame.Get(), pixels, r))
        return false;
    r.text = preview::MakeIconSizesPayload(entries, selected);
    return true;
}

// HEIF / AVIF without their Store extensions: names the missing piece for the
// window's codec card ("heif", "hevc" or "av1"), empty when unknown.
static std::wstring MissingImageCodec(const std::wstring& path, const std::wstring& extension) {
    const bool heif = extension == L".heic" || extension == L".heif" || extension == L".hif";
    const bool avif = extension == L".avif";
    if (!heif && !avif) return {};
    preview::SharedImageFile file;  // outlives the decoder
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    ComPtr<IWICBitmapDecoder> decoder;
    if (!factory)
        return {};
    const HRESULT hr = preview::CreateSharedDecoder(factory.Get(), path, WICDecodeMetadataCacheOnDemand,
                                                    file, &decoder);
    if (hr == WINCODEC_ERR_COMPONENTNOTFOUND) return avif ? L"av1" : L"heif";
    // The HEIF container opened but its pictures did not decode: HEVC is the
    // separate extension HEIC photos need.
    if (SUCCEEDED(hr) && heif) return L"hevc";
    return {};
}

// Image preview pack (HEIC / AVIF / JPEG XL without the Store extensions,
// OpenEXR, Radiance HDR, QOI). False without the pack.
// ---- HEIF embedded thumbnail -------------------------------------------------
// Phones store a small picture next to the photo (iPhone: 320 x 240, as an
// item the 'thmb' reference points at). WIC hands it out through
// GetThumbnail in about 60 ms, where decoding the 12 MP photo itself took
// 1.7 s and a 48 MP one over 4 s. GetThumbnail on a file without one decodes
// the whole photo, so the reference is looked for first.
constexpr UINT kHeifThumbnailEdge = 320;

static bool IsHeifExtension(std::wstring_view extension) {
    return IsOneOf(extension, {L".heic", L".heif", L".hif", L".avif"});
}

// The children of a box held in `bytes`: calls `visit(type, payload, end)`
// until it returns true.
template <typename Visit>
static bool EachBox(const std::vector<uint8_t>& bytes, size_t pos, size_t limit, Visit visit) {
    for (int boxes = 0; boxes < 1024 && pos + 8 <= limit; ++boxes) {
        uint64_t size = (uint64_t(bytes[pos]) << 24) | (uint64_t(bytes[pos + 1]) << 16) |
                        (uint64_t(bytes[pos + 2]) << 8) | bytes[pos + 3];
        size_t payload = pos + 8;
        if (size == 1) {
            if (pos + 16 > limit) return false;
            size = 0;
            for (int i = 0; i < 8; ++i) size = (size << 8) | bytes[pos + 8 + i];
            payload = pos + 16;
        } else if (size == 0) {
            size = limit - pos;
        }
        if (size < payload - pos) return false;
        const size_t end = size > limit - pos ? limit : pos + static_cast<size_t>(size);
        if (visit(reinterpret_cast<const char*>(&bytes[pos + 4]), payload, end)) return true;
        if (size > limit - pos) return false;
        pos = end;
    }
    return false;
}

static bool HeifHasThumbnail(const std::wstring& path) {
    std::vector<uint8_t> bytes;
    uint64_t file_size = 0;
    if (!ReadPrefix(path, 256u * 1024u, bytes, file_size)) return false;
    return EachBox(bytes, 0, bytes.size(), [&](const char* type, size_t payload, size_t end) {
        if (memcmp(type, "meta", 4) != 0) return false;
        return EachBox(bytes, payload + 4, end, [&](const char* child, size_t iref, size_t iref_end) {
            if (memcmp(child, "iref", 4) != 0) return false;
            return EachBox(bytes, iref + 4, iref_end, [](const char* reference, size_t, size_t) {
                return memcmp(reference, "thmb", 4) == 0;
            });
        });
    });
}

static bool HeifThumbnailInto(const DecodeRequest& q, UINT cap, DecodeResult& r) {
    if (!HeifHasThumbnail(q.path)) return false;
    preview::SharedImageFile file;  // outlives the decoder
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> thumbnail;
    if (!factory ||
        FAILED(preview::CreateSharedDecoder(factory.Get(), q.path, WICDecodeMetadataCacheOnDemand, file,
                                            &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetThumbnail(&thumbnail)))
        return false;
    std::vector<uint8_t> canvas;
    UINT width = 0, height = 0, full_w = 0, full_h = 0;
    if (!FramePixels(factory.Get(), thumbnail.Get(), canvas, width, height) || width > 1024 || height > 1024)
        return false;
    ClearBitmap(r);
    if (!FitCanvas(factory.Get(), canvas, width, height, cap, r.pixels, r.width, r.height, r.stride)) {
        ClearBitmap(r);
        return false;
    }
    // The photo's own size (already turned upright by the decoder) for the facts.
    if (SUCCEEDED(frame->GetSize(&full_w, &full_h))) { r.source_width = full_w; r.source_height = full_h; }
    return true;
}

// Big still PNG / WebP through the image pack, several times faster than WIC
// at 100 MP; false (WIC goes on) whenever the pack does not take it.
static bool ImagePackAccelerateInto(const DecodeRequest& q, UINT cap, DecodeResult& r) {
    if (preview::decode_budget_session && preview::ImagePackAvailable()) preview::RequireUnknownImageMemory(q.path, cap, true);
    preview::ImagePackFrame frame;
    if (!preview::ImagePackAccelerate(q.path, cap, q.grid, frame)) return false;
    r.pixels = std::move(frame.pixels);
    r.width = frame.width; r.height = frame.height; r.stride = frame.stride;
    r.source_width = frame.source_width; r.source_height = frame.source_height;
    return true;
}

static bool ImagePackInto(const DecodeRequest& q, UINT cap, DecodeResult& r) {
    if (!preview::IsImagePackExtension(q.extension) || !preview::ImagePackAvailable()) return false;
    preview::RequireUnknownImageMemory(q.path, cap, true);
    preview::ImagePackFrame frame;
    if (!preview::ImagePackDecode(q.path, cap, q.grid, frame)) {
        ClearBitmap(r);
        return false;
    }
    r.pixels = std::move(frame.pixels);
    r.width = frame.width; r.height = frame.height; r.stride = frame.stride;
    r.source_width = frame.source_width; r.source_height = frame.source_height;
    return true;
}

// WIC images (animated GIF frames included).
static bool AcceptsImage(const DecodeRequest& q) { return IsDirectImage(q.extension); }
// Grid pictures: Explorer's thumbnail cache, read only. A folder Explorer has
// shown at this size answers in a millisecond or two instead of a full decode
// (63 photos: 0.2-0.45 s against 1.25-1.45 s). A probe that misses costs about
// as much as a small decode, so a folder whose first probe misses is not
// probed again; one with hits stops after three misses in a row.
namespace {
struct ExplorerCacheFolder { bool hit = false; int misses = 0; };
std::mutex g_explorer_cache_mutex;
std::unordered_map<std::wstring, ExplorerCacheFolder> g_explorer_cache_folders;

std::wstring FolderKey(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring folder = slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
    if (!folder.empty()) CharLowerBuffW(folder.data(), static_cast<DWORD>(folder.size()));
    return folder;
}
} // namespace

static bool ExplorerCachedInto(const DecodeRequest& q, UINT cap, DecodeResult& r) {
    const std::wstring folder = FolderKey(q.path);
    {
        std::lock_guard lock(g_explorer_cache_mutex);
        const auto it = g_explorer_cache_folders.find(folder);
        if (it != g_explorer_cache_folders.end() && (!it->second.hit || it->second.misses >= 3)) return false;
    }
    bool made = false;
    ComPtr<IShellItem> item;
    ComPtr<IThumbnailCache> cache = CachedThumbnailCache();
    ComPtr<ISharedBitmap> shared;
    WTS_CACHEFLAGS cache_flags{};
    HBITMAP shared_bitmap = nullptr;
    // No WTS_SCALETOREQUESTEDSIZE: a smaller cached size comes back as it is
    // and is refused below rather than blown up.
    if (cache &&
        SUCCEEDED(SHCreateItemFromParsingName(ShellPath(q.path).c_str(), nullptr, IID_PPV_ARGS(&item))) &&
        SUCCEEDED(cache->GetThumbnail(item.Get(), cap, WTS_INCACHEONLY, &shared, &cache_flags, nullptr)) && shared &&
        SUCCEEDED(shared->GetSharedBitmap(&shared_bitmap)) && shared_bitmap) {
        WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
        if (FAILED(shared->GetFormat(&alpha))) alpha = WTSAT_UNKNOWN;
        std::vector<uint8_t> canvas;
        UINT width = 0, height = 0, stride = 0;
        ComPtr<IWICImagingFactory> factory = CachedWicFactory();
        made = HbitmapToBgra(shared_bitmap, false, canvas, width, height, stride, alpha) &&
            stride == width * 4 && (std::max)(width, height) >= cap &&
            factory &&
            FitCanvas(factory.Get(), canvas, width, height, cap, r.pixels, r.width, r.height, r.stride);
    }
    if (!made) ClearBitmap(r);
    std::lock_guard lock(g_explorer_cache_mutex);
    if (g_explorer_cache_folders.size() > 256) g_explorer_cache_folders.clear();
    ExplorerCacheFolder& state = g_explorer_cache_folders[folder];
    if (made) { state.hit = true; state.misses = 0; }
    else ++state.misses;
    return made;
}

static DecodeStep RunImage(const DecodeRequest& q, DecodeResult& r) {
    RetireApngForDifferentImage(q.path);
    if (q.extension != L".gif") preview::ResetGifDecodeCache();
    uint32_t frame_count = 1, frame_delay = 0, loop_count = 0;
    const bool gif = q.extension == L".gif";
    const UINT cap = ipc::ClampPreviewPixelSize(q.request.pixel_size, gif && (q.grid || (q.request.flags & ipc::kPreviewRequestFlagCard)));
    const bool detail = !q.grid && !(q.request.flags & ipc::kPreviewRequestFlagCard) &&
                        (q.request.flags & ipc::kPreviewRequestFlagPausedAnimation);
    const UINT animation_cap = ipc::ClampPreviewPixelSize(q.request.pixel_size, !detail);
    if (!q.offline && preview::IsFamilyExtension(preview::PreviewFamily::PortableRaster, q.extension)) {
        if (preview::DecodePortableRaster(q.path, q.extension, cap, r.pixels, r.width, r.height, r.stride,
                r.source_width, r.source_height)) return MadeBitmap(r);
        // DPX and Targa have additional valid variants a registered codec may handle.
        // For a rejected Netpbm/WBMP, do not let a lenient shell codec return misleading pixels.
        if (q.extension != L".dpx" && q.extension != L".tga") {
            r.error = L"image-decode-failed";
            return DecodeStep::Failed;
        }
    }
    bool made = false;
    if (!q.offline && cap <= kHeifThumbnailEdge && IsHeifExtension(q.extension)) {
        // Grid thumbnails and the hover card's first picture: the embedded
        // thumbnail. The card asks for the full photo next, so a file
        // without one answers at once instead of decoding it twice.
        if (HeifThumbnailInto(q, cap, r)) return MadeBitmap(r);
        ClearBitmap(r);
        if (q.request.flags & ipc::kPreviewRequestFlagCard) {
            r.error = L"heif-no-thumbnail";
            return DecodeStep::Failed;
        }
    }
    if (!q.offline && (q.extension == L".tif" || q.extension == L".tiff")) {
        made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height,
            r.stride, r.source_width, r.source_height, nullptr, q.request.frame_index, &frame_count);
        if (made) r.text = preview::MakeImageFramesPayload(L"pages", frame_count, frame_count,
            (std::min)(q.request.frame_index, frame_count - 1));
        else {
            r.error = L"image-page-decode-failed";
            return DecodeStep::Failed;
        }
    } else if (gif) {
        if (q.offline) { r.error = L"gif-offline"; return DecodeStep::Failed; }
        if (q.grid) preview::RequireDecodeMemory(192ull << 20);
        preview::GifFrame frame;
        made = q.grid ? preview::DecodeGifFirstFrameThumbnail(q.path, cap, frame) :
            preview::DecodeGifCached(q.path, cap, q.request.frame_index, frame, animation_cap);
        if (made) {
            r.pixels = std::move(frame.pixels); r.width = frame.width; r.height = frame.height; r.stride = frame.stride;
            r.source_width = frame.source_width; r.source_height = frame.source_height;
            frame_count = frame.count; frame_delay = frame.delay; loop_count = frame.loops;
        } else {
            if (q.grid || frame.error == L"gif-canvas-budget" || frame.error == L"gif-frame-bounds") {
                r.error = frame.error;
                return DecodeStep::Failed;
            }
            // Over the animation budget (a 37 MB screen recording, say): show
            // the first frame as a still instead of an empty preview.
            ClearBitmap(r);
            made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height,
                               r.stride, r.source_width, r.source_height);
            if (!made) { r.error = frame.error; return DecodeStep::Failed; }
        }
    } else if (!q.offline && q.request.frame_index == 0 && imgpack::IsAcceleratedExtension(q.extension) &&
               ImagePackAccelerateInto(q, cap, r)) {
        made = true;
    } else if (!q.offline && !q.grid && q.extension == L".webp" &&
               DecodeWebpFrame(q.path, animation_cap,
                               q.request.frame_index, r, frame_count, frame_delay, loop_count)) {
        made = true;
    } else if (!q.offline && !q.grid && IsOneOf(q.extension, {L".png", L".apng"}) &&
               DecodeApngFrame(q.path, animation_cap,
                               q.request.frame_index, r, frame_count, frame_delay, loop_count)) {
        made = true;
    } else if (!q.offline && !q.grid && !(q.request.flags & ipc::kPreviewRequestFlagCard) &&
               q.extension == L".avif") {
        preview::AvifSequenceFrame frame;
        if (preview::MediaPackAvifFrame(q.path, ipc::ClampPreviewPixelSize(q.request.pixel_size, true),
                                        q.request.frame_index, q.client_pipe, frame, detail ? animation_cap : 0)) {
            auto& bitmap = frame.bitmap;
            r.pixels = std::move(bitmap.pixels);
            r.width = bitmap.width; r.height = bitmap.height; r.stride = bitmap.stride;
            r.source_width = bitmap.source_width; r.source_height = bitmap.source_height;
            frame_count = frame.count; frame_delay = frame.delay_ms;
            made = true;
        } else {
            // Optional refinement must never publish the primary still in place of a timed frame.
            if (detail) { r.error = L"image-paused-frame-unavailable"; return DecodeStep::Failed; }
            if (q.client_pipe && !PeekNamedPipe(q.client_pipe, nullptr, 0, nullptr, nullptr, nullptr))
                return DecodeStep::Failed;
            made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height,
                               r.stride, r.source_width, r.source_height);
        }
    } else if (!q.offline && (q.extension == L".ico" || q.extension == L".cur") &&
               DecodeIconEntry(q.path, cap, q.request.frame_index, r)) {
        made = true;
    } else if (!q.offline && q.grid && q.request.frame_index == 0 &&
               (q.extension == L".bmp" || q.extension == L".dib")) {
        if (preview::decode_budget_session) preview::RequireDecodeMemory(16ull << 20);
        ClearBitmap(r);
        made = pulse::preview::DecodeFastBmpThumbnailFile(
            q.path, cap, r.pixels, r.width, r.height, r.stride, r.source_width, r.source_height);
        if (!made) {
            ClearBitmap(r);
            made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height,
                               r.stride, r.source_width, r.source_height, nullptr, 0, nullptr, 0, true);
        }
    } else {
        ClearBitmap(r);
        preview::JpegProbeSummary jpeg_summary{};
        if (!q.offline && q.grid && q.request.frame_index == 0) {
            // Camera JPEGs: the preview stored inside the file, when it is
            // big enough (a few hundred KB read instead of the whole file).
            preview::JpegEmbeddedPreview embedded;
            // PULSE_THUMBNAIL_EMBEDDED=0 turns it off for measurements.
            static const bool embedded_off = [] {
                wchar_t value[4]{};
                return GetEnvironmentVariableW(L"PULSE_THUMBNAIL_EMBEDDED", value, 4) > 0 && value[0] == L'0';
            }();
            if (!embedded_off && IsOneOf(q.extension, {L".jpg", L".jpeg", L".jpe", L".jfif"}) &&
                preview::ReadJpegEmbeddedPreview(q.path, cap, embedded, &jpeg_summary)) {
                made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height, r.stride,
                                   r.source_width, r.source_height, &embedded.jpeg, 0, nullptr, embedded.orientation, true);
                if (made) {
                    const bool quarter_turn = embedded.orientation >= 5;
                    r.source_width = quarter_turn ? embedded.source_height : embedded.source_width;
                    r.source_height = quarter_turn ? embedded.source_width : embedded.source_height;
                } else ClearBitmap(r);
            }
            if (!made) {
                bool skip_explorer_cache = false;
                if (jpeg_summary.has_size) {
                    skip_explorer_cache = jpeg_summary.file_size < (1ull << 20);
                } else if (IsOneOf(q.extension, {L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".apng", L".webp", L".bmp", L".dib"})) {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (GetFileAttributesExW(q.path.c_str(), GetFileExInfoStandard, &fad)) {
                        const uint64_t bytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                        skip_explorer_cache = bytes < (1ull << 20);
                    }
                }
                if (!skip_explorer_cache) made = ExplorerCachedInto(q, cap, r);
            }
        }
        if (!made) {
            ClearBitmap(r);
            made = DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height,
                               r.stride, r.source_width, r.source_height, nullptr, 0, nullptr, 0, q.grid,
                               jpeg_summary.valid ? &jpeg_summary : nullptr);
        }
    }
    r.frame_count = frame_count;
    r.frame_delay_ms = frame_delay;
    r.loop_count = loop_count;
    if (made) return MadeBitmap(r);
    if (!q.offline) {
        // WIC has no decoder for every format in the list on every machine:
        // AVIF/HEIC need the store extension. The image preview pack reads
        // them when it is installed; otherwise fall back to the shell
        // thumbnail - the path Explorer itself uses - before reporting the
        // preview as unavailable.
        ClearBitmap(r);
        if (ImagePackInto(q, cap, r)) return MadeBitmap(r);
        preview::RequireUnknownImageMemory(q.path, cap);
        if (ShellThumbnailInto(q, r)) return MadeBitmap(r);
        const std::wstring codec = MissingImageCodec(q.path, q.extension);
        if (!codec.empty()) {
            r.error = L"image-codec-missing:" + codec;
            return DecodeStep::Failed;
        }
    }
    if (r.error.empty()) r.error = L"image-decode-failed";
    return DecodeStep::Failed;
}

// Formats outside the WIC image list that the image pack reads. JPEG XL tries
// Windows 11's Store extension first. A file that does not start like one of
// these (an ENVI .hdr header is plain text) keeps the text / hex chain; a real
// picture without the pack names the pack for Quick Look's install card.
static bool AcceptsImagePack(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && preview::IsImagePackOnlyExtension(q.extension);
}
static DecodeStep RunImagePack(const DecodeRequest& q, DecodeResult& r) {
    // 16 bytes decide before any decoder (or process) starts.
    if (!preview::LooksLikeImagePackFile(q.path)) return DecodeStep::Next;
    if (q.extension == L".jxl") {
        ClearBitmap(r);
        if (DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                        r.source_width, r.source_height)) return MadeBitmap(r);
        ClearBitmap(r);
    }
    if (ImagePackInto(q, q.cap, r)) return MadeBitmap(r);
    // Keep the existing installed pack's rendering. Basic QOI thumbnails can
    // also be decoded when that optional process is absent or unavailable.
    if (q.extension == L".qoi" && preview::DecodePortableRaster(q.path, q.extension, q.cap, r.pixels,
            r.width, r.height, r.stride, r.source_width, r.source_height)) return MadeBitmap(r);
    if (q.extension == L".jxl" && HasShellThumbnailHandler(q.extension)) {
        preview::RequireUnknownImageMemory(q.path, q.cap);
        if (ShellThumbnailInto(q, r)) return MadeBitmap(r);
    }
    ClearBitmap(r);
    if (q.grid) return DecodeStep::Next;
    r.error = preview::ImagePackAvailable() ? L"image-decode-failed" : L"image-pack-missing";
    return DecodeStep::Failed;
}

// RAW grid, hover card, and lookahead requests never develop sensor data;
// only an explicit Quick Look request may use the full decoder when there is
// no adequate embedded preview.
static bool AcceptsRawPack(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
        preview::IsFamilyExtension(preview::PreviewFamily::Raw, q.extension);
}
static DecodeStep RunRawPack(const DecodeRequest& q, DecodeResult& r) {
    ClearBitmap(r);
    const bool allow_small = q.grid ||
        (q.request.flags & ipc::kPreviewRequestFlagCard) != 0 ||
        (q.request.flags & ipc::kPreviewRequestFlagRichText) == 0;

    auto apply_source_dims = [&](const preview::RawExtractedPreview& ex) {
        if (ex.source_width && ex.source_height) {
            r.source_width = ex.source_width;
            r.source_height = ex.source_height;
        }
    };

    preview::RawExtractedPreview extracted;
    if (preview::ExtractRawPreview(q.path, q.cap, allow_small, extracted)) {
        if (extracted.kind == preview::RawExtractedPreview::Kind::Jpeg) {
            preview::JpegProbeSummary probe{};
            probe.has_size = true;
            probe.valid = true;
            probe.file_size = extracted.bytes.size();
            probe.is_progressive = extracted.jpeg_is_progressive;
            probe.needs_coefficients = extracted.jpeg_needs_coefficients;
            if (DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                            r.source_width, r.source_height, &extracted.bytes, 0, nullptr,
                            extracted.effective_orientation, q.grid, &probe)) {
                apply_source_dims(extracted);
                return MadeBitmap(r);
            }
        } else if (extracted.kind == preview::RawExtractedPreview::Kind::Rgb8) {
            if (preview::decode_budget_session) {
                preview::RequireDecodeMemory(
                    preview::DecodeEstimate(uint64_t(extracted.width) * extracted.height, 8, q.cap));
            }
            if (preview::DecodeRawRgbPreview(extracted, q.cap, r.pixels, r.width, r.height, r.stride)) {
                apply_source_dims(extracted);
                return MadeBitmap(r);
            }
        }
        ClearBitmap(r);
    }

    if (allow_small) {
        if (preview::RawPackAvailable()) {
            if (preview::decode_budget_session) preview::RequireDecodeMemory(256ull << 20);
            preview::ImagePackFrame frame;
            if (preview::RawPackDecode(q.path, q.cap, false, frame)) {
                r.pixels = std::move(frame.pixels);
                r.width = frame.width;
                r.height = frame.height;
                r.stride = frame.stride;
                r.source_width = frame.source_width;
                r.source_height = frame.source_height;
                return MadeBitmap(r);
            }
        }
        if (q.grid && ExplorerCachedInto(q, q.cap, r)) return MadeBitmap(r);
        // Never fall through to Shell IThumbnailProvider or Hex in Grid/Card/Lookahead:
        // Windows' Raw Image Extension would full-demosaic sensor pixels on the CPU.
        r.error = L"raw-no-preview";
        return DecodeStep::Failed;
    }

    // Explicit Quick Look with no adequate embedded preview: full decode via
    // LibRaw pack first, then system WIC RAW codec, then any tiny JPEG fallback.
    if (preview::RawPackAvailable()) {
        preview::ImagePackFrame frame;
        if (preview::RawPackDecode(q.path, q.cap, true, frame)) {
            r.pixels = std::move(frame.pixels);
            r.width = frame.width;
            r.height = frame.height;
            r.stride = frame.stride;
            r.source_width = frame.source_width;
            r.source_height = frame.source_height;
            return MadeBitmap(r);
        }
        ClearBitmap(r);
    }
    const unsigned orient_override =
        extracted.container_orientation > 1u ? extracted.container_orientation : 0u;
    if (DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                    r.source_width, r.source_height, nullptr, 0, nullptr, orient_override)) {
        apply_source_dims(extracted);
        return MadeBitmap(r);
    }
    ClearBitmap(r);
    if (extracted.has_small_fallback) {
        std::vector<uint8_t> fallback_bytes;
        if (preview::ReadRawJpegSlice(q.path, extracted.fallback_jpeg, fallback_bytes)) {
            preview::JpegProbeSummary probe{};
            probe.has_size = true;
            probe.valid = true;
            probe.file_size = fallback_bytes.size();
            probe.is_progressive = extracted.fallback_jpeg.is_progressive;
            probe.needs_coefficients = extracted.fallback_jpeg.needs_coefficients;
            const uint32_t orient = raw_container::ResolvePreviewOrientation(
                0, 0, extracted.container_orientation, extracted.fallback_jpeg.width,
                extracted.fallback_jpeg.height, extracted.fallback_jpeg.jpeg_orientation);
            if (DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                            r.source_width, r.source_height, &fallback_bytes, 0, nullptr, orient, false,
                            &probe)) {
                apply_source_dims(extracted);
                return MadeBitmap(r);
            }
            ClearBitmap(r);
        }
    }
    if (ShellThumbnailInto(q, r, ShellThumbnailMode::SelectedFile)) return MadeBitmap(r);
    r.error = L"raw-decode-failed";
    return DecodeStep::Failed;
}

// SVG through Direct2D; when the system subset declines (<text>, CSS <style>,
// <filter>, > 8 MB, etc.), try any registered shell thumbnail provider or
// Explorer cache before falling back to source text.
static bool AcceptsVector(const DecodeRequest& q) {
    return !q.is_directory && preview::IsVectorExtension(q.extension);
}
static DecodeStep RunVector(const DecodeRequest& q, DecodeResult& r) {
    return preview::ResolveSvgDecode(
        q, r,
        [](const DecodeRequest& req, DecodeResult& out) {
            out.scalable_raster = preview::RasterizeSvgFile(req.path, req.cap, out.pixels, out.width,
                out.height, out.stride, out.source_width, out.source_height, &out.error, !req.grid);
            return out.scalable_raster;
        },
        [](const DecodeRequest& req, DecodeResult& out) {
            return ShellThumbnailInto(req, out);
        },
        [](const DecodeRequest& req, DecodeResult& out) {
            return TextOrHexInto(req, out);
        });
}

// WMF/EMF: WIC decodes them only when its codec is installed, and the shell has
// no thumbnail provider, so GDI renders them.
static bool AcceptsMetaFile(const DecodeRequest& q) {
    return preview::IsMetaFileExtension(q.extension);
}
static DecodeStep RunMetaFile(const DecodeRequest& q, DecodeResult& r) {
    if (!q.offline && preview::RasterizeMetaFile(q.path, q.cap, r.pixels, r.width, r.height,
            r.stride, r.source_width, r.source_height, &r.error, !q.grid)) {
        r.scalable_raster = true;
        return MadeBitmap(r);
    }
    return DecodeStep::Failed;
}

// PDF / PDF-compatible AI: PDFium renders the requested page (frame_index) at
// the requested size and reports the page count as frame_count with a zero
// frame delay, which tells the UI this is a paged document, not an animation
// (GIF delays are never below 20 ms). Legacy
// PostScript AI, encrypted PDFs or a missing DLL fall back to whatever shell
// thumbnail provider is registered.
static bool AcceptsPdf(const DecodeRequest& q) {
    return !q.is_directory && preview::IsPdfRasterExtension(q.extension);
}
static DecodeStep RunPdf(const DecodeRequest& q, DecodeResult& r) {
    bool made = false;
    if (!q.offline) {
        UINT pages = 0;
        made = preview::RasterizePdfFile(q.path, q.cap, r.pixels, r.width, r.height, r.stride,
                                         r.source_width, r.source_height, &r.error,
                                         q.request.frame_index, &pages, q.grid);
        r.scalable_raster = made;
        if (!made && (r.error == L"pdf-thumbnail-budget" || r.error == L"cancelled" ||
                      preview::IsCurrentRequestCancelled()))
            return DecodeStep::Failed;
        if (made && pages > 1) {
            r.frame_count = pages;
            r.frame_delay_ms = 0;
        }
        if (!made) {
            r.pixels.clear();
            r.width = r.height = r.stride = r.source_width = r.source_height = 0;
            made = ShellThumbnailInto(q, r);
            if (made) r.error.clear();
        }
    }
    if (made) return MadeBitmap(r);
    if (r.error.empty()) r.error = L"provider-failed";
    return DecodeStep::Failed;
}

// The main host routes plugin previews first. These formats require that route;
// never turn a missing archive plugin into a hex dump.
static bool RequiresArchivePlugin(const DecodeRequest& q) {
    return q.extension == L".7z" || q.extension == L".rar";
}

// Other archives use the built-in contents tree.
static bool AcceptsArchive(const DecodeRequest& q) {
    return !q.is_directory && preview::IsArchiveExtension(q.extension) &&
        (!q.offline || RequiresArchivePlugin(q));
}
// Grid tiles of ZIP / 7z / RAR and comic-book archives show a picture from
// inside: a member named cover / folder / preview / thumb, else the first
// picture. Without one the tile goes on exactly as before (contents tree, or
// archive-plugin-required for 7z/RAR). Cloud placeholders are never read.
static bool HasArchiveCover(const DecodeRequest& q) {
    return q.grid && !q.offline &&
        IsOneOf(q.extension, {L".zip", L".cbz", L".7z", L".cb7", L".rar", L".cbr"});
}
static DecodeStep RunArchive(const DecodeRequest& q, DecodeResult& r) {
    if (HasArchiveCover(q) && preview::DecodeArchiveCoverThumbnail(q.path, q.cap, r.pixels, r.width,
                                                                   r.height, r.stride, nullptr))
        return MadeBitmap(r);
    if (RequiresArchivePlugin(q)) {
        r.error = L"archive-plugin-required";
        return DecodeStep::Failed;
    }
    if (!preview::MakeArchiveListing(q.path, r.text, r.bytes_read, &r.error))
        return DecodeStep::Next;
    r.kind = ipc::PreviewContentKind::Archive;
    return DecodeStep::Made;
}

// PSD/PSB: the merged composite with its transparency; grid thumbnails of
// large documents show the embedded JPEG first, then explicitly request the
// composite in a background refinement. Installed shell providers are not
// preferred any more - common ones return the white-matted image labelled
// opaque (white or washed-out thumbnails). Files the reader cannot decode
// still reach the shell thumbnail (Next).
static bool AcceptsPsd(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && preview::IsPsdExtension(q.extension);
}
static DecodeStep RunPsd(const DecodeRequest& q, DecodeResult& r) {
    const bool refine = q.grid && (q.request.flags & ipc::kPreviewRequestFlagPsdRefine);
    if (!preview::RasterizePsdFile(q.path, q.cap, q.grid && !refine, r.pixels, r.width, r.height,
            r.stride, r.source_width, r.source_height, nullptr, &r.embedded_psd))
        return refine ? DecodeStep::Failed : DecodeStep::Next;
    return MadeBitmap(r);
}

// Fonts: specimen page for the details pane and Quick Look; grid thumbnails
// keep the Windows font thumbnail ("Abg").
static bool AcceptsFont(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && preview::IsFontExtension(q.extension) && !q.grid;
}
static DecodeStep RunFont(const DecodeRequest& q, DecodeResult& r) {
    if (!preview::RasterizeFontFile(q.path, q.cap, r.pixels, r.width, r.height, r.stride,
                                    nullptr))
        return DecodeStep::Next;
    r.scalable_raster = true;
    return MadeBitmap(r);
}

// RTF: grid thumbnails get the first-page sketch; the details pane and Quick
// Look get the body text, not the markup the text view would otherwise show.
static bool RtfInto(const DecodeRequest& q, DecodeResult& r) {
    if (q.grid) {
        if (q.cap < preview::kOfficeSketchMinEdge) return false;
        ClearBitmap(r);
        if (!preview::RenderOfficeSketch(q.path, L".rtf", q.cap, r.pixels, r.width, r.height, r.stride,
                                         nullptr)) {
            ClearBitmap(r);
            return false;
        }
        r.kind = ipc::PreviewContentKind::Bitmap;
        return true;
    }
    std::wstring text;
    bool truncated = false;
    if (!preview::ReadRtfText(q.path, text, &truncated, nullptr)) return false;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const uint64_t size = GetFileAttributesExW(q.path.c_str(), GetFileExInfoStandard, &data)
        ? (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow : 0;
    r.kind = ipc::PreviewContentKind::Text;
    r.text = std::move(text);
    r.truncated = truncated;
    r.bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(size, UINT32_MAX));
    return true;
}
static bool AcceptsRtf(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && q.extension == L".rtf";
}
static DecodeStep RunRtf(const DecodeRequest& q, DecodeResult& r) {
    return RtfInto(q, r) ? DecodeStep::Made : DecodeStep::Next;
}

// Videos Windows cannot decode itself - HEVC / AV1 / VP9 without the Store
// extensions, FLV, RMVB, MPEG-TS, ProRes - once the FFmpeg preview pack is
// installed. The native path still runs first and is unchanged: Explorer's
// thumbnail cache and provider answer every file they can, and ffmpeg only
// starts for the ones they could not. Without the pack accepts() is false and
// the table behaves exactly as before.
static bool AcceptsMediaPack(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && preview::IsMediaPackVideoExtension(q.extension) &&
        preview::MediaPackAvailable();
}
// MPEG transport streams: Windows' video thumbnail provider was measured
// stalling for more than 8 s on a 22 s 720p MPEG-2 .ts/.m2ts (with or without
// the pack), while ffmpeg returns the frame in about 150 ms. For these only
// Explorer's existing cache entry is taken before ffmpeg; the provider is not
// asked at all.
static bool IsTransportStreamExtension(std::wstring_view extension) {
    return IsOneOf(extension, {L".ts", L".m2ts", L".mts", L".m2t"});
}
static DecodeStep RunMediaPack(const DecodeRequest& q, DecodeResult& r) {
    const bool shell_known = IsKnownShellPreview(q.extension);
    uint32_t known_duration_ms = 0;
    if (shell_known || HasShellThumbnailHandler(q.extension)) {
        const bool cache_only = IsTransportStreamExtension(q.extension);
        if (cache_only ? CachedShellThumbnailInto(q, r) : ShellThumbnailInto(q, r)) return MadeBitmap(r);
        ClearBitmap(r);
        // Windows may still know the playing time (the property handler
        // parses the container even when no decoder is installed).
        known_duration_ms = preview::ReadMediaDurationMs(q.path);
    }
    preview::MediaFrame frame;
    if (preview::MediaPackFrame(q.path, q.cap, q.grid, known_duration_ms, frame)) {
        r.pixels = std::move(frame.pixels);
        r.width = frame.width; r.height = frame.height; r.stride = frame.stride;
        r.source_width = frame.source_width; r.source_height = frame.source_height;
        r.duration_ms = frame.duration_ms ? frame.duration_ms : known_duration_ms;
        return MadeBitmap(r);
    }
    // What the shell-preview entry would have reported for a video, without
    // asking the provider a second time; other containers keep the old
    // content-sniff / text / hex chain.
    if (shell_known) {
        r.error = L"provider-failed";
        return DecodeStep::Failed;
    }
    return DecodeStep::Next;
}

// ---- Audio cover art ----------------------------------------------------------
// The picture a tagger embedded, read straight from the file: ID3v2 APIC/PIC
// (MP3, ADTS AAC, WAV / AIFF "id3 " chunks), MP4 covr atoms (M4A) and FLAC
// PICTURE blocks. Measured on real music folders this takes a few ms, where
// the shell provider took 250-450 ms to report a file without a cover.

static bool ReadAt(HANDLE file, uint64_t offset, void* buffer, DWORD bytes) {
    LARGE_INTEGER at{};
    at.QuadPart = static_cast<LONGLONG>(offset);
    DWORD got = 0;
    return SetFilePointerEx(file, at, nullptr, FILE_BEGIN) &&
        ReadFile(file, buffer, bytes, &got, nullptr) && got == bytes;
}
static uint32_t Be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
static uint32_t Le32(const uint8_t* p) {
    return (uint32_t(p[3]) << 24) | (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | p[0];
}
static uint32_t Syncsafe(const uint8_t* p) {
    return (uint32_t(p[0] & 0x7F) << 21) | (uint32_t(p[1] & 0x7F) << 14) |
           (uint32_t(p[2] & 0x7F) << 7) | (p[3] & 0x7F);
}
// ID3 unsynchronisation: every FF 00 stands for FF.
static void Resync(std::vector<uint8_t>& bytes) {
    size_t out = 0;
    for (size_t i = 0; i < bytes.size(); ++i) {
        bytes[out++] = bytes[i];
        if (bytes[i] == 0xFF && i + 1 < bytes.size() && bytes[i + 1] == 0x00) ++i;
    }
    bytes.resize(out);
}
constexpr uint32_t kMaxCoverBytes = 32u * 1024u * 1024u;

// APIC / PIC body -> picture bytes; rank 2 for the front cover, 1 otherwise.
static bool Id3Picture(const std::vector<uint8_t>& body, int version,
                       std::vector<unsigned char>& picture, int& rank) {
    if (body.size() < 4) return false;
    const uint8_t encoding = body[0];
    size_t pos = 1;
    if (version == 2) {
        pos += 3;                                     // "JPG" / "PNG"
    } else {
        const size_t start = pos;
        while (pos < body.size() && body[pos]) ++pos; // MIME type
        if (pos - start == 3 && memcmp(&body[start], "-->", 3) == 0) return false;  // a link
        ++pos;
    }
    if (pos >= body.size()) return false;
    const uint8_t type = body[pos++];
    if (encoding == 1 || encoding == 2) {             // UTF-16 description, 00 00 ended
        while (pos + 1 < body.size() && (body[pos] || body[pos + 1])) pos += 2;
        pos += 2;
    } else {
        while (pos < body.size() && body[pos]) ++pos;
        ++pos;
    }
    if (pos >= body.size()) return false;
    picture.assign(body.begin() + static_cast<ptrdiff_t>(pos), body.end());
    rank = type == 3 ? 2 : 1;
    return picture.size() >= 16;
}

static bool Id3Cover(HANDLE file, uint64_t offset, std::vector<unsigned char>& out,
                     uint32_t max_tag = kMaxCoverBytes + 65536u) {
    uint8_t header[10];
    if (!ReadAt(file, offset, header, sizeof(header)) || memcmp(header, "ID3", 3) != 0) return false;
    const int version = header[3];
    const uint8_t flags = header[5];
    const uint32_t size = Syncsafe(header + 6);
    if (version < 2 || version > 4 || !size || size > max_tag) return false;
    std::vector<uint8_t> tag(size);
    if (!ReadAt(file, offset + 10, tag.data(), size)) return false;
    if ((flags & 0x80) && version < 4) Resync(tag);   // v2.4 marks it per frame
    size_t pos = 0;
    if ((flags & 0x40) && version >= 3 && tag.size() >= 4)
        pos = version == 3 ? 4 + Be32(tag.data()) : Syncsafe(tag.data());
    const size_t frame_header = version == 2 ? 6 : 10;
    int best = 0;
    while (pos + frame_header <= tag.size()) {
        const uint8_t* frame = &tag[pos];
        if (!frame[0]) break;                          // padding
        uint32_t frame_size = 0;
        uint16_t frame_flags = 0;
        if (version == 2) {
            frame_size = (uint32_t(frame[3]) << 16) | (uint32_t(frame[4]) << 8) | frame[5];
        } else {
            frame_size = version == 4 ? Syncsafe(frame + 4) : Be32(frame + 4);
            frame_flags = static_cast<uint16_t>((frame[8] << 8) | frame[9]);
        }
        if (frame_size > tag.size() - pos - frame_header) break;
        const bool picture = version == 2 ? memcmp(frame, "PIC", 3) == 0 : memcmp(frame, "APIC", 4) == 0;
        // Compressed or encrypted frames are skipped (v2.3: 0x80 / 0x40, v2.4: 0x08 / 0x04).
        const bool sealed = version == 3 ? (frame_flags & 0x00C0) != 0 :
                            version == 4 ? (frame_flags & 0x000C) != 0 : false;
        if (picture && !sealed) {
            std::vector<uint8_t> body(frame + frame_header, frame + frame_header + frame_size);
            if (version == 4 && (frame_flags & 0x0001) && body.size() >= 4)
                body.erase(body.begin(), body.begin() + 4);   // data length indicator
            if (version == 4 && (frame_flags & 0x0002)) Resync(body);
            std::vector<unsigned char> art;
            int rank = 0;
            if (Id3Picture(body, version, art, rank) && rank > best) {
                out = std::move(art);
                best = rank;
                if (rank == 2) break;
            }
        }
        pos += frame_header + frame_size;
    }
    return best > 0;
}

// RIFF (WAV, little-endian sizes) or FORM (AIFF, big-endian) "id3 " chunk.
static bool ChunkedId3Cover(HANDLE file, uint64_t file_size, bool big_endian,
                            std::vector<unsigned char>& out, bool grid) {
    uint64_t pos = 12;
    for (int chunks = 0; chunks < (grid ? 64 : 256) && pos + 8 <= file_size; ++chunks) {
        uint8_t header[8];
        if (!ReadAt(file, pos, header, sizeof(header))) return false;
        const uint32_t size = big_endian ? Be32(header + 4) : Le32(header + 4);
        if (size > file_size - pos - 8) return false;
        if (_strnicmp(reinterpret_cast<const char*>(header), "id3 ", 4) == 0) {
            if (size < 10 || (grid && size > (1u << 20))) return false;
            return Id3Cover(file, pos + 8, out, (std::min)(size - 10, kMaxCoverBytes + 65536u));
        }
        pos += 8 + uint64_t(size) + (size & 1);
    }
    return false;
}

// The FLAC PICTURE structure (also base64'd into Ogg METADATA_BLOCK_PICTURE).
static bool FlacPicture(const uint8_t* block, size_t length, std::vector<unsigned char>& out) {
    if (length < 32) return false;
    size_t at = 4;                                                 // picture type
    const uint32_t mime = Be32(block + at); at += 4;
    if (mime > length - at - 4) return false;
    at += mime;
    const uint32_t description = Be32(block + at); at += 4;
    if (length - at < 20 || description > length - at - 20) return false;
    at += description + 16;                                        // width, height, depth, colours
    const uint32_t bytes = Be32(block + at); at += 4;
    if (bytes < 16 || bytes > length - at) return false;
    out.assign(block + at, block + at + bytes);
    return true;
}

static bool Base64Decode(std::string_view text, std::vector<uint8_t>& out) {
    return preview::codec_utils::DecodeBase64ToBytes(text, out);
}

// Ogg Vorbis / Opus: the comment packet (the stream's second) and its
// METADATA_BLOCK_PICTURE, or the older COVERART field.
static bool OggCover(HANDLE file, uint64_t file_size, std::vector<unsigned char>& out,
                     DWORD window = 256u * 1024u) {
    const DWORD limit = static_cast<DWORD>((std::min<uint64_t>)(file_size, window));
    std::vector<uint8_t> bytes(limit);
    if (!ReadAt(file, 0, bytes.data(), limit)) return false;
    std::vector<uint8_t> packet;
    int packets = 0;
    uint32_t serial = 0;
    bool first = true;
    size_t pos = 0;
    while (packets < 2 && pos + 27 <= bytes.size() && memcmp(&bytes[pos], "OggS", 4) == 0) {
        const uint32_t page_serial = Le32(&bytes[pos + 14]);
        const uint8_t segments = bytes[pos + 26];
        if (pos + 27 + segments > bytes.size()) break;            // cut by the window
        const uint8_t* table = &bytes[pos + 27];
        size_t data = pos + 27 + segments;
        if (first) { serial = page_serial; first = false; }
        bool cut = false;
        for (uint8_t s = 0; s < segments && packets < 2; ++s) {
            if (data + table[s] > bytes.size()) { cut = true; break; }
            if (page_serial == serial) {
                if (packets == 1) packet.insert(packet.end(), &bytes[data], &bytes[data] + table[s]);
                if (table[s] < 255) ++packets;                     // a packet ends here
            }
            data += table[s];
        }
        if (cut) break;
        size_t page_bytes = 27 + segments;
        for (uint8_t s = 0; s < segments; ++s) page_bytes += table[s];
        pos += page_bytes;
    }
    if (packets < 2) {
        // A large cover spreads the comment packet over many pages: read on.
        const DWORD more = kMaxCoverBytes + 65536u;
        return limit < file_size && window < more && OggCover(file, file_size, out, more);
    }
    size_t at = 0;
    if (packet.size() >= 7 && packet[0] == 3 && memcmp(&packet[1], "vorbis", 6) == 0) at = 7;
    else if (packet.size() >= 8 && memcmp(packet.data(), "OpusTags", 8) == 0) at = 8;
    else return false;
    if (at + 4 > packet.size()) return false;
    at += 4 + Le32(&packet[at]);                                   // vendor string
    if (at + 4 > packet.size()) return false;
    const uint32_t count = Le32(&packet[at]); at += 4;
    for (uint32_t i = 0; i < count && at + 4 <= packet.size(); ++i) {
        const uint32_t length = Le32(&packet[at]); at += 4;
        if (length > packet.size() - at) return false;
        const std::string_view field(reinterpret_cast<const char*>(&packet[at]), length);
        at += length;
        const size_t equals = field.find('=');
        if (equals == std::string_view::npos) continue;
        const std::string_view key = field.substr(0, equals);
        const bool block = _strnicmp(key.data(), "METADATA_BLOCK_PICTURE", key.size()) == 0 && key.size() == 22;
        const bool legacy = _strnicmp(key.data(), "COVERART", key.size()) == 0 && key.size() == 8;
        if (!block && !legacy) continue;
        std::vector<uint8_t> decoded;
        if (!Base64Decode(field.substr(equals + 1), decoded)) continue;
        if (legacy) { out.assign(decoded.begin(), decoded.end()); return out.size() >= 16; }
        if (FlacPicture(decoded.data(), decoded.size(), out)) return true;
    }
    return false;
}

static bool FlacCover(HANDLE file, uint64_t offset, std::vector<unsigned char>& out) {
    uint8_t magic[4];
    if (!ReadAt(file, offset, magic, 4) || memcmp(magic, "fLaC", 4) != 0) return false;
    uint64_t pos = offset + 4;
    bool have_fallback = false;
    for (int blocks = 0; blocks < 128; ++blocks) {
        uint8_t header[4];
        if (!ReadAt(file, pos, header, 4)) break;
        const bool last = (header[0] & 0x80) != 0;
        const uint32_t length = (uint32_t(header[1]) << 16) | (uint32_t(header[2]) << 8) | header[3];
        if ((header[0] & 0x7F) == 6 && length >= 32 && length <= kMaxCoverBytes) {
            uint8_t prefix[11];
            if (!ReadAt(file, pos + 4, prefix, sizeof(prefix))) break;
            const bool front = Be32(prefix) == 3;
            const bool linked = Be32(prefix + 4) == 3 && memcmp(prefix + 8, "-->", 3) == 0;
            // Linked pictures contain a URL, not image data. Keep the first
            // embedded fallback, but prefer a later embedded front cover.
            if (!linked && (front || !have_fallback)) {
                std::vector<uint8_t> block(length);
                memcpy(block.data(), prefix, sizeof(prefix));
                if (!ReadAt(file, pos + 4 + sizeof(prefix), block.data() + sizeof(prefix),
                        length - static_cast<DWORD>(sizeof(prefix)))) break;
                if (FlacPicture(block.data(), block.size(), out)) {
                    if (front) return true;
                    have_fallback = true;
                }
            }
        }
        pos += 4 + length;
        if (last) break;
    }
    return have_fallback;
}

// One MP4 atom header at `pos`: its type, the payload start and the end.
static bool Mp4Atom(HANDLE file, uint64_t pos, uint64_t limit, char type[4],
                    uint64_t& payload, uint64_t& end) {
    if (pos + 8 > limit) return false;
    uint8_t header[16];
    if (!ReadAt(file, pos, header, 8)) return false;
    uint64_t size = Be32(header);
    memcpy(type, header + 4, 4);
    payload = pos + 8;
    if (size == 1) {
        if (pos + 16 > limit || !ReadAt(file, pos + 8, header + 8, 8)) return false;
        size = (uint64_t(Be32(header + 8)) << 32) | Be32(header + 12);
        payload = pos + 16;
    } else if (size == 0) {
        size = limit - pos;
    }
    if (size < payload - pos || pos + size > limit) return false;
    end = pos + size;
    return true;
}
static bool Mp4Child(HANDLE file, uint64_t start, uint64_t limit, const char* wanted,
                     uint64_t& payload, uint64_t& end) {
    uint64_t pos = start;
    for (int atoms = 0; atoms < 4096 && pos < limit; ++atoms) {
        char type[4];
        if (!Mp4Atom(file, pos, limit, type, payload, end)) return false;
        if (memcmp(type, wanted, 4) == 0) return true;
        pos = end;
    }
    return false;
}
static bool Mp4Cover(HANDLE file, uint64_t file_size, std::vector<unsigned char>& out) {
    uint64_t moov = 0, moov_end = 0, udta = 0, udta_end = 0, meta = 0, meta_end = 0;
    uint64_t ilst = 0, ilst_end = 0, covr = 0, covr_end = 0, data = 0, data_end = 0;
    if (!Mp4Child(file, 0, file_size, "moov", moov, moov_end) ||
        !Mp4Child(file, moov, moov_end, "udta", udta, udta_end) ||
        !Mp4Child(file, udta, udta_end, "meta", meta, meta_end)) return false;
    // iTunes writes meta as a full box (4 bytes of version / flags); QuickTime
    // files put the hdlr child right away.
    uint8_t peek[8];
    if (meta + 8 <= meta_end && ReadAt(file, meta, peek, 8) && memcmp(peek + 4, "hdlr", 4) != 0) meta += 4;
    if (!Mp4Child(file, meta, meta_end, "ilst", ilst, ilst_end) ||
        !Mp4Child(file, ilst, ilst_end, "covr", covr, covr_end) ||
        !Mp4Child(file, covr, covr_end, "data", data, data_end)) return false;
    // data: 4 bytes type indicator (13 JPEG, 14 PNG, 27 BMP), 4 bytes locale.
    if (data_end < data + 8 + 16 || data_end - data - 8 > kMaxCoverBytes) return false;
    out.resize(static_cast<size_t>(data_end - data - 8));
    return ReadAt(file, data + 8, out.data(), static_cast<DWORD>(out.size()));
}

// true: the container was understood (`parsed`) and had a picture.
static bool ReadAudioCover(const std::wstring& path, const std::wstring& extension,
                           std::vector<unsigned char>& out, bool& parsed, bool grid) {
    parsed = false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    struct Closer { HANDLE h; ~Closer() { CloseHandle(h); } } closer{file};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 16) return false;
    const uint64_t file_size = static_cast<uint64_t>(size.QuadPart);
    uint8_t head[12];
    if (!ReadAt(file, 0, head, sizeof(head))) return false;
    if (grid) {
        const bool wave = memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "WAVE", 4) == 0;
        const bool aiff = memcmp(head, "FORM", 4) == 0 &&
            (memcmp(head + 8, "AIFF", 4) == 0 || memcmp(head + 8, "AIFC", 4) == 0);
        return (wave || aiff) && ChunkedId3Cover(file, file_size, aiff, out, true);
    }
    if (memcmp(head, "ID3", 3) == 0) {
        parsed = true;
        if (Id3Cover(file, 0, out)) return true;
        // FLAC (and the odd MP4) behind a stray ID3 tag.
        const uint64_t after = 10 + uint64_t(Syncsafe(head + 6)) + ((head[5] & 0x10) ? 10 : 0);
        return FlacCover(file, after, out);
    }
    if (memcmp(head, "fLaC", 4) == 0) { parsed = true; return FlacCover(file, 0, out); }
    if (memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "WAVE", 4) == 0) {
        parsed = true;
        return ChunkedId3Cover(file, file_size, false, out, grid);
    }
    if (memcmp(head, "FORM", 4) == 0 && (memcmp(head + 8, "AIFF", 4) == 0 || memcmp(head + 8, "AIFC", 4) == 0)) {
        parsed = true;
        return ChunkedId3Cover(file, file_size, true, out, grid);
    }
    if (memcmp(head + 4, "ftyp", 4) == 0) { parsed = true; return Mp4Cover(file, file_size, out); }
    if (memcmp(head, "OggS", 4) == 0) { parsed = true; return OggCover(file, file_size, out); }
    // Plain MPEG / ADTS frames without a tag have no picture to find.
    if (head[0] == 0xFF && (head[1] & 0xE0) == 0xE0 && (extension == L".mp3" || extension == L".aac"))
        parsed = true;
    return false;
}

static bool AcceptsAudioCover(const DecodeRequest& q) {
    if (q.is_directory || q.offline || !preview::IsAudioExtension(q.extension)) return false;
    if (!q.grid) return true;
    if ((q.extension != L".wav" && q.extension != L".aif" && q.extension != L".aiff" && q.extension != L".aifc") ||
        (q.request.attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    std::wstring_view path(q.path);
    if (path.starts_with(L"\\\\?\\")) path.remove_prefix(4);
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    const wchar_t root[] = {path[0], L':', L'\\', 0};
    const auto drive = GetDriveTypeW(root);
    return drive == DRIVE_FIXED || drive == DRIVE_REMOVABLE || drive == DRIVE_RAMDISK;
}
static DecodeStep RunAudioCover(const DecodeRequest& q, DecodeResult& r) {
    std::vector<unsigned char> art;
    bool parsed = false;
    if (ReadAudioCover(q.path, q.extension, art, parsed, q.grid)) {
        ClearBitmap(r);
        if (DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                        r.source_width, r.source_height, &art, 0, nullptr, 0, false, nullptr,
                        q.grid ? 4ull * 1024 * 1024 : 0)) return MadeBitmap(r);
        ClearBitmap(r);
    }
    // Quick Look keeps the old chain (shell thumbnail, then the hex view).
    if (q.grid || !(q.request.flags & ipc::kPreviewRequestFlagCard)) return DecodeStep::Next;
    // The card: a container this parser does not read (WMA, Ogg) may still
    // carry art the shell can extract; one that was read has none.
    if (!parsed && ShellThumbnailInto(q, r)) return MadeBitmap(r);
    ClearBitmap(r);
    r.error = L"audio-no-cover";
    return DecodeStep::Failed;
}

// ---- Video poster through Media Foundation -----------------------------------
// Explorer's video thumbnail provider took 0.5-2.8 s per uncached file on the
// test machine; a source reader opens the file, seeks to a key frame and
// decodes that one frame in a fraction of that. Media Foundation is loaded on
// first use: Windows N editions ship without it, and grid thumbnails (cached
// by the shell) never need it.
struct MfApi {
    using Startup = HRESULT (WINAPI*)(ULONG, DWORD);
    using CreateAttributes = HRESULT (WINAPI*)(IMFAttributes**, UINT32);
    using CreateType = HRESULT (WINAPI*)(IMFMediaType**);
    using CreateReader = HRESULT (WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
    CreateAttributes create_attributes = nullptr;
    CreateType create_type = nullptr;
    CreateReader create_reader = nullptr;
    bool ready = false;
};
static const MfApi& Mf() {
    static MfApi api;
    static std::once_flag once;
    std::call_once(once, [] {
        HMODULE plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE readwrite = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!plat || !readwrite) return;   // kept loaded for the host's lifetime
        const auto startup = reinterpret_cast<MfApi::Startup>(GetProcAddress(plat, "MFStartup"));
        api.create_attributes = reinterpret_cast<MfApi::CreateAttributes>(GetProcAddress(plat, "MFCreateAttributes"));
        api.create_type = reinterpret_cast<MfApi::CreateType>(GetProcAddress(plat, "MFCreateMediaType"));
        api.create_reader = reinterpret_cast<MfApi::CreateReader>(
            GetProcAddress(readwrite, "MFCreateSourceReaderFromURL"));
        api.ready = startup && api.create_attributes && api.create_type && api.create_reader &&
            SUCCEEDED(startup(MF_VERSION, MFSTARTUP_LITE));
    });
    return api;
}

static bool MfVideoFrameInto(const DecodeRequest& q, DecodeResult& r) {
    const MfApi& mf = Mf();
    if (!mf.ready) return false;
    std::wstring url = q.path;
    if (url.rfind(L"\\\\?\\UNC\\", 0) == 0) url = L"\\\\" + url.substr(8);
    else if (url.rfind(L"\\\\?\\", 0) == 0) url = url.substr(4);
    ComPtr<IMFAttributes> attributes;
    if (FAILED(mf.create_attributes(&attributes, 1))) return false;
    attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    if (FAILED(mf.create_reader(url.c_str(), attributes.Get(), &reader))) return false;
    const DWORD video = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    ComPtr<IMFMediaType> wanted;
    if (FAILED(reader->SetStreamSelection(video, TRUE)) || FAILED(mf.create_type(&wanted)) ||
        FAILED(wanted->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(wanted->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
        FAILED(reader->SetCurrentMediaType(video, nullptr, wanted.Get()))) return false;
    PROPVARIANT value;
    PropVariantInit(&value);
    uint64_t duration = 0;
    if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                   MF_PD_DURATION, &value)) && value.vt == VT_UI8)
        duration = value.uhVal.QuadPart;
    PropVariantClear(&value);
    // Past the fade-in most clips open with: a tenth in, at most 5 s. The
    // reader lands on the key frame before it, so this costs one GOP at most.
    if (duration >= 20000000ull) {
        PROPVARIANT position;
        PropVariantInit(&position);
        position.vt = VT_I8;
        position.hVal.QuadPart = static_cast<LONGLONG>((std::min)(duration / 10, 50000000ull));
        reader->SetCurrentPosition(GUID_NULL, position);
    }
    ComPtr<IMFSample> sample;
    for (int tries = 0; tries < 16 && !sample; ++tries) {
        DWORD index = 0, flags = 0;
        LONGLONG timestamp = 0;
        if (FAILED(reader->ReadSample(video, 0, &index, &flags, &timestamp, &sample))) return false;
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) break;
    }
    ComPtr<IMFMediaType> actual;
    if (!sample || FAILED(reader->GetCurrentMediaType(video, &actual))) return false;
    UINT32 width = 0, height = 0;
    if (FAILED(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height)) ||
        !width || !height || width > 16384 || height > 16384) return false;
    UINT32 left = 0, top = 0, shown_w = width, shown_h = height;
    MFVideoArea area{};
    if (SUCCEEDED(actual->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area),
                                  sizeof(area), nullptr)) &&
        area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        UINT32(area.OffsetX.value + area.Area.cx) <= width && UINT32(area.OffsetY.value + area.Area.cy) <= height) {
        left = static_cast<UINT32>(area.OffsetX.value); top = static_cast<UINT32>(area.OffsetY.value);
        shown_w = static_cast<UINT32>(area.Area.cx); shown_h = static_cast<UINT32>(area.Area.cy);
    }
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
    std::vector<uint8_t> canvas(static_cast<size_t>(shown_w) * shown_h * 4);
    ComPtr<IMF2DBuffer> planar;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    bool locked2d = SUCCEEDED(buffer.As(&planar)) && SUCCEEDED(planar->Lock2D(&scan0, &pitch));
    BYTE* data = nullptr;
    DWORD length = 0;
    if (!locked2d) {
        if (FAILED(buffer->Lock(&data, nullptr, &length))) return false;
        pitch = static_cast<LONG>(MFGetAttributeUINT32(actual.Get(), MF_MT_DEFAULT_STRIDE, width * 4));
        scan0 = pitch < 0 ? data + static_cast<size_t>(-pitch) * (height - 1) : data;
        if (static_cast<uint64_t>(pitch < 0 ? -pitch : pitch) * height > length) { buffer->Unlock(); return false; }
    }
    for (UINT32 y = 0; y < shown_h; ++y) {
        const BYTE* row = scan0 + static_cast<ptrdiff_t>(pitch) * static_cast<ptrdiff_t>(top + y) + left * 4;
        uint8_t* dst = canvas.data() + static_cast<size_t>(y) * shown_w * 4;
        memcpy(dst, row, static_cast<size_t>(shown_w) * 4);
        for (UINT32 x = 0; x < shown_w; ++x) dst[x * 4 + 3] = 0xFF;   // RGB32's X byte is not alpha
    }
    if (locked2d) planar->Unlock2D(); else buffer->Unlock();
    // Anamorphic video (DV, some broadcast captures): the display shape.
    UINT32 par_n = 1, par_d = 1;
    MFGetAttributeRatio(actual.Get(), MF_MT_PIXEL_ASPECT_RATIO, &par_n, &par_d);
    UINT32 display_w = shown_w;
    if (par_n && par_d && par_n != par_d)
        display_w = (std::max)(1u, static_cast<UINT32>(static_cast<uint64_t>(shown_w) * par_n / par_d));
    ComPtr<IWICImagingFactory> factory = CachedWicFactory();
    if (!factory)
        return false;
    ClearBitmap(r);
    if (display_w != shown_w) {
        // Stretch to the display width first, then fit the cap.
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IWICBitmapScaler> scaler;
        std::vector<uint8_t> wide(static_cast<size_t>(display_w) * shown_h * 4);
        if (FAILED(factory->CreateBitmapFromMemory(shown_w, shown_h, GUID_WICPixelFormat32bppPBGRA, shown_w * 4,
                static_cast<UINT>(canvas.size()), canvas.data(), &bitmap)) ||
            FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(bitmap.Get(), display_w, shown_h, WICBitmapInterpolationModeFant)) ||
            FAILED(scaler->CopyPixels(nullptr, display_w * 4, static_cast<UINT>(wide.size()), wide.data())))
            return false;
        canvas.swap(wide);
        shown_w = display_w;
    }
    if (!FitCanvas(factory.Get(), canvas, shown_w, shown_h, q.cap, r.pixels, r.width, r.height, r.stride)) {
        ClearBitmap(r);
        return false;
    }
    r.source_width = shown_w;
    r.source_height = shown_h;
    r.duration_ms = static_cast<uint32_t>(duration / 10000);
    return true;
}

// Details pane, Quick Look and the hover card: Explorer's cached thumbnail if
// there is one (instant), else the frame from Media Foundation. Formats it
// cannot read continue to the media pack and the shell provider as before.
static bool AcceptsVideoFrame(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && !q.grid && preview::IsVideoExtension(q.extension);
}
static DecodeStep RunVideoFrame(const DecodeRequest& q, DecodeResult& r) {
    if (CachedShellThumbnailInto(q, r)) return MadeBitmap(r);
    ClearBitmap(r);
    if (MfVideoFrameInto(q, r)) return MadeBitmap(r);
    ClearBitmap(r);
    return DecodeStep::Next;
}

// Folders and the formats Windows previews well (Office, video, CAD).
static bool AcceptsShellPreview(const DecodeRequest& q) {
    return q.is_directory || IsKnownShellPreview(q.extension);
}
static DecodeStep RunShellPreview(const DecodeRequest& q, DecodeResult& r) {
    // Grid thumbnails only, except for formats Windows cannot preview at all
    // (WPS, OpenDocument), where the sketch beats an empty details pane.
    const bool sketchable = !q.is_directory && !q.offline &&
        (q.grid || preview::IsSketchOnlyExtension(q.extension)) &&
        q.cap >= preview::kOfficeSketchMinEdge && preview::IsOfficeSketchExtension(q.extension);
    const bool dwg = !q.is_directory && !q.offline && q.extension == L".dwg";
    bool made = false;
    if (dwg && q.grid) {
        // Grid thumbnails must be stable more than sharp: a CAD provider may
        // take seconds or fail intermittently (licence checks, cold start),
        // which made thumbnails flip between picture and icon. Explorer's
        // cache is instant; the preview AutoCAD embeds in the header is a
        // plain file read; only files with neither wake the provider.
        made = CachedShellThumbnailInto(q, r);
        if (!made) made = DwgHeaderThumbnailInto(q, r);
        if (!made) {
            ClearBitmap(r);
            made = ShellThumbnailInto(q, r);
        }
        if (made) return MadeBitmap(r);
        r.error = L"provider-failed";
        return DecodeStep::Failed;
    }
    if (sketchable) {
        // OOXML previews remain available without an installed Office Shell provider.
        for (const char* member : {"docProps/thumbnail.jpeg", "docProps/thumbnail.jpg", "docProps/thumbnail.png"}) {
            std::vector<unsigned char> bytes;
            if (preview::ReadZipEntry(q.path, member, 8u * 1024u * 1024u, bytes, nullptr) &&
                DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                            r.source_width, r.source_height, &bytes) &&
                !preview::IsBlankThumbnail(r.pixels, r.width, r.height, r.stride)) {
                made = true;
                break;
            }
        }
    }
    if (!made) made = ShellThumbnailInto(q, r);
    if (made && sketchable && preview::IsBlankThumbnail(r.pixels, r.width, r.height, r.stride)) {
        // A blank embedded thumbnail (Mac Word writes all-white ones) says
        // less than the sketch below.
        made = false;
    }
    if (!made && dwg) {
        // Large previews: an installed CAD thumbnail provider renders
        // sharper, so it wins; without one, fall back to the small preview
        // AutoCAD embeds in the drawing header.
        made = DwgHeaderThumbnailInto(q, r);
    }
    if (!made && sketchable) {
        // Word / Excel files rarely embed a (non-blank) thumbnail; grid
        // thumbnails then get a sketch of the first page drawn from the
        // document's own text. source_width/height stay 0: the sketch has no
        // pixel size of its own to report.
        r.pixels.clear();
        r.width = r.height = r.stride = r.source_width = r.source_height = 0;
        made = preview::RenderOfficeSketch(q.path, q.extension, q.cap, r.pixels, r.width, r.height,
            r.stride, nullptr);
    }
    if (made) return MadeBitmap(r);
    r.error = L"provider-failed";
    return DecodeStep::Failed;
}

// Any other format with a registered shell thumbnail handler.
static bool AcceptsShellHandler(const DecodeRequest& q) {
    return !IsKnownText(q.extension) && !q.offline && HasShellThumbnailHandler(q.extension);
}
static DecodeStep RunShellHandler(const DecodeRequest& q, DecodeResult& r) {
    const auto mode = q.grid ? ShellThumbnailMode::Standard : ShellThumbnailMode::SelectedFile;
    if (ShellThumbnailInto(q, r, mode)) return MadeBitmap(r);
    // Handler present but it declined this file: keep the old view.
    if (TextOrHexInto(q, r)) return DecodeStep::Made;
    r.error = L"content-read-failed";
    return DecodeStep::Failed;
}

// Files whose extension names nothing we or the shell can preview - AutoCAD
// backups (.bak / .sv$), renamed fonts, images or PDFs - are recognised by
// their signature and previewed as what they really are. Unrecognised content
// continues to the text / hex view.
static bool AcceptsSniffed(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && !IsKnownText(q.extension) &&
        !preview::IsNativeExtension(q.extension) && !IsKnownShellPreview(q.extension) &&
        !preview::IsOfficeSketchExtension(q.extension) && !HasShellThumbnailHandler(q.extension);
}
static DecodeStep RunSniffed(const DecodeRequest& q, DecodeResult& r) {
    bool made = false;
    switch (preview::SniffContent(q.path)) {
    case preview::SniffedFormat::Dwg:
        if (DwgHeaderThumbnailInto(q, r)) return MadeBitmap(r);
        // A drawing saved without a preview: nothing readable to show, and a
        // hex dump of DWG says less than the file icon.
        ClearBitmap(r);
        r.error = L"dwg-no-preview";
        return DecodeStep::Failed;
    case preview::SniffedFormat::Font:
        made = preview::RasterizeFontFile(q.path, q.cap, r.pixels, r.width, r.height, r.stride, nullptr);
        r.scalable_raster = made;
        break;
    case preview::SniffedFormat::Rtf:
        return RtfInto(q, r) ? DecodeStep::Made : DecodeStep::Next;
    case preview::SniffedFormat::Pdf:
        made = preview::RasterizePdfFile(q.path, q.cap, r.pixels, r.width, r.height, r.stride,
                                         r.source_width, r.source_height, &r.error, 0, nullptr, q.grid);
        r.scalable_raster = made;
        if (!made && (r.error == L"pdf-thumbnail-budget" || r.error == L"cancelled" ||
                      preview::IsCurrentRequestCancelled()))
            return DecodeStep::Failed;
        break;
    case preview::SniffedFormat::Archive:
        if (!preview::MakeArchiveListing(q.path, r.text, r.bytes_read, &r.error)) {
            r.text.clear();
            r.bytes_read = 0;
            return DecodeStep::Next;
        }
        r.kind = ipc::PreviewContentKind::Archive;
        return DecodeStep::Made;
    case preview::SniffedFormat::Image:
        made = DecodeImage(q.path, q.request.attrs, q.cap, r.pixels, r.width, r.height, r.stride,
                           r.source_width, r.source_height);
        break;
    default:
        return DecodeStep::Next;
    }
    if (made) return MadeBitmap(r);
    ClearBitmap(r);
    return DecodeStep::Next;
}

// Last resort for everything: text, or a hex dump of binary data.
static bool AcceptsAny(const DecodeRequest&) { return true; }
static DecodeStep RunTextOrHex(const DecodeRequest& q, DecodeResult& r) {
    if (TextOrHexInto(q, r)) return DecodeStep::Made;
    r.error = L"content-read-failed";
    return DecodeStep::Failed;
}

// Markdown in Quick Look: parsed here (untrusted input stays in the sandboxed
// host) into blocks the UI lays out. Elsewhere it stays plain text.
static bool AcceptsMarkdown(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           IsOneOf(q.extension, {L".md", L".markdown", L".mdown", L".mkd", L".mkdn"});
}
static bool AcceptsHtmlDocument(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && !q.grid &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsHtmlDocumentExtension(q.extension);
}
static DecodeStep RunHtmlDocument(const DecodeRequest& q, DecodeResult& r) {
    if (!preview::MakeHtmlDocument(q.path, q.extension, r.text, r.bytes_read, r.truncated)) {
        return DecodeStep::Next;
    }
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

static bool AcceptsAppPackage(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && !q.grid &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsAppPackageExtension(q.extension);
}
static DecodeStep RunAppPackage(const DecodeRequest& q, DecodeResult& r) {
    if (!preview::MakeAppPackageDocument(q.path, q.extension, r.text, r.bytes_read, r.truncated)) {
        return DecodeStep::Next;
    }
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

static DecodeStep RunMarkdown(const DecodeRequest& q, DecodeResult& r) {
    preview::TextStreamStamp stamp{};
    // Large Markdown (>32 KB): stream the first 64 KB aligned on paragraph boundary
    // so long docs open instantly and continue seamlessly on scroll without truncation.
    if (GetTextStamp(q.path, stamp) && stamp.size > 32u * 1024u) {
        std::vector<uint8_t> probe;
        uint64_t fsz = 0;
        if (ReadPrefix(q.path, 4096u, probe, fsz) && !LooksBinary(probe)) {
            ipc::PreviewTextEncoding enc = ipc::PreviewTextEncoding::Utf8;
            uint64_t start_off = 0;
            if (probe.size() >= 3 && probe[0] == 0xEF && probe[1] == 0xBB && probe[2] == 0xBF) {
                enc = ipc::PreviewTextEncoding::Utf8Bom;
                start_off = 3;
            } else if (preview::Utf32Bom(probe) == ipc::PreviewTextEncoding::Unknown &&
                       !(probe.size() >= 2 && ((probe[0] == 0xFF && probe[1] == 0xFE) ||
                                               (probe[0] == 0xFE && probe[1] == 0xFF)))) {
                const size_t valid_len = TrimIncompleteUtf8Tail(probe.data(), probe.size());
                if (valid_len > 0 && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                        reinterpret_cast<const char*>(probe.data()), static_cast<int>(valid_len), nullptr, 0) <= 0) {
                    enc = ipc::PreviewTextEncoding::Ansi;
                }
            } else {
                start_off = UINT64_MAX;  // UTF-16/UTF-32 falls through to standard decoder
            }
            if (start_off != UINT64_MAX) {
                std::wstring chunk_text;
                uint64_t next_off = 0, total_sz = 0;
                bool eof = true;
                if (ReadTextStreamSlice(q.path, start_off, 64u * 1024u, true, enc,
                                        chunk_text, next_off, total_sz, eof)) {
                    std::wstring payload;
                    if (preview::MakeMarkdownDocument(chunk_text, payload)) {
                        r.text = std::move(payload);
                        r.kind = ipc::PreviewContentKind::Markdown;
                        r.bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(next_off, 0xFFFFFFFFull));
                        r.truncated = !eof;
                        r.text_encoding = enc;
                        if (!eof) {
                            g_stream_index.RecordBootstrap(q.path, stamp, true, enc, start_off, next_off, false);
                        }
                        return DecodeStep::Made;
                    }
                }
            }
        }
    }
    if (!TextOrHexInto(q, r) || r.kind != ipc::PreviewContentKind::Text) return DecodeStep::Next;
    std::wstring payload;
    if (preview::MakeMarkdownDocument(r.text, payload)) {
        r.text = std::move(payload);
        r.kind = ipc::PreviewContentKind::Markdown;
    }
    return DecodeStep::Made;
}

// CSV/TSV and XLSX in Quick Look: a grid payload. Needs the RichText flag
// (elsewhere CSV stays text and XLSX keeps its shell thumbnail/preview); a
// workbook that cannot be read falls through to the shell preview.
static bool AcceptsTable(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           (q.extension == L".xls" || q.extension == L".et" || preview::IsOdsExtension(q.extension) ||
            preview::IsTableExtension(q.extension) || preview::IsSpreadsheetExtension(q.extension));
}
static DecodeStep RunTable(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    if (q.extension == L".xls" || q.extension == L".et" || preview::IsOdsExtension(q.extension) ||
        preview::IsSpreadsheetExtension(q.extension)) {
        uint32_t bytes = 0;
        bool loaded = false;
        if (preview::IsOdsExtension(q.extension)) {
            loaded = preview::MakeOdsTable(q.path, payload, bytes, q.request.frame_index);
        } else if (q.extension == L".xls") {
            loaded = preview::MakeXlsTable(q.path, payload, bytes, q.request.frame_index);
        } else if (q.extension == L".et") {
            // WPS .et can be either BIFF compound file or OOXML zip.
            loaded = preview::MakeXlsTable(q.path, payload, bytes, q.request.frame_index) ||
                     preview::MakeXlsxTable(q.path, payload, bytes, q.request.frame_index);
        } else {
            loaded = preview::MakeXlsxTable(q.path, payload, bytes, q.request.frame_index);
        }
        if (!loaded) {
            r.error = L"sheet-read-failed";
            return DecodeStep::Failed;
        }
        r.bytes_read = bytes;
        r.truncated = false;
    } else {
        ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Unknown;
        if (!preview::MakeCsvTable(q.path, q.extension, payload, r.bytes_read, r.truncated, encoding))
            return DecodeStep::Next;
        r.text_encoding = encoding;
    }
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Table;
    return DecodeStep::Made;
}

// Jupyter notebooks in Quick Look: converted to the Markdown payload (cells,
// text outputs, pictures). Code is never run. Not a notebook: next decoder.
static bool AcceptsNotebook(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsNotebookExtension(q.extension);
}
static DecodeStep RunNotebook(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Unknown;
    if (!preview::MakeNotebookDocument(q.path, payload, r.bytes_read, r.truncated, encoding))
        return DecodeStep::Next;
    r.text_encoding = encoding;
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

// JSON and XML in Quick Look: a node tree payload (a parse error still makes
// one, carrying the source). Binary plists and the like fall through.
static bool AcceptsTree(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           (preview::IsJsonExtension(q.extension) || preview::IsXmlExtension(q.extension));
}
static DecodeStep RunTree(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Unknown;
    if (!preview::MakeTreeDocument(q.path, q.extension, payload, r.bytes_read, r.truncated, encoding))
        return DecodeStep::Next;
    r.text_encoding = encoding;
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Tree;
    return DecodeStep::Made;
}

// Office Quick Look uses bounded content readers, never a system-provider
// fallback after a read failure. EPUB keeps its existing conversion path.
static bool AcceptsNativeOffice(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
        (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
        (preview::IsLegacyWordPreviewExtension(q.extension) || preview::IsPresentationPreviewExtension(q.extension));
}
static DecodeStep RunNativeOffice(const DecodeRequest& q, DecodeResult& r) {
    const bool presentation = preview::IsPresentationPreviewExtension(q.extension);
    const bool made = presentation
        ? preview::MakePresentationDocument(q.path, r.text, r.bytes_read, r.truncated)
        : preview::MakeLegacyWordDocument(q.path, r.text, r.bytes_read, r.truncated);
    if (!made) {
        r.error = (!presentation && preview::IsEncryptedOfficeCompoundFile(q.path))
            ? L"doc-encrypted" : L"office-native-read-failed";
        return DecodeStep::Failed;
    }
    if (!r.truncated) r.error = L"office-reading";
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

static bool AcceptsDocx(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           (preview::IsDocxExtension(q.extension) || preview::IsOdtExtension(q.extension));
}
static DecodeStep RunDocx(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    const bool odt = preview::IsOdtExtension(q.extension);
    const bool ok = odt
        ? preview::MakeOdtDocument(q.path, payload, r.bytes_read, r.truncated)
        : preview::MakeDocxDocument(q.path, payload, r.bytes_read, r.truncated);
    if (!ok) {
        r.error = (!odt && preview::IsEncryptedOfficeCompoundFile(q.path))
            ? L"doc-encrypted" : L"docx-read-failed";
        return DecodeStep::Failed;
    }
    r.error = L"docx-reading";
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}
static bool AcceptsEpub(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsEpubExtension(q.extension);
}
static DecodeStep RunEpub(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    if (!preview::MakeEpubDocument(q.path, payload, r.bytes_read, r.truncated)) return DecodeStep::Next;
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

// Folders in Quick Look: a contents listing drawn by the archive tree view.
// Everywhere else (grid, details pane) they keep the shell icon below.
static bool AcceptsFolder(const DecodeRequest& q) {
    return q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagFolderListing) != 0;
}
static DecodeStep RunFolder(const DecodeRequest& q, DecodeResult& r) {
    const bool final_pass = q.request.frame_index != 0;
    if (!preview::MakeFolderListing(q.path, final_pass ? 3000u : 400u, final_pass, r.text))
        return DecodeStep::Next;
    r.kind = ipc::PreviewContentKind::Archive;
    r.bytes_read = 0;
    return DecodeStep::Made;
}

// Shortcuts (.lnk): the preview of the file they point to, as Explorer shows
// it. The link is read, never resolved (Resolve may search the disk or wake a
// network share); network targets, folders and programs keep the link icon.
static bool AcceptsShortcut(const DecodeRequest& q) {
    return !q.is_directory && !q.offline && q.extension == L".lnk";
}
static bool ShortcutTarget(const std::wstring& link, std::wstring& target) {
    ComPtr<IShellLinkW> shell_link;
    ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) ||
        FAILED(shell_link.As(&file)) || FAILED(file->Load(link.c_str(), STGM_READ)))
        return false;
    wchar_t raw[MAX_PATH]{};
    if (FAILED(shell_link->GetPath(raw, ARRAYSIZE(raw), nullptr, SLGP_RAWPATH)) || !raw[0]) return false;
    wchar_t expanded[MAX_PATH]{};
    const DWORD n = ExpandEnvironmentStringsW(raw, expanded, ARRAYSIZE(expanded));
    target = n > 0 && n <= ARRAYSIZE(expanded) ? expanded : raw;
    return true;
}
static DecodeStep RunShortcut(const DecodeRequest& q, DecodeResult& r) {
    std::wstring target;
    if (!ShortcutTarget(q.path, target)) {
        r.error = L"shortcut-no-target";     // shell namespace targets (Control Panel, apps...)
        return DecodeStep::Failed;
    }
    if (PathIsNetworkPathW(target.c_str())) {
        r.error = L"shortcut-network-target";
        return DecodeStep::Failed;
    }
    const DWORD attrs = GetFileAttributesW(target.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        r.error = L"shortcut-target-missing";
        return DecodeStep::Failed;
    }
    const std::wstring extension = ExtensionOf(target);
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 || IsOneOf(extension, {
            L".lnk", L".exe", L".dll", L".com", L".scr", L".msc", L".cpl", L".sys", L".url", L".appref-ms"})) {
        r.error = L"shortcut-to-program";
        return DecodeStep::Failed;
    }
    ipc::PreviewRequest inner = q.request;
    inner.attrs = attrs;
    const DecodeRequest target_request{inner, target, extension, false, IsOfflinePlaceholder(attrs),
                                       q.cap, q.grid, q.client_pipe};
    return preview::DecodeContent(target_request, r) ? DecodeStep::Made : DecodeStep::Failed;
}

// Order is behaviour: it is the order the formats were tested in before the
// table existed. New families go before "shell-preview" unless the shell
// provider must win.
// Cloud placeholders (content not on this device): a grid tile shows the
// thumbnail Explorer already cached and nothing else; every later decoder
// declines offline files, so a miss ends with the type icon.
static bool AcceptsCloudCached(const DecodeRequest& q) {
    return q.offline && !q.is_directory && q.grid;
}
static DecodeStep RunCloudCached(const DecodeRequest& q, DecodeResult& r) {
    if (CachedShellThumbnailInto(q, r)) return MadeBitmap(r);
    ClearBitmap(r);
    return DecodeStep::Next;
}

// A phone's file (MTP / PTP), named by its shell parsing name: only the
// picture the device or Explorer's cache already has (SIIGBF_THUMBNAILONLY),
// never the file itself - reading it would copy the whole photo or video off
// the phone for one tile. A miss leaves the type icon; no other decoder can
// open such a name.
static bool AcceptsDeviceItem(const DecodeRequest& q) {
    return q.path.size() > 2 && q.path[0] == L':' && q.path[1] == L':';
}
static DecodeStep RunDeviceItem(const DecodeRequest& q, DecodeResult& r) {
    r.error = L"device-no-thumbnail";
    if (q.is_directory) return DecodeStep::Failed;
    ComPtr<IShellItem> item;
    if (FAILED(pulse::shell_id::CreateItem(q.path, IID_PPV_ARGS(&item)))) return DecodeStep::Failed;
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(item.As(&factory))) return DecodeStep::Failed;
    const SIZE size{static_cast<LONG>(q.cap), static_cast<LONG>(q.cap)};
    HBITMAP bitmap = nullptr;
    if (FAILED(factory->GetImage(size, static_cast<SIIGBF>(SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT |
            SIIGBF_THUMBNAILONLY), &bitmap)) || !bitmap)
        return DecodeStep::Failed;
    if (!HbitmapToBgra(bitmap, true, r.pixels, r.width, r.height, r.stride)) return DecodeStep::Failed;
    r.error.clear();
    return MadeBitmap(r);
}

// Dynamically discovers system-installed WIC image decoders (e.g. JPEG XL, DDS,
// third-party camera codecs) once per host process so newly installed codecs
// work automatically without maintaining a static extension list.
static bool IsDynamicWicExtension(std::wstring_view ext) {
    if (ext.size() < 2 || ext[0] != L'.') return false;
    static std::unordered_set<std::wstring> extensions;
    static std::once_flag once;
    std::call_once(once, [] {
        IWICImagingFactory* factory = CachedWicFactory();
        if (!factory) return;
        ComPtr<IEnumUnknown> enumerator;
        if (FAILED(factory->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &enumerator)) ||
            !enumerator)
            return;
        ComPtr<IUnknown> unk;
        ULONG fetched = 0;
        while (enumerator->Next(1, &unk, &fetched) == S_OK && fetched == 1) {
            ComPtr<IWICBitmapDecoderInfo> info;
            if (SUCCEEDED(unk.As(&info)) && info) {
                UINT chars = 0;
                if (SUCCEEDED(info->GetFileExtensions(0, nullptr, &chars)) && chars > 1 && chars < 4096) {
                    std::wstring list(chars, L'\0');
                    if (SUCCEEDED(info->GetFileExtensions(chars, list.data(), &chars))) {
                        size_t pos = 0;
                        while (pos < list.size()) {
                            size_t comma = list.find(L',', pos);
                            if (comma == std::wstring::npos) comma = list.size();
                            std::wstring item = list.substr(pos, comma - pos);
                            while (!item.empty() && (item.back() == L'\0' || item.back() == L' ')) item.pop_back();
                            size_t lead = 0;
                            while (lead < item.size() && item[lead] == L' ') ++lead;
                            if (lead > 0) item.erase(0, lead);
                            if (item.size() >= 2 && item[0] == L'.') {
                                for (wchar_t& c : item) {
                                    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
                                }
                                extensions.insert(std::move(item));
                            }
                            pos = comma < list.size() ? comma + 1 : list.size();
                        }
                    }
                }
            }
            unk.Reset();
        }
    });
    return extensions.find(std::wstring(ext)) != extensions.end();
}

static bool AcceptsDynamicWicImage(const DecodeRequest& q) {
    if (q.is_directory || q.offline || q.extension.empty()) return false;
    if (IsDirectImage(q.extension) || preview::IsImagePackExtension(q.extension) ||
        preview::IsFamilyExtension(preview::PreviewFamily::Raw, q.extension) ||
        IsKnownText(q.extension) || IsKnownShellPreview(q.extension) ||
        preview::IsNativeExtension(q.extension))
        return false;
    return IsDynamicWicExtension(q.extension);
}

static DecodeStep RunDynamicWicImage(const DecodeRequest& q, DecodeResult& r) {
    const UINT cap = ipc::ClampPreviewPixelSize(q.request.pixel_size, false);
    if (q.grid && ExplorerCachedInto(q, cap, r)) return MadeBitmap(r);
    if (DecodeImage(q.path, q.request.attrs, cap, r.pixels, r.width, r.height, r.stride,
                    r.source_width, r.source_height)) {
        return MadeBitmap(r);
    }
    ClearBitmap(r);
    return DecodeStep::Next;
}

static bool AcceptsSqlite(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsSqliteExtension(q.extension);
}

static DecodeStep RunSqlite(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    if (!preview::MakeSqliteTable(q.path, payload, r.bytes_read, r.truncated, q.request.frame_index))
        return DecodeStep::Next;
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Table;
    return DecodeStep::Made;
}

static bool AcceptsEmail(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagRichText) != 0 &&
           preview::IsEmailExtension(q.extension);
}

static DecodeStep RunEmail(const DecodeRequest& q, DecodeResult& r) {
    std::wstring payload;
    if (!preview::MakeEmailDocument(q.path, payload, r.bytes_read, r.truncated))
        return DecodeStep::Next;
    r.text = std::move(payload);
    r.kind = ipc::PreviewContentKind::Markdown;
    return DecodeStep::Made;
}

// Progressive continuation chunks (kPreviewRequestFlagStreamChunk): serves
// on-demand PPTX slide canvases, SQLite/CSV/XLSX row batches, DOCX/Markdown
// continuation blocks, and unbounded plain-text/log chunks.
static bool AcceptsStreamChunk(const DecodeRequest& q) {
    return !q.is_directory && !q.offline &&
           (q.request.flags & ipc::kPreviewRequestFlagStreamChunk) != 0;
}

static DecodeStep RunStreamChunk(const DecodeRequest& q, DecodeResult& r) {
    const uint32_t token = q.request.frame_index;
    // 0. PDF full-text search index / bookmark outline / single-page copy text
    if (preview::IsPdfRasterExtension(q.extension)) {
        if (!preview::ExtractPdfTextPayload(q.path, token, r.text)) {
            r.error = L"pdf-text-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Text;
        return DecodeStep::Made;
    }
    // 1. PPTX on-demand single-slide visual canvas
    if (preview::IsPresentationPreviewExtension(q.extension)) {
        if (!preview::MakePresentationSlideCanvas(q.path, token, r.text)) {
            r.error = L"slide-render-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Text;
        return DecodeStep::Made;
    }
    // 2. SQLite continuation row batch
    if (preview::IsSqliteExtension(q.extension)) {
        const uint32_t sheet = ipc::UnpackStreamSheet(token);
        const uint32_t chunk = ipc::UnpackStreamChunk(token);
        if (!preview::MakeSqliteTableChunk(q.path, r.text, r.bytes_read, r.truncated, sheet, chunk)) {
            r.error = L"sqlite-chunk-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Table;
        return DecodeStep::Made;
    }
    // 3. XLSX streaming continuation row batch
    if (preview::IsSpreadsheetExtension(q.extension)) {
        const uint32_t sheet = ipc::UnpackStreamSheet(token);
        const uint32_t chunk = ipc::UnpackStreamChunk(token);
        if (!preview::MakeXlsxTableChunk(q.path, r.text, r.bytes_read, r.truncated, sheet, chunk)) {
            r.error = L"xlsx-chunk-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Table;
        return DecodeStep::Made;
    }
    // 4. CSV/TSV streaming continuation row batch
    if (preview::IsTableExtension(q.extension)) {
        const uint32_t chunk = ipc::UnpackStreamChunk(token);
        if (!preview::MakeCsvTableChunk(q.path, q.extension, r.text, r.bytes_read, r.truncated, chunk)) {
            r.error = L"csv-chunk-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Table;
        return DecodeStep::Made;
    }
    // 5. DOCX streaming continuation block batch
    if (preview::IsDocxExtension(q.extension)) {
        if (!preview::MakeDocxDocumentChunk(q.path, r.text, r.bytes_read, r.truncated, token)) {
            r.error = L"docx-chunk-failed";
            return DecodeStep::Failed;
        }
        r.kind = ipc::PreviewContentKind::Markdown;
        return DecodeStep::Made;
    }
    auto resolve_stream_slice = [&](bool align_paragraph, uint32_t target_token,
                                    ipc::PreviewTextEncoding& enc_out, uint64_t& offset_out) -> bool {
        if (target_token == 0) return false;
        preview::TextStreamStamp stamp{};
        if (!GetTextStamp(q.path, stamp)) return false;
        auto hit = g_stream_index.LookupOffset(q.path, stamp, align_paragraph, target_token);
        if (hit.kind == preview::TextStreamIndex::LookupKind::Miss) {
            if (align_paragraph) {
                DecodeResult boot;
                if (RunMarkdown(q, boot) != DecodeStep::Made) return false;
            } else {
                ipc::PreviewContentKind k{};
                std::wstring boot_txt;
                uint32_t br = 0;
                bool tr = false;
                if (!MakeTextOrHex(q.path, q.request.attrs, k, boot_txt, br, tr, nullptr) ||
                    k != ipc::PreviewContentKind::Text) {
                    return false;
                }
            }
            hit = g_stream_index.LookupOffset(q.path, stamp, align_paragraph, target_token);
        }
        while (hit.kind == preview::TextStreamIndex::LookupKind::ExtendFrom) {
            if (preview::IsCurrentRequestCancelled()) return false;
            std::wstring skip;
            uint64_t next_off = 0, total_sz = 0;
            bool eof = true;
            if (!ReadTextStreamSlice(q.path, hit.offset, 128u * 1024u, align_paragraph,
                                     hit.encoding, skip, next_off, total_sz, eof)) {
                return false;
            }
            g_stream_index.RecordNextOffset(q.path, stamp, align_paragraph, hit.token, next_off, eof);
            if (eof) return false;
            hit = g_stream_index.LookupOffset(q.path, stamp, align_paragraph, target_token);
        }
        if (hit.kind != preview::TextStreamIndex::LookupKind::Hit) return false;
        enc_out = hit.encoding;
        offset_out = hit.offset;
        return true;
    };

    // 6. HTML documents render full page up front (no chunk stream).
    if (preview::IsHtmlDocumentExtension(q.extension)) {
        return DecodeStep::Failed;
    }
    // 6b. Markdown streaming continuation block batch
    if (IsOneOf(q.extension, {L".md", L".markdown", L".mdown", L".mkd", L".mkdn"})) {
        preview::TextStreamStamp stamp{};
        ipc::PreviewTextEncoding enc = ipc::PreviewTextEncoding::Utf8;
        uint64_t offset = 0;
        if (!GetTextStamp(q.path, stamp) || !resolve_stream_slice(true, token, enc, offset)) {
            return DecodeStep::Failed;
        }
        std::wstring md_slice;
        uint64_t next_off = 0, total_sz = 0;
        bool eof = true;
        if (!ReadTextStreamSlice(q.path, offset, 128u * 1024u, true,
                                 enc, md_slice, next_off, total_sz, eof))
            return DecodeStep::Failed;
        g_stream_index.RecordNextOffset(q.path, stamp, true, token, next_off, eof);
        std::wstring doc_payload;
        if (!preview::MakeMarkdownDocument(md_slice, doc_payload)) return DecodeStep::Failed;
        // Strip PULSEMD header and trailing S source record; emit pure incremental block/table records.
        std::wstring body;
        size_t pos = doc_payload.find(L'\n');
        if (pos != std::wstring::npos) {
            ++pos;
            while (pos < doc_payload.size()) {
                size_t end = doc_payload.find(L'\n', pos);
                if (end == std::wstring::npos) end = doc_payload.size();
                const std::wstring_view line(doc_payload.data() + pos, end - pos);
                pos = end < doc_payload.size() ? end + 1 : doc_payload.size();
                if (!line.empty() && (line[0] == L'B' || line[0] == L'T' || line[0] == L'R' || line[0] == L'E')) {
                    body.append(line);
                    body.push_back(L'\n');
                }
            }
        }
        r.truncated = !eof;
        r.bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(next_off, 0xFFFFFFFFull));
        r.text_encoding = enc;
        r.text = L"PULSEMDCHUNK\t1\nH\t" + std::to_wstring(token) + L"\t" + (eof ? L"0" : L"1") + L"\n" + body;
        r.kind = ipc::PreviewContentKind::Markdown;
        return DecodeStep::Made;
    }
    // 7. Plain text / code / log unbounded continuation chunk (128 KB per chunk)
    preview::TextStreamStamp stamp{};
    ipc::PreviewTextEncoding enc = ipc::PreviewTextEncoding::Utf8;
    uint64_t offset = 0;
    if (!GetTextStamp(q.path, stamp) || !resolve_stream_slice(false, token, enc, offset)) {
        return DecodeStep::Failed;
    }
    uint64_t next_off = 0, total_sz = 0;
    bool eof = true;
    if (!ReadTextStreamSlice(q.path, offset, 128u * 1024u, false,
                             enc, r.text, next_off, total_sz, eof))
        return DecodeStep::Failed;
    g_stream_index.RecordNextOffset(q.path, stamp, false, token, next_off, eof);
    r.truncated = !eof;
    r.bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(next_off, 0xFFFFFFFFull));
    r.text_encoding = enc;
    r.kind = ipc::PreviewContentKind::Text;
    return DecodeStep::Made;
}

static const preview::DecoderEntry kDecoders[] = {
    { "stream-chunk",    AcceptsStreamChunk,  RunStreamChunk },
    { "device",          AcceptsDeviceItem,   RunDeviceItem },
    { "cloud-cached",    AcceptsCloudCached,  RunCloudCached },
    { "folder",          AcceptsFolder,       RunFolder },
    { "shortcut",        AcceptsShortcut,     RunShortcut },
    { "image",           AcceptsImage,        RunImage },
    { "image-pack",      AcceptsImagePack,    RunImagePack },
    { "raw-pack",        AcceptsRawPack,      RunRawPack },
    { "wic-dynamic",     AcceptsDynamicWicImage, RunDynamicWicImage },
    { "svg",             AcceptsVector,       RunVector },
    { "metafile",        AcceptsMetaFile,     RunMetaFile },
    { "pdf",             AcceptsPdf,          RunPdf },
    { "archive",         AcceptsArchive,      RunArchive },
    { "markdown",        AcceptsMarkdown,     RunMarkdown },
    { "html-doc",        AcceptsHtmlDocument, RunHtmlDocument },
    { "table",           AcceptsTable,        RunTable },
    { "sqlite",          AcceptsSqlite,       RunSqlite },
    { "notebook",        AcceptsNotebook,     RunNotebook },
    { "tree",            AcceptsTree,         RunTree },
    { "office-native",   AcceptsNativeOffice, RunNativeOffice },
    { "docx",            AcceptsDocx,         RunDocx },
    { "epub",            AcceptsEpub,         RunEpub },
    { "email",           AcceptsEmail,        RunEmail },
    { "app-package",     AcceptsAppPackage,   RunAppPackage },
    { "psd",             AcceptsPsd,          RunPsd },
    { "font",            AcceptsFont,         RunFont },
    { "rtf",             AcceptsRtf,          RunRtf },
    { "audio-cover",     AcceptsAudioCover,   RunAudioCover },
    { "video-frame",     AcceptsVideoFrame,   RunVideoFrame },
    { "media-pack",      AcceptsMediaPack,    RunMediaPack },
    { "shell-preview",   AcceptsShellPreview, RunShellPreview },
    { "content-sniff",   AcceptsSniffed,      RunSniffed },
    { "shell-thumbnail", AcceptsShellHandler, RunShellHandler },
    { "text-or-hex",     AcceptsAny,          RunTextOrHex },
};

bool pulse::preview::ConfirmTransportStream(const DecodeRequest& request) {
    if (request.offline || request.is_directory || !IsAmbiguousTransportPath(request.extension)) return false;
    std::vector<uint8_t> head;
    uint64_t size = 0;
    // Content only, on the bounded-lifetime host worker. Cover the three
    // leading packets, with or without M2TS arrival timestamps.
    return ReadPrefix(request.path, 3 * 192, head, size) && HasTransportPacketHeaders(head);
}

bool pulse::preview::DecodeContent(const DecodeRequest& request, DecodeResult& result) {
    // RunShortcut re-enters with the actual target path; using the link path would evict its animation every frame.
    if (!request.grid && request.extension != L".lnk" && !(request.request.flags & ipc::kPreviewRequestFlagCard))
        RetireAvifSequence(request.path);
    if (request.grid && !request.offline && !request.is_directory) RequireDecodeMemory(DecodeEstimate(0, 1, request.cap));
    for (const auto& entry : kDecoders) {
        if (!entry.accepts(request)) continue;
        if (request.grid && !request.offline && !request.is_directory) {
            if (!strcmp(entry.name, "psd")) {
                if (const auto psd = PsdDecodeEstimate(request.path, request.cap)) RequireDecodeMemory(psd);
                else RequireUnknownImageMemory(request.path, request.cap);
            } else if (!strcmp(entry.name, "svg") || !strcmp(entry.name, "metafile") ||
                       (!strcmp(entry.name, "shell-thumbnail") && (IsDirectImage(request.extension) ||
                           IsImagePackExtension(request.extension)))) {
                RequireUnknownImageMemory(request.path, request.cap);
            }
        }
        result.decoder = nullptr;
        const auto step = entry.run(request, result);
        if (preview::IsCurrentRequestCancelled()) {
            result.error = L"cancelled";
            return false;
        }
        if (step == DecodeStep::Next) continue;
        if (!result.decoder) result.decoder = entry.name;
        return step == DecodeStep::Made;
    }
    return false;
}

void pulse::preview::ReleasePreviewThreadCaches() noexcept {
    g_thread_com_cache.Release();
    g_stream_index.Clear();
    ClearPdfDocumentCache();
    ReleaseDwgWicFactory();
}
