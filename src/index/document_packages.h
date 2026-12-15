#pragma once

#include <windows.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <xmllite.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../common/preview_extensions.h"
#include "../common/utf8_file.h"
#include "../preview_host/preview_codec_utils.h"
#include "document_protocol.h"

namespace pulse::index::packages {
namespace codec = pulse::preview::codec_utils;
using codec::archive;
using codec::archive_entry;
using View = std::wstring_view;
using Bytes = std::vector<uint8_t>;

inline constexpr HRESULT kInvalid = HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
inline constexpr HRESULT kLimit = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
inline constexpr HRESULT kUnavailable = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
inline constexpr size_t kMemberBytes = 16u << 20;

// A document inside an archive spends the same budgets as its parent.
struct Budget {
    size_t bytes = 64u << 20;
    size_t entries = 4096;
    size_t nodes = 2u << 20;

    bool Charge(size_t size) {
        if (size > bytes) return false;
        bytes -= size;
        return true;
    }
};

template<class Fn>
inline Fn ArchiveProc(const char* name) {
    const auto module = codec::SharedLibArchiveApi().module;
    return module ? std::bit_cast<Fn>(GetProcAddress(module, name)) : nullptr;
}

// Reuse the host's checked handle, including for a remote file. The seekable ZIP
// reader can skip pictures and other large parts without fetching their bytes.
struct Source {
    HANDLE file;
    std::array<uint8_t, 64 * 1024> buffer;

    static int64_t Read(archive*, void* context, const void** bytes) {
        auto& source = *static_cast<Source*>(context);
        *bytes = source.buffer.data();
        DWORD got = 0;
        if (!ReadFile(source.file, source.buffer.data(), static_cast<DWORD>(source.buffer.size()), &got, nullptr))
            return -1;
        return got;
    }

    static int64_t Seek(archive*, void* context, int64_t offset, int origin) {
        LARGE_INTEGER distance{}, position{};
        distance.QuadPart = offset;
        if (!SetFilePointerEx(static_cast<Source*>(context)->file, distance, &position, static_cast<DWORD>(origin)))
            return -1;
        return position.QuadPart;
    }

    HRESULT Open(archive* reader) {
        using Action = int (*)(archive*, void*);
        using OpenFn = int (*)(archive*, void*, Action, decltype(&Read), Action);
        static const auto open = ArchiveProc<OpenFn>("archive_read_open");
        static const auto seek = ArchiveProc<int (*)(archive*, decltype(&Seek))>("archive_read_set_seek_callback");
        if (!open || !seek || seek(reader, Seek) != codec::kArchiveOk) return kUnavailable;
        return open(reader, this, nullptr, Read, nullptr) == codec::kArchiveOk ? S_OK : kInvalid;
    }
};

inline bool SafeName(std::wstring& name) {
    if (name.empty() || name.size() > 4096 || name.find(L':') != View::npos) return false;
    for (auto& ch : name) {
        if (ch < 32) return false;
        if (ch == L'\\') ch = L'/';
    }
    View rest(name);
    for (;;) {
        const size_t slash = rest.find(L'/');
        const auto piece = rest.substr(0, slash);
        if (piece.empty() || piece.back() == L'.' || piece.back() == L' ') return false;
        if (slash == View::npos) return true;
        rest.remove_prefix(slash + 1);
    }
}

inline bool Append(std::wstring& body, View text) {
    if (text.size() > document::kMaximumTextChars - body.size()) return false;
    body.append(text);
    return true;
}

inline bool Break(std::wstring& body) {
    return body.empty() || body.back() == L'\n' || Append(body, L"\n");
}

inline bool DecodeText(const Bytes& data, std::wstring& text) {
    if (data.size() >= 2 && ((data[0] == 0xff && data[1] == 0xfe) ||
                             (data[0] == 0xfe && data[1] == 0xff))) {
        if (data.size() % 2) return false;
        const size_t low = data[0] == 0xff ? 0 : 1;
        text.reserve(data.size() / 2);
        for (size_t i = 2; i < data.size(); i += 2)
            text.push_back(static_cast<wchar_t>(data[i + low] | (data[i + 1 - low] << 8)));
        if (!text.empty() && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)) return false;
    } else if (!DecodeUtf8Bytes(data, text)) return false;
    return std::none_of(text.begin(), text.end(), [](wchar_t ch) {
        return ch < 32 && ch != L'\t' && ch != L'\r' && ch != L'\n' && ch != L'\f';
    });
}

enum class Format { Archive, OpenDocument, Book, Ofd, Word, Sheet, Slides, Plain, Ignore };

inline Format Classify(View ext) {
    if (ext == L".zip" || ext == L".rar" || ext == L".7z") return Format::Archive;
    if (ext == L".odt" || ext == L".ods" || ext == L".odp") return Format::OpenDocument;
    if (ext == L".epub") return Format::Book;
    if (ext == L".ofd") return Format::Ofd;
    if (ext == L".docx") return Format::Word;
    if (ext == L".xlsx") return Format::Sheet;
    if (ext == L".pptx") return Format::Slides;
    return preview::IsTextExtension(ext) ? Format::Plain : Format::Ignore;
}

inline bool IsPart(Format format, View name) {
    switch (format) {
    case Format::OpenDocument: return name == L"content.xml";
    case Format::Book:
        return !name.starts_with(L"meta-inf/") &&
            (name.ends_with(L".xhtml") || name.ends_with(L".html") || name.ends_with(L".htm"));
    case Format::Ofd: return name.ends_with(L"/content.xml") || name == L"content.xml";
    case Format::Word: return name == L"word/document.xml";
    case Format::Sheet:
        return name == L"xl/sharedstrings.xml" || (name.starts_with(L"xl/worksheets/") && name.ends_with(L".xml"));
    case Format::Slides: return name.starts_with(L"ppt/slides/slide") && name.ends_with(L".xml");
    default: return false;
    }
}

// Drop HTML5 and legacy XHTML declarations without resolving their URLs.
// Leave any internal subset in place so XmlLite's DTD prohibition rejects it.
inline void PrepareXhtml(Bytes& bytes) {
    constexpr std::string_view declaration = "<!DOCTYPE html";
    const std::string_view input(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const size_t pos = input.find(declaration);
    if (pos != std::string_view::npos && pos < input.find("<html")) {
        const size_t start = pos + declaration.size();
        const auto end = input.find_first_of("[]<>", start);
        if (end != std::string_view::npos && input[end] == '>' && end - pos <= 1024) {
            auto tail = input.substr(start, end - start);
            while (!tail.empty() && tail.front() <= ' ') tail.remove_prefix(1);
            if (tail.empty() || tail.starts_with("PUBLIC ") || tail.starts_with("SYSTEM "))
                std::fill_n(bytes.data() + pos, end - pos + 1, static_cast<uint8_t>(' '));
        }
    }
    for (size_t i = input.find("&nbsp;"); i != std::string_view::npos; i = input.find("&nbsp;", i + 6))
        std::copy_n("&#160;", 6, bytes.data() + i);
}

inline HRESULT ParsePart(Format format, Bytes& data, Budget& budget, std::wstring& output) {
    if (format == Format::Book) PrepareXhtml(data);
    codec::XmlLiteReader xml;
    if (!xml.Open(data.data(), data.size(), 128)) return kInvalid;
    struct State {
        bool body = false, text = false, hidden = false, shared = false;
    };
    std::array<State, 129> stack{};
    size_t depth = 0;
    XmlNodeType type{};
    HRESULT hr;
    while ((hr = xml.Read(type)) == S_OK) {
        if (!budget.nodes) return kLimit;
        --budget.nodes;
        const auto& current = stack[depth];
        if (type == XmlNodeType_Text || type == XmlNodeType_CDATA || type == XmlNodeType_Whitespace) {
            if (current.text && !current.hidden && !Append(output, xml.Value())) return kLimit;
            continue;
        }
        if (type != XmlNodeType_Element && type != XmlNodeType_EndElement) continue;
        const auto name = xml.LocalNameView();
        if (type == XmlNodeType_EndElement) {
            if (!depth) return kInvalid;
            --depth;
            if ((name == L"p" || name == L"h" || name == L"TextObject" || name == L"c" || name == L"si" ||
                 (format == Format::Book && preview::IsOneOf(name, {
                     L"li", L"div", L"td", L"th", L"section", L"h1", L"h2", L"h3", L"h4", L"h5", L"h6"}))) &&
                !Break(output)) return kLimit;
            continue;
        }
        if (!depth && ((format == Format::OpenDocument && name != L"document-content") ||
                       (format == Format::Book && name != L"html") ||
                       (format == Format::Ofd && name != L"Page"))) return kInvalid;
        State next = current;
        switch (format) {
        case Format::OpenDocument:
            if (name == L"body") next.body = true;
            if (next.body && (name == L"p" || name == L"h")) next.text = true;
            if (current.text && name == L"s" && !Append(output, L" ")) return kLimit;
            if (current.text && name == L"tab" && !Append(output, L"\t")) return kLimit;
            if (current.text && name == L"line-break" && !Break(output)) return kLimit;
            if (name == L"binary-data" || name == L"tracked-changes" || name == L"hidden-text") next.hidden = true;
            break;
        case Format::Book: {
            if (name == L"body") next.text = true;
            if (name == L"style" || name == L"script" || name == L"template") next.hidden = true;
            if (name == L"br" && !Break(output)) return kLimit;
            std::wstring value;
            if (next.text && !next.hidden && (xml.Attribute(L"hidden", nullptr, value) ||
                xml.Attribute(L"aria-hidden") == L"true")) next.hidden = true;
            break;
        }
        case Format::Ofd:
            next.text = name == L"TextCode";
            if (name == L"TextObject" && xml.Attribute(L"Visible") == L"false") next.hidden = true;
            break;
        case Format::Sheet:
            if (name == L"c") next.shared = xml.Attribute(L"t") == L"s";
            else if (name == L"rPh") next.hidden = true;
            else next.text = name == L"t" || (name == L"v" && !current.shared);
            break;
        case Format::Word:
        case Format::Slides:
            if ((name == L"tab" || name == L"br" || name == L"cr") && !Break(output)) return kLimit;
            next.text = name == L"t";
            break;
        default: return kInvalid;
        }
        if (!xml.IsEmpty()) {
            if (depth + 1 == stack.size()) return kLimit;
            stack[++depth] = next;
        }
    }
    return hr == S_FALSE && !depth ? S_OK : kInvalid;
}

inline HRESULT ReadMember(archive* reader, size_t size, Bytes& data) {
    if (size > kMemberBytes) return kLimit;
    data.resize(size);
    const auto& api = codec::SharedLibArchiveApi();
    size_t done = 0;
    while (done < size) {
        const auto got = api.read_data(reader, data.data() + done, size - done);
        if (got <= 0 || static_cast<size_t>(got) > size - done) return kInvalid;
        done += static_cast<size_t>(got);
    }
    // Require a clean EOF (including the CRC check), even at the declared size.
    uint8_t extra;
    return api.read_data(reader, &extra, 1) == 0 ? S_OK : kInvalid;
}

inline HRESULT ReadPackage(Source* source, const Bytes* embedded, View ext, Budget& budget, std::wstring& body) {
    const auto& api = codec::SharedLibArchiveApi();
    if (!api.ready_zip || !api.filetype || !api.is_encrypted) return kUnavailable;
    using Enable = int (*)(archive*);
    static const auto seven = ArchiveProc<Enable>("archive_read_support_format_7zip");
    static const auto rar = ArchiveProc<Enable>("archive_read_support_format_rar");
    static const auto rar5 = ArchiveProc<Enable>("archive_read_support_format_rar5");
    static const auto hardlink = ArchiveProc<const wchar_t* (*)(archive_entry*)>("archive_entry_hardlink_w");
    static const auto memory = ArchiveProc<int (*)(archive*, const void*, size_t)>("archive_read_open_memory");
    if (!hardlink) return kUnavailable;
    std::unique_ptr<archive, decltype(api.read_free)> reader(api.read_new(), api.read_free);
    if (!reader) return E_OUTOFMEMORY;
    const Format format = Classify(ext);
    const bool listing = format == Format::Archive;
    if (ext == L".rar") {
        const bool v4 = rar && rar(reader.get()) == codec::kArchiveOk;
        const bool v5 = rar5 && rar5(reader.get()) == codec::kArchiveOk;
        if (!v4 && !v5) return kUnavailable;
    } else {
        const auto enable = ext == L".7z" ? seven : api.support_format_zip_seekable;
        if (!enable || enable(reader.get()) != codec::kArchiveOk) return kUnavailable;
    }
    if (source) {
        const HRESULT hr = source->Open(reader.get());
        if (FAILED(hr)) return hr;
    } else {
        if (!memory || !embedded || listing) return kUnavailable;
        if (memory(reader.get(), embedded->data(), embedded->size()) != codec::kArchiveOk) return kInvalid;
    }
    const bool may_be_solid = ext == L".rar" || ext == L".7z";
    for (;;) {
        archive_entry* entry = nullptr;
        const auto result = api.next_header(reader.get(), &entry);
        if (result == codec::kArchiveEof) break;
        if (result != codec::kArchiveOk || !entry) return kInvalid;
        if (!budget.entries) return kLimit;
        --budget.entries;
        if (api.filetype(entry) != 0100000 || hardlink(entry)) continue;
        if (!api.size_is_set(entry) || api.entry_size(entry) < 0) return kInvalid;
        const auto size = static_cast<size_t>(api.entry_size(entry));
        // Skipping a member of a solid stream can still inflate all its data.
        if (may_be_solid && !budget.Charge(size)) return kLimit;
        auto name = codec::DecodeArchiveEntryNameWide(api, entry);
        if (!SafeName(name)) continue;
        if (listing && (!Append(body, name) || !Break(body))) return kLimit;
        for (auto& ch : name)
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        const size_t dot = name.rfind(L'.');
        const View inner_ext = dot == View::npos ? View{} : View(name).substr(dot);
        const auto member = Classify(inner_ext);
        if (listing) {
            // Only known document packages can enter the inner ZIP reader.
            // Archive-in-archive is always a filename, never a recursive scan.
            if (member == Format::Archive || member == Format::Ignore || api.is_encrypted(entry)) continue;
        } else {
            if (!IsPart(format, name)) continue;
            if (api.is_encrypted(entry)) return E_ACCESSDENIED;
        }
        if (!size) continue;
        if (!may_be_solid && !budget.Charge(size)) return kLimit;
        Bytes data;
        HRESULT hr = ReadMember(reader.get(), size, data);
        if (FAILED(hr)) return hr;
        std::wstring text;
        if (!listing) hr = ParsePart(format, data, budget, text);
        else if (member == Format::Plain) {
            if (!DecodeText(data, text)) continue;
        } else hr = ReadPackage(nullptr, &data, inner_ext, budget, text);
        if (FAILED(hr)) {
            if (!listing || hr == kLimit) return hr;
            continue; // An unreadable inner document still has a real filename.
        }
        if (!Append(body, text) || !Break(body)) return kLimit;
    }
    return body.find_first_not_of(L" \n\r\t") == View::npos ? kUnavailable : S_OK;
}

inline HRESULT Extract(HANDLE file, const std::wstring&, View ext, std::wstring& body) {
    body.clear();
    Budget budget;
    Source source{file, {}};
    const HRESULT hr = ReadPackage(&source, nullptr, ext, budget, body);
    if (FAILED(hr)) body.clear();
    return hr;
}

} // namespace pulse::index::packages
