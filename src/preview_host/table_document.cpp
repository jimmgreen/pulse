// table_document.cpp — see table_document.h.
#include "table_document.h"
#include "excel_number.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "rich_preview_serialization.h"
#include "xlsx_parts.h"
#include "xlsx_formula.h"
#include "office_page_cache.h"
#include "xlsx_drawing_stream.h"
#include "utf32_text.h"

#include "zip_entry.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <optional>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::preview {
namespace {

constexpr size_t kMaxCsvBytes = 8u * 1024u * 1024u;
constexpr size_t kCsvStreamThresholdBytes = 512u * 1024u;
constexpr size_t kCsvStreamChunkBytes = 256u * 1024u;
constexpr size_t kXlsxStreamBatchRows = 1000;
constexpr size_t kMaxRows = 5000;
constexpr size_t kMaxColumns = 256;
constexpr size_t kMaxCellChars = 2000;
constexpr size_t kWorkbookCellChars = 32767;
constexpr size_t kMaxSourceChars = 64u * 1024u;
constexpr size_t kMaxXlsxEntryBytes = 48u * 1024u * 1024u;
constexpr ULONGLONG kXlsxBudgetMs = 2500;

struct TableFileStamp {
    uint64_t size = 0;
    uint64_t mtime = 0;
    bool operator==(const TableFileStamp& o) const noexcept { return size == o.size && mtime == o.mtime; }
};

bool GetTableFileStamp(const std::wstring& path, TableFileStamp& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    stamp.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    stamp.mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                  data.ftLastWriteTime.dwLowDateTime;
    return true;
}

using Row = std::vector<std::wstring>;
struct MergeRange {
    size_t r0 = 0, c0 = 0, r1 = 0, c1 = 0;
};
struct CellExtra {
    size_t row = 0, col = 0;
    unsigned text_color = 0;
    uint8_t align = 0;  // 0=auto, 1=left, 2=center, 3=right
};
struct SheetExtras {
    std::vector<MergeRange> merges;
    std::vector<std::pair<size_t, unsigned>> col_widths;  // col -> width in 0.1 chars
    std::vector<CellExtra> cell_attrs;
    std::wstring xlsx_formats;  // Y format definitions, B cell ranges and D row heights
    std::wstring xlsx_overlay;  // sheet-absolute drawing and conditional records
    OfficePageCache::Assets assets;
    size_t frozen_rows = 0, frozen_cols = 0;
};
inline size_t SafePrefix(std::wstring_view text, size_t limit) noexcept {
    return rich_serialization::SafePrefix(text, limit);
}

void AppendEscaped(std::wstring& out, std::wstring_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'\x0001') out += L"\\B";  // bold marker (XLSX)
        else if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\n') out += L"\\n";
        else if (c == L'\r') {
            if (i + 1 == text.size() || text[i + 1] != L'\n') out += L"\\n";
        }
        else out += c;
    }
}

// Appends one sheet; rows that would push the payload past `budget` characters
// are dropped and the sheet is marked truncated.
bool AppendSheet(std::wstring& out, const wchar_t* kind, std::wstring_view name,
                 const std::vector<Row>& rows, size_t columns, bool truncated,
                 std::wstring_view detail, bool header, size_t budget,
                 const SheetExtras* extras = nullptr) {
    std::wstring body;
    if (extras) {
        if (extras->frozen_rows || extras->frozen_cols) {
            body += L"Z\t" + std::to_wstring(extras->frozen_rows) + L'\t' +
                    std::to_wstring(extras->frozen_cols) + L'\n';
        }
        for (const auto& [col, tenths] : extras->col_widths) {
            if (col < columns && tenths > 0 && out.size() + body.size() + 512 <= budget)
                body += L"C\t" + std::to_wstring(col) + L'\t' + std::to_wstring(tenths) + L'\n';
        }
    }
    size_t written = 0;
    for (const Row& row : rows) {
        const size_t mark = body.size();
        body += L'R';
        for (size_t c = 0; c < columns; ++c) {
            body += L'\t';
            if (c < row.size()) {
                const std::wstring_view cell(row[c]);
                AppendEscaped(body, std::wstring_view(kind) == L"xlsx" && cell.size() >= 9 && cell[0] == L'\x0002' ? cell.substr(9) : cell);
            }
        }
        body += L'\n';
        for (size_t c = 0; c < row.size(); ++c) {
            if (std::wstring_view(kind) == L"xlsx" && row[c].size() >= 9 && row[c][0] == L'\x0002')
                body += L"F\t" + std::to_wstring(written) + L"\t" + std::to_wstring(c) + L"\t" + row[c].substr(1, 8) + L"\n";
        }
        if (out.size() + body.size() + 512 > budget) { body.resize(mark); truncated = true; break; }
        ++written;
    }
    // The parser has already budgeted the overlay. Optional merge and legacy
    // style records must not displace an entire sheet's drawing anchors.
    const size_t overlay_size = extras ? extras->xlsx_overlay.size() : 0;
    const size_t style_budget = budget > overlay_size ? budget - overlay_size : 0;
    if (extras && written > 0) {
        body += extras->xlsx_formats;
        for (const auto& m : extras->merges) {
            if (m.r0 >= written || m.c0 >= columns) continue;
            const size_t r1 = (std::min)(m.r1, written - 1);
            const size_t c1 = (std::min)(m.c1, columns - 1);
            if (r1 <= m.r0 && c1 <= m.c0) continue;
            std::wstring rec = L"M\t" + std::to_wstring(m.r0) + L'\t' + std::to_wstring(m.c0) +
                               L'\t' + std::to_wstring(r1) + L'\t' + std::to_wstring(c1) + L'\n';
            if (out.size() + body.size() + rec.size() + 256 > style_budget) break;
            body += rec;
        }
        for (const auto& attr : extras->cell_attrs) {
            if (attr.row >= written || attr.col >= columns) continue;
            if (attr.text_color) {
                wchar_t color[16];
                swprintf_s(color, L"%08X", attr.text_color);
                std::wstring rec = L"K\t" + std::to_wstring(attr.row) + L'\t' +
                                   std::to_wstring(attr.col) + L'\t' + color + L'\n';
                if (out.size() + body.size() + rec.size() + 256 > style_budget) break;
                body += rec;
            }
            if (attr.align) {
                std::wstring rec = L"A\t" + std::to_wstring(attr.row) + L'\t' +
                                   std::to_wstring(attr.col) + L'\t' + std::to_wstring(attr.align) + L'\n';
                if (out.size() + body.size() + rec.size() + 256 > style_budget) break;
                body += rec;
            }
        }
    }
    if (extras && out.size() + body.size() + extras->xlsx_overlay.size() + 256 <= budget)
        body += extras->xlsx_overlay;
    out += L"S\t";
    out += kind;
    out += L'\t';
    AppendEscaped(out, name);
    out += L'\t' + std::to_wstring(columns) + L'\t' + std::to_wstring(written) + L'\t' +
           (truncated ? L"1" : L"0") + L'\t';
    AppendEscaped(out, detail);
    out += header ? L"\t1\n" : L"\t0\n";
    out += body;
    return truncated;
}

bool DecodeBytes(std::vector<char>& bytes, bool cut, std::wstring& text,
                 ipc::PreviewTextEncoding& encoding) {
    encoding = ipc::PreviewTextEncoding::Utf8;
    const std::span<const uint8_t> raw_bytes(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    const auto utf32 = Utf32Bom(raw_bytes);
    if (utf32 != ipc::PreviewTextEncoding::Unknown) {
        encoding = utf32;
        AppendUtf32(raw_bytes, utf32, cut, text);
        return true;
    }
    size_t offset = 0;
    if (bytes.size() >= 2 && static_cast<uint8_t>(bytes[0]) == 0xFF &&
        static_cast<uint8_t>(bytes[1]) == 0xFE) {
        encoding = ipc::PreviewTextEncoding::Utf16Le;
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            text.push_back(static_cast<wchar_t>(static_cast<uint8_t>(bytes[i]) |
                                                (static_cast<uint8_t>(bytes[i + 1]) << 8)));
        return true;
    }
    if (bytes.size() >= 2 && static_cast<uint8_t>(bytes[0]) == 0xFE &&
        static_cast<uint8_t>(bytes[1]) == 0xFF) {
        encoding = ipc::PreviewTextEncoding::Utf16Be;
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            text.push_back(static_cast<wchar_t>((static_cast<uint8_t>(bytes[i]) << 8) |
                                                static_cast<uint8_t>(bytes[i + 1])));
        return true;
    }
    if (bytes.size() >= 3 && static_cast<uint8_t>(bytes[0]) == 0xEF &&
        static_cast<uint8_t>(bytes[1]) == 0xBB && static_cast<uint8_t>(bytes[2]) == 0xBF) {
        offset = 3;
        encoding = ipc::PreviewTextEncoding::Utf8Bom;
    }
    size_t size = bytes.size();
    if (cut) {
        // A partial read may end inside a multi-byte sequence: stop at the last line.
        while (size > offset && bytes[size - 1] != '\n' && bytes[size - 1] != '\r') --size;
    }
    const char* raw = bytes.data() + offset;
    const int raw_size = static_cast<int>(size - offset);
    if (raw_size <= 0) return true;
    UINT code_page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int chars = MultiByteToWideChar(code_page, flags, raw, raw_size, nullptr, 0);
    if (chars <= 0) {
        code_page = CP_ACP;
        flags = 0;
        encoding = ipc::PreviewTextEncoding::Ansi;
        chars = MultiByteToWideChar(code_page, flags, raw, raw_size, nullptr, 0);
    }
    if (chars <= 0) return false;
    text.resize(static_cast<size_t>(chars));
    MultiByteToWideChar(code_page, flags, raw, raw_size, text.data(), chars);
    return true;
}

inline wchar_t DetectDelimiter(std::wstring_view text, std::wstring_view extension) {
    return rich_serialization::DetectTableDelimiter(text, extension);
}

inline bool ParseCsv(std::wstring_view text, wchar_t delimiter, std::vector<Row>& rows,
                     size_t& columns, bool& truncated) {
    return rich_serialization::ParseDelimitedTable(text, delimiter, kMaxRows, kMaxColumns, kMaxCellChars,
                                                   rows, columns, truncated);
}

inline bool GuessHeader(const std::vector<Row>& rows) noexcept {
    return rich_serialization::GuessTableHeader(rows);
}

// --------------------------------------------------------------- XLSX ----

// Reads one package part (UTF-8 XML); a part larger than the cap keeps its
// start and sets *cut.
bool ReadPart(const std::wstring& path, std::string_view name, std::string& out, bool* cut,
              uint64_t& total) {
    std::vector<unsigned char> bytes;
    bool truncated = false;
    if (!ReadZipEntryPrefix(path, name, kMaxXlsxEntryBytes, bytes, &truncated, nullptr)) return false;
    total += bytes.size();
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (cut) *cut = truncated;
    return true;
}

// Minimal pull parser for the well-formed XML inside OOXML packages.
class XmlReader {
public:
    explicit XmlReader(std::string_view xml) : s_(xml) {}
    size_t position() const noexcept { return pos_; }
    void Rebind(std::string_view xml, size_t pos) noexcept {
        s_ = xml;
        pos_ = pos;
    }
    enum class Kind { Open, Close, Text, End };
    // Advances to the next element or text node. Self-closing elements report
    // Open with self_closing() true and no matching Close.
    Kind Next() {
        attrs_.clear();
        cdata_ = false;
        self_closing_ = false;
        while (pos_ < s_.size()) {
            if (s_[pos_] != '<') {
                const size_t end = s_.find('<', pos_);
                text_ = s_.substr(pos_, end == std::string_view::npos ? s_.size() - pos_ : end - pos_);
                pos_ = end == std::string_view::npos ? s_.size() : end;
                return Kind::Text;
            }
            if (s_.compare(pos_, 4, "<!--") == 0) { Skip("-->"); continue; }
            if (s_.compare(pos_, 9, "<![CDATA[") == 0) {
                const size_t end = s_.find("]]>", pos_ + 9);
                text_ = s_.substr(pos_ + 9, (end == std::string_view::npos ? s_.size() : end) - pos_ - 9);
                pos_ = end == std::string_view::npos ? s_.size() : end + 3;
                cdata_ = true;
                return Kind::Text;
            }
            if (s_.compare(pos_, 2, "<?") == 0 || s_.compare(pos_, 2, "<!") == 0) { Skip(">"); continue; }
            const bool close = pos_ + 1 < s_.size() && s_[pos_ + 1] == '/';
            size_t i = pos_ + (close ? 2 : 1);
            const size_t name_start = i;
            while (i < s_.size() && !IsSpace(s_[i]) && s_[i] != '>' && s_[i] != '/') ++i;
            name_ = LocalName(s_.substr(name_start, i - name_start));
            if (close) {
                const size_t end = s_.find('>', i);
                pos_ = end == std::string_view::npos ? s_.size() : end + 1;
                return Kind::Close;
            }
            // Attributes.
            while (i < s_.size()) {
                while (i < s_.size() && IsSpace(s_[i])) ++i;
                if (i >= s_.size()) break;
                if (s_[i] == '>') { ++i; break; }
                if (s_[i] == '/') { self_closing_ = true; ++i; continue; }
                const size_t key_start = i;
                while (i < s_.size() && s_[i] != '=' && !IsSpace(s_[i]) && s_[i] != '>') ++i;
                const std::string_view key = LocalName(s_.substr(key_start, i - key_start));
                while (i < s_.size() && (IsSpace(s_[i]) || s_[i] == '=')) ++i;
                if (i < s_.size() && (s_[i] == '"' || s_[i] == '\'')) {
                    const char q = s_[i++];
                    const size_t value_start = i;
                    while (i < s_.size() && s_[i] != q) ++i;
                    attrs_.push_back({key, s_.substr(value_start, i - value_start)});
                    if (i < s_.size()) ++i;
                }
            }
            pos_ = i;
            return Kind::Open;
        }
        return Kind::End;
    }
    std::string_view name() const { return name_; }
    bool self_closing() const { return self_closing_; }
    std::string_view Attr(std::string_view key) const {
        for (const auto& [k, v] : attrs_) if (k == key) return v;
        return {};
    }
    // Decoded text of the current Text node.
    std::wstring Text() {
        std::wstring out = Utf8(text_);
        if (cdata_ || text_.find('&') == std::string_view::npos) return out;
        return Unescape(out);
    }
    // Skips to the end of the element just opened.
    void SkipElement() {
        if (self_closing_) return;
        int depth = 1;
        for (Kind k = Next(); k != Kind::End; k = Next()) {
            if (k == Kind::Open && !self_closing_) ++depth;
            else if (k == Kind::Close && --depth == 0) return;
        }
    }
    static std::wstring Utf8(std::string_view s) {
        std::wstring out;
        if (s.empty()) return out;
        // Short ASCII labels and numeric values dominate many worksheet string tables.
        if (s.size() <= 64 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x80; }))
            return std::wstring(s.begin(), s.end());
        if (s.size() <= 128) {
            // UTF-16 cannot require more code units than the input UTF-8 bytes.
            wchar_t text[128];
            const int count = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), text, 128);
            return std::wstring(text, static_cast<size_t>(count));
        }
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return out;
        out.resize(static_cast<size_t>(n));
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
        return out;
    }
    static std::wstring Unescape(const std::wstring& s) {
        if (s.find(L'&') == std::wstring::npos) return s;
        std::wstring out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] != L'&') { out += s[i]; continue; }
            const size_t semi = s.find(L';', i);
            if (semi == std::wstring::npos || semi - i > 10) { out += s[i]; continue; }
            const std::wstring_view entity(s.data() + i + 1, semi - i - 1);
            if (entity == L"amp") out += L'&';
            else if (entity == L"lt") out += L'<';
            else if (entity == L"gt") out += L'>';
            else if (entity == L"quot") out += L'"';
            else if (entity == L"apos") out += L'\'';
            else if (!entity.empty() && entity[0] == L'#') {
                const bool hex = entity.size() > 1 && (entity[1] == L'x' || entity[1] == L'X');
                const unsigned long code = std::wcstoul(std::wstring(entity.substr(hex ? 2 : 1)).c_str(),
                                                        nullptr, hex ? 16 : 10);
                if (code >= 0x10000 && code <= 0x10FFFF) {
                    out += static_cast<wchar_t>(0xD800 + ((code - 0x10000) >> 10));
                    out += static_cast<wchar_t>(0xDC00 + ((code - 0x10000) & 0x3FF));
                } else if (code) {
                    out += static_cast<wchar_t>(code);
                }
            } else {
                out.append(s, i, semi - i + 1);
            }
            i = semi;
        }
        return out;
    }

private:
    static bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
    static std::string_view LocalName(std::string_view name) {
        const size_t colon = name.find(':');
        return colon == std::string_view::npos ? name : name.substr(colon + 1);
    }
    void Skip(const char* terminator) {
        const size_t end = s_.find(terminator, pos_);
        pos_ = end == std::string_view::npos ? s_.size() : end + std::strlen(terminator);
    }
    std::string_view s_;
    size_t pos_ = 0;
    std::string_view name_, text_;
    bool self_closing_ = false, cdata_ = false;
    std::vector<std::pair<std::string_view, std::string_view>> attrs_;
};

unsigned ToUnsigned(std::string_view s) {
    unsigned v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') break;
        v = v * 10 + static_cast<unsigned>(c - '0');
        if (v > 100000000u) break;
    }
    return v;
}

// Optional XLSX records supplement the existing fill, colour, alignment and
// bold markers. Each batch defines only the styles it uses, with style 0
// applying to cells without a B record. Sizes are in tenths of a point.
constexpr size_t kXlsxStyleCount = 65536;
struct XlsxBorder {
    unsigned lines = 0;  // four nibbles, left/top/right/bottom from least significant
    std::array<unsigned, 4> colors{};
    bool operator==(const XlsxBorder&) const = default;
};
struct XlsxFormat {
    std::wstring face;
    unsigned size = 0;
    unsigned flags = 0;  // italic, underline, strike, wrap, top, bottom
    XlsxBorder border;
    bool operator==(const XlsxFormat&) const = default;
};

unsigned PointTenths(std::string_view value) {
    if (value.empty() || value.size() > 24) return 0;
    const double points = std::strtod(std::string(value).c_str(), nullptr);
    return points > 0 && points <= 410 ? static_cast<unsigned>(std::lround(points * 10)) : 0;
}

void AppendXlsxFormat(std::wstring& out, size_t id, const XlsxFormat& format) {
    out += L"Y\t" + std::to_wstring(id) + L'\t' + std::to_wstring(format.size) + L'\t' +
           std::to_wstring(format.flags) + L'\t' + std::to_wstring(format.border.lines);
    for (const auto argb : format.border.colors) {
        wchar_t color[10];
        swprintf_s(color, L"\t%08X", argb);
        out += color;
    }
    out += L'\t';
    AppendEscaped(out, format.face);
    out += L'\n';
}

struct Styles {
    std::vector<xlsx::Differential> dxfs;
    std::vector<XlsxFormat> rich;
    std::vector<unsigned> theme;
    std::vector<unsigned> fill;
    std::vector<unsigned> text_color;  // per cellXfs index (0 = default)
    std::vector<uint8_t> align;        // per cellXfs index (0=auto, 1=left, 2=center, 3=right)
    std::vector<bool> bold;            // per cellXfs index
    std::vector<std::wstring> format;  // number format code per cellXfs index ("" = General)
};

unsigned ResolveXlsxColor(const XmlReader& x, const std::vector<unsigned>& theme) {
    static constexpr unsigned indexed[] = {
        0x000000,0xFFFFFF,0xFF0000,0x00FF00,0x0000FF,0xFFFF00,0xFF00FF,0x00FFFF,
        0x000000,0xFFFFFF,0xFF0000,0x00FF00,0x0000FF,0xFFFF00,0xFF00FF,0x00FFFF,
        0x800000,0x008000,0x000080,0x808000,0x800080,0x008080,0xC0C0C0,0x808080,
        0x9999FF,0x993366,0xFFFFCC,0xCCFFFF,0x660066,0xFF8080,0x0066CC,0xCCCCFF,
        0x000080,0xFF00FF,0xFFFF00,0x00FFFF,0x800080,0x800000,0x008080,0x0000FF,
        0x00CCFF,0xCCFFFF,0xCCFFCC,0xFFFF99,0x99CCFF,0xFF99CC,0xCC99FF,0xFFCC99,
        0x3366FF,0x33CCCC,0x99CC00,0xFFCC00,0xFF9900,0xFF6600,0x666699,0x969696,
        0x003366,0x339966,0x003300,0x333300,0x993300,0x993366,0x333399,0x333333};
    unsigned out = 0;
    if (!x.Attr("indexed").empty() && ToUnsigned(x.Attr("indexed")) < 64)
        out = 0xFF000000u | indexed[ToUnsigned(x.Attr("indexed"))];
    const auto theme_id = x.Attr("theme");
    if (!theme_id.empty() && ToUnsigned(theme_id) < theme.size()) {
        unsigned color = theme[ToUnsigned(theme_id)];
        const std::string tint_text(x.Attr("tint"));
        const double tint = (std::max)(-1.0, (std::min)(1.0, std::strtod(tint_text.c_str(), nullptr)));
        const double red = (color >> 16) & 255u, green = (color >> 8) & 255u, blue = color & 255u;
        const double hi = (std::max)({red, green, blue}), lo = (std::min)({red, green, blue});
        const double light = (hi + lo) / 510.0;
        const double next = tint < 0 ? light * (1 + tint) : light * (1 - tint) + tint;
        const double chroma = hi - lo;
        const double saturation = chroma == 0 ? 0 : chroma / (255 * (1 - std::abs(2 * light - 1)));
        const double new_chroma = (1 - std::abs(2 * next - 1)) * saturation * 255;
        unsigned adjusted = 0;
        for (unsigned shift : {0u, 8u, 16u}) {
            const double channel = (color >> shift) & 255u;
            const double value = (next * 255 - new_chroma / 2) + (chroma == 0 ? 0 : (channel - lo) * new_chroma / chroma);
            adjusted |= static_cast<unsigned>(std::round((std::clamp)(value, 0.0, 255.0))) << shift;
        }
        out = 0xFF000000u | adjusted;
    }
    const std::string rgb(x.Attr("rgb"));
    if (rgb.size() == 8 || rgb.size() == 6)
        out = 0xFF000000u | static_cast<unsigned>(std::strtoul(rgb.c_str(), nullptr, 16));
    return out;
}

struct XlsxTextRun {
    size_t start = 0, end = 0;
    unsigned size = 0, flags = 0, color = 0;
    std::wstring face;
};

// CT_Rst uses the same r/rPr/t sequence in inline and shared strings. Keep
// offsets in decoded UTF-16 units, excluding any phonetic annotations.
struct XlsxTextRuns {
    std::vector<XlsxTextRun> spans;
    XlsxTextRun current;
    bool in_properties = false;

    void Open(const XmlReader& x, size_t pos, const std::vector<unsigned>& theme) {
        const auto n = x.name();
        if (n == "rPr") {
            current = {};
            current.start = pos;
            in_properties = !x.self_closing() && pos < kWorkbookCellChars;
        } else if (in_properties) {
            const auto v = x.Attr("val");
            if (n == "rFont" && v.size() <= 512) {
                current.face = XmlReader::Unescape(XmlReader::Utf8(v));
                current.face.resize(SafePrefix(current.face, 63));
            } else if (n == "sz") current.size = PointTenths(v);
            else if (n == "color") current.color = ResolveXlsxColor(x, theme);
            else {
                const unsigned bit = n == "i" ? 1u : n == "u" ? 2u : n == "strike" ? 4u : n == "b" ? 8u : 0u;
                // High bits explicitly turn off a style inherited from the cell.
                current.flags |= v == "0" || v == "false" || v == "none" ? bit << 4 : bit;
            }
        }
    }

    void Close(std::string_view name, size_t pos) {
        if (name == "rPr") in_properties = false;
        if (name != "r") return;
        if (pos > current.start && (current.size || current.flags || current.color || !current.face.empty())) {
            current.end = pos;
            spans.push_back(std::move(current));
        }
        current = {};
    }
};

// U records address the displayed text, without cell flags, CRLF padding or
// the ellipsis appended by the cell length limit.
void AppendTextRuns(std::wstring& records, size_t row, size_t col, std::wstring_view text,
                    const std::vector<XlsxTextRun>& spans, bool& truncated) {
    size_t pos = 0, display = 0;
    const auto offset = [&](size_t end) {
        while (pos < end && pos < text.size()) {
            if (text[pos] != L'\r' || pos + 1 == text.size() || text[pos + 1] != L'\n') ++display;
            ++pos;
        }
        return display;
    };
    for (const auto& run : spans) {
        if (records.size() >= ipc::kPreviewMaxTableChars) { truncated = true; break; }
        const size_t start = offset(run.start);
        const size_t end = offset(run.end);
        if (start >= end) continue;
        wchar_t header[112];
        swprintf_s(header, L"U\t%zu\t%zu\t%zu\t%zu\t%u\t%u\t%08X\t",
                   row, col, start, end - start, run.size, run.flags, run.color);
        records += header;
        AppendEscaped(records, run.face);
        records += L'\n';
    }
}

using excel::BuiltinFormat;
using excel::FormatNumber;

Styles ReadStyles(std::string_view xml, std::string_view theme_xml) {
    std::vector<unsigned> theme;
    XmlReader tx(theme_xml);
    for (auto k = tx.Next(); k != XmlReader::Kind::End; k = tx.Next()) {
        if (k != XmlReader::Kind::Open) continue;
        if (tx.name() == "srgbClr" || tx.name() == "sysClr") {
            const std::string value(tx.Attr(tx.name() == "sysClr" ? "lastClr" : "val"));
            theme.push_back(static_cast<unsigned>(std::strtoul(value.c_str(), nullptr, 16)));
            if (theme.size() == 12) break;
        }
    }
    if (theme.size() >= 4) { std::swap(theme[0], theme[1]); std::swap(theme[2], theme[3]); }
    Styles styles;
    std::map<unsigned, std::wstring> custom;
    std::vector<XlsxFormat> fonts;
    std::vector<XlsxBorder> borders;
    unsigned edge = 4;
    std::vector<bool> font_bold;
    std::vector<unsigned> font_color;
    std::vector<unsigned> fills;
    bool solid = false, in_fills = false;
    XmlReader x(xml);
    enum class Section { None, Fonts, Borders, CellXfs } section = Section::None;
    bool in_font = false, in_xf = false;
    size_t tokens = 0;
    for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
        if ((++tokens & 1023u) == 0 && IsCurrentRequestCancelled()) return {};
        if (k == XmlReader::Kind::Open) {
            const auto n = x.name();
            if (n == "numFmt") {
                custom[ToUnsigned(x.Attr("numFmtId"))] =
                    XmlReader::Unescape(XmlReader::Utf8(x.Attr("formatCode")));
            } else if (n == "fills") {
                in_fills = true;
            } else if (in_fills && n == "fill") {
                fills.push_back(0); solid = false;
            } else if (in_fills && n == "patternFill") {
                solid = x.Attr("patternType") == "solid";
            } else if (n == "fgColor" && in_fills && solid && !fills.empty()) {
                fills.back() = ResolveXlsxColor(x, theme);
            } else if (n == "fonts") {
                section = Section::Fonts;
            } else if (n == "borders") {
                section = Section::Borders;
            } else if (section == Section::Borders && n == "border") {
                if (borders.size() >= kXlsxStyleCount) { x.SkipElement(); continue; }
                borders.emplace_back();
                edge = 4;
            } else if (section == Section::Borders && !borders.empty()) {
                if (n == "color" && edge < 4) {
                    borders.back().colors[edge] = ResolveXlsxColor(x, theme);
                } else if (n == "left" || n == "top" || n == "right" || n == "bottom") {
                    edge = n == "left" ? 0u : n == "top" ? 1u : n == "right" ? 2u : 3u;
                    const auto style = x.Attr("style");
                    const unsigned line = style.empty() || style == "none" ? 0u :
                        style == "medium" ? 2u : style == "thick" ? 3u : style == "double" ? 4u :
                        style == "dotted" || style == "hair" ? 6u : style == "thin" ? 1u : 5u;
                    borders.back().lines |= line << (edge * 4);
                    if (x.self_closing()) edge = 4;
                }
            } else if (n == "cellXfs") {
                section = Section::CellXfs;
            } else if (n == "dxfs") {
                xlsx::ReadDifferentials(x, [&](const auto& node) { return ResolveXlsxColor(node, theme); }, styles.dxfs);
            } else if (n == "cellStyleXfs") {
                x.SkipElement();
            } else if (section == Section::Fonts && n == "font") {
                if (fonts.size() >= kXlsxStyleCount) { x.SkipElement(); continue; }
                fonts.emplace_back();
                font_bold.push_back(false);
                font_color.push_back(0);
                in_font = !x.self_closing();
            } else if (section == Section::Fonts && in_font && n == "b") {
                const auto val = x.Attr("val");
                if (!font_bold.empty()) font_bold.back() = val.empty() || val == "1" || val == "true";
            } else if (section == Section::Fonts && in_font && n == "color") {
                if (!font_color.empty()) font_color.back() = ResolveXlsxColor(x, theme);
            } else if (section == Section::Fonts && in_font) {
                auto& font = fonts.back();
                const auto val = x.Attr("val");
                if (n == "name" && val.size() <= 512) {
                    font.face = XmlReader::Unescape(XmlReader::Utf8(val));
                    font.face.resize(SafePrefix(font.face, 63));
                } else if (n == "sz") {
                    font.size = PointTenths(val);
                } else if (val != "0" && val != "false" && val != "none") {
                    if (n == "i") font.flags |= 1;
                    else if (n == "u") font.flags |= 2;
                    else if (n == "strike") font.flags |= 4;
                }
            } else if (section == Section::CellXfs && n == "xf") {
                if (styles.rich.size() >= kXlsxStyleCount) { x.SkipElement(); continue; }
                const unsigned font = ToUnsigned(x.Attr("fontId"));
                const unsigned fmt = ToUnsigned(x.Attr("numFmtId"));
                const unsigned fill = ToUnsigned(x.Attr("fillId"));
                const unsigned border = ToUnsigned(x.Attr("borderId"));
                styles.rich.push_back(font < fonts.size() ? fonts[font] : XlsxFormat{});
                if (border < borders.size()) styles.rich.back().border = borders[border];
                styles.fill.push_back(fill < fills.size() ? fills[fill] : 0);
                styles.text_color.push_back(font < font_color.size() ? font_color[font] : 0);
                styles.align.push_back(0);
                styles.bold.push_back(font < font_bold.size() && font_bold[font]);
                const auto it = custom.find(fmt);
                styles.format.push_back(it != custom.end() ? it->second : BuiltinFormat(fmt));
                in_xf = !x.self_closing();
            } else if (section == Section::CellXfs && in_xf && n == "alignment" && !styles.align.empty()) {
                const auto h = x.Attr("horizontal");
                const auto wrap = x.Attr("wrapText"), v = x.Attr("vertical");
                if (wrap == "1" || wrap == "true") styles.rich.back().flags |= 8;
                if (v == "top") styles.rich.back().flags |= 16;
                else if (v == "bottom") styles.rich.back().flags |= 32;
                if (h == "left") styles.align.back() = 1;
                else if (h == "center" || h == "centerContinuous") styles.align.back() = 2;
                else if (h == "right") styles.align.back() = 3;
            }
        } else if (k == XmlReader::Kind::Close) {
            if (x.name() == "fills") in_fills = false;
            else if (x.name() == "font") in_font = false;
            else if (x.name() == "xf") in_xf = false;
            else if (x.name() == "fonts" || x.name() == "borders" || x.name() == "cellXfs") section = Section::None;
            else if (section == Section::Borders && x.name() != "color") edge = 4;
        }
    }
    styles.theme = std::move(theme);
    return styles;
}

size_t ColumnIndex(std::string_view ref) {
    size_t col = 0;
    bool any = false;
    for (const char c : ref) {
        if (c >= 'A' && c <= 'Z') { col = col * 26 + static_cast<size_t>(c - 'A' + 1); any = true; }
        else if (c >= 'a' && c <= 'z') { col = col * 26 + static_cast<size_t>(c - 'a' + 1); any = true; }
        else break;
        if (col > 100000) break;
    }
    return any ? col - 1 : static_cast<size_t>(-1);
}

bool ParseCellCoord(std::string_view ref, size_t& row_out, size_t& col_out) {
    size_t i = 0, col = 0;
    bool any_col = false;
    while (i < ref.size() && ((ref[i] >= 'A' && ref[i] <= 'Z') || (ref[i] >= 'a' && ref[i] <= 'z'))) {
        const char c = ref[i++];
        col = col * 26 + static_cast<size_t>((c >= 'a' ? c - 'a' : c - 'A') + 1);
        any_col = true;
        if (col > 100000) return false;
    }
    if (!any_col || i >= ref.size()) return false;
    size_t row = 0;
    bool any_row = false;
    while (i < ref.size() && ref[i] >= '0' && ref[i] <= '9') {
        row = row * 10 + static_cast<size_t>(ref[i++] - '0');
        any_row = true;
        if (row > 1000000) return false;
    }
    if (!any_row || row == 0) return false;
    row_out = row - 1;
    col_out = col - 1;
    return true;
}

template<class SharedStrings>
bool ReadSheet(std::string_view xml, SharedStrings&& get_shared, const Styles& styles,
               std::vector<Row>& rows, size_t& columns, bool& truncated, bool date1904,
               SheetExtras& extras) {
    XmlReader x(xml);
    size_t row_index = 0, next_col = 0;
    bool in_row = false, in_cell = false, in_value = false, in_inline = false, in_t = false;
    bool past_sheet_data = false, in_cols = false, in_merges = false;
    std::string type;
    unsigned style = 0;
    size_t col = 0;
    std::wstring value, formula;
    bool in_formula = false, formula_shared = false;
    unsigned formula_group = 0;
    SharedFormulas formulas;
    auto store = [&] {
        if (col >= kMaxColumns) { truncated = true; return true; }
        if (row_index >= kMaxRows) { truncated = true; return true; }
        std::wstring text;
        if (value.empty() && !formula.empty()) {
            // Never calculated (generators often write no cached <v>): an
            // empty cell hid whole formula columns, so show the formula.
            text = L"=" + formula;
        } else if (type == "s") {
            unsigned idx = 0;
            for (const wchar_t ch : value) {
                if (ch < L'0' || ch > L'9' || idx > 100000000u) break;
                idx = idx * 10 + static_cast<unsigned>(ch - L'0');
            }
            const auto* shared = get_shared();
            if (!shared) return false;
            if (idx < shared->size()) text = (*shared)[idx];
        } else if (type == "b") {
            text = value == L"1" ? L"TRUE" : L"FALSE";
        } else if (type == "str" || type == "inlineStr" || type == "e") {
            text = value;
        } else if (!value.empty()) {
            text = FormatNumber(value, style < styles.format.size() ? styles.format[style] : std::wstring(), date1904);
        }
        if (text.size() > kWorkbookCellChars) {
            text.resize(SafePrefix(text, kWorkbookCellChars)); text += L'\x2026'; truncated = true;
        }
        const unsigned fill = style < styles.fill.size() ? styles.fill[style] : 0;
        if (text.empty() && !fill) return true;
        if (rows.size() <= row_index) rows.resize(row_index + 1);
        Row& row = rows[row_index];
        if (row.size() <= col) row.resize(col + 1);
        const bool bold = style < styles.bold.size() && styles.bold[style];
        row[col] = bold ? std::wstring(1, L'\x0001') + text : text;
        if (fill) { wchar_t color[9]; swprintf_s(color, L"%08X", fill); row[col] = std::wstring(1, L'\x0002') + color + row[col]; }
        const unsigned tcolor = style < styles.text_color.size() ? styles.text_color[style] : 0;
        const uint8_t align = style < styles.align.size() ? styles.align[style] : 0;
        if ((tcolor || align) && extras.cell_attrs.size() < 20000u) {
            extras.cell_attrs.push_back({row_index, col, tcolor, align});
        }
        columns = (std::max)(columns, col + 1);
        return true;
    };
    for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
        if (k == XmlReader::Kind::Open) {
            const auto n = x.name();
            if (n == "pane" && !past_sheet_data && x.Attr("state") == "frozen") {
                extras.frozen_rows = (std::min<size_t>)(ToUnsigned(x.Attr("ySplit")), 16u);
                extras.frozen_cols = (std::min<size_t>)(ToUnsigned(x.Attr("xSplit")), 8u);
            } else if (n == "cols" && !past_sheet_data) {
                in_cols = !x.self_closing();
            } else if (in_cols && n == "col") {
                const unsigned cmin = ToUnsigned(x.Attr("min"));
                const unsigned cmax = ToUnsigned(x.Attr("max"));
                const std::string wtext(x.Attr("width"));
                const double w = wtext.empty() ? 0.0 : std::strtod(wtext.c_str(), nullptr);
                if (cmin >= 1 && cmax >= cmin && w > 0.5 && w <= 255.0) {
                    const unsigned tenths = static_cast<unsigned>(std::lround(w * 10.0));
                    const unsigned last = (std::min)(cmax, static_cast<unsigned>(kMaxColumns));
                    for (unsigned c = cmin; c <= last && extras.col_widths.size() < kMaxColumns; ++c)
                        extras.col_widths.emplace_back(static_cast<size_t>(c - 1), tenths);
                }
            } else if (n == "mergeCells") {
                in_merges = !x.self_closing();
            } else if (in_merges && n == "mergeCell" && extras.merges.size() < 2048u) {
                const auto ref = x.Attr("ref");
                const size_t colon = ref.find(':');
                size_t r0 = 0, c0 = 0, r1 = 0, c1 = 0;
                if (colon != std::string_view::npos &&
                    ParseCellCoord(ref.substr(0, colon), r0, c0) &&
                    ParseCellCoord(ref.substr(colon + 1), r1, c1) &&
                    r0 <= r1 && c0 <= c1 && r0 < kMaxRows && c0 < kMaxColumns) {
                    extras.merges.push_back({r0, c0, (std::min)(r1, kMaxRows - 1), (std::min)(c1, kMaxColumns - 1)});
                }
            } else if (!past_sheet_data && n == "row") {
                const unsigned r = ToUnsigned(x.Attr("r"));
                row_index = r ? r - 1 : (in_row ? row_index + 1 : rows.size());
                if (row_index >= kMaxRows) {
                    truncated = true;
                    past_sheet_data = true;
                    continue;
                }
                in_row = !x.self_closing();
                next_col = 0;
            } else if (!past_sheet_data && n == "c" && in_row) {
                const auto ref = x.Attr("r");
                const size_t parsed = ref.empty() ? static_cast<size_t>(-1) : ColumnIndex(ref);
                col = parsed == static_cast<size_t>(-1) ? next_col : parsed;
                next_col = col + 1;
                type = std::string(x.Attr("t"));
                style = ToUnsigned(x.Attr("s"));
                value.clear();
                formula.clear();
                in_cell = !x.self_closing();
                if (!in_cell) { value.clear(); if (!store()) return false; }
            } else if (in_cell && n == "v") {
                in_value = !x.self_closing();
            } else if (in_cell && n == "is") {
                in_inline = !x.self_closing();
            } else if (in_inline && n == "t") {
                in_t = !x.self_closing();
            } else if (in_inline && n == "rPh") {
                x.SkipElement();
            } else if (in_cell && n == "f") {
                // Shown only without a cached <v>. Members of a shared formula
                // carry just the group index and take the anchor's text.
                formula_shared = x.Attr("t") == "shared" && !x.Attr("si").empty();
                formula_group = ToUnsigned(x.Attr("si"));
                in_formula = !x.self_closing();
                if (!in_formula && formula_shared)
                    formulas.Resolve(formula_group, static_cast<long long>(row_index),
                                     static_cast<long long>(col), formula);
            }
        } else if (k == XmlReader::Kind::Close) {
            const auto n = x.name();
            if (n == "cols") in_cols = false;
            else if (n == "mergeCells") { in_merges = false; if (past_sheet_data) break; }
            else if (n == "c" && in_cell) { if (!store()) return false; in_cell = false; }
            else if (n == "v") in_value = false;
            else if (n == "f" && in_formula) {
                in_formula = false;
                if (formula_shared)
                    formulas.Resolve(formula_group, static_cast<long long>(row_index),
                                     static_cast<long long>(col), formula);
            }
            else if (n == "is") in_inline = false;
            else if (n == "t") in_t = false;
            else if (n == "row") in_row = false;
            else if (n == "sheetData") past_sheet_data = true;
        } else if (k == XmlReader::Kind::Text && !past_sheet_data) {
            if (in_value || (in_inline && in_t)) value += x.Text();
            else if (in_formula) formula += x.Text();
        }
    }
    // Drop trailing empty rows.
    while (!rows.empty() && rows.back().empty()) rows.pop_back();
    for (const auto& m : extras.merges) {
        if (m.r0 < rows.size() && m.c1 + 1 > columns)
            columns = (std::min)(kMaxColumns, m.c1 + 1);
    }
    return true;
}

constexpr std::string_view kDefaultWorkbook = "xl/workbook.xml";

}  // namespace

bool IsTableExtension(std::wstring_view extension) {
    return extension == L".csv" || extension == L".tsv" || extension == L".tab" ||
           extension == L".psv";
}

bool IsSpreadsheetExtension(std::wstring_view extension) {
    return extension == L".xlsx" || extension == L".xlsm" || extension == L".xls" || extension == L".et";
}

bool IsOdsExtension(std::wstring_view extension) {
    return extension == L".ods";
}

bool ReadTextFile(const std::wstring& path, size_t max_bytes, std::wstring& text, bool& cut,
                  uint32_t& bytes_read, ipc::PreviewTextEncoding& encoding) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    const size_t want = static_cast<size_t>((std::min)(static_cast<unsigned long long>(size.QuadPart),
                                                       static_cast<unsigned long long>(max_bytes)));
    std::vector<char> bytes(want);
    DWORD got = 0;
    size_t total = 0;
    while (total < want && ReadFile(file, bytes.data() + total,
                                    static_cast<DWORD>((std::min)(want - total, size_t{1} << 20)), &got, nullptr) && got)
        total += got;
    CloseHandle(file);
    bytes.resize(total);
    cut = static_cast<unsigned long long>(size.QuadPart) > total;
    bytes_read = static_cast<uint32_t>(total);
    text.clear();
    return DecodeBytes(bytes, cut, text, encoding);
}

struct CsvStreamSession {
    std::wstring path;
    TableFileStamp stamp{};
    wchar_t delimiter = L',';
    ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Utf8;
    size_t columns = 0;
    uint64_t next_offset = 0;
    uint32_t next_chunk = 0;
};
CsvStreamSession g_csv_stream;

bool DecodeChunkRaw(const std::vector<char>& bytes, ipc::PreviewTextEncoding encoding, std::wstring& text) {
    text.clear();
    if (bytes.empty()) return true;
    const UINT cp = encoding == ipc::PreviewTextEncoding::Ansi ? CP_ACP : CP_UTF8;
    DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int n = MultiByteToWideChar(cp, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    UINT actual_cp = cp;
    if (n <= 0 && cp == CP_UTF8) {
        actual_cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(actual_cp, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    }
    if (n <= 0) return false;
    text.resize(static_cast<size_t>(n));
    MultiByteToWideChar(actual_cp, flags, bytes.data(), static_cast<int>(bytes.size()), text.data(), n);
    return true;
}

bool ReadFileSliceAligned(const std::wstring& path, uint64_t offset, size_t max_bytes,
                          std::vector<char>& out, uint64_t& next_offset, uint64_t& file_size, bool& eof) {
    out.clear();
    next_offset = offset;
    file_size = 0;
    eof = true;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart < 0) { CloseHandle(file); return false; }
    file_size = static_cast<uint64_t>(sz.QuadPart);
    if (offset >= file_size) { CloseHandle(file); return true; }
    LARGE_INTEGER seek{};
    seek.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, seek, nullptr, FILE_BEGIN)) { CloseHandle(file); return false; }
    const size_t want = static_cast<size_t>((std::min<uint64_t>)(file_size - offset, max_bytes));
    out.resize(want);
    DWORD got = 0;
    size_t total = 0;
    while (total < want && ReadFile(file, out.data() + total,
                                    static_cast<DWORD>((std::min)(want - total, size_t{1} << 20)), &got, nullptr) && got) {
        total += got;
    }
    CloseHandle(file);
    out.resize(total);
    eof = (offset + total) >= file_size;
    if (!eof && !out.empty()) {
        size_t cut = out.size();
        while (cut > 0 && out[cut - 1] != '\n') --cut;
        if (cut > 0) {
            out.resize(cut);
        }
    }
    next_offset = offset + out.size();
    eof = next_offset >= file_size;
    return true;
}

// A refill may split any XML token, including an entity, comment or UTF-8
// sequence. Replay just the unfinished token. Keep offsets instead of views
// across refills because growing the buffer can move the underlying storage.
struct XlsxXmlStream {
    ZipEntryStream zip;
    std::string buf;
    bool eof = false, failed = false, cut = false;

    XmlReader::Kind Next(XmlReader& x, ULONGLONG started, uint64_t& total,
                         size_t entry_limit = kMaxXlsxEntryBytes) {
        const size_t pos = x.position();
        for (;;) {
            const auto k = x.Next();
            if (eof || x.position() < buf.size()) return k;
            if (buf.size() >= entry_limit) {
                cut = true;
                return XmlReader::Kind::End;
            }
            // Grow geometrically for a single unusually large token.
            const size_t old = buf.size();
            const size_t want = (std::min)(entry_limit - old,
                                            (std::max)(size_t{65536}, old - pos));
            buf.resize(old + want);
            size_t got = 0;
            if (IsCurrentRequestCancelled() || GetTickCount64() - started >= kXlsxBudgetMs ||
                !zip.Read(buf.data() + old, want, got)) {
                failed = true;
                return XmlReader::Kind::End;
            }
            total += got;
            buf.resize(old + got);
            if (!got) {
                eof = true;
                zip.Close();
            }
            x.Rebind(buf, pos);
        }
    }
};

// Keep only the inflated prefix through the highest requested index and a
// compact index into it. High, sparse references need no UTF-16 conversion
// for skipped strings. Repeated labels hit a small direct-mapped cache.
struct XlsxSharedStrings {
    XlsxXmlStream xml;
    std::vector<uint32_t> ends;
    struct Label {
        size_t key = SIZE_MAX;
        std::wstring text;
        std::vector<XlsxTextRun> runs;
    };
    std::array<Label, 128> labels;
    bool exhausted = false;

    // Most shared strings contain just one text node. Index the complete
    // element and decode the requested label in one pass. Anything richer
    // or split across ZIP reads stays on the full, namespace-aware parser.
    size_t PlainItem(std::string_view rest, size_t index) {
        constexpr std::string_view start = "<si><t>", end = "</t></si>";
        if (!rest.starts_with(start)) return 0;
        rest.remove_prefix(start.size());
        const auto n = rest.substr(0, kWorkbookCellChars + 1).find('<');
        if (n > kWorkbookCellChars || !rest.substr(n).starts_with(end)) return 0;
        if (index == ends.size()) {
            const auto raw = rest.substr(0, n);
            auto& label = labels[index % labels.size()];
            label.key = index;
            label.runs.clear();
            label.text = XmlReader::Utf8(raw);
            if (raw.find('&') != raw.npos) label.text = XmlReader::Unescape(label.text);
        }
        return start.size() + n + end.size();
    }

    bool Get(size_t index, ULONGLONG started, uint64_t& total, std::wstring& out, bool& truncated,
             const std::vector<unsigned>& theme, const std::vector<XlsxTextRun>*& runs) {
        if (index >= ends.size() && !exhausted) {
            XmlReader x(xml.buf);
            x.Rebind(xml.buf, ends.empty() ? 0 : ends.back());
            while (index >= ends.size()) {
                if (const auto bytes = PlainItem(std::string_view(xml.buf).substr(x.position()), index)) {
                    const auto next = x.position() + bytes;
                    ends.push_back(static_cast<uint32_t>(next));
                    x.Rebind(xml.buf, next);
                    continue;
                }
                const auto k = xml.Next(x, started, total);
                if (k == XmlReader::Kind::End) {
                    exhausted = true;
                    xml.zip.Close();
                    if (xml.failed) return false;
                    break;
                }
                if ((k == XmlReader::Kind::Close || (k == XmlReader::Kind::Open && x.self_closing())) &&
                    x.name() == "si") {
                    ends.push_back(static_cast<uint32_t>(x.position()));
                }
            }
        }
        if (index >= ends.size()) {
            truncated = true;
            return true;
        }
        auto& label = labels[index % labels.size()];
        if (label.key != index) {
            const size_t begin = index ? ends[index - 1] : 0;
            XmlReader x(std::string_view(xml.buf).substr(begin, ends[index] - begin));
            label.key = index;
            label.text.clear();
            XlsxTextRuns parsed;
            bool in_t = false;
            for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
                if (k == XmlReader::Kind::Open) {
                    if (x.name() == "rPh") x.SkipElement();
                    else if (x.name() == "t") in_t = !x.self_closing();
                    else if (x.name() == "rPr" || parsed.in_properties) parsed.Open(x, label.text.size(), theme);
                } else if (k == XmlReader::Kind::Close) {
                    if (x.name() == "t") in_t = false;
                    else parsed.Close(x.name(), label.text.size());
                } else if (k == XmlReader::Kind::Text && in_t) {
                    // Keep one extra character so normal cell clipping can signal truncation.
                    label.text.append(x.Text(), 0, kWorkbookCellChars + 1 - label.text.size());
                    if (label.text.size() > kWorkbookCellChars) {
                        parsed.Close("r", label.text.size());
                        break;
                    }
                }
            }
            label.runs = std::move(parsed.spans);
        }
        if (!label.runs.empty()) runs = &label.runs;
        out = label.text;
        return true;
    }
};

struct XlsxStreamSession {
    std::wstring path;
    PreviewFileStamp stamp{};
    uint32_t sheet_index = 0;
    uint32_t next_chunk = 0;
    XlsxXmlStream sheet;
    std::array<unsigned, kMaxColumns> column_styles{};
    bool past_sheet_data = false;
    Styles styles;
    std::string sheet_part, shared_part;
    xlsx::NumberHistory numbers;
    std::vector<xlsx::SheetRef> formula_sheets;
    std::unique_ptr<xlsx::ChartCellIndex<XmlReader, XlsxXmlStream>> formula_index;
    std::optional<XlsxSharedStrings> shared;
    bool date1904 = false;
    SharedFormulas formulas;
    size_t columns = 0;
    size_t next_abs_row = 0;
    uint64_t total_read = 0;
    bool active = false;
    unsigned request_depth = 0;

    void Reset(bool keep_shared = false) {
        sheet = {};
        column_styles.fill(0);
        numbers = {};
        formula_sheets.clear();
        formula_index.reset();
        if (!keep_shared) shared.reset();
        styles = {};
        formulas = {};
        past_sheet_data = false;
        columns = 0;
        next_abs_row = 0;
        next_chunk = 0;
        total_read = 0;
        active = false;
    }

    bool GetShared(size_t index, ULONGLONG started, std::wstring& out, bool& truncated,
                   const std::vector<XlsxTextRun>*& runs) {
        if (!shared) {
            shared.emplace();
            shared->exhausted = !shared->xml.zip.Open(path, shared_part);
        }
        return shared->Get(index, started, total_read, out, truncated, styles.theme, runs);
    }
};
thread_local XlsxStreamSession g_xlsx_stream;
thread_local OfficePageCache g_xlsx_first_pages;
thread_local OfficePageCache g_xlsx_chunks{128, 32u << 20};

// Replaying a continuation can call MakeXlsxTable inside the same request.
// Keep both readers live during replay, but never hold the workbook between
// requests, even when a sheet switch retains the shared-string index.
struct XlsxRequestScope {
    XlsxRequestScope() noexcept { ++g_xlsx_stream.request_depth; }
    XlsxRequestScope(const XlsxRequestScope&) = delete;
    XlsxRequestScope& operator=(const XlsxRequestScope&) = delete;
    ~XlsxRequestScope() noexcept {
        if (--g_xlsx_stream.request_depth) return;
        g_xlsx_stream.sheet.zip.Pause();
        if (g_xlsx_stream.formula_index) g_xlsx_stream.formula_index->Pause();
        if (g_xlsx_stream.shared) g_xlsx_stream.shared->xml.zip.Pause();
    }
};

// The drawing cursor holds only package metadata, never the active row
// reader. This is also used after host restart or a first-page cache hit.
struct XlsxDrawingSession {
    XlsxStreamSession source;
    std::vector<xlsx::SheetRef> sheets;
    xlsx::DrawingList list;
};
thread_local std::unique_ptr<XlsxDrawingSession> g_xlsx_drawings;
thread_local OfficePageCache g_xlsx_drawing_pages{128, 4u << 20};

static bool RenderXlsxDrawings(XlsxStreamSession& s, const std::vector<xlsx::SheetRef>& sheets,
                               const std::vector<Row>& rows, std::span<const xlsx::Graphic> objects,
                               size_t budget, ULONGLONG started, std::wstring& records,
                               OfficePageCache::Assets& assets) {
    xlsx::ChartCellIndex<XmlReader, XlsxXmlStream> chart_index;
    const auto lookup = [&](const std::string& part, unsigned y, unsigned column, bool numeric, std::wstring& raw) {
        const bool ok = chart_index.Read(s.path, part, y, column, started, s.total_read, raw,
            [&](std::string_view kind, unsigned xf, std::wstring& data) {
                if (numeric) return kind.empty() || kind == "n" || (kind == "e" && data == L"#N/A");
                if (kind == "s") {
                    unsigned idx = 0;
                    for (const auto c : data) {
                        if (c < L'0' || c > L'9' || idx > 100000000u) return false;
                        idx = idx * 10 + static_cast<unsigned>(c - L'0');
                    }
                    bool cut = false;
                    const std::vector<XlsxTextRun>* runs = nullptr;
                    if (!s.GetShared(idx, started, data, cut, runs)) {
                        // A timed-out chart lookup must not poison later table pages.
                        s.shared.reset();
                        return false;
                    }
                    return !cut;
                }
                if (kind == "b") data = data == L"1" ? L"TRUE" : L"FALSE";
                else if (kind.empty() || kind == "n") {
                    static const std::wstring general;
                    const auto& fmt = xf < s.styles.format.size() ? s.styles.format[xf] : general;
                    data = FormatNumber(data, fmt, s.date1904);
                }
                return true;
            });
        // A failed, oversized reference must not starve the next chart.
        if (!ok && chart_index.Full()) chart_index = {};
        return ok;
    };
    return xlsx::RenderDrawings<XmlReader>(s.path, objects, s.styles.theme,
                                           {sheets, s.sheet_index, rows, s.numbers.cells, kMaxColumns, {}},
                                           lookup, budget, s.total_read, started, kXlsxBudgetMs,
                                           AppendEscaped, records, assets);
}

static void RememberXlsxDrawings(const XlsxStreamSession& s, const std::vector<xlsx::SheetRef>& sheets,
                                 xlsx::DrawingList&& list) {
    if (!s.stamp.valid) return;
    auto session = std::make_unique<XlsxDrawingSession>();
    auto& source = session->source;
    source.path = s.path;
    source.stamp = s.stamp;
    source.sheet_index = s.sheet_index;
    source.shared_part = s.shared_part;
    source.date1904 = s.date1904;
    source.styles.theme = s.styles.theme;
    source.styles.format = s.styles.format;
    session->sheets = sheets;
    session->list = std::move(list);
    g_xlsx_drawings = std::move(session);
}

bool ParseXlsxBatch(XlsxStreamSession& s, bool first_batch, size_t max_rows, ULONGLONG started,
                    std::vector<Row>& rows, SheetExtras& extras, bool& has_more, bool& truncated,
                    size_t payload_space = ipc::kPreviewMaxTableChars,
                    const std::vector<xlsx::SheetRef>& sheets = {}) {
    rows.clear();
    extras = {};
    has_more = false;
    // Reserve the anchors before filling a dense row packet. A row replay
    // must stop at precisely the same boundary as the original first page.
    xlsx::DrawingList drawing_list;
    size_t drawing_space = 0;
    if (first_batch) {
        if (!xlsx::ReadDrawingList<XmlReader>(s.path, s.sheet_part, s.styles.theme,
                                              s.total_read, started, kXlsxBudgetMs, drawing_list)) return false;
        if (drawing_list.objects.size() > kInitialDrawings) {
            drawing_list.Defer(extras.xlsx_overlay, AppendEscaped);
            drawing_space = extras.xlsx_overlay.size();
        } else {
            // Allow escaped shape text (up to 2048 UTF-16 units) plus the anchor.
            for (const auto& item : drawing_list.objects)
                drawing_space += 4480 + item.path.size() + item.rotations.size();
        }
        if (drawing_space > payload_space) return false;
        payload_space -= drawing_space;
    }
    XmlReader x(s.sheet.buf);
    size_t cut_pos = 0, row_start = 0, rows_seen = 0, start_attrs = 0;
    size_t row_chars = 0, content_chars = 0;
    const size_t base_row = s.next_abs_row;
    size_t start_numbers = 0, start_unknown = 0, start_labels = 0, start_strings = 0, cf_pos = std::string::npos;
    bool numbers_complete = true, labels_complete = true, unknown_complete = true, keep_label = false;
    // Resolve only referenced cells. Leave enough time for the visible rows
    // and their styles even if a formula asks for a very distant dependency.
    const ULONGLONG formula_deadline = started + kXlsxBudgetMs * 3 / 4;
    xlsx::CellFormulas calculate(s.numbers, first_batch ? sheets : s.formula_sheets, s.sheet_index,
        [&](const std::string& part, unsigned r, unsigned c, bool want_text, xlsx::CellAnswer& result,
            std::wstring& expression) {
            if (GetTickCount64() >= formula_deadline || IsCurrentRequestCancelled()) return false;
            if (!s.formula_index)
                s.formula_index = std::make_unique<xlsx::ChartCellIndex<XmlReader, XlsxXmlStream>>();
            std::wstring raw;
            return s.formula_index->Read(s.path, part, r, c, started, s.total_read, raw,
                [&](std::string_view kind, unsigned, const std::wstring& data) {
                    if (kind == "str" || kind == "inlineStr" || kind == "b") {
                        if (want_text) {
                            if (kind == "b") result.text = data == L"1" ? L"TRUE" : L"FALSE";
                            else result.text = data;
                        }
                        return true;
                    }
                    if (kind == "s") {
                        if (!want_text) return true;
                        unsigned id = 0;
                        for (const auto ch : data) {
                            if (ch < L'0' || ch > L'9' || id > 100000000u) return false;
                            id = id * 10 + static_cast<unsigned>(ch - L'0');
                        }
                        bool cut = false;
                        const std::vector<XlsxTextRun>* runs = nullptr;
                        if (!s.GetShared(id, started, result.text, cut, runs)) {
                            s.shared.reset();
                            return false;
                        }
                        return !cut;
                    }
                    if ((!kind.empty() && kind != "n") || data.size() > 96) return false;
                    std::string ascii;
                    for (const auto ch : data) {
                        if (ch > 127) return false;
                        ascii.push_back(static_cast<char>(ch));
                    }
                    result.number = xlsx::NumericLiteral(ascii);
                    return result.number.has_value();
                }, &expression, formula_deadline);
        });
    std::string drawing_id;
    Row row;
    std::vector<uint16_t> row_formats;
    std::vector<bool> defined(s.styles.rich.size(), false);
    if (!s.styles.rich.empty() && s.styles.rich.front() != XlsxFormat{})
        AppendXlsxFormat(extras.xlsx_formats, 0, s.styles.rich.front());
    unsigned row_height = 0, row_style = 0;
    size_t abs_row = s.next_abs_row;
    size_t rel_row = 0;
    size_t next_col = 0;
    bool in_row = false, in_cell = false, in_value = false, in_inline = false, in_t = false;
    bool in_cols = false, in_merges = false;
    bool in_phonetic = false;
    enum class CellType { Number, Text, Shared, Boolean, Error };
    CellType type = CellType::Number;
    unsigned style = 0;
    size_t col = 0;
    std::wstring value, formula, row_runs;
    std::optional<XlsxTextRuns> inline_runs;
    bool in_formula = false, formula_shared = false, has_formula = false;
    unsigned formula_group = 0;

    auto store = [&] {
        if (col >= kMaxColumns) {
            s.numbers.complete = s.numbers.labels_complete = false;
            truncated = true;
            return true;
        }
        std::wstring text;
        const std::vector<XlsxTextRun>* runs = nullptr;
        if (type == CellType::Error || (has_formula && value.empty() && formula.empty()))
            s.numbers.RecordUnknown(abs_row, col);
        if (value.empty() && !formula.empty()) {
            keep_label = false;
            text = L"=" + formula;
            // Keep the shifted expression in R for source/older readers.
            // V supplies the displayed result to the native view of this batch.
            const auto answer = type == CellType::Error ? std::nullopt :
                calculate.Evaluate(formula, static_cast<unsigned>(abs_row), static_cast<unsigned>(col));
            if (answer) {
                std::wstring display;
                if (answer->number) {
                    wchar_t raw[64];
                    swprintf_s(raw, L"%.17g", *answer->number);
                    static const std::wstring general;
                    const auto& fmt = style < s.styles.format.size() ? s.styles.format[style] : general;
                    display = FormatNumber(raw, fmt, s.date1904, nullptr);
                    s.numbers.Record(abs_row, col, *answer->number);
                } else {
                    display = answer->text;
                    s.numbers.RecordText(abs_row, col, display);
                }
                row_runs += L"V\t" + std::to_wstring(rel_row) + L'\t' + std::to_wstring(col) + L'\t';
                AppendEscaped(row_runs, display);
                row_runs += L'\n';
            } else if (type != CellType::Error) s.numbers.RecordUnknown(abs_row, col);
        } else if (type == CellType::Shared && !value.empty()) {
            unsigned idx = 0;
            for (const wchar_t ch : value) {
                if (ch < L'0' || ch > L'9' || idx > 100000000u) break;
                idx = idx * 10 + static_cast<unsigned>(ch - L'0');
            }
            if (!s.GetShared(idx, started, text, truncated, runs)) return false;
        } else if (type == CellType::Boolean && !value.empty()) {
            text = value == L"1" ? L"TRUE" : L"FALSE";
        } else if (type == CellType::Text || type == CellType::Error) {
            text = std::move(value);
            if (inline_runs) runs = &inline_runs->spans;
        } else if (!value.empty()) {
            static const std::wstring general;
            const auto& format = style < s.styles.format.size() ? s.styles.format[style] : general;
            // General uses %.15g. A canonical integer up to 15 digits is already in that form.
            double number = 0;
            bool integer = format.empty() && value.size() <= 15 && (value.size() == 1 || value[0] != L'0');
            if (integer) {
                for (const wchar_t ch : value) {
                    if (ch < L'0' || ch > L'9') { integer = false; break; }
                    number = number * 10.0 + (ch - L'0');
                }
            }
            if (integer) text = std::move(value);
            else {
                number = std::nan("");
                text = FormatNumber(value, format, s.date1904, &number);
            }
            if (std::isfinite(number)) s.numbers.Record(abs_row, col, number);
            else s.numbers.RecordUnknown(abs_row, col);
        }
        if (keep_label) s.numbers.RecordText(abs_row, col, text);
        if (runs && !runs->empty())
            AppendTextRuns(row_runs, rel_row, col, std::wstring_view(text).substr(0, SafePrefix(text, kWorkbookCellChars)),
                           *runs, truncated);
        if (text.size() > kWorkbookCellChars) {
            text.resize(SafePrefix(text, kWorkbookCellChars)); text += L'\x2026'; truncated = true;
        }
        const unsigned fill = style < s.styles.fill.size() ? s.styles.fill[style] : 0;
        const auto* rich = style < s.styles.rich.size() ? &s.styles.rich[style] : nullptr;
        if (text.empty() && !fill && (!rich || !rich->border.lines)) return true;
        if (rich && style && *rich != s.styles.rich.front()) {
            if (row_formats.size() <= col) row_formats.resize(col + 1);
            row_formats[col] = static_cast<uint16_t>(style);
        }
        if (row.size() <= col) row.resize(col + 1);
        const bool bold = style < s.styles.bold.size() && s.styles.bold[style];
        row_chars += text.size() + (bold ? 2u : 0u);
        for (const wchar_t c : text) {
            if (c == L'\\' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\x0001') ++row_chars;
        }
        row[col] = bold ? std::wstring(1, L'\x0001') + text : std::move(text);
        if (fill) {
            row_chars += 24;  // F record
            wchar_t color[9];
            swprintf_s(color, L"%08X", fill);
            row[col] = std::wstring(1, L'\x0002') + color + row[col];
        }
        const unsigned tcolor = style < s.styles.text_color.size() ? s.styles.text_color[style] : 0;
        const uint8_t align = style < s.styles.align.size() ? s.styles.align[style] : 0;
        if ((tcolor || align) && extras.cell_attrs.size() < 20000u) {
            extras.cell_attrs.push_back({rel_row, col, tcolor, align});
            row_chars += (tcolor ? 24u : 0u) + (align ? 16u : 0u);
        }
        return true;
    };

    auto required = [&](size_t n, size_t columns, size_t chars) {
        return 512 + extras.col_widths.size() * 16 + n * (columns + 2) + chars + extras.xlsx_formats.size();
    };
    auto fits = [&](size_t n, size_t columns, size_t chars) {
        return required(n, columns, chars) <= payload_space;
    };
    // Advance only after a complete row and its style records fit the outgoing
    // payload. Retain an overflowing row's XML for the following chunk.
    auto finish_row = [&] {
        auto& formats = extras.xlsx_formats;
        const size_t mark = formats.size();
        if (row_height)
            formats += L"D\t" + std::to_wstring(rel_row) + L'\t' + std::to_wstring(row_height) + L'\n';
        // Adjacent cells using the same XF share one range on the wire.
        for (size_t c = 0; c < row_formats.size();) {
            const unsigned id = row_formats[c];
            const size_t first = c++;
            if (!id) continue;
            if (!defined[id]) {
                AppendXlsxFormat(formats, id, s.styles.rich[id]);
                defined[id] = true;
            }
            while (c < row_formats.size() && row_formats[c] == id) ++c;
            formats += L"B\t" + std::to_wstring(rel_row) + L'\t' + std::to_wstring(first) + L'\t' +
                       std::to_wstring(c - 1) + L'\t' + std::to_wstring(id) + L'\n';
        }
        const size_t columns = (std::max)(s.columns, row.size());
        const size_t base = required(rel_row + 1, columns, content_chars + row_chars);
        if (base + row_runs.size() > payload_space && rows.empty() && base <= payload_space) {
            // A single exceptionally rich row can exceed an entire IPC packet.
            // Preserve its text and keep as many complete runs as fit.
            const auto last = base == payload_space ? std::wstring::npos :
                              row_runs.rfind(L'\n', payload_space - base - 1);
            row_runs.resize(last == std::wstring::npos ? 0 : last + 1);
            truncated = true;
        }
        if (base + row_runs.size() > payload_space) {
            formats.resize(mark);
            extras.cell_attrs.resize(start_attrs);
            s.numbers.cells.resize(start_numbers);
            s.numbers.complete = numbers_complete;
            s.numbers.unknown.resize(start_unknown);
            s.numbers.labels.resize(start_labels);
            s.numbers.strings.resize(start_strings);
            s.numbers.labels_complete = labels_complete;
            s.numbers.unknown_complete = unknown_complete;
            cut_pos = row_start;
            has_more = true;
            return false;
        }
        if (!row_runs.empty()) formats += row_runs;
        rows.resize(rel_row + 1);
        rows.back() = std::move(row);
        content_chars += row_chars;
        s.columns = columns;
        s.next_abs_row = abs_row + 1;
        ++rows_seen;
        return true;
    };

    for (;;) {
        const size_t before = x.position();
        const auto k = s.sheet.Next(x, started, s.total_read);
        if (k == XmlReader::Kind::End) break;
        if (k == XmlReader::Kind::Open) {
            const auto n = x.name();
            if (n == "conditionalFormatting" && s.past_sheet_data && cf_pos == std::string::npos) {
                cf_pos = before;
            } else if (first_batch && n == "drawing" && x.Attr("id").size() <= 256) {
                drawing_id = x.Attr("id");
            } else if (first_batch && n == "pane" && !s.past_sheet_data && x.Attr("state") == "frozen") {
                extras.frozen_rows = (std::min<size_t>)(ToUnsigned(x.Attr("ySplit")), 16u);
                extras.frozen_cols = (std::min<size_t>)(ToUnsigned(x.Attr("xSplit")), 8u);
            } else if (first_batch && n == "cols" && !s.past_sheet_data) {
                in_cols = !x.self_closing();
            } else if (first_batch && in_cols && n == "col") {
                const unsigned cmin = ToUnsigned(x.Attr("min"));
                const unsigned cmax = ToUnsigned(x.Attr("max"));
                if (cmin && cmin <= cmax && cmin <= kMaxColumns && !x.Attr("style").empty()) {
                    const unsigned xf = ToUnsigned(x.Attr("style"));
                    for (size_t c = cmin - 1; c < cmax && c < kMaxColumns; ++c) s.column_styles[c] = xf;
                }
                const std::string wtext(x.Attr("width"));
                const double w = wtext.empty() ? 0.0 : std::strtod(wtext.c_str(), nullptr);
                if (cmin >= 1 && cmax >= cmin && w > 0.5 && w <= 255.0) {
                    const unsigned tenths = static_cast<unsigned>(std::lround(w * 10.0));
                    const unsigned last = (std::min)(cmax, static_cast<unsigned>(kMaxColumns));
                    for (unsigned c = cmin; c <= last && extras.col_widths.size() < kMaxColumns; ++c)
                        extras.col_widths.emplace_back(static_cast<size_t>(c - 1), tenths);
                }
            } else if (n == "mergeCells") {
                in_merges = !x.self_closing();
            } else if (in_merges && n == "mergeCell" && extras.merges.size() < 2048u) {
                const auto ref = x.Attr("ref");
                const size_t colon = ref.find(':');
                size_t r0 = 0, c0 = 0, r1 = 0, c1 = 0;
                if (colon != std::string_view::npos &&
                    ParseCellCoord(ref.substr(0, colon), r0, c0) &&
                    ParseCellCoord(ref.substr(colon + 1), r1, c1) &&
                    r0 <= r1 && c0 <= c1 && r0 < 1048576u && c0 < kMaxColumns) {
                    extras.merges.push_back({r0, c0, (std::min<size_t>)(r1, 1048575u), (std::min)(c1, kMaxColumns - 1)});
                }
            } else if (!s.past_sheet_data && n == "row") {
                const unsigned r = ToUnsigned(x.Attr("r"));
                abs_row = r ? static_cast<size_t>(r - 1) : s.next_abs_row;
                if (abs_row < s.next_abs_row || abs_row >= 1048576u) {
                    truncated = true;
                    in_row = false;
                    continue;
                }
                rel_row = abs_row - base_row;
                if (rel_row >= max_rows) {
                    // A missing run of row numbers represents empty rows.
                    if (fits(max_rows, (std::max)(s.columns, size_t{1}), content_chars)) {
                        rows.resize(max_rows);
                        s.next_abs_row = base_row + max_rows;
                    }
                    cut_pos = before;
                    has_more = true;
                    break;
                }
                if ((rows_seen & 63u) == 0 &&
                    (IsCurrentRequestCancelled() || GetTickCount64() - started >= kXlsxBudgetMs)) return false;
                row_start = before;
                row_chars = 0;
                start_attrs = extras.cell_attrs.size();
                start_numbers = s.numbers.cells.size();
                numbers_complete = s.numbers.complete;
                start_unknown = s.numbers.unknown.size();
                unknown_complete = s.numbers.unknown_complete;
                start_labels = s.numbers.labels.size();
                start_strings = s.numbers.strings.size();
                labels_complete = s.numbers.labels_complete;
                row.clear();
                row_formats.clear();
                row_runs.clear();
                row_height = PointTenths(x.Attr("ht"));
                row_style = ToUnsigned(x.Attr("s"));
                in_row = !x.self_closing();
                next_col = 0;
                if (!in_row && !finish_row()) break;
            } else if (!s.past_sheet_data && n == "c" && in_row) {
                const auto ref = x.Attr("r");
                const size_t parsed = ref.empty() ? static_cast<size_t>(-1) : ColumnIndex(ref);
                col = parsed == static_cast<size_t>(-1) ? next_col : parsed;
                next_col = col + 1;
                const auto t = x.Attr("t");
                type = t == "s" ? CellType::Shared : t == "b" ? CellType::Boolean :
                       t == "e" ? CellType::Error : (t == "str" || t == "inlineStr" || t == "d") ?
                       CellType::Text : CellType::Number;
                keep_label = type == CellType::Shared || (type == CellType::Text && t != "d");
                const auto xf = x.Attr("s");
                style = !xf.empty() ? ToUnsigned(xf) :
                        row_style || col >= kMaxColumns ? row_style : s.column_styles[col];
                value.clear();
                formula.clear();
                has_formula = false;
                inline_runs.reset();
                in_cell = !x.self_closing();
                if (!in_cell) { value.clear(); if (!store()) return false; }
            } else if (in_cell && n == "v") {
                in_value = !x.self_closing();
            } else if (in_cell && n == "is") {
                in_inline = !x.self_closing();
            } else if (in_inline && n == "t") {
                in_t = !x.self_closing();
            } else if (in_inline && n == "rPh") {
                in_phonetic = !x.self_closing();
            } else if (in_inline && !in_phonetic && (n == "rPr" || (inline_runs && inline_runs->in_properties))) {
                if (!inline_runs) inline_runs.emplace();
                inline_runs->Open(x, value.size(), s.styles.theme);
            } else if (in_cell && n == "f") {
                has_formula = true;
                formula_shared = x.Attr("t") == "shared" && !x.Attr("si").empty();
                formula_group = ToUnsigned(x.Attr("si"));
                in_formula = !x.self_closing();
                if (!in_formula && formula_shared)
                    s.formulas.Resolve(formula_group, static_cast<long long>(abs_row),
                                       static_cast<long long>(col), formula);
            }
        } else if (k == XmlReader::Kind::Close) {
            const auto n = x.name();
            if (n == "cols") in_cols = false;
            else if (n == "mergeCells") in_merges = false;
            else if (n == "c" && in_cell) { if (!store()) return false; in_cell = false; }
            else if (n == "v") in_value = false;
            else if (n == "f" && in_formula) {
                in_formula = false;
                if (formula_shared)
                    s.formulas.Resolve(formula_group, static_cast<long long>(abs_row),
                                       static_cast<long long>(col), formula);
            }
            else if (n == "is") in_inline = false;
            else if (n == "t") in_t = false;
            else if (n == "rPh") in_phonetic = false;
            else if (in_inline && inline_runs && !in_phonetic) inline_runs->Close(n, value.size());
            else if (n == "row" && in_row) {
                in_row = false;
                if (!finish_row()) break;
            }
            else if (n == "sheetData") s.past_sheet_data = true;
        } else if (k == XmlReader::Kind::Text && !s.past_sheet_data) {
            if (in_value || (in_inline && in_t && !in_phonetic)) {
                if (value.empty()) value = x.Text();
                else value += x.Text();
            }
            else if (in_formula) formula += x.Text();
        }
    }

    if (s.sheet.failed) return false;
    if (s.sheet.cut) truncated = true;
    if (has_more) {
        s.sheet.buf.erase(0, cut_pos);
        if (!s.columns && !rows.empty()) s.columns = 1;
    } else {
        while (!rows.empty() && rows.back().empty()) rows.pop_back();
        s.sheet.zip.Close();
    }
    // mergeCells follows sheetData and may describe an earlier packet.
    // Coordinates remain absolute so the view can refresh an existing anchor.
    for (const auto& m : extras.merges) {
        if (m.r0 >= base_row + rows.size()) continue;
        if (m.c1 + 1 > s.columns) {
            if (fits(rows.size(), m.c1 + 1, content_chars)) s.columns = m.c1 + 1;
            else truncated = true;
        }
        if (!first_batch && m.c1 < s.columns) {
            const auto end = (std::min)(m.r1, base_row + rows.size() - 1);
            if (end == m.r0 && m.c0 == m.c1) continue;
            const auto record = L"M\t" + std::to_wstring(m.r0) + L'\t' + std::to_wstring(m.c0) +
                                L'\t' + std::to_wstring(end) + L'\t' + std::to_wstring(m.c1) + L'\n';
            if (!fits(rows.size(), s.columns, content_chars + record.size())) { truncated = true; break; }
            extras.xlsx_formats += record;
        }
    }
    if (!first_batch) extras.merges.clear();
    if (!drawing_list.objects.empty()) {
        const bool linked = drawing_id.empty() ? has_more : drawing_id == drawing_list.id;
        if (!linked || s.request_depth > 1) {
            extras.xlsx_overlay.clear();
        } else {
            bool deferred = !extras.xlsx_overlay.empty();
            if (!deferred && !RenderXlsxDrawings(s, sheets, rows, drawing_list.objects, drawing_space, started,
                                                  extras.xlsx_overlay, extras.assets)) {
                if (IsCurrentRequestCancelled()) return false;
                // Never publish a timed-out prefix. A fresh drawing request
                // can render this small sheet in groups with its own deadline.
                extras.assets.clear();
                drawing_list.Defer(extras.xlsx_overlay, AppendEscaped);
                deferred = true;
            }
            if (deferred) RememberXlsxDrawings(s, sheets, std::move(drawing_list));
        }
    }
    // The rule XML follows sheetData. Keep text and raw numbers distinct
    // across batches so numeric formatting cannot change comparisons.
    payload_space += drawing_space;
    const size_t used = required(rows.size(), s.columns, content_chars) +
                        extras.merges.size() * 32 + extras.xlsx_overlay.size();
    size_t remaining = payload_space > used ? payload_space - used : 0;
    // The ZIP reader may already have buffered the end of the sheet.
    // Resolve self-contained rules now without another read or moving
    // the stream cursor. Do not accept a partial set of priority rules.
    if (first_batch && has_more && !s.sheet.cut && remaining && s.sheet.buf.size() <= 128 * 1024 &&
        s.sheet.buf.find("conditionalFormatting") != std::string::npos &&
        GetTickCount64() - started < kXlsxBudgetMs) {
        XmlReader pending(s.sheet.buf);
        size_t after_rows = std::string::npos;
        for (auto k = pending.Next(); k != XmlReader::Kind::End; k = pending.Next()) {
            if (IsCurrentRequestCancelled()) return false;
            if (k != XmlReader::Kind::Close) continue;
            if (pending.name() == "sheetData") after_rows = pending.position();
            if (pending.name() == "worksheet") { cf_pos = after_rows; break; }
        }
    }
    if (!s.sheet.cut && cf_pos != std::string::npos && remaining &&
        GetTickCount64() - started < kXlsxBudgetMs) {
        XmlReader tail(std::string_view(s.sheet.buf).substr(cf_pos));
        const auto rules = xlsx::ReadRules(tail, s.styles.dxfs,
            [&](const auto& node) { return ResolveXlsxColor(node, s.styles.theme); }, ToUnsigned);
        extras.xlsx_overlay += xlsx::Evaluate(rules, s.numbers, remaining, s.next_abs_row, s.columns, has_more);
    }
    return true;
}

bool MakeCsvTable(const std::wstring& path, std::wstring_view extension, std::wstring& payload,
                  uint32_t& bytes_read, bool& truncated, ipc::PreviewTextEncoding& encoding) {
    TableFileStamp stamp{};
    const bool have_stamp = GetTableFileStamp(path, stamp);
    // Large CSV (>512 KB): stream the first 256 KB aligned on a newline so huge
    // multi-hundred-MB CSVs open in ~2ms, then resume on scroll via MakeCsvTableChunk.
    if (have_stamp && stamp.size > kCsvStreamThresholdBytes) {
        std::vector<char> raw;
        uint64_t next_offset = 0, file_size = 0;
        bool eof = true;
        if (ReadFileSliceAligned(path, 0, kCsvStreamChunkBytes, raw, next_offset, file_size, eof)) {
            std::wstring text;
            const bool cut_flag = !eof;
            if (DecodeBytes(raw, cut_flag, text, encoding) &&
                encoding != ipc::PreviewTextEncoding::Utf16Le &&
                encoding != ipc::PreviewTextEncoding::Utf16Be &&
                encoding != ipc::PreviewTextEncoding::Utf32Le &&
                encoding != ipc::PreviewTextEncoding::Utf32Be &&
                text.find(L'\0') == std::wstring::npos) {
                const wchar_t delimiter = DetectDelimiter(text, extension);
                std::vector<Row> rows;
                size_t columns = 0;
                bool more = !eof;
                if (ParseCsv(text, delimiter, rows, columns, more)) {
                    g_csv_stream = CsvStreamSession{path, stamp, delimiter, encoding, columns, next_offset, 1};
                    const wchar_t* detail = delimiter == L'\t' ? L"tab" : delimiter == L';' ? L"semicolon"
                                          : delimiter == L'|' ? L"pipe" : L"comma";
                    payload = L"PULSETBL\t1\n";
                    const size_t slash = path.find_last_of(L"\\/");
                    std::wstring source;
                    AppendEscaped(source, std::wstring_view(text).substr(0, SafePrefix(text, kMaxSourceChars)));
                    more |= text.size() > kMaxSourceChars;
                    truncated = AppendSheet(payload, L"csv", slash == std::wstring::npos ? path : path.substr(slash + 1),
                                            rows, columns, more, detail, GuessHeader(rows),
                                            ipc::kPreviewMaxTableChars - source.size() - 64);
                    payload += L"X\t";
                    payload += source;
                    payload += L'\n';
                    bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(next_offset, 0xFFFFFFFFull));
                    return true;
                }
            }
        }
    }
    std::wstring text;
    bool cut = false;
    if (!ReadTextFile(path, kMaxCsvBytes, text, cut, bytes_read, encoding)) return false;
    if (text.find(L'\0') != std::wstring::npos) return false;  // binary
    const wchar_t delimiter = DetectDelimiter(text, extension);
    std::vector<Row> rows;
    size_t columns = 0;
    bool more = cut;
    if (!ParseCsv(text, delimiter, rows, columns, more)) return false;
    const wchar_t* detail = delimiter == L'\t' ? L"tab" : delimiter == L';' ? L"semicolon"
                          : delimiter == L'|' ? L"pipe" : L"comma";
    payload = L"PULSETBL\t1\n";
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring source;
    AppendEscaped(source, std::wstring_view(text).substr(0, SafePrefix(text, kMaxSourceChars)));
    more |= text.size() > kMaxSourceChars;
    truncated = AppendSheet(payload, L"csv", slash == std::wstring::npos ? path : path.substr(slash + 1), rows,
                columns, more, detail, GuessHeader(rows),
                ipc::kPreviewMaxTableChars - source.size() - 64);
    payload += L"X\t";
    payload += source;
    payload += L'\n';
    return true;
}

bool MakeCsvTableChunk(const std::wstring& path, std::wstring_view extension, std::wstring& payload,
                       uint32_t& bytes_read, bool& truncated, uint32_t chunk_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (chunk_index == 0) return false;
    TableFileStamp stamp{};
    if (!GetTableFileStamp(path, stamp)) return false;
    if (g_csv_stream.path != path || !(g_csv_stream.stamp == stamp) ||
        g_csv_stream.next_chunk != chunk_index) {
        // Re-bootstrap sequentially if session was evicted or host restarted.
        std::wstring ignored;
        uint32_t b = 0;
        bool tr = false;
        ipc::PreviewTextEncoding enc = ipc::PreviewTextEncoding::Utf8;
        if (!MakeCsvTable(path, extension, ignored, b, tr, enc)) return false;
        if (g_csv_stream.path != path || g_csv_stream.next_chunk > chunk_index) return false;
        while (g_csv_stream.next_chunk < chunk_index) {
            std::vector<char> skip;
            uint64_t next_off = 0, fsz = 0;
            bool eof = true;
            if (!ReadFileSliceAligned(path, g_csv_stream.next_offset, kCsvStreamChunkBytes, skip, next_off, fsz, eof))
                return false;
            g_csv_stream.next_offset = next_off;
            ++g_csv_stream.next_chunk;
            if (eof && g_csv_stream.next_chunk < chunk_index) return false;
        }
    }
    std::vector<char> raw;
    uint64_t next_offset = 0, file_size = 0;
    bool eof = true;
    if (!ReadFileSliceAligned(path, g_csv_stream.next_offset, kCsvStreamChunkBytes, raw, next_offset, file_size, eof))
        return false;
    std::wstring text;
    if (!DecodeChunkRaw(raw, g_csv_stream.encoding, text)) return false;
    std::vector<Row> rows;
    size_t columns = g_csv_stream.columns;
    bool parse_cut = false;
    ParseCsv(text, g_csv_stream.delimiter, rows, columns, parse_cut);
    g_csv_stream.columns = (std::max)(g_csv_stream.columns, columns);
    g_csv_stream.next_offset = next_offset;
    ++g_csv_stream.next_chunk;

    const size_t limit = ipc::kPreviewMaxTableChars;
    std::wstring body;
    body.reserve(65536);
    size_t written = 0;
    for (const Row& row : rows) {
        std::wstring line = L"R";
        for (size_t c = 0; c < g_csv_stream.columns; ++c) {
            line += L'\t';
            if (c < row.size()) AppendEscaped(line, row[c]);
        }
        line += L'\n';
        if (body.size() + line.size() + 256 > limit) { eof = false; break; }
        body += line;
        ++written;
    }
    truncated = !eof;
    bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(next_offset, 0xFFFFFFFFull));
    payload = L"PULSETBLCHUNK\t1\nH\t0\t" + std::to_wstring(chunk_index) + L"\t" +
              std::to_wstring(g_csv_stream.columns) + L"\t" + std::to_wstring(written) + L"\t" +
              (truncated ? L"1" : L"0") + L"\n";
    payload += body;
    return true;
}

static bool ReadXlsxWorkbook(const std::wstring& path, const PreviewFileStamp& stamp, uint32_t sheet_index,
                             XlsxStreamSession& session, std::vector<xlsx::SheetRef>& sheets,
                             size_t& total_sheets, size_t& metadata_chars) {
    uint64_t total = 0;
    std::string workbook, rels, styles_xml;
    // Parts are found through relationships: not every generator names the
    // workbook, its sheets, shared strings and styles the way Excel does,
    // and a missed shared-strings part left every text cell empty.
    std::string workbook_part(kDefaultWorkbook);
    {
        std::string package_rels;
        if (ReadPart(path, "_rels/.rels", package_rels, nullptr, total)) {
            XmlReader x(package_rels);
            for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
                if (k == XmlReader::Kind::Open && x.name() == "Relationship" &&
                    RelationshipTypeIs(x.Attr("Type"), "officeDocument") &&
                    InternalPartTarget(x.Attr("TargetMode"), x.Attr("Target"))) {
                    workbook_part = ResolvePartTarget("", x.Attr("Target"));
                    break;
                }
            }
        }
    }
    bool workbook_cut = false;
    bool have_workbook = ReadPart(path, workbook_part, workbook, &workbook_cut, total);
    if (!have_workbook && workbook_part != kDefaultWorkbook) {
        workbook_part = kDefaultWorkbook;
        have_workbook = ReadPart(path, workbook_part, workbook, &workbook_cut, total);
    }
    if (!have_workbook || workbook_cut) return false;
    ReadPart(path, RelationshipsPart(workbook_part), rels, nullptr, total);
    // Sheet order and names from the workbook, targets from its relationships.
    std::map<std::string, std::string> targets;
    std::string shared_part = "xl/sharedStrings.xml", styles_part = "xl/styles.xml", theme_part = "xl/theme/theme1.xml";
    {
        XmlReader x(rels);
        for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
            if (IsCurrentRequestCancelled()) return false;
            if (k != XmlReader::Kind::Open || x.name() != "Relationship" ||
                !InternalPartTarget(x.Attr("TargetMode"), x.Attr("Target"))) continue;
            const std::string target = ResolvePartTarget(workbook_part, x.Attr("Target"));
            const auto type = x.Attr("Type");
            if (RelationshipTypeIs(type, "sharedStrings")) shared_part = target;
            else if (RelationshipTypeIs(type, "styles")) styles_part = target;
            else if (RelationshipTypeIs(type, "theme")) theme_part = target;
            else if (!x.Attr("Id").empty() && (type.empty() || RelationshipTypeIs(type, "worksheet") ||
                                              RelationshipTypeIs(type, "chartsheet"))) {
                auto [it, inserted] = targets.emplace(std::string(x.Attr("Id")), target);
                if (!inserted) it->second.clear();
            }
        }
    }
    bool metadata_full = false;
    bool date1904 = false;
    {
        XmlReader x(workbook);
        for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
            if (IsCurrentRequestCancelled()) return false;
            if (k != XmlReader::Kind::Open) continue;
            if (x.name() == "workbookPr") {
                const auto value = x.Attr("date1904");
                date1904 = value == "1" || value == "true";
            }
            if (x.name() != "sheet") continue;
            const auto state = x.Attr("state");
            ++total_sheets;
            const auto rel = targets.find(std::string(x.Attr("id")));
            auto name = XmlReader::Unescape(XmlReader::Utf8(x.Attr("name")));
            const bool name_cut = name.size() > 256;
            name.resize(SafePrefix(name, 256));
            // Reserve metadata before cell data so content cannot displace later tabs.
            const size_t reserve = name.size() * 2 + 512;
            if (metadata_full || metadata_chars + reserve > ipc::kPreviewMaxTableChars / 2) {
                metadata_full = true;
                continue;
            }
            metadata_chars += reserve;
            sheets.push_back({std::move(name), rel == targets.end() ? std::string() : rel->second,
                              state == "hidden" || state == "veryHidden", name_cut});
        }
    }
    if (sheet_index >= sheets.size()) return false;
    Styles styles;
    if (!sheets[sheet_index].hidden && !sheets[sheet_index].part.empty()) {
        if (ReadPart(path, styles_part, styles_xml, nullptr, total)) {
            std::string theme_xml;
            ReadPart(path, theme_part, theme_xml, nullptr, total);
            styles = ReadStyles(styles_xml, theme_xml);
        }
    }
    if (session.shared_part != shared_part) session.shared.reset();
    session.path = path;
    session.stamp = stamp;
    session.sheet_index = sheet_index;
    session.styles = std::move(styles);
    session.sheet_part = sheets[sheet_index].part;
    session.shared_part = std::move(shared_part);
    session.date1904 = date1904;
    session.total_read = total;
    return !IsCurrentRequestCancelled();
}

bool MakeXlsxTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                   uint32_t sheet_index) {
    const XlsxRequestScope request;
    payload.clear();
    bytes_read = 0;
    const ULONGLONG started = GetTickCount64();
    const auto stamp = ReadPreviewFileStamp(path);
    // A replay for a missing continuation needs a live XML reader. Only an
    // ordinary open or tab switch is allowed to reuse the first response.
    bool cached_more = false;
    if (g_xlsx_stream.request_depth == 1 &&
        g_xlsx_first_pages.Get(path, stamp, sheet_index, payload, bytes_read, cached_more)) return true;
    g_xlsx_stream.Reset(stamp.valid && g_xlsx_stream.path == path && g_xlsx_stream.stamp == stamp);
    if (IsCurrentRequestCancelled()) {
        g_xlsx_stream.Reset();
        return false;
    }
    using xlsx::SheetRef;
    std::vector<SheetRef> sheets;
    size_t total_sheets = 0, metadata_chars = 0;
    if (!ReadXlsxWorkbook(path, stamp, sheet_index, g_xlsx_stream, sheets, total_sheets, metadata_chars)) return false;
    uint64_t total = g_xlsx_stream.total_read;
    payload = L"PULSETBL\t1\n";
    size_t loaded = 0;
    bool cacheable = false;
    OfficePageCache::Assets assets;
    for (size_t index = 0; index < sheets.size(); ++index) {
        const SheetRef& sheet = sheets[index];
        std::vector<Row> rows;
        SheetExtras extras;
        size_t columns = 0;
        bool truncated = sheet.name_cut, cut = false;
        std::wstring reason;
        bool read = false;
        if (sheet.hidden) reason = L"hidden";
        else if (sheet.part.empty()) reason = L"missing-relationship";
        else if (index != sheet_index) reason = L"not-loaded";
        else if (GetTickCount64() - started >= kXlsxBudgetMs) reason = L"time-limit";
        else if (payload.size() + metadata_chars + 512 >= ipc::kPreviewMaxTableChars) reason = L"payload-limit";
        else {
            g_xlsx_stream.next_chunk = 1;
            if (g_xlsx_stream.sheet.zip.Open(path, sheet.part)) {
                bool has_more = false;
                if (ParseXlsxBatch(g_xlsx_stream, true, kXlsxStreamBatchRows, started,
                                   rows, extras, has_more, truncated,
                                   ipc::kPreviewMaxTableChars - payload.size() - metadata_chars - 128, sheets)) {
                    read = true;
                    cacheable = !truncated;
                    assets = std::move(extras.assets);
                    columns = g_xlsx_stream.columns;
                    total = g_xlsx_stream.total_read;
                    if (has_more) {
                        cut = true;
                        g_xlsx_stream.active = true;
                    } else {
                        g_xlsx_stream.Reset();
                    }
                    ++loaded;
                } else {
                    g_xlsx_stream.Reset();
                    rows.clear();
                    extras = {};
                    columns = 0;
                    reason = GetTickCount64() - started >= kXlsxBudgetMs ? L"time-limit" : L"read-failed";
                }
            } else {
                reason = L"read-failed";
            }
        }
        metadata_chars -= sheet.name.size() * 2 + 512;
        AppendSheet(payload, L"xlsx", sheet.name, rows, columns,
                    truncated || cut || (!read && reason != L"not-loaded"), reason, false,
                    ipc::kPreviewMaxTableChars - metadata_chars - 128, read ? &extras : nullptr);
        if (read && cut && !truncated) payload += L"Q\trows\n";
    }
    if (IsCurrentRequestCancelled() || (stamp.valid && ReadPreviewFileStamp(path) != stamp)) {
        g_xlsx_stream.Reset();
        payload.clear();
        return false;
    }
    payload += L"W\t" + std::to_wstring(total_sheets) + L'\t' + std::to_wstring(loaded) +
               L'\t' + std::to_wstring(sheet_index) + L'\n';
    bytes_read = static_cast<uint32_t>((std::min)(total, uint64_t{0xFFFFFFFFu}));
    if (g_xlsx_stream.active) g_xlsx_stream.formula_sheets = std::move(sheets);
    if (cacheable && g_xlsx_stream.request_depth == 1)
        g_xlsx_first_pages.Put(path, stamp, sheet_index, payload, bytes_read, g_xlsx_stream.active, std::move(assets));
    return true;
}

static bool MakeXlsxDrawingChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                                 uint32_t sheet_index, uint32_t chunk_index) {
    if (chunk_index - kDrawingChunkBase > (kSheetDrawingLimit - 1) / kDrawingBatch || IsCurrentRequestCancelled())
        return false;
    const auto started = GetTickCount64();
    const auto stamp = ReadPreviewFileStamp(path);
    if (!stamp.valid) return false;
    const uint64_t key = (static_cast<uint64_t>(sheet_index) << 32) | chunk_index;
    bool unused = false;
    if (g_xlsx_drawing_pages.Get(path, stamp, key, payload, bytes_read, unused)) {
        if (!IsCurrentRequestCancelled() && ReadPreviewFileStamp(path) == stamp) return true;
        payload.clear();
        bytes_read = 0;
        return false;
    }

    if (!g_xlsx_drawings || g_xlsx_drawings->source.path != path || g_xlsx_drawings->source.stamp != stamp ||
        g_xlsx_drawings->source.sheet_index != sheet_index) {
        // A direct jump to a late group must not reopen or replay row pages.
        auto next = std::make_unique<XlsxDrawingSession>();
        auto& source = next->source;
        size_t total_sheets = 0, metadata_chars = 0;
        if (!ReadXlsxWorkbook(path, stamp, sheet_index, source, next->sheets, total_sheets, metadata_chars) ||
            next->sheets[sheet_index].hidden || source.sheet_part.empty() ||
            !xlsx::ReadDrawingList<XmlReader>(path, source.sheet_part, source.styles.theme, source.total_read,
                                              started, kXlsxBudgetMs, next->list)) return false;
        g_xlsx_drawings = std::move(next);
    }
    auto& session = *g_xlsx_drawings;
    const auto group = session.list.Group(chunk_index);
    if (group.empty()) return false;

    std::wstring packet = L"PULSEDRAW\t1\nH\t" + std::to_wstring(sheet_index) +
                          L'\t' + std::to_wstring(chunk_index) + L'\n';
    OfficePageCache::Assets assets;
    auto& s = session.source;
    const bool complete = RenderXlsxDrawings(s, session.sheets, {}, group, ipc::kPreviewMaxTableChars,
                                             started, packet, assets);
    s.shared.reset();
    const auto total = std::exchange(s.total_read, 0);
    if (!complete || IsCurrentRequestCancelled() || ReadPreviewFileStamp(path) != stamp) return false;
    payload = std::move(packet);
    bytes_read = static_cast<uint32_t>((std::min)(total, uint64_t{0xffffffffu}));
    // A broken object can be skipped without losing its neighbours. Only
    // memoize intact groups so an asset creation failure can be retried.
    if (static_cast<size_t>(std::count(payload.begin(), payload.end(), L'\n')) == group.size() + 2)
        g_xlsx_drawing_pages.Put(path, stamp, key, payload, bytes_read, false, std::move(assets));
    return true;
}

bool MakeOoxmlTableChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                        bool& truncated, uint32_t sheet_index, uint32_t chunk_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (chunk_index >= kDrawingChunkBase)
        return MakeXlsxDrawingChunk(path, payload, bytes_read, sheet_index, chunk_index);
    const XlsxRequestScope request;
    if (chunk_index == 0) return false;
    const auto stamp = ReadPreviewFileStamp(path);
    if (IsCurrentRequestCancelled() || !stamp.valid) {
        g_xlsx_stream.Reset();
        return false;
    }
    const uint64_t key = (static_cast<uint64_t>(sheet_index) << 32) | chunk_index;
    if (g_xlsx_chunks.Get(path, stamp, key, payload, bytes_read, truncated)) return true;
    if (!g_xlsx_stream.active || g_xlsx_stream.path != path || !(g_xlsx_stream.stamp == stamp) ||
        g_xlsx_stream.sheet_index != sheet_index || g_xlsx_stream.next_chunk > chunk_index) {
        // Re-open and advance cleanly if session was evicted or host restarted.
        std::wstring ignored;
        uint32_t b = 0;
        if (!MakeXlsxTable(path, ignored, b, sheet_index)) return false;
        if (!g_xlsx_stream.active || g_xlsx_stream.next_chunk > chunk_index ||
            g_xlsx_stream.stamp != stamp) return false;
    }
    // Replayed packets do not advance the reader. On a later miss, walk
    // forward from the last live cursor instead of reopening the workbook.
    if (g_xlsx_stream.next_chunk < chunk_index) {
        const ULONGLONG started = GetTickCount64();
        while (g_xlsx_stream.active && g_xlsx_stream.next_chunk < chunk_index) {
            std::vector<Row> skip_rows;
            SheetExtras skip_extras;
            bool more = false, cut = false;
            if (!ParseXlsxBatch(g_xlsx_stream, false, kXlsxStreamBatchRows, started,
                                skip_rows, skip_extras, more, cut)) {
                g_xlsx_stream.Reset();
                return false;
            }
            ++g_xlsx_stream.next_chunk;
            if (!more) {
                g_xlsx_stream.Reset();
                if (g_xlsx_stream.next_chunk < chunk_index) return false;
            }
        }
        if (!g_xlsx_stream.active) return false;
    }

    const ULONGLONG started = GetTickCount64();
    std::vector<Row> rows;
    SheetExtras extras;
    bool has_more = false;
    bool cell_cut = false;
    if (!ParseXlsxBatch(g_xlsx_stream, false, kXlsxStreamBatchRows, started,
                        rows, extras, has_more, cell_cut) || IsCurrentRequestCancelled() ||
        ReadPreviewFileStamp(path) != stamp) {
        g_xlsx_stream.Reset();
        return false;
    }
    ++g_xlsx_stream.next_chunk;
    const size_t cols = g_xlsx_stream.columns;
    const uint64_t total = g_xlsx_stream.total_read;
    if (!has_more) g_xlsx_stream.Reset();

    const size_t limit = ipc::kPreviewMaxTableChars;
    std::wstring body;
    body.reserve(65536);
    size_t written = 0;
    for (const Row& row : rows) {
        const size_t mark = body.size();
        body += L'R';
        for (size_t c = 0; c < cols; ++c) {
            body += L'\t';
            if (c < row.size()) {
                const std::wstring_view cell(row[c]);
                AppendEscaped(body, cell.size() >= 9 && cell[0] == L'\x0002' ? cell.substr(9) : cell);
            }
        }
        body += L'\n';
        for (size_t c = 0; c < row.size(); ++c) {
            if (row[c].size() >= 9 && row[c][0] == L'\x0002')
                body += L"F\t" + std::to_wstring(written) + L"\t" + std::to_wstring(c) + L"\t" + row[c].substr(1, 8) + L"\n";
        }
        if (body.size() + 512 > limit) { body.resize(mark); has_more = true; break; }
        ++written;
    }
    body += extras.xlsx_formats;
    for (const auto& attr : extras.cell_attrs) {
        if (attr.row >= written || attr.col >= cols) continue;
        if (attr.text_color) {
            wchar_t color[16];
            swprintf_s(color, L"%08X", attr.text_color);
            std::wstring rec = L"K\t" + std::to_wstring(attr.row) + L'\t' +
                               std::to_wstring(attr.col) + L'\t' + color + L'\n';
            if (body.size() + rec.size() + 256 > limit) break;
            body += rec;
        }
        if (attr.align) {
            std::wstring rec = L"A\t" + std::to_wstring(attr.row) + L'\t' +
                               std::to_wstring(attr.col) + L'\t' + std::to_wstring(attr.align) + L'\n';
            if (body.size() + rec.size() + 256 > limit) break;
            body += rec;
        }
    }
    if (IsCurrentRequestCancelled()) {
        g_xlsx_stream.Reset();
        return false;
    }
    if (body.size() + extras.xlsx_overlay.size() + 256 <= limit) body += extras.xlsx_overlay;
    truncated = has_more;
    bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(total, 0xFFFFFFFFull));
    payload = L"PULSETBLCHUNK\t1\nH\t" + std::to_wstring(sheet_index) + L"\t" +
              std::to_wstring(chunk_index) + L"\t" + std::to_wstring(cols) + L"\t" +
              std::to_wstring(written) + L"\t" + (has_more ? L"1" : L"0") + L"\n";
    payload += body;
    if (cell_cut || written != rows.size()) payload += L"Q\tcut\n";
    if (!cell_cut && written == rows.size())
        g_xlsx_chunks.Put(path, stamp, key, payload, bytes_read, has_more);
    return true;
}

bool MakeOdsTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                  uint32_t sheet_index) {
    payload.clear();
    bytes_read = 0;
    uint64_t total = 0;
    std::string xml;
    bool xml_cut = false;
    if (!ReadPart(path, "content.xml", xml, &xml_cut, total) || xml.empty()) return false;
    struct OdsSheet {
        std::wstring name;
        std::vector<Row> rows;
        SheetExtras extras;
        size_t cols = 0;
        bool truncated = false;
    };
    std::vector<OdsSheet> sheets;
    XmlReader x(xml);
    size_t current_table = static_cast<size_t>(-1);
    bool in_row = false, in_cell = false, in_p = false;
    unsigned row_repeat = 1, col_repeat = 1, col_span = 1, row_span = 1;
    Row current_row;
    std::wstring cell_text;
    for (auto k = x.Next(); k != XmlReader::Kind::End; k = x.Next()) {
        if (k == XmlReader::Kind::Open) {
            const auto n = x.name();
            if (n == "table") {
                OdsSheet s;
                s.name = XmlReader::Unescape(XmlReader::Utf8(x.Attr("name")));
                if (s.name.empty()) s.name = L"Sheet" + std::to_wstring(sheets.size() + 1);
                if (s.name.size() > 256) s.name.resize(SafePrefix(s.name, 256));
                current_table = sheets.size();
                sheets.push_back(std::move(s));
            } else if (current_table != static_cast<size_t>(-1) && n == "table-row") {
                row_repeat = (std::max)(1u, ToUnsigned(x.Attr("number-rows-repeated")));
                current_row.clear();
                in_row = !x.self_closing();
            } else if (in_row && (n == "table-cell" || n == "covered-table-cell")) {
                col_repeat = (std::max)(1u, ToUnsigned(x.Attr("number-columns-repeated")));
                col_span = (std::max)(1u, ToUnsigned(x.Attr("number-columns-spanned")));
                row_span = (std::max)(1u, ToUnsigned(x.Attr("number-rows-spanned")));
                cell_text.clear();
                in_cell = !x.self_closing();
                if (!in_cell && current_table == sheet_index) {
                    const size_t fill_n = (std::min<size_t>)(col_repeat, kMaxColumns - (std::min)(current_row.size(), kMaxColumns));
                    current_row.resize(current_row.size() + fill_n);
                }
            } else if (in_cell && n == "p") {
                if (!cell_text.empty()) cell_text += L'\n';
                in_p = !x.self_closing();
            } else if (in_p && n == "s") {
                const unsigned c = (std::max)(1u, ToUnsigned(x.Attr("c")));
                cell_text.append((std::min)(c, 32u), L' ');
            } else if (in_p && n == "tab") {
                cell_text += L'\t';
            } else if (in_p && n == "line-break") {
                cell_text += L'\n';
            }
        } else if (k == XmlReader::Kind::Close) {
            const auto n = x.name();
            if (n == "p") {
                in_p = false;
            } else if ((n == "table-cell" || n == "covered-table-cell") && in_cell) {
                in_cell = false;
                if (current_table == sheet_index) {
                    auto& s = sheets[current_table];
                    if (cell_text.size() > kMaxCellChars) {
                        cell_text.resize(SafePrefix(cell_text, kMaxCellChars));
                        cell_text += L'\x2026';
                        s.truncated = true;
                    }
                    const size_t start_col = current_row.size();
                    const size_t r0 = s.rows.size();
                    if ((col_span > 1 || row_span > 1) && start_col < kMaxColumns && r0 < kMaxRows &&
                        s.extras.merges.size() < 2048u) {
                        s.extras.merges.push_back({r0, start_col,
                            (std::min)(r0 + row_span - 1, kMaxRows - 1),
                            (std::min)(start_col + col_span - 1, kMaxColumns - 1)});
                    }
                    const size_t cap = (std::min<size_t>)(col_repeat, kMaxColumns - (std::min)(start_col, kMaxColumns));
                    if (cell_text.empty()) {
                        current_row.resize(start_col + cap);
                    } else {
                        for (size_t i = 0; i < cap; ++i) current_row.push_back(cell_text);
                    }
                }
            } else if (n == "table-row" && in_row) {
                in_row = false;
                if (current_table == sheet_index) {
                    auto& s = sheets[current_table];
                    while (!current_row.empty() && current_row.back().empty()) current_row.pop_back();
                    if (!current_row.empty()) {
                        s.cols = (std::max)(s.cols, current_row.size());
                        const size_t reps = (std::min<size_t>)(row_repeat, kMaxRows - (std::min)(s.rows.size(), kMaxRows));
                        for (size_t r = 0; r < reps; ++r) s.rows.push_back(current_row);
                        if (row_repeat > reps) s.truncated = true;
                    } else if (!s.rows.empty() && s.rows.size() + row_repeat < kMaxRows && row_repeat <= 32) {
                        for (unsigned r = 0; r < row_repeat; ++r) s.rows.emplace_back();
                    }
                }
            } else if (n == "table") {
                current_table = static_cast<size_t>(-1);
            }
        } else if (k == XmlReader::Kind::Text && in_p && current_table == sheet_index) {
            cell_text += x.Text();
        }
    }
    if (sheets.empty() || sheet_index >= sheets.size()) return false;
    while (!sheets[sheet_index].rows.empty() && sheets[sheet_index].rows.back().empty())
        sheets[sheet_index].rows.pop_back();
    payload = L"PULSETBL\t1\n";
    for (size_t i = 0; i < sheets.size(); ++i) {
        const bool selected = i == sheet_index;
        AppendSheet(payload, L"ods", sheets[i].name,
                    selected ? sheets[i].rows : std::vector<Row>{},
                    selected ? sheets[i].cols : 0,
                    selected && (sheets[i].truncated || xml_cut),
                    selected ? std::wstring_view{} : std::wstring_view(L"not-loaded"),
                    false, ipc::kPreviewMaxTableChars - 256,
                    selected ? &sheets[i].extras : nullptr);
    }
    payload += L"W\t" + std::to_wstring(sheets.size()) + L"\t1\t" + std::to_wstring(sheet_index) + L'\n';
    bytes_read = static_cast<uint32_t>((std::min)(total, uint64_t{0xFFFFFFFFu}));
    return true;
}

}  // namespace pulse::preview
