#pragma once

// Shared header-only codecs and dynamic system-DLL loaders for preview_host.
// Centralizes Base64, Quoted-Printable, MHTML extraction, XML entity decoding,
// and on-demand XmlLite / D2D1 / DWrite factory initialization with zero extra
// link dependencies at startup.

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace pulse::preview::codec_utils {

template <typename Fn>
inline Fn ResolveSystemDll(const wchar_t* dll, const char* proc_name) noexcept {
    const HMODULE mod = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod ? reinterpret_cast<Fn>(GetProcAddress(mod, proc_name)) : nullptr;
}

inline int HexDigitValue(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline std::string AsciiLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

template <typename CharT>
inline bool DecodeBase64ToBytes(std::basic_string_view<CharT> in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve((in.size() * 3u) / 4u);
    uint32_t bits = 0;
    int bit_count = 0;
    for (const CharT raw_c : in) {
        const unsigned ch = static_cast<unsigned>(raw_c);
        if (ch > 0x7Fu) continue;
        const char c = static_cast<char>(ch);
        if (c == '=') break;
        int d = -1;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else continue;  // padding, whitespace, line breaks
        bits = (bits << 6) | static_cast<uint32_t>(d);
        bit_count += 6;
        if (bit_count >= 8) {
            bit_count -= 8;
            out.push_back(static_cast<uint8_t>((bits >> bit_count) & 0xFFu));
        }
    }
    return !out.empty();
}

inline std::string DecodeBase64String(std::string_view in) {
    std::string out;
    out.reserve((in.size() * 3u) / 4u);
    uint32_t bits = 0;
    int bit_count = 0;
    for (const char c : in) {
        if (c == '=') break;
        int d = -1;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else continue;
        bits = (bits << 6) | static_cast<uint32_t>(d);
        bit_count += 6;
        if (bit_count >= 8) {
            bit_count -= 8;
            out.push_back(static_cast<char>((bits >> bit_count) & 0xFFu));
        }
    }
    return out;
}

inline std::string DecodeQuotedPrintable(std::string_view in, bool header_q_mode = false) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (header_q_mode && c == '_') {
            out.push_back(' ');
            continue;
        }
        if (c == '=') {
            if (!header_q_mode && i + 1 < in.size() && in[i + 1] == '\n') {
                ++i;
                continue;
            }
            if (!header_q_mode && i + 2 < in.size() && in[i + 1] == '\r' && in[i + 2] == '\n') {
                i += 2;
                continue;
            }
            if (i + 2 < in.size()) {
                const int hi = HexDigitValue(in[i + 1]);
                const int lo = HexDigitValue(in[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 2;
                    continue;
                }
            }
        }
        out.push_back(c);
    }
    return out;
}

inline UINT DetectHtmlCharset(std::string_view raw) {
    const size_t n = (std::min<size_t>)(raw.size(), 8192u);
    const std::string lower = AsciiLower(raw.substr(0, n));
    if (lower.find("utf-8") != std::string::npos || lower.find("utf8") != std::string::npos) return CP_UTF8;
    if (lower.find("gb18030") != std::string::npos || lower.find("gbk") != std::string::npos ||
        lower.find("gb2312") != std::string::npos) {
        return 54936;
    }
    if (lower.find("big5") != std::string::npos) return 950;
    return 0;
}

inline std::string ExtractMhtmlHtmlBody(std::string_view raw, UINT* cp_out = nullptr) {
    const size_t probe_len = (std::min<size_t>)(raw.size(), 65536u);
    const std::string lower = AsciiLower(raw.substr(0, probe_len));
    if (lower.find("mime-version:") == std::string::npos &&
        lower.find("multipart/") == std::string::npos) {
        return {};
    }

    auto find_hdr_split = [](std::string_view text, size_t start_pos, size_t& sep_len) -> size_t {
        const size_t crlf = text.find("\r\n\r\n", start_pos);
        const size_t lf = text.find("\n\n", start_pos);
        if (crlf != std::string_view::npos && (lf == std::string_view::npos || crlf < lf)) {
            sep_len = 4;
            return crlf;
        }
        if (lf != std::string_view::npos) {
            sep_len = 2;
            return lf;
        }
        sep_len = 0;
        return std::string_view::npos;
    };

    size_t html_hdr = lower.find("content-type: text/html");
    if (html_hdr == std::string::npos) html_hdr = lower.find("content-type:text/html");

    std::string marker;
    const size_t boundary_search_limit = (html_hdr != std::string::npos) ? html_hdr : probe_len;
    if (const size_t bpos = lower.find("boundary=");
        bpos != std::string::npos && bpos < boundary_search_limit) {
        size_t s = bpos + 9;
        if (s < raw.size() && (raw[s] == '"' || raw[s] == '\'')) {
            const char q = raw[s++];
            const size_t e = raw.find(q, s);
            if (e != std::string_view::npos && e > s) {
                marker = "--" + std::string(raw.substr(s, e - s));
            }
        } else {
            size_t e = s;
            while (e < raw.size() && raw[e] != ';' && raw[e] != '\r' && raw[e] != '\n' && raw[e] != ' ') {
                ++e;
            }
            if (e > s) marker = "--" + std::string(raw.substr(s, e - s));
        }
    }

    auto decode_part = [&](std::string_view hdr_lower, std::string_view body) -> std::string {
        if (cp_out) {
            if (hdr_lower.find("gbk") != std::string_view::npos ||
                hdr_lower.find("gb2312") != std::string_view::npos ||
                hdr_lower.find("gb18030") != std::string_view::npos) {
                *cp_out = 54936;
            } else if (hdr_lower.find("utf-8") != std::string_view::npos) {
                *cp_out = CP_UTF8;
            }
        }
        if (hdr_lower.find("quoted-printable") != std::string_view::npos) {
            return DecodeQuotedPrintable(body, false);
        }
        if (hdr_lower.find("base64") != std::string_view::npos) {
            return DecodeBase64String(body);
        }
        return std::string(body);
    };

    // Walk multipart sections when an outer boundary exists so non-text/html parts are skipped cleanly.
    if (!marker.empty()) {
        size_t split_len = 0;
        const size_t split = find_hdr_split(raw, 0, split_len);
        size_t pos = raw.find(marker, split == std::string_view::npos ? 0 : split);
        while (pos != std::string_view::npos) {
            pos += marker.size();
            if (pos + 1 < raw.size() && raw[pos] == '-' && raw[pos + 1] == '-') break;
            if (pos < raw.size() && raw[pos] == '\r') ++pos;
            if (pos < raw.size() && raw[pos] == '\n') ++pos;
            const size_t next = raw.find(marker, pos);
            const std::string_view part =
                next == std::string_view::npos ? raw.substr(pos) : raw.substr(pos, next - pos);
            size_t psep_len = 0;
            const size_t psep = find_hdr_split(part, 0, psep_len);
            if (psep != std::string_view::npos) {
                const std::string phdr = AsciiLower(part.substr(0, psep));
                if (phdr.find("text/html") != std::string::npos) {
                    return decode_part(phdr, part.substr(psep + psep_len));
                }
            }
            pos = next;
        }
    }

    if (html_hdr == std::string::npos) return {};
    size_t sep_len = 0;
    const size_t hdr_end = find_hdr_split(raw, html_hdr, sep_len);
    if (hdr_end == std::string_view::npos) return {};
    const size_t body_start = hdr_end + sep_len;
    size_t body_end = raw.size();
    if (!marker.empty()) {
        if (const size_t next_b = raw.find(marker, body_start); next_b != std::string_view::npos) {
            body_end = next_b;
        }
    }
    return decode_part(lower.substr(html_hdr, hdr_end - html_hdr),
                       raw.substr(body_start, body_end - body_start));
}

inline void AppendUtf16CodePoint(std::wstring& out, uint32_t cp) {
    if (cp == 0) return;
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
    if (cp >= 0x10000u) {
        cp -= 0x10000u;
        out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10)));
        out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
    } else {
        out.push_back(static_cast<wchar_t>(cp));
    }
}

inline std::wstring DecodeXmlEntitiesCommon(std::wstring_view s, bool nbsp_as_space = false) {
    if (s.find(L'&') == std::wstring_view::npos) return std::wstring(s);
    struct Named {
        const wchar_t* name;
        uint32_t cp;
    };
    static constexpr Named kNamed[] = {
        {L"lt", '<'},       {L"gt", '>'},       {L"amp", '&'},      {L"quot", '"'},
        {L"apos", '\''},    {L"nbsp", 0xA0},    {L"copy", 0xA9},    {L"reg", 0xAE},
        {L"trade", 0x2122}, {L"hellip", 0x2026},{L"mdash", 0x2014}, {L"ndash", 0x2013},
        {L"lsquo", 0x2018}, {L"rsquo", 0x2019}, {L"ldquo", 0x201C}, {L"rdquo", 0x201D},
        {L"laquo", 0xAB},   {L"raquo", 0xBB},   {L"middot", 0xB7},  {L"bull", 0x2022},
        {L"times", 0xD7},   {L"deg", 0xB0},     {L"shy", 0xAD},     {L"emsp", 0x2003},
        {L"ensp", 0x2002},  {L"thinsp", 0x2009},{L"zwnj", 0x200C},  {L"zwj", 0x200D},
        {L"sect", 0xA7},    {L"para", 0xB6},    {L"eacute", 0xE9},  {L"egrave", 0xE8},
        {L"agrave", 0xE0},  {L"ccedil", 0xE7},  {L"uuml", 0xFC},    {L"ouml", 0xF6},
        {L"auml", 0xE4},    {L"szlig", 0xDF},
    };
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'&') {
            out.push_back(s[i]);
            continue;
        }
        const size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring_view::npos || semi - i > 12u) {
            out.push_back(s[i]);
            continue;
        }
        const std::wstring_view e = s.substr(i + 1, semi - i - 1);
        uint32_t cp = 0;
        bool known = false;
        if (!e.empty() && e[0] == L'#') {
            const bool hex = e.size() > 1 && (e[1] == L'x' || e[1] == L'X');
            bool valid_digits = e.size() > (hex ? 2u : 1u);
            for (size_t k = hex ? 2u : 1u; k < e.size(); ++k) {
                const wchar_t d = e[k];
                int v = -1;
                if (d >= L'0' && d <= L'9') v = d - L'0';
                else if (hex && d >= L'a' && d <= L'f') v = d - L'a' + 10;
                else if (hex && d >= L'A' && d <= L'F') v = d - L'A' + 10;
                if (v < 0) {
                    if (nbsp_as_space) {
                        valid_digits = false;
                        break;
                    }
                    cp = 0xFFFDu;
                    break;
                }
                if (cp > 0x10FFFFu) {
                    if (nbsp_as_space) {
                        valid_digits = false;
                        break;
                    }
                    cp = 0xFFFDu;
                    break;
                }
                cp = cp * (hex ? 16u : 10u) + static_cast<uint32_t>(v);
            }
            if (nbsp_as_space && (cp == 0 || cp > 0x10FFFFu)) valid_digits = false;
            known = valid_digits;
        } else {
            for (const Named& n : kNamed) {
                if (e == n.name) {
                    cp = (nbsp_as_space && cp == 0 && e == L"nbsp") ? L' ' : n.cp;
                    known = true;
                    break;
                }
            }
        }
        if (!known) {
            if (nbsp_as_space) {
                out.append(s.substr(i, semi - i + 1));
                i = semi;
            } else {
                out.push_back(s[i]);
            }
            continue;
        }
        if (nbsp_as_space || cp != 0xADu) AppendUtf16CodePoint(out, cp);
        i = semi;
    }
    return out;
}

#if defined(__IXmlReader_INTERFACE_DEFINED__)
#include <shlwapi.h>
#endif
#if defined(__IWICImagingFactory_INTERFACE_DEFINED__)
#include <objbase.h>
#endif
#if defined(__IXmlReader_INTERFACE_DEFINED__) || defined(_D2D1_H_) || defined(DWRITE_H_INCLUDED) || \
    defined(__IWICImagingFactory_INTERFACE_DEFINED__)
#include <wrl/client.h>
#endif

#if defined(__IXmlReader_INTERFACE_DEFINED__)
using CreateXmlReaderFn = HRESULT(WINAPI*)(REFIID, void**, IMalloc*);

inline CreateXmlReaderFn CreateXmlReaderProc() noexcept {
    static const CreateXmlReaderFn create =
        ResolveSystemDll<CreateXmlReaderFn>(L"xmllite.dll", "CreateXmlReader");
    return create;
}

class XmlLiteReader {
public:
    bool Open(const void* data, size_t size, UINT max_element_depth = 0) {
        stream_.Reset();
        reader_.Reset();
        const CreateXmlReaderFn create = CreateXmlReaderProc();
        if (!create || !data || size == 0 || size > MAXDWORD) return false;
        stream_.Attach(SHCreateMemStream(static_cast<const BYTE*>(data), static_cast<UINT>(size)));
        if (!stream_ || FAILED(create(__uuidof(IXmlReader),
                                      reinterpret_cast<void**>(reader_.GetAddressOf()), nullptr))) {
            return false;
        }
        reader_->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
        if (max_element_depth > 0) {
            reader_->SetProperty(XmlReaderProperty_MaxElementDepth, max_element_depth);
        }
        return SUCCEEDED(reader_->SetInput(stream_.Get()));
    }

    HRESULT Read(XmlNodeType& type) { return reader_->Read(&type); }

    bool NextContent(XmlNodeType& type) {
        for (;;) {
            if (reader_->Read(&type) != S_OK) return false;
            if (type == XmlNodeType_Element || type == XmlNodeType_EndElement ||
                type == XmlNodeType_Text || type == XmlNodeType_CDATA ||
                type == XmlNodeType_Whitespace) {
                return true;
            }
        }
    }

    std::wstring_view LocalNameView() const {
        const wchar_t* name = nullptr;
        UINT length = 0;
        if (FAILED(reader_->GetLocalName(&name, &length)) || !name) return {};
        return {name, length};
    }

    std::wstring LocalName() const { return std::wstring(LocalNameView()); }

    std::wstring Value() const {
        const wchar_t* value = nullptr;
        UINT length = 0;
        if (FAILED(reader_->GetValue(&value, &length)) || !value) return {};
        return {value, length};
    }

    bool IsEmpty() const { return reader_->IsEmptyElement() != FALSE; }

    bool Attribute(const wchar_t* local, const wchar_t* ns, std::wstring& out) {
        out.clear();
        if (reader_->MoveToAttributeByName(local, ns) != S_OK) return false;
        out = Value();
        reader_->MoveToElement();
        return true;
    }

    std::wstring Attribute(const wchar_t* local, const wchar_t* ns = nullptr) {
        std::wstring out;
        (void)Attribute(local, ns, out);
        return out;
    }

private:
    Microsoft::WRL::ComPtr<IStream> stream_;
    Microsoft::WRL::ComPtr<IXmlReader> reader_;
};
#endif  // __IXmlReader_INTERFACE_DEFINED__

#if defined(_D2D1_H_)
using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID,
                                             const D2D1_FACTORY_OPTIONS*, void**);

inline ID2D1Factory* SharedD2D1Factory() {
    static Microsoft::WRL::ComPtr<ID2D1Factory> factory = [] {
        Microsoft::WRL::ComPtr<ID2D1Factory> f;
        static const auto create =
            ResolveSystemDll<D2D1CreateFactoryFn>(L"d2d1.dll", "D2D1CreateFactory");
        D2D1_FACTORY_OPTIONS options{};
        if (create) {
            create(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &options,
                   reinterpret_cast<void**>(f.GetAddressOf()));
        }
        return f;
    }();
    return factory.Get();
}
#endif

#if defined(DWRITE_H_INCLUDED)
using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

template <typename FactoryIface = IDWriteFactory>
inline FactoryIface* SharedDWriteFactory() {
    static Microsoft::WRL::ComPtr<FactoryIface> factory = [] {
        Microsoft::WRL::ComPtr<FactoryIface> f;
        static const auto create =
            ResolveSystemDll<DWriteCreateFactoryFn>(L"dwrite.dll", "DWriteCreateFactory");
        if (create) {
            create(DWRITE_FACTORY_TYPE_SHARED, __uuidof(FactoryIface),
                   reinterpret_cast<IUnknown**>(f.GetAddressOf()));
        }
        return f;
    }();
    return factory.Get();
}
#endif

#if defined(__IWICImagingFactory_INTERFACE_DEFINED__)
struct WicFactoryCache {
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;

    ~WicFactoryCache() noexcept {
        APTTYPE apt_type{};
        APTTYPEQUALIFIER apt_qual{};
        if (SUCCEEDED(CoGetApartmentType(&apt_type, &apt_qual))) {
            factory.Reset();
        } else {
            factory.Detach();
        }
    }
};

inline WicFactoryCache& SharedWicFactorySlot() noexcept {
    static thread_local WicFactoryCache cache;
    return cache;
}

inline IWICImagingFactory* SharedWicFactory() noexcept {
    auto& slot = SharedWicFactorySlot();
    if (!slot.factory) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&slot.factory));
    }
    return slot.factory.Get();
}

inline void ReleaseSharedWicFactory() noexcept {
    SharedWicFactorySlot().factory.Reset();
}
#endif

// ---- Shared libarchive (System32 archiveint.dll) ---------------------------

struct archive;
struct archive_entry;

inline constexpr int kArchiveOk = 0;
inline constexpr int kArchiveEof = 1;
inline constexpr int kArchiveWarn = -20;

struct LibArchiveApi {
    HMODULE module = nullptr;
    archive* (*read_new)() = nullptr;
    int (*support_format_zip_seekable)(archive*) = nullptr;
    int (*support_format_all)(archive*) = nullptr;
    int (*support_filter_all)(archive*) = nullptr;
    int (*support_format_raw)(archive*) = nullptr;
    int (*format)(archive*) = nullptr;
    const char* (*format_name)(archive*) = nullptr;
    int (*filter_code)(archive*, int) = nullptr;
    int (*open_filename_w)(archive*, const wchar_t*, size_t) = nullptr;
    int (*next_header)(archive*, archive_entry**) = nullptr;
    int (*data_skip)(archive*) = nullptr;
    int64_t (*read_data)(archive*, void*, size_t) = nullptr;  // la_ssize_t on x64
    int (*read_free)(archive*) = nullptr;
    const wchar_t* (*pathname_w)(archive_entry*) = nullptr;
    const char* (*pathname_utf8)(archive_entry*) = nullptr;
    int64_t (*entry_size)(archive_entry*) = nullptr;
    int (*size_is_set)(archive_entry*) = nullptr;
    int64_t (*entry_mtime)(archive_entry*) = nullptr;   // 64-bit time_t on x64
    unsigned short (*filetype)(archive_entry*) = nullptr;  // __LA_MODE_T on Windows
    int (*is_encrypted)(archive_entry*) = nullptr;
    bool ready_zip = false;
    bool ready_member = false;
    bool ready_listing = false;

    LibArchiveApi() noexcept {
        module = LoadLibraryExW(L"archiveint.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return;
        auto load = [&](auto& fn, const char* name) noexcept {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(module, name));
            return fn != nullptr;
        };
        (void)load(support_format_raw, "archive_read_support_format_raw");
        (void)load(format, "archive_format");
        (void)load(format_name, "archive_format_name");
        (void)load(filter_code, "archive_filter_code");

        const bool base =
            load(read_new, "archive_read_new") &&
            load(open_filename_w, "archive_read_open_filename_w") &&
            load(next_header, "archive_read_next_header") &&
            load(read_data, "archive_read_data") &&
            load(read_free, "archive_read_free") &&
            load(pathname_w, "archive_entry_pathname_w") &&
            load(pathname_utf8, "archive_entry_pathname_utf8") &&
            load(entry_size, "archive_entry_size") &&
            load(size_is_set, "archive_entry_size_is_set");
        const bool zip_seek = load(support_format_zip_seekable, "archive_read_support_format_zip_seekable");
        const bool all_fmts = load(support_format_all, "archive_read_support_format_all");
        const bool all_flts = load(support_filter_all, "archive_read_support_filter_all");
        const bool skip_fn = load(data_skip, "archive_read_data_skip");
        const bool mtime_fn = load(entry_mtime, "archive_entry_mtime");
        const bool ftype_fn = load(filetype, "archive_entry_filetype");
        const bool enc_fn = load(is_encrypted, "archive_entry_is_encrypted");

        ready_zip = base && zip_seek;
        ready_member = ready_zip && all_fmts && all_flts;
        ready_listing = base && all_flts && all_fmts && skip_fn && mtime_fn && ftype_fn && enc_fn;
    }
};

inline LibArchiveApi& SharedLibArchiveApi() noexcept {
    static LibArchiveApi api;
    return api;
}

inline std::wstring DecodeArchiveEntryNameWide(const LibArchiveApi& api, archive_entry* entry) {
    if (!entry) return {};
    if (const wchar_t* wide = api.pathname_w(entry)) return wide;
    const char* utf8 = api.pathname_utf8(entry);
    if (!utf8) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), n);
    return out;
}

inline std::string DecodeArchiveEntryNameUtf8(const LibArchiveApi& api, archive_entry* entry) {
    if (!entry) return {};
    if (const char* utf8 = api.pathname_utf8(entry)) return utf8;
    const wchar_t* wide = api.pathname_w(entry);
    if (!wide) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace pulse::preview::codec_utils
