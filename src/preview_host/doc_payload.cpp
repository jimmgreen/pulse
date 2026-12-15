// doc_payload.cpp — see doc_payload.h.
#include "doc_payload.h"
#include "doc_payload_race_test_hook.h"
#include "preview_codec_utils.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <system_error>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace pulse::preview {

namespace {

constexpr size_t kMaxImageBytes = 24u * 1024u * 1024u;   // one picture
constexpr size_t kMaxStoredBytes = 96u * 1024u * 1024u;  // one document
constexpr size_t kMaxStoredCount = 400;
constexpr size_t kMaxCanvasBytes = 72u * 1024u * 1024u;

// Locally rendered slides can be regenerated on demand. Reclaim cold files
// instead of rejecting every later page once the document budget is spent.
void PruneCanvases(const std::filesystem::path& dir, const std::wstring& cover) {
    namespace fs = std::filesystem;
    constexpr uintmax_t kSoftBytes = 512u * 1024u * 1024u;
    constexpr size_t kSoftCount = 1024;
    const auto cutoff = fs::file_time_type::clock::now() - std::chrono::minutes(15);
    struct Entry { fs::path path; fs::file_time_type modified; uintmax_t bytes; };
    std::vector<Entry> cold;
    uintmax_t total = 0;
    size_t count = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (name.size() != 27 || !name.starts_with(L"canvas-") || !name.ends_with(L".png") ||
            name.find_first_not_of(L"0123456789abcdef", 7) != 23) continue;
        std::error_code err;
        if (!it->is_regular_file(err) || err || it->is_symlink(err) || err) continue;
        const auto bytes = it->file_size(err);
        if (err) continue;
        total += bytes;
        ++count;
        const auto modified = it->last_write_time(err);
        if (!err && modified < cutoff && it->path() != cover && cold.size() < 4096)
            cold.push_back({it->path(), modified, bytes});
    }
    if (total <= kSoftBytes && count <= kSoftCount) return;
    std::sort(cold.begin(), cold.end(), [](const Entry& a, const Entry& b) { return a.modified < b.modified; });
    for (const auto& item : cold) {
        if (total <= kSoftBytes && count <= kSoftCount) break;
        if (fs::last_write_time(item.path, ec) != item.modified || ec || !fs::remove(item.path, ec)) continue;
        total -= item.bytes;
        --count;
    }
}

FILE* OpenImagePartial(const std::filesystem::path& file, std::filesystem::path& partial) {
    static std::atomic<uint64_t> sequence{0};
#ifdef _WIN32
    const auto process = _getpid();
#else
    const auto process = getpid();
#endif
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        partial = file;
        partial += L"." + std::to_wstring(process) + L"." +
            std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".part";
        int descriptor = -1;
#ifdef _WIN32
        const int error = _wsopen_s(&descriptor, partial.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
            _SH_DENYRW, _S_IREAD | _S_IWRITE);
        if (error) { if (error == EEXIST) continue; return nullptr; }
        FILE* stream = _fdopen(descriptor, "wb");
#else
        descriptor = open(partial.c_str(), O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
        if (descriptor < 0) { if (errno == EEXIST) continue; return nullptr; }
        FILE* stream = fdopen(descriptor, "wb");
#endif
        if (stream) return stream;
#ifdef _WIN32
        _close(descriptor);
#else
        close(descriptor);
#endif
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        return nullptr;
    }
    return nullptr;
}

void AppendTarget(std::wstring& out, const std::wstring& target) {
    std::wstring encoded;
    for (wchar_t c : target) {
        if (c == L'%') encoded += L"%25";
        else if (c == L',') encoded += L"%2C";
        else if (c == L';') encoded += L"%3B";
        else encoded += c;
    }
    AppendPayloadField(out, encoded);
}

void AppendRgb(std::wstring& out, uint32_t rgb) {
    if (rgb > 0xffffff) return;
    constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    for (int shift = 20; shift >= 0; shift -= 4) out += kHex[(rgb >> shift) & 15];
}

uint64_t Fnv1a(const unsigned char* data, size_t size) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) { h ^= data[i]; h *= 1099511628211ull; }
    return h;
}

void AppendCodePoint(std::wstring& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) { out += L'\xFFFD'; return; }
    if (cp >= 0x10000) {
        cp -= 0x10000;
        out += static_cast<wchar_t>(0xD800 + (cp >> 10));
        out += static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
    } else {
        out += static_cast<wchar_t>(cp);
    }
}

}  // namespace

void AppendPayloadField(std::wstring& out, std::wstring_view text) {
    for (wchar_t c : text) {
        if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\n') out += L"\\n";
        else if (c != L'\r') out += c;
    }
}

// ---- DocPayload -------------------------------------------------------------

DocPayload::DocPayload(size_t limit) : limit_(limit) { out_ = L"PULSEMD\t1\n"; }

void DocPayload::Record(const std::wstring& line) {
    if (full_) return;
    if (out_.size() + line.size() + 1 > limit_) { full_ = true; return; }
    out_ += line;
    out_ += L'\n';
}

void DocPayload::Begin(wchar_t kind, std::wstring arg, int quote, int indent, std::wstring marker,
                       int alignment, uint32_t background, size_t span, unsigned vertical_merge) {
    if (open_) End();
    open_ = true;
    kind_ = kind;
    arg_ = std::move(arg);
    quote_ = quote;
    indent_ = indent;
    marker_ = std::move(marker);
    alignment_ = alignment;
    background_ = background;
    span_ = span;
    vertical_merge_ = vertical_merge;
    text_.clear();
    runs_.clear();
}

void DocPayload::Text(std::wstring_view text, unsigned flags, const std::wstring& target,
                      const DocTextStyle& style) {
    if (!open_ || text.empty() || text_truncated_) return;
    size_t count = (std::min)(text.size(), kMaxBlockChars - text_.size());
    if (count < text.size()) {
        text_truncated_ = true;
        if (count && text[count - 1] >= 0xD800 && text[count - 1] <= 0xDBFF) --count;
        if (!count && !text_.empty() && text_.back() >= 0xD800 && text_.back() <= 0xDBFF)
            text_.pop_back();
    }
    text = text.substr(0, count);
    if (text.empty()) return;
    const size_t start = text_.size();
    text_.append(text);
    if (!flags && style.empty()) return;
    if (!runs_.empty() && !(flags & (kDocMath | kDocDisplayMath))) {
        Run& last = runs_.back();
        if (last.flags == flags && last.target == target && last.style == style && last.start + last.length == start) {
            last.length += text.size();
            return;
        }
    }
    runs_.push_back({start, text.size(), flags, target, style});
}

void DocPayload::End(bool keep_empty) {
    if (!open_) return;
    open_ = false;
    if (kind_ != L'c') {
        // Trailing spaces left by collapsed whitespace.
        size_t end = text_.size();
        while (end > 0 && (text_[end - 1] == L' ' || text_[end - 1] == L'\n')) --end;
        text_.resize(end);
        for (Run& run : runs_) {
            if (run.start >= end) run.length = 0;
            else run.length = (std::min)(run.length, end - run.start);
        }
    } else {
        while (!text_.empty() && (text_.back() == L'\n' || text_.back() == L'\r')) text_.pop_back();
    }
    if (text_.empty() && !keep_empty && kind_ != L'r') return;
    std::wstring line = L"B\t";
    line += kind_;
    line += L'\t';
    AppendPayloadField(line, arg_);
    line += L'\t' + std::to_wstring(quote_) + L'\t' + std::to_wstring(indent_) + L'\t' + marker_ + L'\t';
    AppendPayloadField(line, text_);
    line += L'\t';
    for (const Run& run : runs_) {
        if (!run.length) continue;
        line += std::to_wstring(run.start) + L',' + std::to_wstring(run.length) + L',' + std::to_wstring(run.flags);
        if (!run.target.empty() || !run.style.empty()) {
            line += L',';
            AppendTarget(line, run.target);
        }
        if (!run.style.empty()) {
            line += L',';
            AppendRgb(line, run.style.color);
            line += L',';
            AppendRgb(line, run.style.highlight);
            line += L',';
            if (run.style.half_points) line += std::to_wstring(run.style.half_points);
            line += L',';
            AppendTarget(line, run.style.font);
        }
        line += L';';
    }
    if (alignment_ || background_ <= 0xffffff || span_ > 1 || vertical_merge_) {
        line += L'\t' + std::to_wstring(alignment_) + L'\t';
        AppendRgb(line, background_);
        if (span_ > 1 || vertical_merge_) line += L'\t' + std::to_wstring(span_);
        if (vertical_merge_) line += L'\t' + std::to_wstring(vertical_merge_);
    }
    const bool was_full = full_;
    Record(line);
    if (!was_full && !full_) ++blocks_;
}

void DocPayload::Image(const std::wstring& path, const std::wstring& alt, int quote, int indent) {
    if (open_) End();
    const std::wstring label = alt.empty() ? std::wstring(L"image") : alt;
    Begin(L'p', {}, quote, indent);
    Text(label, kDocImage, path);
    End();
}

void DocPayload::Rule() {
    if (open_) End();
    Begin(L'r');
    End(true);
}

void DocPayload::TableBegin(size_t columns, int quote, int indent, const std::vector<int>& grid, bool continue_merge) {
    if (open_) End();
    auto line = L"T\t" + std::to_wstring(columns) + L'\t' + std::to_wstring(quote) + L'\t' + std::to_wstring(indent);
    if (grid.size() == columns && std::all_of(grid.begin(), grid.end(), [](int width) { return width > 0; })) {
        for (size_t i = 0; i < grid.size(); ++i) line += (i ? L',' : L'\t') + std::to_wstring(grid[i]);
    } else if (continue_merge) line += L'\t';
    if (continue_merge) line += L"\tv";
    Record(line);
}

void DocPayload::TableRow(bool page_before, bool repeat_header) {
    if (open_) End(true);
    if (page_before) Record(repeat_header ? L"R\tpage\theader" : L"R\tpage");
    else Record(repeat_header ? L"R\theader" : L"R");
}

void DocPayload::TableEnd() {
    if (open_) End(true);
    Record(L"E");
}

// ---- Image cache ------------------------------------------------------------

namespace {
struct RegisterSheetImageWriter {
    RegisterSheetImageWriter() {
        g_xlsx_image_store = [](PreviewImageCache& cache, const std::vector<unsigned char>& bytes,
                                std::wstring_view extension) { return cache.Store(bytes, extension); };
    }
} register_sheet_image_writer;
}

bool PreviewImageCache::Ready() {
    if (tried_) return !dir_.empty();
    tried_ = true;
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) return false;
    dir /= L"Pulse";
    dir /= L"QuickLook";
    std::filesystem::create_directories(dir, ec);
    if (!std::filesystem::is_directory(dir, ec)) return false;
    dir_ = dir.wstring();
    // Prune pictures of documents looked at more than a day ago.
    const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
    std::vector<std::filesystem::path> old;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_regular_file(e2) && !e2 && it->last_write_time(e2) < cutoff && !e2) old.push_back(it->path());
        if (old.size() > 4000) break;
    }
    for (const auto& p : old) std::filesystem::remove(p, ec);
    return true;
}

std::wstring PreviewImageCache::Store(const std::vector<unsigned char>& bytes, std::wstring_view extension,
                                       bool rendered_canvas) {
    if (bytes.size() < 8 || bytes.size() > (rendered_canvas ? kMaxCanvasBytes : kMaxImageBytes)) return {};
    if (rendered_canvas) {
        constexpr unsigned char png[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
        if (extension != L".png" || !std::equal(png, png + sizeof(png), bytes.begin())) return {};
    } else if (stored_count_ >= kMaxStoredCount || stored_bytes_ + bytes.size() > kMaxStoredBytes) {
        return {};
    }
    if (!Ready()) return {};
    std::wstring ext(extension);
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    for (wchar_t c : ext) if (!(c == L'.' || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9'))) { ext = L".bin"; break; }
    if (ext.size() > 6) ext = L".bin";
    wchar_t name[40];
    swprintf(name, 40, L"%016llx", static_cast<unsigned long long>(Fnv1a(bytes.data(), bytes.size())));
    const std::wstring prefix = rendered_canvas ? L"canvas-" : L"";
    const std::filesystem::path file = std::filesystem::path(dir_) / (prefix + name + ext);
    std::error_code ec;
    const auto modified = std::filesystem::last_write_time(file, ec);
    if (ec) {
        ec.clear();
        // Each writer owns its temporary file; another host can publish the
        // same content without truncating or removing this writer's bytes.
        std::filesystem::path partial;
        FILE* f = OpenImagePartial(file, partial);
        if (!f) return {};
#ifdef PULSE_PREVIEW_IMAGE_CACHE_RACE_TEST
        PreviewImageCacheTestStage(1);
#endif
        const bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        const bool closed = fclose(f) == 0;
        if (!ok || !closed) { std::filesystem::remove(partial, ec); return {}; }
#ifdef PULSE_PREVIEW_IMAGE_CACHE_RACE_TEST
        PreviewImageCacheTestStage(2);
#endif
        std::filesystem::rename(partial, file, ec);
        if (ec) {
            std::filesystem::remove(partial, ec);
            if (!std::filesystem::exists(file, ec)) return {};
        } else if (rendered_canvas) {
            new_canvas_bytes_ += bytes.size();
            ++new_canvas_count_;
        }
    } else {
        // Duplicate drawings share a content-hashed file. Touching a fresh
        // image invalidates earlier anchors and every page using its stamp.
        // Refresh well before the daily prune. Canvases have separate eviction.
        const auto now = std::filesystem::file_time_type::clock::now();
        if (rendered_canvas || modified < now - std::chrono::hours(1))
            std::filesystem::last_write_time(file, now, ec);
    }
    if (rendered_canvas) {
        if (first_canvas_.empty() || new_canvas_bytes_ >= 128u * 1024u * 1024u || new_canvas_count_ >= 128) {
            if (first_canvas_.empty()) first_canvas_ = file.wstring();
            PruneCanvases(dir_, first_canvas_);
            new_canvas_bytes_ = new_canvas_count_ = 0;
        }
    } else {
        stored_bytes_ += bytes.size();
        ++stored_count_;
    }
    return file.wstring();
}

std::wstring PreviewImageCache::StoreBase64(const std::wstring& data, std::wstring_view extension) {
    std::vector<unsigned char> out;
    codec_utils::DecodeBase64ToBytes(std::wstring_view(data), out);
    return Store(out, extension);
}

std::wstring PreviewImageCache::StoreText(const std::wstring& text, std::wstring_view extension) {
    const std::string utf8 = ToUtf8(text);
    return Store(std::vector<unsigned char>(utf8.begin(), utf8.end()), extension);
}

// ---- Text helpers -----------------------------------------------------------

std::string ToUtf8(std::wstring_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (static_cast<uint32_t>(s[i + 1]) - 0xDC00);
            ++i;
        }
        if (c < 0x80) out += static_cast<char>(c);
        else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 63));
            out += static_cast<char>(0x80 | (c & 63));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 63));
            out += static_cast<char>(0x80 | ((c >> 6) & 63));
            out += static_cast<char>(0x80 | (c & 63));
        }
    }
    return out;
}

std::wstring DecodeDocumentText(const std::vector<unsigned char>& b) {
    std::wstring out;
    size_t i = 0;
    if (b.size() >= 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF))) {
        const bool le = b[0] == 0xFF;
        out.reserve(b.size() / 2);
        for (i = 2; i + 1 < b.size(); i += 2)
            out += static_cast<wchar_t>(le ? (b[i] | (b[i + 1] << 8)) : ((b[i] << 8) | b[i + 1]));
        return out;
    }
    if (b.size() >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) i = 3;
    out.reserve(b.size());
    while (i < b.size()) {
        const unsigned c = b[i];
        if (c < 0x80) { out += static_cast<wchar_t>(c); ++i; continue; }
        int len = (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + len > b.size()) { out += L'\xFFFD'; ++i; continue; }
        uint32_t cp = c & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
        bool ok = true;
        for (int k = 1; k < len; ++k) {
            if ((b[i + k] & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (b[i + k] & 0x3F);
        }
        if (!ok) { out += L'\xFFFD'; ++i; continue; }
        AppendCodePoint(out, cp);
        i += len;
    }
    return out;
}

std::wstring DecodeXmlEntities(std::wstring_view s) {
    return codec_utils::DecodeXmlEntitiesCommon(s, false);
}

std::wstring ResolvePartName(std::wstring_view base_dir, std::wstring_view href) {
    std::wstring h(href.substr(0, href.find(L'#')));
    // Percent-decoding (UTF-8 sequences).
    std::vector<unsigned char> bytes;
    bool encoded = false;
    const std::string utf8 = ToUtf8(h);
    for (size_t i = 0; i < utf8.size(); ++i) {
        const auto hexval = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        if (utf8[i] == '%' && i + 2 < utf8.size() && hexval(utf8[i + 1]) >= 0 && hexval(utf8[i + 2]) >= 0) {
            bytes.push_back(static_cast<unsigned char>(hexval(utf8[i + 1]) * 16 + hexval(utf8[i + 2])));
            i += 2;
            encoded = true;
        } else {
            bytes.push_back(static_cast<unsigned char>(utf8[i]));
        }
    }
    if (encoded) h = DecodeDocumentText(bytes);
    std::replace(h.begin(), h.end(), L'\\', L'/');
    std::wstring joined = !h.empty() && h[0] == L'/' ? h.substr(1) : std::wstring(base_dir) + h;
    std::vector<std::wstring> parts;
    size_t start = 0;
    while (start <= joined.size()) {
        size_t slash = joined.find(L'/', start);
        if (slash == std::wstring::npos) slash = joined.size();
        const std::wstring part = joined.substr(start, slash - start);
        if (part == L"..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != L".") parts.push_back(part);
        start = slash + 1;
    }
    std::wstring out;
    for (const auto& p : parts) { if (!out.empty()) out += L'/'; out += p; }
    return out;
}

// ---- XmlPull ----------------------------------------------------------------

XmlPull::Kind XmlPull::Next() {
    while (pos_ < s_.size()) {
        if (s_[pos_] != L'<') {
            const size_t lt = s_.find(L'<', pos_);
            const size_t end = lt == std::wstring_view::npos ? s_.size() : lt;
            text_ = DecodeXmlEntities(s_.substr(pos_, end - pos_));
            pos_ = end;
            return Text;
        }
        if (s_.compare(pos_, 4, L"<!--") == 0) {
            const size_t end = s_.find(L"-->", pos_ + 4);
            pos_ = end == std::wstring_view::npos ? s_.size() : end + 3;
            continue;
        }
        if (s_.compare(pos_, 9, L"<![CDATA[") == 0) {
            const size_t end = s_.find(L"]]>", pos_ + 9);
            const size_t stop = end == std::wstring_view::npos ? s_.size() : end;
            text_.assign(s_.substr(pos_ + 9, stop - pos_ - 9));
            pos_ = end == std::wstring_view::npos ? s_.size() : end + 3;
            return Text;
        }
        if (s_.compare(pos_, 2, L"<?") == 0 || s_.compare(pos_, 2, L"<!") == 0) {
            const size_t end = s_.find(L'>', pos_ + 2);
            pos_ = end == std::wstring_view::npos ? s_.size() : end + 1;
            continue;
        }
        const bool closing = pos_ + 1 < s_.size() && s_[pos_ + 1] == L'/';
        size_t i = pos_ + (closing ? 2 : 1);
        const size_t name_start = i;
        while (i < s_.size() && !std::iswspace(s_[i]) && s_[i] != L'>' && s_[i] != L'/') ++i;
        std::wstring qname(s_.substr(name_start, i - name_start));
        if (qname.empty()) {  // stray '<' in text
            text_ = L"<";
            ++pos_;
            return Text;
        }
        const size_t colon = qname.find(L':');
        name_ = colon == std::wstring::npos ? qname : qname.substr(colon + 1);
        if (html_) for (auto& c : name_) c = static_cast<wchar_t>(std::towlower(c));
        attrs_.clear();
        self_closing_ = false;
        // Attributes.
        while (i < s_.size() && s_[i] != L'>') {
            if (s_[i] == L'/') { self_closing_ = true; ++i; continue; }
            if (std::iswspace(s_[i])) { ++i; continue; }
            const size_t an = i;
            while (i < s_.size() && !std::iswspace(s_[i]) && s_[i] != L'=' && s_[i] != L'>' && s_[i] != L'/') ++i;
            Attribute a;
            a.qualified.assign(s_.substr(an, i - an));
            while (i < s_.size() && std::iswspace(s_[i])) ++i;
            if (i < s_.size() && s_[i] == L'=') {
                ++i;
                while (i < s_.size() && std::iswspace(s_[i])) ++i;
                if (i < s_.size() && (s_[i] == L'"' || s_[i] == L'\'')) {
                    const wchar_t q = s_[i];
                    const size_t close = s_.find(q, i + 1);
                    const size_t stop = close == std::wstring_view::npos ? s_.size() : close;
                    a.value = DecodeXmlEntities(s_.substr(i + 1, stop - i - 1));
                    i = close == std::wstring_view::npos ? s_.size() : close + 1;
                } else {
                    const size_t vs = i;
                    while (i < s_.size() && !std::iswspace(s_[i]) && s_[i] != L'>') ++i;
                    a.value = DecodeXmlEntities(s_.substr(vs, i - vs));
                }
            }
            if (a.qualified.empty()) { ++i; continue; }
            const size_t ac = a.qualified.find(L':');
            a.local = ac == std::wstring::npos ? a.qualified : a.qualified.substr(ac + 1);
            if (html_) for (auto& c : a.local) c = static_cast<wchar_t>(std::towlower(c));
            attrs_.push_back(std::move(a));
        }
        pos_ = i < s_.size() ? i + 1 : s_.size();
        if (closing) return Close;
        if (html_) {
            static constexpr std::wstring_view kVoid[] = {L"br", L"img", L"hr", L"meta", L"link", L"input",
                                                          L"col", L"area", L"base", L"wbr", L"source", L"param"};
            for (auto v : kVoid) if (name_ == v) self_closing_ = true;
            if (!self_closing_ && (name_ == L"script" || name_ == L"style")) {
                const std::wstring close = L"</" + qname;
                size_t end = pos_;
                for (;;) {
                    end = s_.find(L"</", end);
                    if (end == std::wstring_view::npos) break;
                    std::wstring tag(s_.substr(end, close.size()));
                    for (auto& c : tag) c = static_cast<wchar_t>(std::towlower(c));
                    std::wstring want = close;
                    for (auto& c : want) c = static_cast<wchar_t>(std::towlower(c));
                    if (tag == want) break;
                    end += 2;
                }
                if (end == std::wstring_view::npos) { pos_ = s_.size(); }
                else { const size_t gt = s_.find(L'>', end); pos_ = gt == std::wstring_view::npos ? s_.size() : gt + 1; }
                self_closing_ = true;  // content skipped
            }
        }
        return Open;
    }
    return Eof;
}

std::wstring XmlPull::Attr(std::wstring_view local) const {
    for (const auto& a : attrs_) if (a.local == local) return a.value;
    return {};
}

std::wstring XmlPull::QAttr(std::wstring_view qualified) const {
    for (const auto& a : attrs_) if (a.qualified == qualified) return a.value;
    return {};
}

void XmlPull::SkipPropertyTree() {
    if (self_closing_) return;
    // XML forbids literal '<' inside attribute values. Until a comment,
    // CDATA section, PI or nested namesake occurs, scanning tag names is
    // enough. Leave pos_ untouched so the full parser can always replay.
    if (!html_) {
        size_t cursor = pos_;
        while ((cursor = s_.find(L'<', cursor)) != s_.npos) {
            ++cursor;
            if (cursor >= s_.size() || s_[cursor] == L'!' || s_[cursor] == L'?') break;
            const bool closing = s_[cursor] == L'/';
            if (closing) ++cursor;
            const auto start = cursor;
            size_t local = start;
            while (cursor < s_.size()) {
                const auto c = s_[cursor];
                if (c == L'>' || c == L'/' || c <= L' ') break;
                if (c == L':') local = cursor + 1;
                ++cursor;
            }
            if (cursor == start || cursor >= s_.size()) break;
            if (s_.substr(local, cursor - local) != name_) continue;
            if (!closing || s_[cursor] != L'>') break;
            pos_ = cursor + 1;
            attrs_.clear();
            return;
        }
    }
    SkipElement();
}

void XmlPull::SkipElement() {
    if (self_closing_) return;
    const std::wstring target = name_;
    int depth = 1;
    for (;;) {
        const Kind k = Next();
        if (k == Eof) return;
        if (k == Open && !self_closing_ && name_ == target) ++depth;
        else if (k == Close && name_ == target && --depth == 0) return;
    }
}

}  // namespace pulse::preview
