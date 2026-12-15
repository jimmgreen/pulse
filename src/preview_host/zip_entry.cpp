// zip_entry.cpp - see zip_entry.h.
#include "zip_entry.h"
#include "preview_file_stamp.h"
#include "preview_codec_utils.h"
#include "request_cancel.h"
#if PULSE_HAS_RUST_ARCHIVE
#include "pulse_archive.h"
#endif
#include <algorithm>
#include <cstdint>
#include <map>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace pulse::preview {
namespace {

using codec_utils::archive;
using codec_utils::archive_entry;
using codec_utils::kArchiveEof;
using codec_utils::kArchiveOk;
using codec_utils::kArchiveWarn;
using codec_utils::LibArchiveApi;

void SetError(std::wstring* error, const wchar_t* text) {
    if (error) *error = text;
}

char AsciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string NormalizeZipKey(std::string_view name) {
    if (!name.empty() && (name.front() == '/' || name.front() == '\\')) name.remove_prefix(1);
    std::string out;
    out.reserve(name.size());
    for (char c : name) out.push_back(c == '\\' ? '/' : AsciiLower(c));
    return out;
}

bool SameName(std::string_view a, std::string_view b) {
    if (!a.empty() && a.front() == '/') a.remove_prefix(1);
    if (!b.empty() && b.front() == '/') b.remove_prefix(1);
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i] == '\\' ? '/' : a[i];
        char y = b[i] == '\\' ? '/' : b[i];
        if (AsciiLower(x) != AsciiLower(y)) return false;
    }
    return true;
}

struct ZipReader {
    LibArchiveApi& api = codec_utils::SharedLibArchiveApi();
    archive* handle = nullptr;
    ZipReader() = default;
    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;
    ~ZipReader() { if (handle) api.read_free(handle); }
    bool Open(const std::wstring& path) {
        if (!api.ready_zip || !(handle = api.read_new())) return false;
        api.support_format_zip_seekable(handle);
        return api.open_filename_w(handle, path.c_str(), 64 * 1024) == kArchiveOk;
    }
};

bool ReadCurrent(LibArchiveApi& api, archive* a, archive_entry* entry, size_t max_bytes, bool allow_prefix,
                 std::vector<unsigned char>& data, bool* truncated, std::wstring* error) {
    if (api.size_is_set(entry) && api.entry_size(entry) >= 0 &&
        static_cast<uint64_t>(api.entry_size(entry)) > max_bytes && !allow_prefix) {
        SetError(error, L"entry-too-large");
        return false;
    }
    unsigned char buffer[64 * 1024];
    for (;;) {
        const int64_t got = api.read_data(a, buffer, sizeof(buffer));
        if (got == 0) return true;
        if (got < 0) {
            data.clear();
            SetError(error, L"entry-read-failed");
            return false;
        }
        if (data.size() + static_cast<size_t>(got) > max_bytes) {
            if (allow_prefix) {
                data.insert(data.end(), buffer, buffer + (max_bytes - data.size()));
                if (truncated) *truncated = true;
                return true;
            }
            data.clear();
            SetError(error, L"entry-too-large");
            return false;
        }
        data.insert(data.end(), buffer, buffer + got);
    }
}

#if PULSE_HAS_RUST_ARCHIVE
std::string DecodeZipEntryName(const PulseUnzipEntry& entry) {
    if (!entry.name || entry.name_len == 0) return {};
    const std::string_view raw(reinterpret_cast<const char*>(entry.name), entry.name_len);
    if ((entry.flags & PULSE_UNZIP_UTF8) != 0) return std::string(raw);
    bool ascii = true;
    for (unsigned char c : raw) {
        if (c >= 0x80) { ascii = false; break; }
    }
    if (ascii) return std::string(raw);
    const int wn = MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wn <= 0) return std::string(raw);
    std::wstring wide(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), wide.data(), wn);
    const int un = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return std::string(raw);
    std::string utf8(static_cast<size_t>(un), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, utf8.data(), un, nullptr, nullptr);
    return utf8;
}

struct CachedRustZip {
    PulseUnzip* handle = nullptr;
    std::wstring path;
    PreviewFileStamp stamp{};
    ULONGLONG opened_tick = 0;
    std::unordered_map<std::string, size_t> index_by_name;

    ~CachedRustZip() { Clear(); }

    void Clear() noexcept {
        if (handle) {
            pulse_unzip_close(handle);
            handle = nullptr;
        }
        path.clear();
        stamp = {};
        opened_tick = 0;
        index_by_name.clear();
    }

    uint32_t Open(const std::wstring& target_path) {
        const auto cur = ReadPreviewFileStamp(target_path);
        const ULONGLONG now = GetTickCount64();
        if (handle && cur.valid && target_path == path && cur == stamp && (now - opened_tick) < 500u) {
            return 0;
        }
        Clear();
        PulseUnzip* opened = nullptr;
        const uint32_t status = pulse_unzip_open(target_path.c_str(), &opened);
        if (status != 0 || !opened) return status ? status : ERROR_INVALID_DATA;
        const size_t n = pulse_unzip_count(opened);
        index_by_name.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            PulseUnzipEntry entry{};
            if (pulse_unzip_entry(opened, i, &entry) != 0) continue;
            if ((entry.flags & PULSE_UNZIP_DIR) != 0) continue;
            std::string key = NormalizeZipKey(DecodeZipEntryName(entry));
            if (!key.empty()) index_by_name.try_emplace(std::move(key), i);
        }
        handle = opened;
        path = target_path;
        stamp = cur;
        opened_tick = now;
        return 0;
    }

    bool FindIndex(std::string_view name, size_t& index_out) const {
        const auto it = index_by_name.find(NormalizeZipKey(name));
        if (it == index_by_name.end()) return false;
        index_out = it->second;
        return true;
    }
};

CachedRustZip& RustZipCache() noexcept {
    static thread_local CachedRustZip cache;
    return cache;
}

uint32_t AppendRustChunk(void* ctx, const uint8_t* bytes, size_t len) {
    auto* out = static_cast<std::vector<unsigned char>*>(ctx);
    out->insert(out->end(), bytes, bytes + len);
    return 1;
}

enum class RustReadResult { Done, UnsupportedFallback, Failed };

RustReadResult TryReadRustMember(const std::wstring& path, std::string_view name, size_t max_bytes,
                                 bool allow_prefix, std::vector<unsigned char>& data,
                                 bool* truncated, std::wstring* error) {
    auto& cache = RustZipCache();
    const uint32_t open_status = cache.Open(path);
    if (open_status == ERROR_NOT_SUPPORTED) return RustReadResult::UnsupportedFallback;
    if (open_status != 0) {
        SetError(error, L"archive-open-failed");
        return RustReadResult::Failed;
    }
    size_t idx = 0;
    if (!cache.FindIndex(name, idx)) {
        SetError(error, L"entry-not-found");
        return RustReadResult::Failed;
    }
    data.clear();
    uint32_t raw_truncated = 0;
    const uint32_t status = pulse_unzip_read_member(
        cache.handle, idx, max_bytes, allow_prefix ? 1u : 0u,
        &AppendRustChunk, &data, &raw_truncated);
    if (status == 0) {
        if (truncated) *truncated = raw_truncated != 0;
        return RustReadResult::Done;
    }
    data.clear();
    if (status == ERROR_NOT_SUPPORTED) return RustReadResult::UnsupportedFallback;
    if (status == ERROR_INSUFFICIENT_BUFFER) {
        SetError(error, L"entry-too-large");
        return RustReadResult::Failed;
    }
    SetError(error, L"entry-read-failed");
    return RustReadResult::Failed;
}
#endif

// Shared body: with allow_prefix a member larger than max_bytes yields its
// first max_bytes and sets *truncated instead of failing.
bool ReadMember(const std::wstring& path, std::string_view name, size_t max_bytes, bool allow_prefix,
                std::vector<unsigned char>& data, bool* truncated, std::wstring* error) {
    data.clear();
    if (truncated) *truncated = false;
#if PULSE_HAS_RUST_ARCHIVE
    const RustReadResult rr = TryReadRustMember(path, name, max_bytes, allow_prefix, data, truncated, error);
    if (rr == RustReadResult::Done) return true;
    if (rr == RustReadResult::Failed) return false;
#endif
    ZipReader reader;
    auto& api = reader.api;
    if (!reader.Open(path)) {
        SetError(error, api.ready_zip ? L"archive-open-failed" : L"libarchive-unavailable");
        return false;
    }
    auto* a = reader.handle;
    for (;;) {
        archive_entry* entry = nullptr;
        const int r = api.next_header(a, &entry);
        if (r == kArchiveEof) break;
        if (r < kArchiveWarn || !entry) {
            SetError(error, L"entry-read-failed");
            return false;
        }
        if (!SameName(codec_utils::DecodeArchiveEntryNameUtf8(api, entry), name)) continue;
        return ReadCurrent(api, a, entry, max_bytes, allow_prefix, data, truncated, error);
    }
    SetError(error, L"entry-not-found");
    return false;
}

} // namespace

bool VisitZipEntries(const std::wstring& path, const std::vector<std::string>& names, size_t max_bytes,
                     const ZipEntryVisitor& visit) {
    if (names.empty()) return true;
#if PULSE_HAS_RUST_ARCHIVE
    {
        auto& cache = RustZipCache();
        const uint32_t open_status = cache.Open(path);
        if (open_status == 0) {
            std::map<size_t, std::vector<size_t>> ordered;
            bool all_supported = true;
            for (size_t i = 0; i < names.size(); ++i) {
                size_t idx = 0;
                if (!cache.FindIndex(names[i], idx)) {
                    continue;
                }
                PulseUnzipEntry meta{};
                if (pulse_unzip_entry(cache.handle, idx, &meta) != 0 ||
                    (meta.flags & PULSE_UNZIP_SUPPORTED) == 0) {
                    all_supported = false;
                    break;
                }
                ordered[idx].push_back(i);
            }
            if (all_supported) {
                std::vector<unsigned char> data;
                for (const auto& [entry_idx, reqs] : ordered) {
                    data.clear();
                    uint32_t raw_truncated = 0;
                    const uint32_t st = pulse_unzip_read_member(
                        cache.handle, entry_idx, max_bytes, 0u,
                        &AppendRustChunk, &data, &raw_truncated);
                    if (st == ERROR_NOT_SUPPORTED) {
                        all_supported = false;
                        break;
                    }
                    if (st != 0) return false;
                    for (size_t req : reqs) {
                        if (!visit(req, data)) return false;
                    }
                }
                if (all_supported) return true;
            }
        } else if (open_status != ERROR_NOT_SUPPORTED) {
            return false;
        }
    }
#endif
    std::map<std::string, std::vector<size_t>> pending;
    for (size_t i = 0; i < names.size(); ++i) pending[NormalizeZipKey(names[i])].push_back(i);
    ZipReader reader;
    if (!reader.Open(path)) return false;
    std::vector<unsigned char> data;
    while (!pending.empty()) {
        archive_entry* entry = nullptr;
        const int r = reader.api.next_header(reader.handle, &entry);
        if (r == kArchiveEof || r < kArchiveWarn || !entry) return false;
        auto it = pending.find(NormalizeZipKey(codec_utils::DecodeArchiveEntryNameUtf8(reader.api, entry)));
        if (it == pending.end()) continue;
        data.clear();
        if (!ReadCurrent(reader.api, reader.handle, entry, max_bytes, false, data, nullptr, nullptr))
            return false;
        for (size_t i : it->second)
            if (!visit(i, data)) return false;
        pending.erase(it);
    }
    return true;
}

bool ReadZipEntry(const std::wstring& path, std::string_view name, size_t max_bytes,
                  std::vector<unsigned char>& data, std::wstring* error) {
    return ReadMember(path, name, max_bytes, false, data, nullptr, error);
}

bool ReadZipEntryPrefix(const std::wstring& path, std::string_view name, size_t max_bytes,
                        std::vector<unsigned char>& data, bool* truncated, std::wstring* error) {
    return ReadMember(path, name, max_bytes, true, data, truncated, error);
}

struct ZipEntryStreamState {
    bool is_rust = false;
    void* ptr = nullptr;
    std::wstring path;
    std::string entry;
    uint64_t offset = 0;
};

ZipEntryStream::~ZipEntryStream() { Close(); }

ZipEntryStream::ZipEntryStream(ZipEntryStream&& other) noexcept : handle_(other.handle_) {
    other.handle_ = nullptr;
}

ZipEntryStream& ZipEntryStream::operator=(ZipEntryStream&& other) noexcept {
    if (this != &other) {
        Close();
        handle_ = other.handle_;
        other.handle_ = nullptr;
    }
    return *this;
}

void ZipEntryStream::Pause() noexcept {
    auto* state = static_cast<ZipEntryStreamState*>(handle_);
    if (!state || !state->ptr) return;
    if (state->is_rust) {
#if PULSE_HAS_RUST_ARCHIVE
        pulse_unzip_stream_pause(static_cast<PulseUnzipStream*>(state->ptr));
#endif
    } else {
        auto& api = codec_utils::SharedLibArchiveApi();
        if (api.read_free) api.read_free(static_cast<archive*>(state->ptr));
        state->ptr = nullptr;
    }
}

void ZipEntryStream::Close() noexcept {
    if (!handle_) return;
    auto* state = static_cast<ZipEntryStreamState*>(handle_);
    handle_ = nullptr;
    if (state->is_rust) {
#if PULSE_HAS_RUST_ARCHIVE
        if (state->ptr) pulse_unzip_stream_close(static_cast<PulseUnzipStream*>(state->ptr));
#endif
    } else if (state->ptr) {
        LibArchiveApi& api = codec_utils::SharedLibArchiveApi();
        if (api.read_free) api.read_free(static_cast<archive*>(state->ptr));
    }
    delete state;
}

bool ZipEntryStream::Open(const std::wstring& path, std::string_view entry_name) {
    Close();
#if PULSE_HAS_RUST_ARCHIVE
    {
        auto& cache = RustZipCache();
        const uint32_t open_status = cache.Open(path);
        if (open_status == 0) {
            size_t idx = 0;
            if (!cache.FindIndex(entry_name, idx)) return false;
            PulseUnzipStream* rs = nullptr;
            const uint32_t st = pulse_unzip_stream_open(cache.handle, idx, &rs);
            if (st == 0 && rs) {
                handle_ = new ZipEntryStreamState{true, rs, {}, {}, 0};
                return true;
            }
            if (st != ERROR_NOT_SUPPORTED) return false;
        } else if (open_status != ERROR_NOT_SUPPORTED) {
            return false;
        }
    }
#endif
    LibArchiveApi& api = codec_utils::SharedLibArchiveApi();
    if (!api.ready_zip) return false;
    archive* a = api.read_new();
    if (!a) return false;
    api.support_format_zip_seekable(a);
    if (api.open_filename_w(a, path.c_str(), 64 * 1024) != kArchiveOk) {
        api.read_free(a);
        return false;
    }
    for (;;) {
        archive_entry* entry = nullptr;
        const int r = api.next_header(a, &entry);
        if (r == kArchiveEof || r < kArchiveWarn || !entry) {
            api.read_free(a);
            return false;
        }
        if (SameName(codec_utils::DecodeArchiveEntryNameUtf8(api, entry), entry_name)) {
            handle_ = new ZipEntryStreamState{false, a, path, std::string(entry_name), 0};
            return true;
        }
    }
}

bool ZipEntryStream::Read(void* buffer, size_t capacity, size_t& bytes_read) {
    bytes_read = 0;
    if (!handle_ || !buffer || capacity == 0) return false;
    auto* state = static_cast<ZipEntryStreamState*>(handle_);
    if (state->is_rust) {
#if PULSE_HAS_RUST_ARCHIVE
        size_t got = 0;
        if (pulse_unzip_stream_read(static_cast<PulseUnzipStream*>(state->ptr),
                                    static_cast<uint8_t*>(buffer), capacity, &got) != 0) {
            return false;
        }
        bytes_read = got;
        return true;
#else
        return false;
#endif
    }
    LibArchiveApi& api = codec_utils::SharedLibArchiveApi();
    if (!api.read_data) return false;
    if (!state->ptr) {
        // The libarchive fallback has no resumable inflater. Replay just the
        // already consumed prefix if it was necessary to release this reader.
        ZipEntryStream resumed;
        if (!resumed.Open(state->path, state->entry)) return false;
        unsigned char skip[32 * 1024];
        for (uint64_t left = state->offset; left;) {
            if (IsCurrentRequestCancelled()) return false;
            size_t got = 0;
            const auto count = static_cast<size_t>((std::min)(left, uint64_t{sizeof(skip)}));
            if (!resumed.Read(skip, count, got) || !got) return false;
            left -= got;
        }
        *this = std::move(resumed);
        return Read(buffer, capacity, bytes_read);
    }
    const int64_t n = api.read_data(static_cast<archive*>(state->ptr), buffer, capacity);
    if (n < 0) return false;
    bytes_read = static_cast<size_t>(n);
    state->offset += bytes_read;
    return true;
}

namespace {

std::string NormalizeOpcPart(std::string_view base_dir, std::string_view target) {
    if (const size_t hash = target.find('#'); hash != std::string_view::npos) target = target.substr(0, hash);
    while (!target.empty() && (target.front() == ' ' || target.front() == '\t')) target.remove_prefix(1);
    while (!target.empty() && (target.back() == ' ' || target.back() == '\t')) target.remove_suffix(1);
    std::string raw;
    const bool root_relative = !target.empty() && (target.front() == '/' || target.front() == '\\');
    if (!root_relative && !base_dir.empty()) {
        raw.assign(base_dir);
        if (raw.back() != '/' && raw.back() != '\\') raw.push_back('/');
    }
    raw.append(target);
    std::vector<std::string> segs;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && (raw[i] == '/' || raw[i] == '\\')) ++i;
        size_t j = i;
        while (j < raw.size() && raw[j] != '/' && raw[j] != '\\') ++j;
        if (j > i) {
            std::string_view seg(raw.data() + i, j - i);
            if (seg == "..") {
                if (!segs.empty()) segs.pop_back();
            } else if (seg != ".") {
                segs.emplace_back(seg);
            }
        }
        i = j;
    }
    std::string out;
    for (size_t k = 0; k < segs.size(); ++k) {
        if (k) out.push_back('/');
        out += segs[k];
    }
    return out;
}

bool EndsWithInsensitive(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (AsciiLower(s[off + i]) != AsciiLower(suffix[i])) return false;
    }
    return true;
}

std::string ExtractXmlAttr(std::string_view tag, std::string_view attr_name) {
    for (size_t i = 0; i < tag.size();) {
        while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t' || tag[i] == '\r' || tag[i] == '\n')) ++i;
        if (i >= tag.size()) break;
        const size_t name_start = i;
        while (i < tag.size() && tag[i] != '=' && tag[i] != ' ' && tag[i] != '\t' &&
               tag[i] != '\r' && tag[i] != '\n' && tag[i] != '/' && tag[i] != '>') {
            ++i;
        }
        const std::string_view full_name(tag.data() + name_start, i - name_start);
        while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t')) ++i;
        if (i >= tag.size() || tag[i] != '=') {
            if (i == name_start) ++i;
            continue;
        }
        ++i;
        while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t')) ++i;
        if (i >= tag.size()) break;
        std::string_view val;
        if (tag[i] == '"' || tag[i] == '\'') {
            const char q = tag[i++];
            const size_t vstart = i;
            while (i < tag.size() && tag[i] != q) ++i;
            val = tag.substr(vstart, i - vstart);
            if (i < tag.size()) ++i;
        } else {
            const size_t vstart = i;
            while (i < tag.size() && tag[i] != ' ' && tag[i] != '\t' && tag[i] != '>') ++i;
            val = tag.substr(vstart, i - vstart);
        }
        const size_t colon = full_name.rfind(':');
        const std::string_view local = colon == std::string_view::npos ? full_name : full_name.substr(colon + 1);
        if (local.size() == attr_name.size() && EndsWithInsensitive(local, attr_name)) {
            return std::string(val);
        }
    }
    return {};
}

} // namespace

bool FindOpcRelationshipTarget(const std::wstring& path, std::string_view rels_entry,
                               std::string_view base_dir, std::string_view type_suffix,
                               std::string& target_out) {
    target_out.clear();
    std::vector<unsigned char> bytes;
    if (!ReadZipEntry(path, rels_entry, 4u * 1024u * 1024u, bytes, nullptr)) return false;
    std::string_view xml(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t pos = 0;
    while (pos < xml.size()) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos) break;
        const size_t gt = xml.find('>', lt + 1);
        if (gt == std::string_view::npos) break;
        pos = gt + 1;
        const std::string_view tag = xml.substr(lt + 1, gt - lt - 1);
        if (tag.empty() || tag[0] == '/' || tag[0] == '?' || tag[0] == '!') continue;
        size_t sp = 0;
        while (sp < tag.size() && tag[sp] != ' ' && tag[sp] != '\t' && tag[sp] != '\r' &&
               tag[sp] != '\n' && tag[sp] != '/') {
            ++sp;
        }
        std::string_view elem = tag.substr(0, sp);
        if (const size_t colon = elem.rfind(':'); colon != std::string_view::npos) elem.remove_prefix(colon + 1);
        if (!(elem.size() == 12 && EndsWithInsensitive(elem, "Relationship"))) continue;
        const std::string mode = ExtractXmlAttr(tag.substr(sp), "TargetMode");
        if (mode.size() == 8 && EndsWithInsensitive(mode, "external")) continue;
        const std::string type = ExtractXmlAttr(tag.substr(sp), "Type");
        if (!EndsWithInsensitive(type, type_suffix)) continue;
        const std::string target = ExtractXmlAttr(tag.substr(sp), "Target");
        if (target.empty()) continue;
        target_out = NormalizeOpcPart(base_dir, target);
        if (!target_out.empty()) return true;
    }
    return false;
}

WordPackageParts ResolveWordPackageParts(const std::wstring& path) {
    WordPackageParts parts;
    std::string resolved_doc;
    if (FindOpcRelationshipTarget(path, "_rels/.rels", "", "/officeDocument", resolved_doc)) {
        parts.document = std::move(resolved_doc);
    } else {
        std::vector<unsigned char> probe;
        if (!ReadZipEntryPrefix(path, parts.document, 64, probe, nullptr, nullptr) &&
            ReadZipEntryPrefix(path, "word/document2.xml", 64, probe, nullptr, nullptr)) {
            parts.document = "word/document2.xml";
        }
    }
    const size_t slash = parts.document.rfind('/');
    if (slash != std::string::npos) {
        parts.base_dir = parts.document.substr(0, slash + 1);
        parts.rels = parts.base_dir + "_rels/" + parts.document.substr(slash + 1) + ".rels";
    } else {
        parts.base_dir.clear();
        parts.rels = "_rels/" + parts.document + ".rels";
    }
    parts.styles = parts.base_dir + "styles.xml";
    parts.numbering = parts.base_dir + "numbering.xml";
    std::string target;
    if (FindOpcRelationshipTarget(path, parts.rels, parts.base_dir, "/styles", target)) {
        parts.styles = std::move(target);
    }
    if (FindOpcRelationshipTarget(path, parts.rels, parts.base_dir, "/numbering", target)) {
        parts.numbering = std::move(target);
    }
    return parts;
}

} // namespace pulse::preview
