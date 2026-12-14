#pragma once
#include "document_filter.h"
#include "document_protocol.h"
#ifdef PULSE_SEARCH_ENHANCED
#include "search_pack/drawing.h"
#endif
#include <shlwapi.h>
#include <wrl/client.h>
#include <xmllite.h>
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>

namespace pulse::index::design {
namespace detail {

struct ParseError { DWORD code; };
[[noreturn]] inline void Invalid() { throw ParseError{ERROR_BAD_FORMAT}; }
[[noreturn]] inline void TooLarge() { throw ParseError{ERROR_FILE_TOO_LARGE}; }
inline constexpr size_t kTextLimit = document::kMaximumTextChars;

// Read only the sections we visit. Layer pixel data and previews can be much
// larger than the document worker's memory limit, especially on a share.
struct Source {
    HANDLE file;
    uint64_t first = 0, next = 0;
    char buffer[64 * 1024]{};

    std::string_view Window(uint64_t at, uint64_t end) {
        if (at >= end) Invalid();
        if (at < first || at >= next) {
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(at);
            if (at != next && !SetFilePointerEx(file, pos, nullptr, FILE_BEGIN))
                throw ParseError{GetLastError()};
            DWORD count = 0;
            if (!ReadFile(file, buffer, sizeof(buffer), &count, nullptr)) throw ParseError{GetLastError()};
            if (!count) Invalid();
            first = at;
            next = at + count;
        }
        return {buffer + (at - first), static_cast<size_t>((std::min)(next, end) - at)};
    }
};

struct Cursor {
    Source& source;
    uint64_t pos, end;

    uint64_t Remaining() const { return end - pos; }
    Cursor Take(uint64_t size) {
        if (size > Remaining()) Invalid();
        pos += size;
        return {source, pos - size, pos};
    }
    uint8_t Byte() {
        const auto value = static_cast<uint8_t>(source.Window(pos, end).front());
        ++pos;
        return value;
    }
    uint64_t Number(unsigned width) {
        uint64_t result = 0;
        for (unsigned i = 0; i < width; ++i) result = (result << 8) | Byte();
        return result;
    }
    std::string Bytes(uint64_t length) {
        if (length > kTextLimit) TooLarge();
        auto piece = Take(length);
        std::string bytes;
        bytes.reserve(static_cast<size_t>(length));
        while (piece.Remaining()) {
            const auto part = source.Window(piece.pos, piece.end);
            bytes.append(part);
            piece.pos += part.size();
        }
        return bytes;
    }
    std::string Line(char delimiter) {
        std::string value;
        while (Remaining()) {
            const auto part = source.Window(pos, end);
            const auto stop = part.find(delimiter);
            value.append(part.substr(0, stop));
            if (value.size() > 256 * 1024) TooLarge();
            if (stop != std::string_view::npos) {
                pos += stop + 1;
                return value;
            }
            pos += part.size();
        }
        if (delimiter == '\0') Invalid();
        return value;
    }
};

inline void Append(std::wstring& body, std::wstring_view value) {
    while (!value.empty() && (value.back() == 0 || value.back() == L'\r')) value.remove_suffix(1);
    if (value.empty()) return;
    if (value.size() + !body.empty() > kTextLimit - body.size()) TooLarge();
    if (!body.empty()) body += L'\n';
    for (wchar_t ch : value) body += !ch || ch == L'\r' ? L'\n' : ch;
}

inline std::wstring Decode(std::string_view bytes, UINT codepage) {
    if (bytes.empty()) return {};
    const int length = static_cast<int>(bytes.size());
    const int count = MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, bytes.data(), length, nullptr, 0);
    if (!count) Invalid();
    if (static_cast<size_t>(count) > kTextLimit) TooLarge();
    std::wstring text(count, L'\0');
    if (!MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, bytes.data(), length, text.data(), count)) Invalid();
    return text;
}

inline std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

inline unsigned Decimal(std::string_view value) {
    unsigned number = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), number);
    if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) Invalid();
    return number;
}

inline void DxfPlainText(std::wstring& text, bool multiline) {
    // Concatenate MTEXT's group 3 continuations before interpreting escapes.
    size_t out = 0;
    for (size_t i = 0; i < text.size();) {
        wchar_t c = text[i++];
        if (c == L'\\' && i < text.size()) {
            const wchar_t code = text[i];
            if (code == L'U' && i + 6 <= text.size() && text[i + 1] == L'+') {
                unsigned value = 0;
                for (size_t j = i + 2; j < i + 6; ++j) {
                    const wchar_t h = text[j];
                    if (h >= '0' && h <= '9') value = value * 16 + h - '0';
                    else if (h >= 'A' && h <= 'F') value = value * 16 + h - 'A' + 10;
                    else if (h >= 'a' && h <= 'f') value = value * 16 + h - 'a' + 10;
                    else Invalid();
                }
                c = static_cast<wchar_t>(value);
                i += 6;
            } else if (multiline) {
                if (code == L'P' || code == L'X' || code == L'N') { ++i; c = L'\n'; }
                else if (code == L'~') { ++i; c = L' '; }
                else if (code == L'\\' || code == L'{' || code == L'}') { ++i; c = code; }
                else if (std::wstring_view(L"LlOoKk").find(code) != std::wstring_view::npos) { ++i; continue; }
                else if (std::wstring_view(L"AaCcFfHhQqTtWwpS").find(code) != std::wstring_view::npos) {
                    const auto stop = text.find(L';', i + 1);
                    if (stop == std::wstring::npos) {
                        text.erase(out, i - 1 - out);
                        return;
                    }
                    if (code == L'S') {
                        for (++i; i < stop; ++i)
                            text[out++] = text[i] == L'^' || text[i] == L'#' ? L'/' : text[i];
                    }
                    i = stop + 1;
                    continue;
                }
            }
        } else if (multiline && (c == L'{' || c == L'}')) continue;
        else if (c == L'%' && i + 1 < text.size() && text[i] == L'%') {
            const wchar_t code = text[i + 1];
            if (code == L'd' || code == L'D') c = L'°';
            else if (code == L'p' || code == L'P') c = L'±';
            else if (code == L'c' || code == L'C') c = L'Ø';
            else if (code == L'u' || code == L'U' || code == L'o' || code == L'O') { i += 2; continue; }
            else { text[out++] = c; continue; }
            i += 2;
        }
        text[out++] = c;
    }
    text.resize(out);
}

// The binary DXF group code determines the width of the following field.
// Only string fields have a terminator. Numeric and opaque fields are skipped.
inline std::string BinaryValue(Cursor& in, unsigned code) {
    const auto range = [code](unsigned low, unsigned high) { return low <= code && code <= high; };
    if (range(310, 319) || code == 1004) in.Take(in.Byte());
    else if (range(290, 299)) in.Take(1);
    else if (range(60, 79) || range(170, 179) || range(270, 289) || range(370, 389) ||
             range(400, 409) || range(1060, 1070)) in.Take(2);
    else if (range(90, 99) || range(420, 429) || range(440, 459) || code == 1071) in.Take(4);
    else if (range(10, 59) || range(110, 149) || range(160, 169) || range(210, 239) ||
             range(460, 469) || range(1010, 1059)) in.Take(8);
    else return in.Line('\0');
    return {};
}

inline void Dxf(Cursor in, std::wstring& body) {
    constexpr std::string_view signature("AutoCAD Binary DXF\r\n\x1a\0", 22);
    const bool binary = in.Remaining() >= signature.size() && Cursor(in).Bytes(signature.size()) == signature;
    bool legacy = false;
    if (binary) {
        in.Take(signature.size());
        auto peek = in;
        if (peek.Byte() != 0) Invalid();
        legacy = peek.Byte() != 0;
    } else if (in.Remaining() >= 3 && Cursor(in).Bytes(3) == "\xef\xbb\xbf") in.Take(3);
    bool section_name = false, seen = false, utf8 = false;
    std::string section, type, variable, continuation;
    UINT codepage = CP_UTF8;
    while (in.Remaining()) {
        unsigned code;
        std::string value;
        if (binary) {
            code = in.Byte();
            if (legacy && code == 255) {
                code = in.Byte();
                code += 256u * in.Byte();
            } else if (!legacy) code += 256u * in.Byte();
            value = BinaryValue(in, code);
        } else {
            code = Decimal(Trim(in.Line('\n')));
            if (!in.Remaining()) Invalid();
            value = in.Line('\n');
            if (!value.empty() && value.back() == '\r') value.pop_back();
        }
        if (code > 1071) Invalid();
        if (code == 999) continue;
        if (section_name) {
            if (code != 2 || Trim(value).empty()) Invalid();
            section = Trim(value);
            seen = true;
            section_name = false;
        } else if (!code) {
            if (!continuation.empty()) Invalid();
            variable.clear();
            type = Trim(value);
            if (type == "EOF" && seen && section.empty()) return;
            if (type == "SECTION" && section.empty()) section_name = true;
            else if (type == "ENDSEC" && !section.empty()) section.clear();
            else if (section.empty() || type == "SECTION" || type == "EOF") Invalid();
        } else if (section == "HEADER") {
            if (code == 9) variable = Trim(value);
            else if (code == 1 && variable == "$ACADVER" && Trim(value).starts_with("AC")) {
                utf8 = Trim(value) >= "AC1021";
                if (!utf8 && codepage == CP_UTF8) codepage = 1252;
            } else if (code == 3 && variable == "$DWGCODEPAGE" && Trim(value).starts_with("ANSI_")) {
                const auto cp = Decimal(Trim(value).substr(5));
                if (!IsValidCodePage(cp) || !cp) Invalid();
                codepage = cp;
            }
        } else if (section == "ENTITIES" || section == "BLOCKS") {
            if (type == "MTEXT" && code == 3) {
                if (value.size() > kTextLimit * 4 - continuation.size()) TooLarge();
                continuation += value;
            } else if ((code == 1 && (type == "TEXT" || type == "MTEXT" || type == "ATTRIB" ||
                        type == "ATTDEF" || type == "DIMENSION" || type == "TOLERANCE")) ||
                       (code == 3 && type == "ATTDEF") ||
                       (code == 304 && (type == "MULTILEADER" || type == "MLEADER") && value != "LEADER_LINE{")) {
                if (!continuation.empty()) {
                    if (value.size() > kTextLimit * 4 - continuation.size()) TooLarge();
                    continuation += value;
                    value.swap(continuation);
                    continuation.clear();
                }
                auto text = Decode(value, utf8 ? CP_UTF8 : codepage);
                DxfPlainText(text, type == "MTEXT" || code == 304);
                Append(body, text);
            }
        }
    }
    Invalid();  // Missing EOF record.
}

inline std::wstring Unicode(Cursor& in) {
    const auto length = in.Number(4);
    if (length > kTextLimit) TooLarge();
    auto data = in.Take(length * 2);
    std::wstring value(static_cast<size_t>(length), L'\0');
    for (auto& ch : value) ch = static_cast<wchar_t>(data.Number(2));
    return value;
}

inline std::string DescriptorId(Cursor& in) {
    const auto size = in.Number(4);
    if (size > 1024) TooLarge();
    return in.Bytes(size ? size : 4);
}

inline bool Descriptor(Cursor& in, std::wstring& body, unsigned depth, bool list = false) {
    if (depth > 16) TooLarge();
    if (!list) {
        in.Take(in.Number(4) * 2); // Descriptor name.
        DescriptorId(in);
    }
    const auto count = in.Number(4);
    if (count > 65536) TooLarge();
    for (uint64_t i = 0; i < count; ++i) {
        const auto id = list ? std::string{} : DescriptorId(in);
        const auto type = in.Bytes(4);
        if (!depth && id == "Txt " && type == "TEXT") {
            Append(body, Unicode(in));
            return true;
        }
        if (type == "TEXT") in.Take(in.Number(4) * 2);
        else if (type == "enum") { DescriptorId(in); DescriptorId(in); }
        else if (type == "long") in.Take(4);
        else if (type == "doub" || type == "comp" || type == "UnFl") in.Take(8);
        else if (type == "UntF") in.Take(12);
        else if (type == "bool") in.Take(1);
        else if (type == "tdta" || type == "alis" || type == "Pth ") in.Take(in.Number(4));
        else if (type == "Objc" || type == "GlbO" || type == "VlLs") Descriptor(in, body, depth + 1, type == "VlLs");
        else throw ParseError{ERROR_NOT_SUPPORTED};
    }
    return false;
}

inline bool LongKey(std::string_view key) {
    for (const auto* name : {"LMsk", "Lr16", "Lr32", "Layr", "Mt16", "Mt32", "Mtrn",
                             "Alph", "FMsk", "lnk2", "FEid", "FXid", "PxSD"})
        if (key == name) return true;
    return false;
}

inline void Layers(Cursor in, bool psb, std::wstring& body);

inline void TaggedBlocks(Cursor in, bool psb, std::wstring& body, bool global, std::string_view fallback = {}) {
    bool named = false;
    while (in.Remaining()) {
        // Additional layer blocks may be padded to two or four bytes.
        for (int i = 0; i < 3 && in.Remaining() && Cursor(in).Byte() == 0; ++i) in.Take(1);
        if (!in.Remaining()) break;
        const auto sig = in.Bytes(4);
        if (sig != "8BIM" && sig != "8B64") Invalid();
        const auto key = in.Bytes(4);
        auto data = in.Take(in.Number(psb && LongKey(key) ? 8 : 4));
        if (global) {
            if (key == "Lr16" || key == "Lr32" || key == "Layr") Layers(data, psb, body);
        } else if (key == "luni") {
            Append(body, Unicode(data));
            named = true;
        } else if (key == "TySh") {
            if (data.Number(2) != 1) throw ParseError{ERROR_NOT_SUPPORTED};
            data.Take(48); // Transform.
            if (data.Number(2) != 50 || data.Number(4) != 16) throw ParseError{ERROR_NOT_SUPPORTED};
            if (!Descriptor(data, body, 0)) Invalid();
        }
    }
    if (!named && !fallback.empty()) Append(body, Decode(fallback, CP_MACCP));
}

inline void Layers(Cursor in, bool psb, std::wstring& body) {
    if (!in.Remaining()) return;
    const auto count = std::abs(static_cast<int>(static_cast<int16_t>(in.Number(2))));
    uint64_t pixels = 0;
    for (int i = 0; i < count; ++i) {
        in.Take(16); // Bounds.
        const auto channels = in.Number(2);
        if (channels > 56) Invalid();
        for (uint64_t j = 0; j < channels; ++j) {
            in.Take(2);
            const auto size = in.Number(psb ? 8 : 4);
            if (size > in.Remaining()) Invalid();
            pixels += size;
        }
        if (in.Bytes(4) != "8BIM") Invalid();
        in.Take(8); // Blend mode, opacity, clipping, flags, padding.
        auto extra = in.Take(in.Number(4));
        extra.Take(extra.Number(4)); // Mask.
        extra.Take(extra.Number(4)); // Blending ranges.
        const auto name = extra.Bytes(extra.Byte());
        extra.Take((3 - name.size() % 4) % 4);
        TaggedBlocks(extra, psb, body, false, name);
    }
    in.Take(pixels);
}

inline bool XmpProperty(IXmlReader* xml) {
    const wchar_t *name = nullptr, *ns = nullptr;
    UINT name_length = 0, ns_length = 0;
    if (FAILED(xml->GetLocalName(&name, &name_length)) ||
        FAILED(xml->GetNamespaceUri(&ns, &ns_length))) Invalid();
    if (!name_length || !ns_length) return false;
    const std::wstring_view key(name, name_length), uri(ns, ns_length);
    if (uri == L"http://purl.org/dc/elements/1.1/")
        return key == L"title" || key == L"creator" || key == L"description" ||
               key == L"subject" || key == L"rights";
    if (uri == L"http://ns.adobe.com/photoshop/1.0/")
        return key == L"Headline" || key == L"CaptionWriter" || key == L"Credit" || key == L"City" ||
               key == L"State" || key == L"Country" || key == L"Instructions" || key == L"Source";
    return false;
}

inline void Xmp(Cursor in, std::wstring& body) {
    using Microsoft::WRL::ComPtr;
    const auto packet = in.Bytes(in.Remaining());
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(packet.data()), static_cast<UINT>(packet.size())));
    if (!stream) throw std::bad_alloc{};
    ComPtr<IXmlReader> reader;
    if (FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_MaxElementDepth, 64)) ||
        FAILED(reader->SetInput(stream.Get()))) Invalid();
    const auto add = [&] {
        const wchar_t* value = nullptr;
        UINT count = 0;
        if (FAILED(reader->GetValue(&value, &count))) Invalid();
        if (count) Append(body, {value, count});
    };
    XmlNodeType type{};
    HRESULT hr;
    UINT selected = 0;
    while ((hr = reader->Read(&type)) == S_OK) {
        if (type == XmlNodeType_Element) {
            if (!selected && XmpProperty(reader.Get()) && !reader->IsEmptyElement()) {
                UINT depth = 0;
                if (FAILED(reader->GetDepth(&depth))) Invalid();
                selected = depth + 1;
            }
            if (reader->MoveToFirstAttribute() == S_OK) {
                do {
                    if (XmpProperty(reader.Get())) add();
                } while (reader->MoveToNextAttribute() == S_OK);
                reader->MoveToElement();
            }
        } else if (selected && type == XmlNodeType_EndElement) {
            UINT depth = 0;
            if (FAILED(reader->GetDepth(&depth))) Invalid();
            if (depth + 1 == selected) selected = 0;
        } else if (selected && (type == XmlNodeType_Text || type == XmlNodeType_CDATA)) add();
    }
    if (FAILED(hr)) Invalid();
}

inline void Photoshop(Cursor in, std::wstring& body) {
    if (in.Bytes(4) != "8BPS") Invalid();
    const auto version = in.Number(2);
    if (version != 1 && version != 2) Invalid();
    const bool psb = version == 2;
    if (in.Number(6)) Invalid();
    const auto channels = in.Number(2), height = in.Number(4), width = in.Number(4), depth = in.Number(2);
    if (!channels || channels > 56 || !width || !height || (std::max)(width, height) > (psb ? 300000u : 30000u) ||
        (depth != 1 && depth != 8 && depth != 16 && depth != 32)) Invalid();
    in.Take(2); // Color mode.
    in.Take(in.Number(4));
    auto resources = in.Take(in.Number(4));
    while (resources.Remaining()) {
        const auto signature = resources.Bytes(4);
        const auto id = resources.Number(2);
        const auto length = resources.Byte();
        resources.Take(length + ((length + 1u) & 1u));
        const auto size = resources.Number(4);
        auto data = resources.Take(size);
        resources.Take(size & 1);
        if (signature == "8BIM" && id == 1060 && size) Xmp(data, body);
    }
    auto masks = in.Take(in.Number(psb ? 8 : 4));
    if (masks.Remaining()) {
        Layers(masks.Take(masks.Number(psb ? 8 : 4)), psb, body);
        if (masks.Remaining()) {
            masks.Take(masks.Number(4)); // Global layer mask.
            TaggedBlocks(masks, psb, body, true);
        }
    }
    if (in.Number(2) > 3) Invalid(); // Composite compression. Don't decode pixels.
}

} // namespace detail

inline HRESULT Extract(HANDLE file, const std::wstring& path, std::wstring_view ext, std::wstring& body,
                       uint32_t drawing_mode = 0) {
    body.clear();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) return HRESULT_FROM_WIN32(GetLastError());
    const auto bytes = static_cast<uint64_t>(size.QuadPart);
    if (bytes > document::kMaximumFileBytes) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    try {
        detail::Source source{file};
        detail::Cursor in{source, 0, bytes};
        std::wstring text;
        if (ext == L".dxf") detail::Dxf(in, text);
        else if (ext == L".psd" || ext == L".psb") detail::Photoshop(in, text);
        else if (ext == L".dwg") {
            const auto header = in.Bytes(6);
            if (!header.starts_with("AC10") || header.find_first_not_of("0123456789", 4) != std::string::npos)
                detail::Invalid();
            HRESULT hr = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
#ifdef PULSE_SEARCH_ENHANCED
            if (drawing_mode != document::kDrawingFilter) hr = drawing::Extract(file, text);
#endif
            if (hr == HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)) {
                if (drawing_mode == document::kDrawingParser) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
                hr = ExtractOfficeFilter(path, text);
            }
            if (FAILED(hr)) return hr;
            if (text.find_first_not_of(L" \t\r\n\0", 0, 5) == std::wstring::npos)
                return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        } else return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        body.swap(text);
        return S_OK;
    } catch (const detail::ParseError& e) {
        return HRESULT_FROM_WIN32(e.code);
    }
}
} // namespace pulse::index::design
