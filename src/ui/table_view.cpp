// table_view.cpp — see table_view.h.
#include "table_view.h"
#include "office_shapes.h"
#include "table_shapes.h"
#include "typography.h"
#include "../common/localization.h"
#include "../common/worksheet_drawings.h"
#include "../ipc/preview_protocol.h"
#include <algorithm>
#include <cmath>

namespace pulse::ui {
namespace {

template <class T> using WrlPtr = Microsoft::WRL::ComPtr<T>;

enum : uint8_t {
    kBold = 1,
    kNumeric = 2,
    kAlignShift = 2,
    kAlignMask = 3u << kAlignShift,
    kAlignLeft = 1u << kAlignShift,
    kAlignCenter = 2u << kAlignShift,
    kAlignRight = 3u << kAlignShift,
};

bool IsHex8(std::wstring_view v) {
    return v.size() == 8 && std::all_of(v.begin(), v.end(), [](wchar_t ch) {
        return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'F') || (ch >= L'a' && ch <= L'f');
    });
}

float RelativeLuma(const D2D1_COLOR_F& c) noexcept {
    return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
}

D2D1_COLOR_F ReadableCellInk(unsigned explicit_argb, unsigned fill_argb,
                             const D2D1_COLOR_F& theme_text, bool dark) noexcept {
    const bool has_fill = fill_argb != 0;
    const float bg_luma = has_fill ? RelativeLuma(HexColor(fill_argb & 0xFFFFFFu))
                                   : (dark ? 0.12f : 0.96f);
    if (explicit_argb) {
        const D2D1_COLOR_F ink = HexColor(explicit_argb & 0xFFFFFFu);
        const float ink_luma = RelativeLuma(ink);
        if (std::fabs(ink_luma - bg_luma) >= 0.25f) return ink;
        // Preserve a warning or accounting hue on dark paper. Black/gray
        // automatic text should still use the user's normal theme color.
        if (!has_fill && dark && (std::max)({ink.r, ink.g, ink.b}) - (std::min)({ink.r, ink.g, ink.b}) > .08f) {
            const float tint = (.59f - ink_luma) / (1.f - ink_luma);
            return D2D1::ColorF(ink.r + (1.f - ink.r) * tint, ink.g + (1.f - ink.g) * tint,
                               ink.b + (1.f - ink.b) * tint);
        }
    }
    if (has_fill) return bg_luma > 0.55f ? HexColor(0x202020) : HexColor(0xFFFFFF);
    return theme_text;
}

constexpr size_t kMeasureRows = 1000;

std::wstring Unescape(std::wstring_view field, bool* bold) {
    std::wstring out;
    out.reserve(field.size());
    if (bold) *bold = false;
    size_t i = 0;
    if (field.size() >= 2 && field[0] == L'\\' && field[1] == L'B') {
        if (bold) *bold = true;
        i = 2;
    }
    for (; i < field.size(); ++i) {
        if (field[i] == L'\\' && i + 1 < field.size()) {
            const wchar_t n = field[++i];
            out += n == L't' ? L'\t' : n == L'n' ? L'\n' : n;
        } else {
            out += field[i];
        }
    }
    return out;
}

std::vector<std::wstring_view> Split(std::wstring_view line, wchar_t separator) {
    std::vector<std::wstring_view> fields;
    size_t start = 0;
    while (true) {
        const size_t at = line.find(separator, start);
        if (at == std::wstring_view::npos) { fields.push_back(line.substr(start)); break; }
        fields.push_back(line.substr(start, at - start));
        start = at + 1;
    }
    return fields;
}

size_t ToSize(std::wstring_view v) {
    size_t n = 0;
    for (const wchar_t c : v) { if (c < L'0' || c > L'9') break; n = n * 10 + static_cast<size_t>(c - L'0'); }
    return n;
}

void NormalizeCell(std::wstring& text, bool xlsx, bool& multiline) {
    for (auto& ch : text) {
        if (xlsx && ch == L'\n') multiline = true;
        else if (ch == L'\n' || ch == L'\t' || ch == L'\r') ch = L' ';
    }
}

void AppendSingleLine(std::wstring& out, const std::wstring& text, bool multiline) {
    const size_t start = out.size();
    out += text;
    if (multiline) std::replace(out.begin() + static_cast<ptrdiff_t>(start), out.end(), L'\n', L' ');
}

bool LooksNumeric(std::wstring_view s) {
    size_t i = 0;
    while (i < s.size() && s[i] == L' ') ++i;
    if (i < s.size() && (s[i] == L'-' || s[i] == L'+')) ++i;
    if (i < s.size() && (s[i] == L'$' || s[i] == L'\x00A5' || s[i] == L'\x20AC' || s[i] == L'\xFFE5')) ++i;
    bool digit = false;
    for (; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c >= L'0' && c <= L'9') digit = true;
        else if (c != L'.' && c != L',' && c != L'%' && c != L' ' && c != L'e' && c != L'E' &&
                 c != L'-' && c != L'+')
            return false;
    }
    return digit;
}

std::wstring ColumnName(size_t index) {
    std::wstring name;
    ++index;
    while (index) {
        const size_t rem = (index - 1) % 26;
        name.insert(name.begin(), static_cast<wchar_t>(L'A' + rem));
        index = (index - 1) / 26;
    }
    return name;
}

std::wstring Grouped(size_t value) {
    std::wstring digits = std::to_wstring(value), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += L',';
        out += digits[i];
    }
    return out;
}

bool Zh() { return pulse::l10n::IsChinese(); }

// Column types shown under the header: what most filled cells look like.
enum : uint8_t { kTypeNone = 0, kTypeText, kTypeNumber, kTypePercent, kTypeDate };

bool LooksDate(std::wstring_view s) {
    while (!s.empty() && s.front() == L' ') s.remove_prefix(1);
    // 2026-10-22, 2026/10/22, 2026.10.22 (time may follow), or 10/22/2026.
    size_t digits[3]{}, part = 0, i = 0;
    wchar_t sep = 0;
    for (; i < s.size() && part < 3; ++i) {
        const wchar_t c = s[i];
        if (c >= L'0' && c <= L'9') { ++digits[part]; continue; }
        if ((c == L'-' || c == L'/' || c == L'.') && part < 2 && digits[part] && (!sep || c == sep)) {
            sep = c; ++part; continue;
        }
        break;
    }
    if (part != 2 || !digits[2]) return false;
    if (i < s.size() && s[i] != L' ' && s[i] != L'T') return false;
    const bool ymd = digits[0] == 4 && digits[1] <= 2 && digits[2] <= 2;
    const bool mdy = digits[0] <= 2 && digits[1] <= 2 && digits[2] == 4;
    return ymd || mdy;
}

uint8_t CellType(const std::wstring& text, uint8_t flags) {
    if (text.empty()) return kTypeNone;
    if (LooksDate(text)) return kTypeDate;
    if ((flags & kNumeric) || LooksNumeric(text)) {
        size_t end = text.size();
        while (end > 0 && text[end - 1] == L' ') --end;
        return end > 0 && text[end - 1] == L'%' ? kTypePercent : kTypeNumber;
    }
    return kTypeText;
}

D2D1_RECT_F R(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }

}  // namespace

// ---------------------------------------------------------------- payload

bool TableView::SetPayload(const std::shared_ptr<const std::wstring>& payload) {
    if (payload && payload_identity_.lock() == payload && !sheets_.empty()) {
        if (lazy_sheets_ && sheet_ == response_sheet_)
            awaiting_sheet_ = pending_sheet_request_ = false;
        return true;
    }
    if (!payload) return false;
    const bool accepted = SetPayloadImpl(*payload, payload);
    // Table responses may be valid but superseded: remember only committed content.
    if (accepted && Payload() == *payload) {
        StorePayload(*payload, payload);
        payload_identity_ = payload;
    }
    return accepted;
}

bool TableView::SetPayload(const std::wstring& payload) {
    return SetPayloadImpl(payload, {});
}

// Y defines a workbook XF, B assigns a horizontal run, D sets a row height.
// U applies font overrides to a UTF-16 range. Rows are local to each batch.
void TableView::ReadFormat(Sheet& sheet, std::wstring_view line, size_t base) {
    if (!sheet.xlsx && line[0] != L'M') return;
    const auto fields = Split(line.substr(2), L'\t');
    const auto argb = [](std::wstring_view v) {
        return IsHex8(v) ? static_cast<unsigned>(std::wcstoul(std::wstring(v).c_str(), nullptr, 16)) : 0u;
    };
    if (line[0] == L'V' && fields.size() == 3) {
        const size_t row = ToSize(fields[0]), col = ToSize(fields[1]);
        if (base > sheet.cells.size() || row >= sheet.cells.size() - base || col >= sheet.cols) return;
        auto& text = sheet.cells[base + row][col];
        if (!text.starts_with(L'=')) return;
        text = Unescape(fields[2], nullptr);
        NormalizeCell(text, true, sheet.multiline);
        if (LooksNumeric(text)) sheet.flags[base + row][col] |= kNumeric;
    } else if (line[0] == L'M' && fields.size() == 4) {
        // A merge crossing a packet boundary is announced once its last row
        // arrives. Its anchor can already have measured text in a narrower cell.
        const size_t r0 = ToSize(fields[0]), c0 = ToSize(fields[1]), r1 = ToSize(fields[2]), c1 = ToSize(fields[3]);
        if (r0 > r1 || c0 > c1 || r1 >= sheet.cells.size() || c1 >= sheet.cols ||
            (r0 == r1 && c0 == c1) || sheet.merges.size() >= 2048u) return;
        sheet.merges.push_back({r0, c0, r1, c1});
        if (base && c0 != c1) {
            if (r0 < kMeasureRows) sheet.measured_scale = 0;
            if (r0 < sheet.row_y.size()) sheet.row_y.resize(r0 + 1);
            if (r0 < sheet.measure_wrap.size()) sheet.measure_wrap.resize(r0);
        }
    } else if (line[0] == L'I' && fields.size() == 5) {
        // Icons, like J records, can arrive in a later row packet.
        if (sheet.icons.size() >= 32768 || fields[2].size() > 32 || fields[3].size() != 1 ||
            (fields[4] != L"0" && fields[4] != L"1")) return;
        for (auto field : {fields[0], fields[1], fields[3]}) {
            if (field.empty() || field.size() > 7 || field.find_first_not_of(L"0123456789") != field.npos) return;
        }
        const size_t r = ToSize(fields[0]), c = ToSize(fields[1]);
        if (r >= sheet.cells.size() || c >= sheet.cols) return;
        char name[32]{};
        for (size_t i = 0; i < fields[2].size(); ++i) {
            if (fields[2][i] > 127) return;
            name[i] = static_cast<char>(fields[2][i]);
        }
        const auto family = preview::ParseWorksheetIcon({name, fields[2].size()});
        const auto level = static_cast<uint8_t>(fields[3][0] - L'0');
        if (level >= preview::WorksheetIconCount(family)) return;
        sheet.icons[{r, c}] = {family, level, fields[4] == L"1"};
        if (base && r < kMeasureRows) sheet.measured_scale = 0;
    } else if (line[0] == L'J' && fields.size() == 8) {
        // Conditional rules follow the data. The final packet can decorate
        // earlier packets in the same sheet using absolute row coordinates.
        const size_t r = ToSize(fields[0]), c = ToSize(fields[1]);
        if (r >= sheet.cells.size() || c >= sheet.cols) return;
        if (const auto fill = argb(fields[2])) sheet.fills[r][c] = fill;
        if (const auto ink = argb(fields[3])) {
            if (sheet.text_colors.size() <= r) sheet.text_colors.resize(r + 1);
            if (sheet.text_colors[r].size() < sheet.cols) sheet.text_colors[r].resize(sheet.cols);
            sheet.text_colors[r][c] = ink;
        }
        if (fields[4] == L"1") sheet.flags[r][c] |= kBold;
        const auto bar = argb(fields[5]);
        const size_t start = ToSize(fields[6]), end = ToSize(fields[7]);
        if (bar && start <= 1000 && end <= 1000 && sheet.bars.size() < 32768)
            sheet.bars[{r, c}] = {bar, static_cast<float>(start) / 1000.0f, static_cast<float>(end) / 1000.0f};
    } else if (line[0] == L'G' && (fields.size() == 17 || fields.size() == 23 || fields.size() == 25) &&
               sheet.drawings.size() < preview::kSheetDrawingLimit) {
        Drawing item;
        item.kind = fields[0];
        if (!table_shapes::ReadGeometry(item, fields)) return;
        if (item.kind == L"defer") {
            const auto token = fields[16];
            if (token.size() != 5 || token.find_first_not_of(L"0123456789") != token.npos) return;
            item.deferred = static_cast<uint32_t>(ToSize(token));
            if (item.deferred < preview::kDrawingChunkBase ||
                item.deferred - preview::kDrawingChunkBase >= preview::kSheetDrawingLimit / preview::kDrawingBatch)
                return;
        } else if (item.kind != L"pic" && item.kind != L"custom" && !office::Shape(item.kind)) return;
        item.two = fields[5] != L"-";
        for (size_t i = 0; i < 4; ++i) {
            item.from[i] = ToSize(fields[i + 1]);
            item.to[i] = ToSize(fields[i + 5]);
            const size_t limit = i == 0 ? 16383 : i == 1 ? 1048575 : 128000000;
            if (item.from[i] > limit || item.to[i] > limit) return;
        }
        item.fill = argb(fields[9]);
        item.stroke = argb(fields[10]);
        item.ink = argb(fields[11]);
        item.point100 = static_cast<unsigned>(std::clamp(ToSize(fields[12]), size_t{500}, size_t{40900}));
        item.bold = fields[13] == L"1";
        item.size = ToSize(fields[14]);
        item.modified = ToSize(fields[15]);
        if (fields[16].size() > 4096) return;
        item.value = Unescape(fields[16], nullptr);
        if (item.kind == L"pic") {
            const auto& path = item.value;
            const auto slash = path.rfind(L'\\');
            if (path.size() < 20 || path[1] != L':' || path[2] != L'\\' || !item.size ||
                path.find(L"\\Pulse\\QuickLook\\") == path.npos || path.find(L"..") != path.npos ||
                slash == path.npos || slash + 17 >= path.size() || path[slash + 17] != L'.') return;
            const std::wstring_view extension(path.data() + slash + 17, path.size() - slash - 17);
            if (extension != L".png" && extension != L".jpg" && extension != L".gif" &&
                extension != L".bmp" && extension != L".webp") return;
        }
        sheet.drawings.push_back(std::move(item));
    } else if (line[0] == L'Y' && fields.size() == 9) {
        const size_t id = ToSize(fields[0]), size = ToSize(fields[1]);
        if (id > 65535 || size > 4100 || fields[8].size() > 126) return;
        CellFormat format;
        format.size = static_cast<unsigned>(size);
        format.flags = static_cast<unsigned>(ToSize(fields[2]) & 63u);
        format.borders = static_cast<unsigned>(ToSize(fields[3]) & 65535u);
        for (size_t i = 0; i < format.colors.size(); ++i) {
            if (!IsHex8(fields[i + 4])) return;
            format.colors[i] = static_cast<unsigned>(std::wcstoul(std::wstring(fields[i + 4]).c_str(), nullptr, 16));
        }
        format.face = Unescape(fields[8], nullptr);
        sheet.formats.try_emplace(static_cast<uint16_t>(id), std::move(format));
    } else if (line[0] == L'U' && fields.size() == 8) {
        const size_t relative = ToSize(fields[0]), col = ToSize(fields[1]);
        if (base > sheet.cells.size() || relative >= sheet.cells.size() - base || col >= sheet.cols ||
            sheet.run_count >= 524288u || !IsHex8(fields[6]) || fields[7].size() > 126) return;
        const size_t row = base + relative;
        const auto& text = sheet.cells[row][col];
        const size_t start = ToSize(fields[2]), length = ToSize(fields[3]), size = ToSize(fields[4]);
        if (!length || start >= text.size() || length > text.size() - start || size > 4100) return;
        const auto split_pair = [&](size_t at) {
            return at < text.size() && text[at] >= 0xDC00 && text[at] <= 0xDFFF;
        };
        if (split_pair(start) || split_pair(start + length)) return;
        TextRun run;
        run.range = {static_cast<UINT32>(start), static_cast<UINT32>(length)};
        run.size = static_cast<unsigned>(size);
        run.flags = static_cast<unsigned>(ToSize(fields[5]) & 255u);
        run.color = static_cast<unsigned>(std::wcstoul(std::wstring(fields[6]).c_str(), nullptr, 16));
        run.face = Unescape(fields[7], nullptr);
        sheet.runs[{row, col}].push_back(std::move(run));
        ++sheet.run_count;
    } else if ((line[0] == L'B' && fields.size() == 4) || (line[0] == L'D' && fields.size() == 2)) {
        const size_t relative = ToSize(fields[0]);
        if (base > sheet.cells.size() || relative >= sheet.cells.size() - base) return;
        const size_t r = base + relative;
        if (sheet.row_formats.size() <= r) sheet.row_formats.resize(r + 1);
        auto& row = sheet.row_formats[r];
        if (line[0] == L'D') {
            const size_t h = ToSize(fields[1]);
            if (h <= 4100) row.height = static_cast<unsigned>(h);
        } else {
            const size_t first = ToSize(fields[1]), last = ToSize(fields[2]), id = ToSize(fields[3]);
            if (first > last || last >= sheet.cols || last >= 256 || id > 65535 ||
                !sheet.formats.contains(static_cast<uint16_t>(id))) return;
            if (row.cells.size() <= last) row.cells.resize(last + 1);
            for (size_t c = first; c <= last; ++c) row.cells[c] = static_cast<uint16_t>(id);
        }
    }
}

const TableView::CellFormat* TableView::FormatAt(const Sheet& sheet, size_t row, size_t col) {
    if (sheet.formats.empty()) return nullptr;
    uint16_t id = 0;
    if (row < sheet.row_formats.size() && col < sheet.row_formats[row].cells.size())
        id = sheet.row_formats[row].cells[col];
    const auto it = sheet.formats.find(id);
    return it == sheet.formats.end() ? nullptr : &it->second;
}

std::span<const TableView::TextRun> TableView::RunsAt(const Sheet& sheet, size_t row, size_t col) {
    if (sheet.runs.empty()) return {};
    const auto it = sheet.runs.find({row, col});
    if (it == sheet.runs.end()) return {};
    return it->second;
}

bool TableView::SetPayloadImpl(const std::wstring& payload,
                           std::shared_ptr<const std::wstring> owner) {
    payload_identity_.reset();
    if (payload == Payload() && !sheets_.empty()) {
        if (lazy_sheets_ && sheet_ == response_sheet_)
            awaiting_sheet_ = pending_sheet_request_ = false;
        return true;
    }
    if (payload.rfind(L"PULSETBL\t1\n", 0) != 0) return false;
    std::vector<Sheet> sheets;
    std::wstring source;
    bool spreadsheet = false;
    size_t total_sheets = 0, loaded_sheets = 0, selected_sheet = 0;
    bool lazy_sheets = false;
    size_t pos = payload.find(L'\n') + 1;
    while (pos < payload.size()) {
        size_t end = payload.find(L'\n', pos);
        if (end == std::wstring::npos) end = payload.size();
        const std::wstring_view line(payload.data() + pos, end - pos);
        pos = end + 1;
        if (line.size() < 2 || line[1] != L'\t') continue;
        if (line[0] == L'S') {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() < 7) continue;
            Sheet sheet;
            spreadsheet = f[0] == L"xlsx" || f[0] == L"xls" || f[0] == L"ods" || f[0] == L"sqlite";
            sheet.name = Unescape(f[1], nullptr);
            sheet.cols = (std::min)(ToSize(f[2]), size_t{4096});
            sheet.truncated = f[4] == L"1";
            sheet.detail = Unescape(f[5], nullptr);
            sheet.header = f[6] == L"1";
            sheet.xlsx = (f[0] == L"xlsx" || f[0] == L"xls") && !sheet.header;
            const size_t rows = (std::min)(ToSize(f[3]), size_t{200000});
            sheet.cells.reserve(rows);
            sheet.flags.reserve(rows);
            sheets.push_back(std::move(sheet));
        } else if (line[0] == L'R' && !sheets.empty()) {
            Sheet& sheet = sheets.back();
            const auto f = Split(line.substr(2), L'\t');
            std::vector<std::wstring> row(sheet.cols);
            std::vector<uint8_t> flags(sheet.cols, 0);
            for (size_t c = 0; c < f.size() && c < sheet.cols; ++c) {
                bool bold = false;
                std::wstring text = Unescape(f[c], &bold);
                NormalizeCell(text, sheet.xlsx, sheet.multiline);
                if (bold) flags[c] |= kBold;
                if (LooksNumeric(text)) flags[c] |= kNumeric;
                row[c] = std::move(text);
            }
            sheet.fills.emplace_back(sheet.cols, 0);
            sheet.cells.push_back(std::move(row));
            sheet.flags.push_back(std::move(flags));
        } else if (line[0] == L'F' && !sheets.empty()) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3) {
                auto& sheet = sheets.back();
                const size_t r = ToSize(f[0]), c = ToSize(f[1]);
                if (r < sheet.fills.size() && c < sheet.cols && IsHex8(f[2]))
                    sheet.fills[r][c] = static_cast<unsigned>(std::wcstoul(std::wstring(f[2]).c_str(), nullptr, 16));
            }
        } else if (line[0] == L'K' && !sheets.empty()) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3) {
                auto& sheet = sheets.back();
                const size_t r = ToSize(f[0]), c = ToSize(f[1]);
                if (r < sheet.cells.size() && c < sheet.cols && IsHex8(f[2])) {
                    if (sheet.text_colors.size() <= r) sheet.text_colors.resize(r + 1);
                    if (sheet.text_colors[r].size() < sheet.cols) sheet.text_colors[r].resize(sheet.cols, 0);
                    sheet.text_colors[r][c] = static_cast<unsigned>(std::wcstoul(std::wstring(f[2]).c_str(), nullptr, 16));
                }
            }
        } else if (line[0] == L'A' && !sheets.empty()) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3) {
                auto& sheet = sheets.back();
                const size_t r = ToSize(f[0]), c = ToSize(f[1]), a = ToSize(f[2]);
                if (r < sheet.flags.size() && c < sheet.cols && a >= 1 && a <= 3) {
                    sheet.flags[r][c] = static_cast<uint8_t>((sheet.flags[r][c] & ~kAlignMask) | (a << kAlignShift));
                }
            }
        } else if (!sheets.empty() && (line[0] == L'V' || line[0] == L'Y' || line[0] == L'B' || line[0] == L'D' ||
                   line[0] == L'U' || line[0] == L'J' || line[0] == L'I' || line[0] == L'G' || line[0] == L'M')) {
            ReadFormat(sheets.back(), line, 0);
        } else if (line[0] == L'C' && !sheets.empty()) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 2) {
                auto& sheet = sheets.back();
                const size_t c = ToSize(f[0]), tenths = ToSize(f[1]);
                if (c < sheet.cols && tenths > 0 && tenths <= 2550) {
                    if (sheet.hint_col_chars.size() < sheet.cols) sheet.hint_col_chars.resize(sheet.cols, 0.0f);
                    sheet.hint_col_chars[c] = static_cast<float>(tenths) / 10.0f;
                }
            }
        } else if (line[0] == L'Z' && !sheets.empty()) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() >= 1) sheets.back().frozen_rows = (std::min)(ToSize(f[0]), size_t{16});
            if (f.size() >= 2) sheets.back().frozen_cols = (std::min)(ToSize(f[1]), size_t{8});
        } else if (!sheets.empty() && line == L"Q\trows") {
            auto& sheet = sheets.back();
            sheet.pending_rows = sheet.xlsx && sheet.truncated && !sheet.cells.empty();
        } else if (line[0] == L'W') {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() >= 2) { total_sheets = ToSize(f[0]); loaded_sheets = ToSize(f[1]); }
            if (f.size() >= 3) { selected_sheet = ToSize(f[2]); lazy_sheets = true; }
        } else if (line[0] == L'X') {
            source = Unescape(line.substr(2), nullptr);
        }
    }
    if (sheets.empty()) return false;
    if (selected_sheet >= sheets.size()) return false;
    // A response for a superseded sheet must not undo a more recent switch.
    // File changes are separated by Clear(); compare names as an additional
    // guard against treating a different workbook as an in-flight response.
    if (lazy_sheets && lazy_sheets_ && sheets.size() == sheets_.size()) {
        bool same_workbook = true;
        for (size_t i = 0; i < sheets.size(); ++i)
            if (sheets[i].name != sheets_[i].name) { same_workbook = false; break; }
        if (same_workbook && selected_sheet != sheet_) return true;
    }
    for (size_t i = 0; i < (std::min)(sheets.size(), sheets_.size()); ++i) {
        if (sheets[i].name == sheets_[i].name) {
            sheets[i].tab_width = sheets_[i].tab_width;
            sheets[i].selected_tab_width = sheets_[i].selected_tab_width;
        }
    }
    StorePayload(payload, std::move(owner));
    sheets_ = std::move(sheets);
    source_ = std::move(source);
    spreadsheet_ = spreadsheet;
    total_sheets_ = total_sheets ? total_sheets : sheets_.size();
    loaded_sheets_ = total_sheets ? loaded_sheets : sheets_.size();
    sheet_ = selected_sheet;
    response_sheet_ = selected_sheet;
    lazy_sheets_ = lazy_sheets;
    awaiting_sheet_ = pending_sheet_request_ = false;
    sel_valid_ = false;
    drag_ = Drag::None;
    scrollbar_hover_ = Drag::None;
    hover_tab_ = tip_row_ = tip_col_ = -1;
    tip_shown_ = false;
    BuildPlain();
    return true;
}

void TableView::Clear() {
    payload_identity_.reset();
    ++text_revision_;
    decltype(payload_){}.swap(payload_);
    shared_payload_.reset();
    decltype(source_){}.swap(source_);
    decltype(plain_){}.swap(plain_);
    decltype(sheets_){}.swap(sheets_);
    total_sheets_ = loaded_sheets_ = 0;
    lazy_sheets_ = awaiting_sheet_ = pending_sheet_request_ = false;
    spreadsheet_ = false;
    decltype(row_offsets_){}.swap(row_offsets_);
    sheet_ = 0;
    first_visible_sheet_ = 0;
    response_sheet_ = 0;
    sel_valid_ = false;
    drag_ = Drag::None;
    scrollbar_hover_ = Drag::None;
    hover_tab_ = tip_row_ = tip_col_ = -1;
    tip_shown_ = false;
}

size_t TableView::HeaderRows() const noexcept {
    const Sheet* s = Current();
    return s && s->header && !s->cells.empty() ? 1 : 0;
}

size_t TableView::BodyRows() const noexcept {
    const Sheet* s = Current();
    return s ? s->cells.size() - HeaderRows() : 0;
}

void TableView::BuildPlain() {
    ++text_revision_;
    plain_.clear();
    row_offsets_.clear();
    const Sheet* s = Current();
    if (!s) return;
    row_offsets_.reserve(s->cells.size());
    for (const auto& row : s->cells) {
        row_offsets_.push_back(static_cast<uint32_t>(plain_.size()));
        for (size_t c = 0; c < row.size(); ++c) {
            if (c) plain_ += L'\t';
            AppendSingleLine(plain_, row[c], s->multiline);
        }
        plain_ += L'\n';
    }
}

std::vector<std::wstring> TableView::StatusParts(uint32_t encoding) const {
    std::vector<std::wstring> parts;
    const Sheet* s = Current();
    if (!s) return parts;
    const bool zh = Zh();
    const auto shape = [&] {
        const std::wstring rows = Grouped(BodyRows()) + (s->pending_rows ? L"+" : L"");
        const std::wstring cols = Grouped(s->cols);
        std::wstring size = zh ? rows + pulse::l10n::Cn(L" \x884C \x00D7 ") + cols + pulse::l10n::Cn(L" \x5217")
                               : rows + L" rows \x00D7 " + cols + L" columns";
        if (s->truncated && !s->pending_rows) size = zh ? pulse::l10n::Cn(L"\x524D ") + size + pulse::l10n::Cn(L"\xFF08\x5DF2\x622A\x65AD\xFF09")
                                    : L"first " + size + L" (truncated)";
        if (s->drawings_incomplete) size += pulse::l10n::Get(pulse::l10n::StringId::Incomplete).c_str();
        return size;
    };
    if (spreadsheet_) {
        // The window adds the format and size around: sheet name, then its shape.
        if (!s->name.empty() && !footer_tabs_) parts.push_back(s->name);
        parts.push_back(shape());
        return parts;
    }
    parts.push_back(s->detail == L"tab" ? L"TSV" : L"CSV");
    std::wstring detail;
    if (s->detail == L"tab") detail = pulse::l10n::Get(pulse::l10n::StringId::Tab).c_str();
    else if (s->detail == L"semicolon") detail = pulse::l10n::Get(pulse::l10n::StringId::Semicolon).c_str();
    else if (s->detail == L"pipe") detail = pulse::l10n::Get(pulse::l10n::StringId::Pipe).c_str();
    else detail = pulse::l10n::Get(pulse::l10n::StringId::Comma).c_str();
    std::wstring name;
    switch (static_cast<ipc::PreviewTextEncoding>(encoding)) {
    case ipc::PreviewTextEncoding::Utf8: name = L"UTF-8"; break;
    case ipc::PreviewTextEncoding::Utf8Bom: name = L"UTF-8 BOM"; break;
    case ipc::PreviewTextEncoding::Utf16Le: name = L"UTF-16 LE"; break;
    case ipc::PreviewTextEncoding::Utf16Be: name = L"UTF-16 BE"; break;
    case ipc::PreviewTextEncoding::Utf32Le: name = L"UTF-32 LE"; break;
    case ipc::PreviewTextEncoding::Utf32Be: name = L"UTF-32 BE"; break;
    case ipc::PreviewTextEncoding::Ansi:
        switch (GetACP()) {
        case 936: name = L"GBK"; break;
        case 950: name = L"Big5"; break;
        case 932: name = L"Shift-JIS"; break;
        case 949: name = L"EUC-KR"; break;
        case 1252: name = L"Windows-1252"; break;
        default: name = L"ANSI " + std::to_wstring(GetACP()); break;
        }
        break;
    default: break;
    }
    parts.push_back(std::move(detail));
    if (!name.empty()) parts.push_back(std::move(name));
    parts.push_back(shape());
    return parts;
}

// ---------------------------------------------------------------- layout

bool TableView::EnsureFormats(IDWriteFactory2* factory, float scale) {
    if (!factory) return false;
    if (factory == factory_ && scale == format_scale_ && text_) return true;
    for (auto& sheet : sheets_) sheet.tab_width = sheet.selected_tab_width = -1.0f;
    factory_ = factory;
    format_scale_ = scale;
    text_.Reset(); text_center_.Reset(); text_right_.Reset();
    bold_.Reset(); bold_center_.Reset(); bold_right_.Reset(); small_.Reset(); tip_.Reset();
    const float size = 12.5f * scale;
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size}, &text_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size}, &text_center_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size}, &text_right_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &bold_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &bold_center_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size, DWRITE_FONT_WEIGHT_SEMI_BOLD}, &bold_right_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, 12.0f * scale}, &small_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, size}, &tip_);
    if (!text_ || !text_center_ || !text_right_ || !bold_ || !bold_center_ || !bold_right_ || !small_ || !tip_) return false;
    WrlPtr<IDWriteInlineObject> ellipsis;
    factory->CreateEllipsisTrimmingSign(text_.Get(), &ellipsis);
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    for (IDWriteTextFormat* f : {text_.Get(), text_center_.Get(), text_right_.Get(),
                                 bold_.Get(), bold_center_.Get(), bold_right_.Get(), small_.Get()}) {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        f->SetTrimming(&trimming, ellipsis.Get());
    }
    text_center_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    bold_center_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    text_right_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    bold_right_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    tip_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    tip_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    // Reference advances for the column-width estimate.
    const auto advance = [&](const wchar_t* sample, float fallback) {
        WrlPtr<IDWriteTextLayout> layout;
        const UINT32 n = static_cast<UINT32>(wcslen(sample));
        if (FAILED(factory->CreateTextLayout(sample, n, text_.Get(), 10000.0f, 100.0f, &layout)) || !layout)
            return fallback;
        DWRITE_TEXT_METRICS m{};
        if (FAILED(layout->GetMetrics(&m)) || m.widthIncludingTrailingWhitespace <= 0.0f) return fallback;
        return m.widthIncludingTrailingWhitespace / static_cast<float>(n);
    };
    digit_w_ = advance(L"0123456789", 7.0f * scale);
    cjk_w_ = advance(L"\x4E2D\x6587\x8868\x683C\x9884", 12.5f * scale);
    latin_w_ = advance(L"abcdefghijklmnopqrstuvwxyz ,.-", 6.5f * scale);
    upper_w_ = advance(L"ABCDEFGHIJKLMNOPQRSTUVWXYZ", 8.0f * scale);
    for (Sheet& s : sheets_) s.measured_scale = 0.0f;
    return true;
}

float TableView::Estimate(const std::wstring& text) const {
    float w = 0.0f;
    for (const wchar_t c : text) {
        if (c >= L'0' && c <= L'9') w += digit_w_;
        else if (c >= 0x2E80) w += cjk_w_;
        else if (c >= L'A' && c <= L'Z') w += upper_w_;
        else w += latin_w_;
    }
    return w;
}

void TableView::EnsureWidths(Sheet& s) {
    if (s.col_types.size() != s.cols) {
        // A type wins a column when at least 80% of its filled cells agree.
        s.col_types.assign(s.cols, kTypeNone);
        const size_t first = s.header && !s.cells.empty() ? 1 : 0;
        const size_t last = (std::min)(s.cells.size(), first + kMeasureRows);
        for (size_t c = 0; c < s.cols; ++c) {
            size_t counts[5]{};
            size_t filled = 0;
            for (size_t r = first; r < last; ++r) {
                if (c >= s.cells[r].size()) continue;
                const uint8_t type = CellType(s.cells[r][c], s.flags[r][c]);
                if (type == kTypeNone) continue;
                ++counts[type];
                ++filled;
            }
            if (!filled) continue;
            s.col_types[c] = kTypeText;
            const size_t numeric = counts[kTypeNumber] + counts[kTypePercent];
            if (counts[kTypeDate] * 5 >= filled * 4) s.col_types[c] = kTypeDate;
            else if (counts[kTypePercent] * 5 >= filled * 4) s.col_types[c] = kTypePercent;
            else if (numeric * 5 >= filled * 4) s.col_types[c] = kTypeNumber;
        }
    }
    if (s.measured_scale == scale_ && s.col_x.size() == s.cols + 1) return;
    s.measured_scale = scale_;
    s.row_y.clear();
    s.measure_wrap.clear();
    const float pad = 10.0f * scale_;
    const float min_w = 48.0f * scale_, max_w = 320.0f * scale_;
    std::vector<float> widths(s.cols, 0.0f);
    const bool letters = !s.header;
    for (size_t c = 0; c < s.cols && letters; ++c) widths[c] = Estimate(ColumnName(c));
    // Fully loaded spreadsheets can have isolated values far below the first
    // screen. Streamed sheets retain their stable sample while rows arrive.
    const size_t rows = s.xlsx && !s.truncated ? s.cells.size() : (std::min)(s.cells.size(), kMeasureRows);
    auto is_wide_merge = [&](size_t r, size_t c) {
        for (const auto& m : s.merges)
            if (m.c1 > m.c0 && r >= m.r0 && r <= m.r1 && c >= m.c0 && c <= m.c1) return true;
        return false;
    };
    for (size_t r = 0; r < rows; ++r) {
        const auto& row = s.cells[r];
        for (size_t c = 0; c < s.cols && c < row.size(); ++c) {
            if (row[c].empty()) continue;
            // A long note should not widen a column that has an explicit
            // Excel width. Allow numbers and dates to grow so they remain legible.
            if (s.xlsx && c < s.hint_col_chars.size() && s.hint_col_chars[c] > 0.f &&
                CellType(row[c], s.flags[r][c]) == kTypeText) continue;
            float w = Estimate(row[c]);
            const auto* format = FormatAt(s, r, c);
            const auto runs = RunsAt(s, r, c);
            if (format || !runs.empty()) {
                w *= FontSize(format, runs) / (12.5f * scale_) * 1.1f;
                if (format && (format->flags & 8u)) {
                    const float wrap_width = c < s.hint_col_chars.size() && s.hint_col_chars[c] > 0 ?
                        s.hint_col_chars[c] * digit_w_ * 1.15f : 224.0f * scale_;
                    w = (std::min)(w, wrap_width);
                }
            }
            if ((s.flags[r][c] & kBold) || (s.header && r == 0)) w *= 1.08f;
            if (const auto* icon = s.IconAt(r, c))
                w = icon->show_value ? w + icon->Inset(scale_) : 16.f * scale_;
            if (w > widths[c] && !is_wide_merge(r, c)) widths[c] = w;
        }
    }
    s.col_x.assign(s.cols + 1, 0.0f);
    for (size_t c = 0; c < s.cols; ++c) {
        float w = widths[c] + pad * 2.0f + 2.0f * scale_;
        if (c < s.hint_col_chars.size() && s.hint_col_chars[c] > 0.0f) {
            const float excel_w = s.hint_col_chars[c] * digit_w_ * 1.15f + pad;
            w = (std::max)(w, excel_w);
        }
        const float cap = s.xlsx && (!s.formats.empty() || !s.runs.empty()) ? 640.0f * scale_ : max_w;
        s.col_x[c + 1] = s.col_x[c] + std::clamp(w, min_w, cap);
    }
    const size_t body = s.cells.size() - (s.header && !s.cells.empty() ? 1 : 0);
    const size_t digits = std::to_wstring((std::max)(body, size_t{1})).size();
    s.num_w = (std::max)(38.0f * scale_, static_cast<float>(digits) * digit_w_ + pad * 1.6f);
}

float TableView::FontSize(const CellFormat* format, std::span<const TextRun> runs) const {
    unsigned size = format ? format->size : 0;
    for (const auto& run : runs) size = (std::max)(size, run.size);
    return (size ? (std::max)(6.0f, static_cast<float>(size) * (2.0f / 15.0f)) : 12.5f) * scale_;
}

WrlPtr<IDWriteTextLayout> TableView::BodyLayout(const Sheet& sheet, size_t row, size_t col,
                                              float width, float height, ID2D1DeviceContext* target) const {
    const auto flags = sheet.flags[row][col];
    const auto align = flags & kAlignMask;
    const bool right = align == kAlignRight || (!align && (flags & kNumeric));
    const auto& text = sheet.cells[row][col];
    auto layout = CellLayout(text, (flags & kBold) != 0, right, width);
    if (!layout) return layout;
    layout->SetMaxHeight((std::max)(height, 1.0f));
    if (align == kAlignCenter) layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    const auto* format = FormatAt(sheet, row, col);
    if (format) {
        const DWRITE_TEXT_RANGE range{0, static_cast<UINT32>(text.size())};
        if (!format->face.empty()) layout->SetFontFamilyName(format->face.c_str(), range);
        if (format->size) layout->SetFontSize(FontSize(format), range);
        if (flags & kBold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
        if (format->flags & 1u) layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
        if (format->flags & 2u) layout->SetUnderline(TRUE, range);
        if (format->flags & 4u) layout->SetStrikethrough(TRUE, range);
        if (format->flags & 8u) layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        if (format->flags & 16u) layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        if (format->flags & 32u) layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_FAR);
    }
    for (const auto& run : RunsAt(sheet, row, col)) {
        const auto range = run.range;
        if (!run.face.empty()) layout->SetFontFamilyName(run.face.c_str(), range);
        if (run.size)
            layout->SetFontSize((std::max)(6.0f, static_cast<float>(run.size) * (2.0f / 15.0f)) * scale_, range);
        if (run.flags & 0x11u)
            layout->SetFontStyle(run.flags & 1u ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, range);
        if (run.flags & 0x22u) layout->SetUnderline((run.flags & 2u) != 0, range);
        if (run.flags & 0x44u) layout->SetStrikethrough((run.flags & 4u) != 0, range);
        if (run.flags & 0x88u)
            layout->SetFontWeight(run.flags & 8u ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL, range);
        if (target && run.color) {
            WrlPtr<ID2D1SolidColorBrush> ink;
            if (SUCCEEDED(target->CreateSolidColorBrush(HexColor(run.color & 0xFFFFFFu), &ink)))
                layout->SetDrawingEffect(ink.Get(), range);
        }
    }
    return layout;
}

float TableView::RowTop(const Sheet& sheet, size_t row) const {
    if (row < sheet.row_y.size()) return sheet.row_y[row];
    const size_t ready = sheet.row_y.empty() ? 0 : sheet.row_y.size() - 1;
    return (ready ? sheet.row_y.back() : 0.0f) + static_cast<float>(row - ready) * 26.0f * scale_;
}

size_t TableView::RowAt(const Sheet& sheet, float y) const {
    if (y <= 0) return 0;
    if (!sheet.row_y.empty() && y < sheet.row_y.back()) {
        const auto it = std::upper_bound(sheet.row_y.begin(), sheet.row_y.end(), y);
        return static_cast<size_t>(it - sheet.row_y.begin() - 1);
    }
    const size_t ready = sheet.row_y.empty() ? 0 : sheet.row_y.size() - 1;
    return ready + static_cast<size_t>((y - (ready ? sheet.row_y.back() : 0.0f)) / (26.0f * scale_));
}

void TableView::EnsureRowHeights(Sheet& s) {
    if (!s.xlsx || (s.formats.empty() && s.row_formats.empty() && s.runs.empty() && !s.multiline)) return;
    const float normal = 26.0f * scale_;
    const auto height = [&](size_t r, bool measure) {
        float h = normal;
        if (r < s.row_formats.size() && s.row_formats[r].height)
            h = (std::max)(h, static_cast<float>(s.row_formats[r].height) * (2.0f / 15.0f) * scale_);
        for (size_t c = 0; c < s.cells[r].size(); ++c) {
            const auto& text = s.cells[r][c];
            if (text.empty()) continue;
            const auto* format = FormatAt(s, r, c);
            const auto runs = RunsAt(s, r, c);
            const float font = FontSize(format, runs);
            const float line = font * 1.45f;
            h = (std::max)(h, line + 6.0f * scale_);
            const bool wrap = format && (format->flags & 8u);
            if (!wrap && runs.empty() && (!s.multiline || text.find(L'\n') == std::wstring::npos)) continue;
            size_t last = c;
            for (const auto& merge : s.merges)
                if (merge.r0 == r && merge.c0 == c) { last = merge.c1; break; }
            const auto* icon = s.IconAt(r, c);
            const float width = (std::max)(1.0f, s.col_x[last + 1] - s.col_x[c] - 20.0f * scale_ -
                                                 (icon ? icon->Inset(scale_) : 0.f));
            if (measure) {
                const auto layout = BodyLayout(s, r, c, width, 65536.0f);
                DWRITE_TEXT_METRICS metrics{};
                if (layout && SUCCEEDED(layout->GetMetrics(&metrics))) {
                    h = (std::max)(h, metrics.height + 8.0f * scale_);
                    continue;
                }
            }
            const float breaks = static_cast<float>(std::count(text.begin(), text.end(), L'\n'));
            const float lines = wrap ? std::ceil(Estimate(text) * font / (12.5f * scale_ * width)) : 1.0f;
            h = (std::max)(h, (breaks + (std::max)(1.0f, lines)) * line + 8.0f * scale_);
            s.measure_wrap[r] = true;
        }
        return (std::min)(2048.0f * scale_, std::ceil(h));
    };
    // Estimate new rows once. Refine only those about to enter the viewport
    // with the same DirectWrite layout that will be used to paint and search.
    if (s.row_y.empty()) s.row_y.push_back(0);
    s.measure_wrap.resize(s.cells.size());
    for (size_t r = s.row_y.size() - 1; r < s.cells.size(); ++r)
        s.row_y.push_back(s.row_y.back() + height(r, false));
    const size_t first = RowAt(s, s.sy);
    const float bottom = s.sy + (std::max)(normal, view_.bottom - view_.top) + normal;
    float delta = 0;
    size_t r = first;
    while (r < s.cells.size() && s.row_y[r] <= bottom) {
        float next = s.row_y[r + 1] + delta;
        if (s.measure_wrap[r]) {
            s.measure_wrap[r] = false;
            next = s.row_y[r] + height(r, true);
            delta = next - s.row_y[r + 1];
        }
        s.row_y[++r] = next;
    }
    if (delta != 0)
        for (size_t i = r + 1; i < s.row_y.size(); ++i) s.row_y[i] += delta;
}

D2D1_RECT_F TableView::DrawingAnchor(const Sheet& sheet, const Drawing& item) const {
    // DrawingML offsets and one-cell extents are EMUs (9525 per DIP).
    const auto x = [&](size_t col) {
        const size_t ready = sheet.col_x.empty() ? 0 : sheet.col_x.size() - 1;
        if (col < ready) return sheet.col_x[col];
        return (ready ? sheet.col_x.back() : 0.0f) + static_cast<float>(col - ready) * 72.0f * scale_;
    };
    const auto pixels = [&](size_t emu) { return static_cast<float>(emu) * (scale_ / 9525.0f); };
    const float left = x(item.from[0]) + pixels(item.from[2]);
    const float top = RowTop(sheet, item.from[1]) + pixels(item.from[3]);
    const float right = (item.two ? x(item.to[0]) : left) + pixels(item.to[2]);
    const float bottom = (item.two ? RowTop(sheet, item.to[1]) : top) + pixels(item.to[3]);
    return R(left, top, right, bottom);
}

D2D1_RECT_F TableView::DrawingBounds(const Sheet& sheet, const Drawing& item) const {
    return table_shapes::Place(DrawingAnchor(sheet, item), item).bounds;
}

void TableView::DrawObjects(ID2D1DeviceContext* dc, const Sheet& sheet, const Geometry& geometry,
                            const Theme& theme, const ImageDrawer& draw_image, float sx, float sy,
                            const D2D1_RECT_F& clip) const {
    const float dx = geometry.body.left - sx, dy = geometry.body.top - sy;
    auto* ink = brush_.Get();
    for (const auto& item : sheet.drawings) {
        const auto anchor = DrawingAnchor(sheet, item);
        const auto placed = table_shapes::Place(R(anchor.left + dx, anchor.top + dy,
                                                  anchor.right + dx, anchor.bottom + dy), item);
        const auto& bounds = placed.bounds;
        const auto& box = placed.box;
        if (bounds.right < clip.left || bounds.left >= clip.right || bounds.bottom < clip.top ||
            bounds.top >= clip.bottom || box.left > box.right || box.top > box.bottom) continue;
        table_shapes::Transform rotation(dc, placed.rotation);
        if (item.deferred) {
            // Reserve the exact anchor while the host prepares the image.
            ink->SetColor(WithAlpha(theme.text, .04f));
            dc->FillRectangle(box, ink);
            ink->SetColor(WithAlpha(theme.text, .14f));
            dc->DrawRectangle(box, ink, scale_);
            if (item.retry_at && box.right - box.left >= 120 * scale_ && box.bottom - box.top >= 28 * scale_) {
                const auto label = l10n::Get(l10n::StringId::PreviewLoadFailed);
                ink->SetColor(theme.text);
                dc->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), text_center_.Get(), box,
                              ink, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            continue;
        }
        if (item.kind == L"pic") {
            table_shapes::Transform mirror(dc, placed.mirror);
            if (draw_image && box.right > box.left && box.bottom > box.top)
                draw_image(item.value, box, item.size, item.modified);
            continue;
        }
        const bool connector = office::Connector(item.kind);
        const auto weight = item.line_width ? std::clamp(item.line_width / 9525.f, .4f, 80.f) :
                            connector ? 1.5f : 1.f;
        const auto stroke = item.stroke ? HexColor(item.stroke & 0xffffffu) :
            connector || (!item.fill && item.value.empty()) ? theme.text : D2D1_COLOR_F{};
        const auto fill = item.fill ? HexColor(item.fill & 0xffffffu) : D2D1_COLOR_F{};
        if (item.kind == L"custom") {
            table_shapes::Transform mirror(dc, placed.mirror);
            table_shapes::DrawPath(dc, ink, item.path, box, weight * scale_, fill, stroke);
        } else office::DrawShape(dc, ink, item.kind, box, item.shape_flags, weight * scale_, fill, stroke);
        if (connector) continue;
        const float w = box.right - box.left, h = box.bottom - box.top;
        if (w < 1 || h < 1) continue;
        if (item.value.empty()) continue;
        WrlPtr<IDWriteTextLayout> layout;
        const auto length = static_cast<UINT32>(item.value.size());
        factory_->CreateTextLayout(item.value.data(), length, text_center_.Get(), w, h, &layout);
        if (!layout) continue;
        const DWRITE_TEXT_RANGE span{0, length};
        layout->SetFontSize(static_cast<float>(item.point100) * scale_ / 75.0f, span);
        if (item.bold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, span);
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        ink->SetColor(item.ink ? HexColor(item.ink & 0xFFFFFFu) :
            item.fill && RelativeLuma(HexColor(item.fill & 0xFFFFFFu)) < 0.5f ? HexColor(0xFFFFFF) :
            item.fill ? HexColor(0x202020) : theme.text);
        dc->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(), ink, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
}

TableView::Geometry TableView::Measure() const {
    Geometry g;
    const Sheet* s = Current();
    const float k = scale_;
    g.row_h = 26.0f * k;
    g.head_h = (s && !s->col_types.empty() ? 42.0f : 28.0f) * k;  // name over the inferred type
    g.pad = 10.0f * k;
    g.grid = view_;
    if (spreadsheet_ && !footer_tabs_) {
        g.tabs = R(view_.left, view_.bottom - 34.0f * k, view_.right, view_.bottom);
        g.grid.bottom = g.tabs.top;
    }
    if (!s) return g;
    g.body = R(g.grid.left + s->num_w, g.grid.top + g.head_h, g.grid.right, g.grid.bottom);
    g.content_w = s->col_x.empty() ? 0.0f : s->col_x.back();
    // CSV leaves room under the last row for the status pill.
    g.content_h = RowTop(*s, BodyRows()) + 48.0f * k;  // room for the end line
    for (const auto& item : s->drawings) {
        if (s->truncated && item.from[1] >= s->cells.size()) continue;
        const auto bounds = DrawingBounds(*s, item);
        g.content_w = (std::max)(g.content_w, bounds.right);
        g.content_h = (std::max)(g.content_h, bounds.bottom + 48.0f * k);
    }
    g.max_sx = (std::max)(0.0f, g.content_w - (g.body.right - g.body.left));
    g.max_sy = (std::max)(0.0f, g.content_h - (g.body.bottom - g.body.top));
    // Always leave room for scrolling, including when a high DPI or narrow
    // window would otherwise let the frozen cells cover the entire grid.
    if (s->xlsx) {
        const float cap_x = g.body.right - g.body.left - 64.f * k;
        const float cap_y = g.body.bottom - g.body.top - 40.f * k;
        for (size_t i = 1; i <= s->frozen_cols && i < s->col_x.size() && s->col_x[i] <= cap_x; ++i)
            g.frozen_w = s->col_x[i];
        for (size_t i = 1; i + HeaderRows() <= s->frozen_rows && i <= BodyRows(); ++i) {
            const float y = RowTop(*s, i);
            if (y > cap_y) break;
            g.frozen_h = y;
        }
    }
    return g;
}

void TableView::Clamp() {
    Sheet* s = Current();
    if (!s) return;
    const Geometry g = Measure();
    s->sx = std::clamp(s->sx, 0.0f, g.max_sx);
    s->sy = std::clamp(s->sy, 0.0f, g.max_sy);
}

WrlPtr<IDWriteTextLayout> TableView::CellLayout(const std::wstring& text, bool bold, bool right,
                                               float width) const {
    WrlPtr<IDWriteTextLayout> layout;
    IDWriteTextFormat* f = bold ? (right ? bold_right_.Get() : bold_.Get())
                                : (right ? text_right_.Get() : text_.Get());
    if (factory_ && f)
        factory_->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), f,
                                   (std::max)(1.0f, width), 26.0f * scale_, &layout);
    return layout;
}

// ---------------------------------------------------------------- drawing

void TableView::Draw(ID2D1DeviceContext* dc, IDWriteFactory2* factory, const D2D1_RECT_F& rect,
                     const Theme& theme, bool dark, float scale, const D2D1_COLOR_F& background,
                     SearchHighlights matches, const ImageDrawer& draw_image) {
    Sheet* sheet = Current();
    if (!dc || !sheet || !EnsureFormats(factory, scale)) return;
    if (rect.left != view_.left || rect.top != view_.top || rect.right != view_.right ||
        rect.bottom != view_.bottom || scale != scale_) {
        if (DraggingScrollbar()) drag_ = Drag::None;
    }
    view_ = rect;
    scale_ = scale;
    if (brush_owner_ != dc || !brush_) {
        brush_.Reset();
        brush_owner_ = dc;
        dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush_);
    }
    if (!brush_) return;
    EnsureWidths(*sheet);
    EnsureRowHeights(*sheet);
    Clamp();
    Sheet& s = *sheet;
    const Geometry g = Measure();
    const float k = scale;
    const size_t hdr = HeaderRows();
    const size_t body_rows = BodyRows();
    ID2D1SolidColorBrush* b = brush_.Get();
    dc->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const float split_x = g.body.left + g.frozen_w, split_y = g.body.top + g.frozen_h;
    const bool fixed_x = g.frozen_w > 0 && s.sx > 0;
    const bool fixed_y = g.frozen_h > 0 && s.sy > 0;
    // Render the same grid with independent origins. A cell, a merged
    // range or a drawing straddling a split remains clipped to its pane.
    const auto pane = [&](D2D1_RECT_F clip, float sx, float sy) {
        if (clip.right > clip.left && clip.bottom > clip.top)
            DrawGrid(dc, s, g, theme, dark, background, matches, draw_image, sx, sy, clip);
    };
    const float split_left = fixed_x ? split_x : g.grid.left;
    const float split_top = fixed_y ? split_y : g.grid.top;
    pane(R(split_left, split_top, g.grid.right, g.grid.bottom), s.sx, s.sy);
    if (fixed_x) pane(R(g.grid.left, split_top, split_x, g.grid.bottom), 0, s.sy);
    if (fixed_y) pane(R(split_left, g.grid.top, g.grid.right, split_y), s.sx, 0);
    if (fixed_x && fixed_y) pane(R(g.grid.left, g.grid.top, split_x, split_y), 0, 0);
    b->SetColor(WithAlpha(theme.text, .35f));
    if (g.frozen_w > 0)
        dc->DrawLine(D2D1::Point2F(split_x, g.grid.top), D2D1::Point2F(split_x, g.grid.bottom), b, 1.5f * k);
    if (g.frozen_h > 0)
        dc->DrawLine(D2D1::Point2F(g.grid.left, split_y), D2D1::Point2F(g.grid.right, split_y), b, 1.5f * k);

    // Scroll indicators (draggable thumbs, inset clear of Quick Look's outer 3 DIP resize edge).
    vthumb_ = hthumb_ = D2D1_RECT_F{};
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum <= 0.0f) continue;
        const Drag axis = horizontal ? Drag::HThumb : Drag::VThumb;
        if (horizontal) hthumb_ = bar.thumb;
        else vthumb_ = bar.thumb;
        const float alpha = drag_ == axis ? 0.45f : scrollbar_hover_ == axis ? 0.36f : 0.28f;
        b->SetColor(WithAlpha(theme.text, alpha));
        dc->FillRoundedRectangle(D2D1::RoundedRect(bar.thumb, 2.0f * k, 2.0f * k), b);
    }

    // Workbook sheet tabs (the window may draw them in its footer instead).
    if (spreadsheet_ && !footer_tabs_) DrawTabsIn(dc, factory, g.tabs, theme, dark, true);
    else if (!spreadsheet_) tab_rects_.clear();

    // Full text of a clipped cell.
    if (tip_shown_ && tip_row_ >= 0 && tip_col_ >= 0 &&
        static_cast<size_t>(tip_row_) < body_rows && static_cast<size_t>(tip_col_) < s.cols) {
        const std::wstring& text = s.cells[static_cast<size_t>(tip_row_) + hdr][static_cast<size_t>(tip_col_)];
        WrlPtr<IDWriteTextLayout> layout;
        factory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), tip_.Get(), 420.0f * k, 2000.0f * k, &layout);
        if (layout) {
            DWRITE_TEXT_METRICS m{};
            layout->GetMetrics(&m);
            const float h = (std::min)(m.height, 300.0f * k);
            float x = tip_x_ + 12.0f * k, y = tip_y_ + 20.0f * k;
            const float w = m.width + 20.0f * k, bh = h + 14.0f * k;
            if (x + w > rect.right - 6.0f * k) x = (std::max)(rect.left + 6.0f * k, rect.right - 6.0f * k - w);
            if (y + bh > rect.bottom - 6.0f * k) y = (std::max)(rect.top + 6.0f * k, tip_y_ - 8.0f * k - bh);
            const D2D1_RECT_F box = R(x, y, x + w, y + bh);
            b->SetColor(ThemePackColorOr("surfaceFlyout", dark, dark ? HexColor(0x2C2C2C) : HexColor(0xFFFFFF)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(box, 6.0f * k, 6.0f * k), b);
            b->SetColor(ThemePackColorOr("strokeCard", dark, dark ? HexColor(0x454545) : HexColor(0xD0D0D0)));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 6.0f * k, 6.0f * k), b, 1.0f);
            dc->PushAxisAlignedClip(R(box.left + 10.0f * k, box.top + 7.0f * k, box.right - 10.0f * k, box.bottom - 7.0f * k), D2D1_ANTIALIAS_MODE_ALIASED);
            b->SetColor(theme.text);
            dc->DrawTextLayout(D2D1::Point2F(box.left + 10.0f * k, box.top + 7.0f * k), layout.Get(), b);
            dc->PopAxisAlignedClip();
        }
    }
    dc->PopAxisAlignedClip();
}

void TableView::DrawGrid(ID2D1DeviceContext* dc, const Sheet& s, const Geometry& g, const Theme& theme,
                         bool dark, const D2D1_COLOR_F& background, SearchHighlights matches,
                         const ImageDrawer& draw_image, float sx, float sy, const D2D1_RECT_F& clip) {
    const float k = scale_;
    const size_t hdr = HeaderRows(), body_rows = BodyRows();
    auto* b = brush_.Get();
    TableIcon::Paths icon_paths;
    const auto fill = [&](const D2D1_RECT_F& r, const D2D1_COLOR_F& c) { b->SetColor(c); dc->FillRectangle(r, b); };
    const D2D1_COLOR_F zebra = dark ? D2D1::ColorF(1, 1, 1, 0.025f) : D2D1::ColorF(0, 0, 0, 0.022f);
    const D2D1_COLOR_F divider = dark ? D2D1::ColorF(1, 1, 1, 0.05f) : D2D1::ColorF(0, 0, 0, 0.05f);
    const D2D1_COLOR_F header_bg = ThemePackColorOr("headerBackground", dark, dark ? HexColor(0x2A2A2A) : HexColor(0xFAFAFA));
    const D2D1_COLOR_F header_line = ThemePackColorOr("strokeDivider", dark, dark ? HexColor(0x3A3A3A) : HexColor(0xDDDDDD));
    const D2D1_COLOR_F sel_line = ThemePackAccentOr(dark, dark ? HexColor(0x60CDFF) : HexColor(0x005FB8));
    const D2D1_COLOR_F sel_fill = WithAlpha(sel_line, dark ? 0.16f : 0.12f);
    const D2D1_COLOR_F dim = WithAlpha(theme.text, 0.45f);

    dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
    if ((s.cols == 0 || s.cells.empty()) && s.drawings.empty()) {
        std::wstring empty = pulse::l10n::Get(pulse::l10n::StringId::EmptySheet).c_str();
        if (spreadsheet_ && !s.detail.empty()) {
            if (awaiting_sheet_) empty = pulse::l10n::Get(pulse::l10n::StringId::LoadingSheet).c_str();
            else if (s.detail == L"hidden") empty = pulse::l10n::Get(pulse::l10n::StringId::HiddenSheetOpenInTheOriginalApp).c_str();
            else if (s.detail == L"not-loaded") empty = pulse::l10n::Get(pulse::l10n::StringId::SelectASheetToLoadItsContent).c_str();
            else if (s.detail == L"time-limit") empty = pulse::l10n::Get(pulse::l10n::StringId::NotLoadedPreviewTimeLimitReached).c_str();
            else if (s.detail == L"payload-limit") empty = pulse::l10n::Get(pulse::l10n::StringId::NotLoadedPreviewSizeLimitReached).c_str();
            else if (s.detail == L"missing-relationship") empty = pulse::l10n::Get(pulse::l10n::StringId::NotLoadedMissingWorksheetRelationship).c_str();
            else empty = pulse::l10n::Get(pulse::l10n::StringId::NotLoadedWorksheetContentCouldNotBeRead).c_str();
        } else if (spreadsheet_ && s.truncated) {
            empty = pulse::l10n::Get(pulse::l10n::StringId::NoCellsAvailablePreviewContentWasTruncated).c_str();
        }
        text_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        text_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        b->SetColor(theme.text_secondary);
        dc->DrawTextW(empty.data(), static_cast<UINT32>(empty.size()), text_.Get(), g.grid, b);
        text_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        text_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    // Visible ranges.
    const float view_w = clip.right - g.body.left;
    const size_t r0 = RowAt(s, sy + (std::max)(0.f, clip.top - g.body.top));
    const size_t r1 = (std::min)(body_rows, RowAt(s, sy + (clip.bottom - g.body.top)) + 1);
    size_t c0 = 0;
    const float start_x = sx + (std::max)(0.f, clip.left - g.body.left);
    while (c0 < s.cols && s.col_x[c0 + 1] <= start_x) ++c0;
    size_t c1 = c0;
    while (c1 < s.cols && s.col_x[c1] < sx + view_w) ++c1;
    const auto row_top = [&](size_t r) { return g.body.top + RowTop(s, r) - sy; };
    const auto col_left = [&](size_t c) { return g.body.left + s.col_x[c] - sx; };

    // Body: zebra, highlights, selection, text, dividers.
    dc->PushAxisAlignedClip(g.body, D2D1_ANTIALIAS_MODE_ALIASED);
    for (size_t r = r0; r < r1; ++r)
        if (r % 2 == 1) fill(R(g.body.left, row_top(r), g.body.right, row_top(r + 1)), zebra);
    for (size_t r = r0; r < r1; ++r) {
        const size_t source = r + HeaderRows();
        if (source >= s.fills.size()) continue;
        for (size_t c = c0; c < c1; ++c)
            if (s.fills[source][c]) fill(R(col_left(c), row_top(r), col_left(c + 1), row_top(r + 1)), HexColor(s.fills[source][c] & 0xFFFFFF));
    }
    if (!s.bars.empty()) {
        for (auto it = s.bars.lower_bound({r0 + hdr, 0}); it != s.bars.end() && it->first.first < r1 + hdr; ++it) {
            const size_t r = it->first.first - hdr, c = it->first.second;
            if (c < c0 || c >= c1) continue;
            const auto& bar = it->second;
            const float left = col_left(c) + 2.0f * k, width = col_left(c + 1) - left - 2.0f * k;
            const float from = left + width * bar.start, to = left + width * bar.end;
            if (from != to) {
                const auto box = R((std::min)(from, to), row_top(r) + 3.0f * k,
                                   (std::max)(from, to), row_top(r + 1) - 3.0f * k);
                fill(box, HexColor(bar.color & 0xFFFFFFu, 0.55f));
            }
        }
    }
    // Crosshair: the hovered row and column, faintly.
    const D2D1_COLOR_F cross = WithAlpha(sel_line, dark ? 0.07f : 0.05f);
    const bool crosshair = drag_ == Drag::None && hover_row_ >= 0 && hover_col_ >= 0 &&
                           static_cast<size_t>(hover_row_) < body_rows && static_cast<size_t>(hover_col_) < s.cols;
    if (crosshair) {
        const size_t hr = static_cast<size_t>(hover_row_), hc = static_cast<size_t>(hover_col_);
        fill(R(g.body.left, row_top(hr), (std::min)(g.body.right, col_left(s.cols)), row_top(hr + 1)), cross);
        fill(R(col_left(hc), g.body.top, col_left(hc + 1), (std::min)(g.body.bottom, row_top(body_rows))), cross);
    }
    int sr0 = 0, sr1 = -1, sc0 = 0, sc1 = -1;
    if (sel_valid_) {
        sr0 = (std::min)(sel_r0_, sel_r1_); sr1 = (std::max)(sel_r0_, sel_r1_);
        sc0 = (std::min)(sel_c0_, sel_c1_); sc1 = (std::max)(sel_c0_, sel_c1_);
        const D2D1_RECT_F box = R(col_left(static_cast<size_t>(sc0)), row_top(static_cast<size_t>(sr0)),
                                  col_left(static_cast<size_t>(sc1) + 1), row_top(static_cast<size_t>(sr1) + 1));
        fill(box, sel_fill);
    }
    // Find matches in the visible rows.
    if (!matches.empty() && r1 > r0) {
        const uint32_t first = row_offsets_[r0 + hdr];
        const uint32_t last = r1 + hdr < row_offsets_.size() ? row_offsets_[r1 + hdr]
                                                             : static_cast<uint32_t>(plain_.size());
        for (const Highlight match : matches.Intersecting(first, last)) {
            size_t row = 0, col = 0;
            uint32_t in_cell = 0;
            if (!OffsetToCell(match.start, row, col, in_cell) || row < hdr + r0 || col < c0 || col >= c1) continue;
            const std::wstring& text = s.cells[row][col];
            const uint32_t len = (std::min)(match.length, static_cast<uint32_t>(text.size()) - (std::min)(in_cell, static_cast<uint32_t>(text.size())));
            if (!len) continue;
            const float cw = s.col_x[col + 1] - s.col_x[col] - g.pad * 2.0f;
            const float ch = row_top(row - hdr + 1) - row_top(row - hdr);
            auto layout = BodyLayout(s, row, col, cw, ch);
            if (!layout) continue;
            UINT32 count = 0;
            layout->HitTestTextRange(in_cell, len, 0, 0, nullptr, 0, &count);
            if (!count) continue;
            std::vector<DWRITE_HIT_TEST_METRICS> m(count);
            if (FAILED(layout->HitTestTextRange(in_cell, len, 0, 0, m.data(), count, &count))) continue;
            const float ox = col_left(col) + g.pad;
            const float oy = row_top(row - hdr);
            b->SetColor(match.current ? HexColor(0xF59E0B, 0.85f) : HexColor(0xFACC15, dark ? 0.45f : 0.55f));
            for (UINT32 i = 0; i < count; ++i) {
                const float l = ox + m[i].left, rr = (std::min)(ox + m[i].left + m[i].width, ox + cw);
                const float top = (std::max)(oy, oy + m[i].top);
                const float bottom = (std::min)(oy + ch, oy + m[i].top + m[i].height);
                if (rr > l && bottom > top)
                    dc->FillRoundedRectangle(D2D1::RoundedRect(R(l, top, rr, bottom), 2.0f * k, 2.0f * k), b);
            }
        }
    }
    auto in_any_merge = [&](size_t src_r, size_t c) {
        for (const auto& m : s.merges)
            if (src_r >= m.r0 && src_r <= m.r1 && c >= m.c0 && c <= m.c1) return true;
        return false;
    };
    auto format_for_cell = [&](uint8_t cell_flags) -> IDWriteTextFormat* {
        const bool bold = (cell_flags & kBold) != 0;
        const uint8_t align = cell_flags & kAlignMask;
        if (align == kAlignCenter) return bold ? bold_center_.Get() : text_center_.Get();
        if (align == kAlignRight || (align == 0 && (cell_flags & kNumeric) != 0))
            return bold ? bold_right_.Get() : text_right_.Get();
        return bold ? bold_.Get() : text_.Get();
    };
    const auto draw_cell = [&](size_t row, size_t col, D2D1_RECT_F box) {
        if (const auto* icon = s.IconAt(row, col)) {
            const unsigned bg = row < s.fills.size() && col < s.fills[row].size() ? s.fills[row][col] : 0;
            icon->Paint(dc, b, icon_paths, box, scale_, bg ? RelativeLuma(HexColor(bg & 0xffffff)) < .45f : dark);
            box.left += icon->Inset(scale_);
            if (!icon->show_value || box.left >= box.right) return;
        }
        const auto& text = s.cells[row][col];
        const auto* format = FormatAt(s, row, col);
        if (format || !RunsAt(s, row, col).empty() || (s.multiline && text.find(L'\n') != std::wstring::npos)) {
            auto layout = BodyLayout(s, row, col, box.right - box.left, box.bottom - box.top, dc);
            if (layout) {
                dc->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                return;
            }
        }
        dc->DrawTextW(text.data(), static_cast<UINT32>(text.size()), format_for_cell(s.flags[row][col]),
                      box, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    for (size_t r = r0; r < r1; ++r) {
        const size_t src_r = r + hdr;
        const auto& row = s.cells[src_r];
        const float top = row_top(r);
        for (size_t c = c0; c < c1; ++c) {
            if (row[c].empty() || (!s.merges.empty() && in_any_merge(src_r, c))) continue;
            const unsigned fill_argb = src_r < s.fills.size() ? s.fills[src_r][c] : 0;
            const unsigned ink_argb = (src_r < s.text_colors.size() && c < s.text_colors[src_r].size())
                ? s.text_colors[src_r][c] : 0;
            b->SetColor(ReadableCellInk(ink_argb, fill_argb, theme.text, dark));
            draw_cell(src_r, c, R(col_left(c) + g.pad, top, col_left(c + 1) - g.pad, row_top(r + 1)));
        }
    }
    b->SetColor(divider);
    for (size_t c = c0; c < c1; ++c) {
        const float x = std::floor(col_left(c + 1)) - 0.5f;
        dc->DrawLine(D2D1::Point2F(x, g.body.top), D2D1::Point2F(x, (std::min)(g.body.bottom, row_top(body_rows))), b, 1.0f);
    }
    // Draw the workbook borders over grid lines. A merged block gets its
    // outer edges from the anchor and any formatted cells on the far sides.
    WrlPtr<ID2D1StrokeStyle> dashed, dotted;
    const auto draw_border = [&](const CellFormat* style, unsigned edge, const D2D1_RECT_F& box) {
        if (!style) return;
        const unsigned line = (style->borders >> (edge * 4)) & 15u;
        if (!line) return;
        const auto color = style->colors[edge];
        b->SetColor(color ? HexColor(color & 0xFFFFFFu) : theme.text);
        const float thickness = line == 3 ? 3.0f * k : line == 2 ? 2.0f * k : k;
        ID2D1StrokeStyle* pattern = nullptr;
        if (line == 5 || line == 6) {
            auto& stroke = line == 5 ? dashed : dotted;
            if (!stroke) {
                WrlPtr<ID2D1Factory> owner;
                dc->GetFactory(&owner);
                auto props = D2D1::StrokeStyleProperties();
                props.dashStyle = line == 5 ? D2D1_DASH_STYLE_DASH : D2D1_DASH_STYLE_DOT;
                props.dashCap = D2D1_CAP_STYLE_ROUND;
                if (owner) owner->CreateStrokeStyle(props, nullptr, 0, &stroke);
            }
            pattern = stroke.Get();
        }
        const auto stroke_line = [&](float inset) {
            if (edge == 0 || edge == 2) {
                const float x = edge == 0 ? box.left + inset : box.right - inset;
                dc->DrawLine(D2D1::Point2F(x, box.top), D2D1::Point2F(x, box.bottom), b, thickness, pattern);
            } else {
                const float y = edge == 1 ? box.top + inset : box.bottom - inset;
                dc->DrawLine(D2D1::Point2F(box.left, y), D2D1::Point2F(box.right, y), b, thickness, pattern);
            }
        };
        stroke_line(thickness * 0.5f);
        if (line == 4) stroke_line(2.5f * k);
    };
    if (!s.formats.empty()) {
        for (size_t r = r0; r < r1; ++r) {
            for (size_t c = c0; c < c1; ++c) {
                const auto* style = FormatAt(s, r + hdr, c);
                if (!style || !style->borders || in_any_merge(r + hdr, c)) continue;
                const auto box = R(col_left(c), row_top(r), col_left(c + 1), row_top(r + 1));
                for (unsigned edge = 0; edge < 4; ++edge) draw_border(style, edge, box);
            }
        }
    }
    // Merged cells drawn over internal dividers so spanning headers/blocks stay clean.
    for (const auto& m : s.merges) {
        if (m.r1 < hdr + r0 || m.r0 >= hdr + r1 || m.c1 < c0 || m.c0 >= c1) continue;
        const float ml = col_left(m.c0);
        const float mr = col_left(m.c1 + 1);
        const float mt = row_top(m.r0 >= hdr ? m.r0 - hdr : 0);
        const float mb = row_top(m.r1 + 1 >= hdr ? m.r1 + 1 - hdr : 0);
        const D2D1_RECT_F mrect = R(ml, mt, mr, mb);
        const unsigned fill_argb = (m.r0 < s.fills.size() && m.c0 < s.fills[m.r0].size()) ? s.fills[m.r0][m.c0] : 0;
        fill(mrect, fill_argb ? HexColor(fill_argb & 0xFFFFFFu) : background);
        if (sel_valid_ && static_cast<int>(m.r1 - hdr) >= sr0 && static_cast<int>(m.r0 - hdr) <= sr1 &&
            static_cast<int>(m.c1) >= sc0 && static_cast<int>(m.c0) <= sc1) {
            fill(mrect, sel_fill);
        }
        b->SetColor(divider);
        dc->DrawRectangle(R(ml + 0.5f, mt + 0.5f, mr - 0.5f, mb - 0.5f), b, 1.0f);
        const auto* anchor = FormatAt(s, m.r0, m.c0);
        for (unsigned edge = 0; edge < 4; ++edge) {
            const auto* style = anchor;
            if (edge >= 2 && (!style || !((style->borders >> (edge * 4)) & 15u)))
                style = FormatAt(s, edge == 3 ? m.r1 : m.r0, edge == 2 ? m.c1 : m.c0);
            draw_border(style, edge, mrect);
        }
        if (m.r0 < s.cells.size() && m.c0 < s.cells[m.r0].size() && !s.cells[m.r0][m.c0].empty()) {
            const unsigned ink_argb = (m.r0 < s.text_colors.size() && m.c0 < s.text_colors[m.r0].size())
                ? s.text_colors[m.r0][m.c0] : 0;
            b->SetColor(ReadableCellInk(ink_argb, fill_argb, theme.text, dark));
            draw_cell(m.r0, m.c0, R(ml + g.pad, mt, mr - g.pad, mb));
        }
    }
    // Below the last row: how many rows there are and whether that is all.
    const float end_y = g.body.top + g.content_h - 48.0f * k - sy;
    if (body_rows > 0 && end_y < g.body.bottom) {
        wchar_t line[160];
        if (s.pending_rows) wcscpy_s(line, pulse::l10n::Get(pulse::l10n::StringId::LoadingEllipsis).c_str());
        else swprintf_s(line, pulse::l10n::Get(s.truncated ? pulse::l10n::StringId::PreviewTablePartialRows
                                                      : pulse::l10n::StringId::PreviewTableAllRows).c_str(),
                   Grouped(body_rows).c_str());
        b->SetColor(dim);
        dc->DrawTextW(line, static_cast<UINT32>(wcslen(line)), small_.Get(),
                      R(g.body.left + 2.0f * g.pad - sx, end_y + 4.0f * k,
                        g.body.right + 2000.0f * k, end_y + 40.0f * k), b);
    }
    if (sel_valid_) {
        const D2D1_RECT_F box = R(col_left(static_cast<size_t>(sc0)) + 1.0f * k, row_top(static_cast<size_t>(sr0)) + 1.0f * k,
                                  col_left(static_cast<size_t>(sc1) + 1) - 1.0f * k, row_top(static_cast<size_t>(sr1) + 1) - 1.0f * k);
        b->SetColor(sel_line);
        dc->DrawRectangle(box, b, 2.0f * k);
    }
    if (!s.drawings.empty()) DrawObjects(dc, s, g, theme, draw_image, sx, sy, clip);
    dc->PopAxisAlignedClip();

    // Pinned row-number column.
    const D2D1_RECT_F numbers = R(g.grid.left, g.body.top, g.body.left, g.grid.bottom);
    fill(numbers, background);
    dc->PushAxisAlignedClip(numbers, D2D1_ANTIALIAS_MODE_ALIASED);
    for (size_t r = r0; r < r1; ++r) {
        const float top = row_top(r);
        const D2D1_RECT_F cell = R(numbers.left, top, numbers.right, row_top(r + 1));
        if (r % 2 == 1) fill(cell, zebra);
        const bool selected = sel_valid_ && static_cast<int>(r) >= sr0 && static_cast<int>(r) <= sr1;
        if (selected) fill(cell, sel_fill);
        else if (crosshair && static_cast<int>(r) == hover_row_) fill(cell, cross);
        const std::wstring n = std::to_wstring(r + 1);
        b->SetColor(selected ? theme.text : dim);
        dc->DrawTextW(n.data(), static_cast<UINT32>(n.size()), text_right_.Get(),
                      R(cell.left + 4.0f * k, top, cell.right - g.pad * 0.8f, row_top(r + 1)), b);
    }
    b->SetColor(divider);
    dc->DrawLine(D2D1::Point2F(numbers.right - 0.5f, numbers.top), D2D1::Point2F(numbers.right - 0.5f, numbers.bottom), b, 1.0f);
    dc->PopAxisAlignedClip();

    // Pinned header row: column names (CSV header) or letters.
    const D2D1_RECT_F head = R(g.grid.left, g.grid.top, g.grid.right, g.body.top);
    fill(head, header_bg);
    {
        const D2D1_RECT_F cols = R(g.body.left, head.top, head.right, head.bottom);
        dc->PushAxisAlignedClip(cols, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t c = c0; c < c1; ++c) {
            const bool selected = sel_valid_ && static_cast<int>(c) >= sc0 && static_cast<int>(c) <= sc1;
            if (selected) fill(R(col_left(c), head.top, col_left(c + 1), head.bottom), sel_fill);
            else if (crosshair && static_cast<int>(c) == hover_col_)
                fill(R(col_left(c), head.top, col_left(c + 1), head.bottom), cross);
            const std::wstring label = hdr ? s.cells[0][c] : ColumnName(c);
            const float cw = s.col_x[c + 1] - s.col_x[c] - g.pad * 2.0f;
            auto layout = CellLayout(label, true, false, cw);
            const bool typed = c < s.col_types.size() && s.col_types[c] != kTypeNone;
            const float name_h = s.col_types.empty() ? head.bottom - head.top : 28.0f * k;
            if (layout) layout->SetMaxHeight(name_h);
            if (typed) {
                static constexpr pulse::l10n::StringId kTypeNames[] = {
                    pulse::l10n::StringId::PreviewColumnText, pulse::l10n::StringId::PreviewColumnText,
                    pulse::l10n::StringId::PreviewColumnNumber, pulse::l10n::StringId::PreviewColumnPercent,
                    pulse::l10n::StringId::PreviewColumnDate};
                const std::wstring type = pulse::l10n::Get(kTypeNames[s.col_types[c]]).c_str();
                b->SetColor(dim);
                dc->DrawTextW(type.data(), static_cast<UINT32>(type.size()), small_.Get(),
                              R(col_left(c) + g.pad, head.top + 22.0f * k, col_left(c + 1) - g.pad, head.bottom - 2.0f * k),
                              b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (hdr && layout) {
                for (const Highlight match : matches.Intersecting(0, row_offsets_.size() > 1 ? row_offsets_[1] : plain_.size())) {
                    size_t row = 0, col = 0;
                    uint32_t in_cell = 0;
                    if (!OffsetToCell(match.start, row, col, in_cell) || row != 0 || col != c) continue;
                    const uint32_t len = (std::min)(match.length, static_cast<uint32_t>(label.size()) - (std::min)(in_cell, static_cast<uint32_t>(label.size())));
                    UINT32 count = 0;
                    layout->HitTestTextRange(in_cell, len, 0, 0, nullptr, 0, &count);
                    if (!count) continue;
                    std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
                    if (FAILED(layout->HitTestTextRange(in_cell, len, 0, 0, metrics.data(), count, &count))) continue;
                    b->SetColor(match.current ? HexColor(0xF59E0B, 0.85f) : HexColor(0xFACC15, dark ? 0.45f : 0.55f));
                    for (UINT32 i = 0; i < count; ++i) {
                        const float left = col_left(c) + g.pad + metrics[i].left;
                        const float right = (std::min)(left + metrics[i].width, col_left(c + 1) - g.pad);
                        if (right > left) dc->FillRoundedRectangle(D2D1::RoundedRect(R(left, head.top + 4.0f * k,
                            right, head.bottom - 4.0f * k), 2.0f * k, 2.0f * k), b);
                    }
                }
            }
            b->SetColor(theme.text);
            if (layout) dc->DrawTextLayout(D2D1::Point2F(col_left(c) + g.pad, head.top), layout.Get(), b,
                                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        dc->PopAxisAlignedClip();
        if (hdr) {
            const std::wstring corner = L"#";
            b->SetColor(dim);
            dc->DrawTextW(corner.data(), 1, bold_right_.Get(),
                          R(head.left + 4.0f * k, head.top, g.body.left - g.pad * 0.8f, head.bottom), b);
        }
        b->SetColor(header_line);
        dc->DrawLine(D2D1::Point2F(head.left, head.bottom - 0.5f), D2D1::Point2F(head.right, head.bottom - 0.5f), b, 1.0f);
    }
    dc->PopAxisAlignedClip();
}

// Sheet tabs: under the grid (with the sheet count on the right), or in the
// window's footer when the window hosts them there.
float TableView::DrawTabsIn(ID2D1DeviceContext* dc, IDWriteFactory2* factory, const D2D1_RECT_F& tabs,
                            const Theme& theme, bool dark, bool status) {
    tab_rects_.clear();
    Sheet* sheet = Current();
    if (!dc || !factory || !sheet || !brush_ || !small_ || !text_) return tabs.left;
    const Sheet& s = *sheet;
    const float k = scale_;
    ID2D1SolidColorBrush* b = brush_.Get();
    const auto fill = [&](const D2D1_RECT_F& r, const D2D1_COLOR_F& c) { b->SetColor(c); dc->FillRectangle(r, b); };
    const D2D1_COLOR_F dim = WithAlpha(theme.text, 0.45f);
    if (status) {
        fill(tabs, ThemePackColorOr("surfaceSheet", dark, dark ? HexColor(0x1B1B1B) : HexColor(0xEBEBEB)));
        b->SetColor(ThemePackColorOr("strokeDivider", dark, dark ? HexColor(0x333333) : HexColor(0xD6D6D6)));
        dc->DrawLine(D2D1::Point2F(tabs.left, tabs.top + 0.5f), D2D1::Point2F(tabs.right, tabs.top + 0.5f), b, 1.0f);
    }
    // Size on the right.
    const bool zh = Zh();
    std::wstring size = std::to_wstring(sheet_ + 1) + L"/" + std::to_wstring(total_sheets_) +
        (zh ? L" 表 · 已读取 " : L" sheets · read ") + std::to_wstring(loaded_sheets_);
    if (sheets_.size() < total_sheets_)
        size += zh ? L" · 列表已截断（容量上限）" : L" · list capped (size limit)";
    if ((s.truncated && !s.pending_rows) || s.drawings_incomplete) size += pulse::l10n::Get(pulse::l10n::StringId::Incomplete).c_str();
    WrlPtr<IDWriteTextLayout> size_layout;
    const float status_width = (std::max)(1.0f, (tabs.right - tabs.left - 100.0f * k) * 0.55f);
    factory->CreateTextLayout(size.data(), static_cast<UINT32>(size.size()), small_.Get(), status_width, 30.0f * k, &size_layout);
    float size_w = 0.0f;
    if (size_layout && status) {
        size_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        WrlPtr<IDWriteInlineObject> ellipsis;
        factory->CreateEllipsisTrimmingSign(small_.Get(), &ellipsis);
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        size_layout->SetTrimming(&trimming, ellipsis.Get());
        DWRITE_TEXT_METRICS m{};
        size_layout->GetMetrics(&m);
        size_w = (std::min)(m.width, (std::max)(0.0f, (tabs.right - tabs.left - 100.0f * k) * 0.55f));
        b->SetColor(dim);
        dc->PushAxisAlignedClip(R(tabs.right - 14.0f * k - size_w, tabs.top,
                                 tabs.right - 14.0f * k, tabs.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        dc->DrawTextLayout(D2D1::Point2F(tabs.right - 14.0f * k - size_w,
                                         (tabs.top + tabs.bottom) * 0.5f - 15.0f * k), size_layout.Get(), b);
        dc->PopAxisAlignedClip();
    }
    previous_sheet_ = R(tabs.left + 4.0f * k, tabs.top, tabs.left + 30.0f * k, tabs.bottom);
    next_sheet_ = R(tabs.left + 30.0f * k, tabs.top, tabs.left + 56.0f * k, tabs.bottom);
    b->SetColor(sheet_ > 0 ? theme.text : dim);
    dc->DrawTextW(L"‹", 1, text_.Get(), previous_sheet_, b);
    b->SetColor(sheet_ + 1 < sheets_.size() ? theme.text : dim);
    dc->DrawTextW(L"›", 1, text_.Get(), next_sheet_, b);
    float x = tabs.left + 60.0f * k;
    const float limit = (std::max)(x, tabs.right - size_w - 28.0f * k);
    // Keep earlier tabs visible when they fit; selection is not a scroll origin.
    const auto make_layout = [&](size_t i) {
        WrlPtr<IDWriteTextLayout> layout;
        const auto& name = sheets_[i].name;
        factory->CreateTextLayout(name.data(), static_cast<UINT32>(name.size()), small_.Get(),
            400.0f * k, 24.0f * k, &layout);
        if (layout && i == sheet_) layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_RANGE{0, static_cast<UINT32>(name.size())});
        return layout;
    };
    const auto width_for = [&](size_t i, IDWriteTextLayout* ready = nullptr) {
        auto& sheet = sheets_[i];
        float& width = i == sheet_ ? sheet.selected_tab_width : sheet.tab_width;
        if (width >= 0.0f) return width;
        auto measured = ready ? WrlPtr<IDWriteTextLayout>{} : make_layout(i);
        IDWriteTextLayout* layout = ready ? ready : measured.Get();
        DWRITE_TEXT_METRICS metrics{};
        if (layout && SUCCEEDED(layout->GetMetrics(&metrics)))
            width = (std::min)(metrics.width, 240.0f * k) + 24.0f * k;
        return width >= 0.0f ? width : 24.0f * k;
    };
    float selected_extent = 0.0f;
    for (size_t i = 0; i <= sheet_; ++i) selected_extent += width_for(i) + 2.0f * k;
    first_visible_sheet_ = 0;
    while (first_visible_sheet_ < sheet_ && selected_extent - 2.0f * k > limit - x)
        selected_extent -= width_for(first_visible_sheet_++) + 2.0f * k;
    dc->PushAxisAlignedClip(R(x, tabs.top, limit, tabs.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    for (size_t i = first_visible_sheet_; i < sheets_.size() && x < limit; ++i) {
        const bool on = i == sheet_;
        auto layout = make_layout(i);
        const float w = width_for(i, layout.Get());
        const float inset = (std::max)(2.0f * k, (tabs.bottom - tabs.top - 23.0f * k) * 0.5f);
        const D2D1_RECT_F tab = R(x, tabs.top + inset, x + w, tabs.bottom - inset);
        tab_rects_.push_back(R(tab.left, tab.top, (std::min)(tab.right, limit), tab.bottom));
        if (on || static_cast<int>(i - first_visible_sheet_) == hover_tab_) {
            b->SetColor(on ? (dark ? D2D1::ColorF(1, 1, 1, 0.09f) : HexColor(0xFFFFFF))
                           : (dark ? D2D1::ColorF(1, 1, 1, 0.05f) : D2D1::ColorF(0, 0, 0, 0.04f)));
            dc->FillRoundedRectangle(D2D1::RoundedRect(tab, 5.0f * k, 5.0f * k), b);
        }
        b->SetColor(on ? theme.text : WithAlpha(theme.text, 0.7f));
        if (layout) {
            layout->SetMaxWidth(w - 22.0f * k);  // a hair over the measured width: no false ellipsis
            dc->PushAxisAlignedClip(tab, D2D1_ANTIALIAS_MODE_ALIASED);
            dc->DrawTextLayout(D2D1::Point2F(tab.left + 12.0f * k, (tab.top + tab.bottom) * 0.5f - 12.0f * k), layout.Get(), b);
            dc->PopAxisAlignedClip();
        }
        x += w + 2.0f * k;
    }
    dc->PopAxisAlignedClip();
    return (std::min)(x, limit);
}

// ---------------------------------------------------------------- input

bool TableView::Scroll(float wheel_steps, bool horizontal) {
    Sheet* s = Current();
    if (!s) return false;
    const float before_x = s->sx, before_y = s->sy;
    if (horizontal) s->sx -= wheel_steps * 80.0f * scale_;
    else s->sy -= wheel_steps * 26.0f * 3.0f * scale_;
    Clamp();
    if (s->sx != before_x || s->sy != before_y) {
        tip_row_ = tip_col_ = -1;
        tip_shown_ = false;
        return true;
    }
    return false;
}

void TableView::EnsureVisible(int row, int col) {
    Sheet* s = Current();
    if (!s || row < 0 || col < 0 || static_cast<size_t>(col) >= s->cols) return;
    const Geometry g = Measure();
    const float top = RowTop(*s, static_cast<size_t>(row));
    const float bottom = RowTop(*s, static_cast<size_t>(row) + 1);
    const float view_h = g.body.bottom - g.body.top - (spreadsheet_ ? 0.0f : 40.0f * scale_);
    if (top >= g.frozen_h) {
        if (top < s->sy + g.frozen_h) s->sy = top - g.frozen_h;
        else if (bottom > s->sy + view_h) s->sy = (std::min)(top - g.frozen_h, bottom - view_h);
    }
    const float left = s->col_x[static_cast<size_t>(col)], right = s->col_x[static_cast<size_t>(col) + 1];
    const float view_w = g.body.right - g.body.left;
    if (left >= g.frozen_w) {
        if (left < s->sx + g.frozen_w) s->sx = left - g.frozen_w;
        else if (right > s->sx + view_w) s->sx = (std::min)(left - g.frozen_w, right - view_w);
    }
    Clamp();
}

bool TableView::Key(UINT vk, bool shift, bool ctrl) {
    Sheet* s = Current();
    if (!s) return false;
    if (spreadsheet_ && ctrl && (vk == VK_PRIOR || vk == VK_NEXT)) {
        if (vk == VK_PRIOR && sheet_ > 0) SwitchSheet(sheet_ - 1);
        if (vk == VK_NEXT && sheet_ + 1 < sheets_.size()) SwitchSheet(sheet_ + 1);
        return true;
    }
    const Geometry g = Measure();
    const float page = (std::max)(g.row_h, g.body.bottom - g.body.top - g.row_h);
    const int rows = static_cast<int>(BodyRows()), cols = static_cast<int>(s->cols);
    if (sel_valid_ && rows > 0 && cols > 0 &&
        (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT ||
         vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END)) {
        int r = sel_r1_, c = sel_c1_;
        const float top = RowTop(*s, static_cast<size_t>(r));
        switch (vk) {
        case VK_UP: r = ctrl ? 0 : r - 1; break;
        case VK_DOWN: r = ctrl ? rows - 1 : r + 1; break;
        case VK_LEFT: c = ctrl ? 0 : c - 1; break;
        case VK_RIGHT: c = ctrl ? cols - 1 : c + 1; break;
        case VK_PRIOR: r = (std::min)(r - 1, static_cast<int>(RowAt(*s, top - page))); break;
        case VK_NEXT: r = (std::max)(r + 1, static_cast<int>(RowAt(*s, top + page))); break;
        case VK_HOME: c = 0; if (ctrl) r = 0; break;
        case VK_END: c = cols - 1; if (ctrl) r = rows - 1; break;
        default: break;
        }
        sel_r1_ = std::clamp(r, 0, rows - 1);
        sel_c1_ = std::clamp(c, 0, cols - 1);
        if (!shift) { sel_r0_ = sel_r1_; sel_c0_ = sel_c1_; }
        EnsureVisible(sel_r1_, sel_c1_);
        tip_row_ = tip_col_ = -1;
        tip_shown_ = false;
        return true;
    }
    switch (vk) {
    case VK_UP: s->sy -= g.row_h; break;
    case VK_DOWN: s->sy += g.row_h; break;
    case VK_PRIOR: s->sy -= page; break;
    case VK_NEXT: s->sy += page; break;
    case VK_HOME: s->sy = 0.0f; if (ctrl) s->sx = 0.0f; break;
    case VK_END: s->sy = g.max_sy; break;
    default: return false;  // Left/Right step through files
    }
    Clamp();
    return true;
}

bool TableView::OffsetToCell(uint32_t offset, size_t& row, size_t& col, uint32_t& in_cell) const {
    const Sheet* s = Current();
    if (!s || row_offsets_.empty()) return false;
    auto it = std::upper_bound(row_offsets_.begin(), row_offsets_.end(), offset);
    if (it == row_offsets_.begin()) return false;
    row = static_cast<size_t>(it - row_offsets_.begin()) - 1;
    uint32_t at = row_offsets_[row];
    const auto& cells = s->cells[row];
    for (size_t c = 0; c < cells.size(); ++c) {
        const uint32_t end = at + static_cast<uint32_t>(cells[c].size());
        if (offset <= end) {
            col = c;
            in_cell = offset - at;
            return true;
        }
        at = end + 1;
    }
    return false;
}

void TableView::Reveal(uint32_t offset) {
    size_t row = 0, col = 0;
    uint32_t in_cell = 0;
    if (!OffsetToCell(offset, row, col, in_cell)) return;
    const size_t hdr = HeaderRows();
    if (row < hdr) {
        EnsureVisible(0, static_cast<int>(col));
        return;
    }
    EnsureVisible(static_cast<int>(row - hdr), static_cast<int>(col));
}

bool TableView::CellAt(float x, float y, int& row, int& col, bool clamp) const {
    const Sheet* s = Current();
    if (!s || s->cols == 0 || s->col_x.size() != s->cols + 1) return false;
    const Geometry g = Measure();
    const size_t rows = BodyRows();
    if (!rows) return false;
    if (!clamp && (x < g.body.left || x >= g.body.right || y < g.body.top || y >= g.body.bottom)) return false;
    const float doc_x = x - g.body.left + (x < g.body.left + g.frozen_w ? 0 : s->sx);
    const float doc_y = y - g.body.top + (y < g.body.top + g.frozen_h ? 0 : s->sy);
    int r = doc_y < 0.0f ? -1 : static_cast<int>(RowAt(*s, doc_y));
    if (!clamp && (r < 0 || static_cast<size_t>(r) >= rows)) return false;
    r = std::clamp(r, 0, static_cast<int>(rows) - 1);
    auto it = std::upper_bound(s->col_x.begin(), s->col_x.end(), doc_x);
    int c = static_cast<int>(it - s->col_x.begin()) - 1;
    if (!clamp && (c < 0 || static_cast<size_t>(c) >= s->cols)) return false;
    c = std::clamp(c, 0, static_cast<int>(s->cols) - 1);
    row = r;
    col = c;
    return true;
}

void TableView::SwitchSheet(size_t index) {
    if (index >= sheets_.size() || index == sheet_) return;
    sheet_ = index;
    const auto& detail = sheets_[sheet_].detail;
    awaiting_sheet_ = lazy_sheets_ && (detail == L"not-loaded" || detail == L"read-failed" ||
        detail == L"time-limit" || detail == L"payload-limit");
    pending_sheet_request_ = awaiting_sheet_;
    sel_valid_ = false;
    drag_ = Drag::None;
    scrollbar_hover_ = Drag::None;
    tip_row_ = tip_col_ = -1;
    tip_shown_ = false;
    BuildPlain();
}

bool TableView::TakePendingSheetRequest(uint32_t& index) {
    if (!pending_sheet_request_) return false;
    index = static_cast<uint32_t>(sheet_);
    pending_sheet_request_ = false;
    return true;
}

void TableView::FailPendingSheetRequest(uint32_t index) {
    if (index != sheet_ || !awaiting_sheet_) return;
    awaiting_sheet_ = pending_sheet_request_ = false;
    sheets_[sheet_].detail = L"read-failed";
    sheets_[sheet_].truncated = true;
}

bool TableView::NeedsStreamChunk(uint32_t& sheet_index, uint32_t& chunk_index) noexcept {
    Sheet* s = Current();
    if (!s || awaiting_sheet_) return false;
    s->requested_drawing = 0;
    // A narrow worksheet can have the full Excel row count. Bound wide
    // sheets by the actual rectangular allocation instead of a blanket cutoff.
    const size_t max_rows = s->xlsx ? (std::min<size_t>)(1048576u, (32u << 20) / (std::max<size_t>)(s->cols, 1))
                                    : 100000u;
    if (s->cells.size() >= max_rows || s->next_chunk >= preview::kDrawingChunkBase) s->pending_rows = false;
    const bool rows = s->truncated && !s->stream_exhausted && !s->cells.empty() && s->cells.size() < max_rows &&
        s->next_chunk && s->next_chunk < (s->xlsx ? preview::kDrawingChunkBase : 0xFFFFu) &&
        (s->detail.empty() || s->detail == L"comma" || s->detail == L"tab" ||
         s->detail == L"semicolon" || s->detail == L"pipe");
    if (!rows && std::none_of(s->drawings.begin(), s->drawings.end(),
                              [](const Drawing& item) { return item.deferred != 0; })) return false;
    const Geometry g = Measure();
    const float view_h = (std::max)(1.0f, g.body.bottom - g.body.top);
    const float view_w = (std::max)(1.0f, g.body.right - g.body.left);
    const auto now = GetTickCount64();
    uint32_t nearby = 0;
    for (const auto& item : s->drawings) {
        if (!item.deferred || item.retry_at > now) continue;
        const auto box = DrawingBounds(*s, item);
        const bool pinned_x = box.left < g.frozen_w && box.right >= 0;
        const bool pinned_y = box.top < g.frozen_h && box.bottom >= 0;
        if (!pinned_x && (box.right < s->sx + g.frozen_w || box.left > s->sx + view_w)) continue;
        if (pinned_y || (box.bottom >= s->sy + g.frozen_h && box.top <= s->sy + view_h)) {
            s->requested_drawing = item.deferred;
            break;
        }
        if (!nearby && box.bottom >= s->sy - .5f * view_h && box.top <= s->sy + 2 * view_h)
            nearby = item.deferred;
    }
    if (!s->requested_drawing && !(rows && (g.max_sy <= 1.0f || s->sy >= g.max_sy - view_h * 1.5f))) {
        if (!nearby) return false;
        s->requested_drawing = nearby;
    }
    sheet_index = static_cast<uint32_t>(sheet_);
    chunk_index = s->requested_drawing ? s->requested_drawing : s->next_chunk;
    return true;
}

void TableView::FailStreamChunk(uint32_t sheet_index) noexcept {
    if (sheet_index >= sheets_.size()) return;
    Sheet& s = sheets_[sheet_index];
    if (!s.requested_drawing) {
        s.stream_exhausted = true;
        s.pending_rows = false;
        return;
    }
    const auto retry = GetTickCount64() + 2000;
    for (auto& item : s.drawings)
        if (item.deferred == s.requested_drawing) item.retry_at = retry;
    s.requested_drawing = 0;
}

bool TableView::AppendDrawingChunk(std::wstring_view payload) {
    Sheet* s = Current();
    if (!s || awaiting_sheet_ || !s->requested_drawing) return false;
    const size_t eol = payload.find(L'\n');
    if (eol == payload.npos) return false;
    const auto header = Split(payload.substr(0, eol), L'\t');
    if (header.size() != 3 || header[0] != L"H" || header[1] != std::to_wstring(sheet_) ||
        header[2] != std::to_wstring(s->requested_drawing)) return false;

    // Validate the entire group before touching the sheet. A stale or malformed
    // packet must not move other drawings, change selection or append rows.
    auto first = std::find_if(s->drawings.begin(), s->drawings.end(),
        [&](const Drawing& d) { return d.deferred == s->requested_drawing; });
    auto last = first;
    while (last != s->drawings.end() && last->deferred == s->requested_drawing) ++last;
    if (first == last || static_cast<size_t>(last - first) > preview::kDrawingBatch) return false;
    Sheet batch;
    batch.xlsx = true;
    auto anchor = first;
    for (size_t pos = eol + 1; pos < payload.size();) {
        const auto end = payload.find(L'\n', pos);
        const auto line = payload.substr(pos, end - pos);
        if (!line.starts_with(L"G\t") || anchor == last) return false;
        const auto before = batch.drawings.size();
        ReadFormat(batch, line, 0);
        if (before == batch.drawings.size()) return false;
        const auto& item = batch.drawings.back();
        if (item.deferred) return false;
        while (anchor != last && (item.from != anchor->from || item.to != anchor->to || item.two != anchor->two ||
                                  item.relative != anchor->relative || item.shape_flags != anchor->shape_flags ||
                                  item.line_width != anchor->line_width || item.rotations != anchor->rotations ||
                                  (!anchor->path.empty() && (item.path.empty() || item.path.front().op != L'B' ||
                                   item.path.front().args != anchor->path.front().args))))
            ++anchor;
        if (anchor == last) return false;
        ++anchor;
        if (end == payload.npos) break;
        pos = end + 1;
    }
    auto tail = std::move(batch.drawings.begin(), batch.drawings.end(), first);
    if (tail != last) {
        s->drawings_incomplete = true;
        s->drawings.erase(tail, last);
    }
    s->requested_drawing = 0;
    return true;
}

bool TableView::AppendChunkPayload(const std::wstring& payload) {
    constexpr std::wstring_view drawing_header = L"PULSEDRAW\t1\n";
    if (payload.starts_with(drawing_header))
        return AppendDrawingChunk(std::wstring_view(payload).substr(drawing_header.size()));
    if (payload.rfind(L"PULSETBLCHUNK\t1\n", 0) != 0 || sheets_.empty()) return false;
    size_t pos = payload.find(L'\n') + 1;
    size_t target_sheet = static_cast<size_t>(-1);
    uint32_t chunk_index = 0;
    size_t chunk_cols = 0;
    bool has_more = false;
    bool got_header = false;
    size_t base_row = 0;
    while (pos < payload.size()) {
        size_t end = payload.find(L'\n', pos);
        if (end == std::wstring::npos) end = payload.size();
        const std::wstring_view line(payload.data() + pos, end - pos);
        pos = end + 1;
        if (line.size() < 2 || line[1] != L'\t') continue;
        if (line[0] == L'H' && !got_header) {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() < 5) return false;
            target_sheet = ToSize(f[0]);
            chunk_index = static_cast<uint32_t>(ToSize(f[1]));
            chunk_cols = (std::min)(ToSize(f[2]), size_t{4096});
            has_more = f[4] == L"1";
            if (target_sheet >= sheets_.size()) return false;
            Sheet& sheet = sheets_[target_sheet];
            if (sheet.requested_drawing || chunk_index != sheet.next_chunk) return false;
            if (sheet.xlsx && (chunk_cols > 256 || sheet.cells.size() >= 1048576u ||
                (chunk_cols && sheet.cells.size() > (32u << 20) / chunk_cols))) return false;
            if (chunk_cols > sheet.cols) {
                sheet.cols = chunk_cols;
                for (auto& r : sheet.cells) r.resize(sheet.cols);
                for (auto& fl : sheet.flags) fl.resize(sheet.cols, 0);
                for (auto& fi : sheet.fills) fi.resize(sheet.cols, 0);
                sheet.col_x.clear();
                sheet.measured_scale = 0.0f;
            }
            base_row = sheet.cells.size();
            got_header = true;
        } else if (got_header && line[0] == L'R') {
            Sheet& sheet = sheets_[target_sheet];
            const auto f = Split(line.substr(2), L'\t');
            std::vector<std::wstring> row(sheet.cols);
            std::vector<uint8_t> flags(sheet.cols, 0);
            for (size_t c = 0; c < f.size() && c < sheet.cols; ++c) {
                bool bold = false;
                std::wstring text = Unescape(f[c], &bold);
                NormalizeCell(text, sheet.xlsx, sheet.multiline);
                flags[c] = (bold ? kBold : 0) | (LooksNumeric(text) ? kNumeric : 0);
                row[c] = std::move(text);
            }
            sheet.fills.emplace_back(sheet.cols, 0);
            sheet.cells.push_back(std::move(row));
            sheet.flags.push_back(std::move(flags));
        } else if (got_header && (line[0] == L'V' || line[0] == L'Y' || line[0] == L'B' || line[0] == L'D' ||
                   line[0] == L'U' || line[0] == L'J' || line[0] == L'I' || line[0] == L'G' || line[0] == L'M')) {
            ReadFormat(sheets_[target_sheet], line, base_row);
        } else if (got_header && line == L"Q\tcut") {
            sheets_[target_sheet].stream_clipped = true;
        } else if (got_header && line[0] == L'F') {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3 && IsHex8(f[2])) {
                Sheet& sheet = sheets_[target_sheet];
                const size_t r = base_row + ToSize(f[0]), c = ToSize(f[1]);
                if (r < sheet.cells.size() && c < sheet.cols) {
                    if (sheet.fills.size() <= r) sheet.fills.resize(r + 1);
                    if (sheet.fills[r].size() < sheet.cols) sheet.fills[r].resize(sheet.cols, 0);
                    sheet.fills[r][c] = static_cast<unsigned>(std::wcstoul(std::wstring(f[2]).c_str(), nullptr, 16));
                }
            }
        } else if (got_header && line[0] == L'K') {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3 && IsHex8(f[2])) {
                Sheet& sheet = sheets_[target_sheet];
                const size_t r = base_row + ToSize(f[0]), c = ToSize(f[1]);
                if (r < sheet.cells.size() && c < sheet.cols) {
                    if (sheet.text_colors.size() <= r) sheet.text_colors.resize(r + 1);
                    if (sheet.text_colors[r].size() < sheet.cols) sheet.text_colors[r].resize(sheet.cols, 0);
                    sheet.text_colors[r][c] = static_cast<unsigned>(std::wcstoul(std::wstring(f[2]).c_str(), nullptr, 16));
                }
            }
        } else if (got_header && line[0] == L'A') {
            const auto f = Split(line.substr(2), L'\t');
            if (f.size() == 3) {
                Sheet& sheet = sheets_[target_sheet];
                const size_t r = base_row + ToSize(f[0]), c = ToSize(f[1]), a = ToSize(f[2]);
                if (r < sheet.flags.size() && c < sheet.cols && a >= 1 && a <= 3) {
                    sheet.flags[r][c] = static_cast<uint8_t>((sheet.flags[r][c] & ~kAlignMask) | (a << kAlignShift));
                }
            }
        }
    }
    if (!got_header) return false;
    Sheet& sheet = sheets_[target_sheet];
    sheet.next_chunk = chunk_index + 1;
    sheet.pending_rows = sheet.pending_rows && has_more && !sheet.stream_clipped;
    sheet.truncated = has_more || sheet.stream_clipped;
    sheet.stream_exhausted = !has_more;
    const size_t body_rows = sheet.cells.size() - (sheet.header && !sheet.cells.empty() ? 1 : 0);
    const size_t digits = std::to_wstring((std::max)(body_rows, size_t{1})).size();
    sheet.num_w = (std::max)(38.0f * scale_, static_cast<float>(digits) * digit_w_ + 16.0f * scale_);
    // Append new rows into plain_ and row_offsets_ incrementally without resetting scroll or selection.
    if (target_sheet == sheet_) {
        row_offsets_.reserve(sheet.cells.size());
        for (size_t r = base_row; r < sheet.cells.size(); ++r) {
            row_offsets_.push_back(static_cast<uint32_t>(plain_.size()));
            for (size_t c = 0; c < sheet.cells[r].size(); ++c) {
                if (c) plain_ += L'\t';
                AppendSingleLine(plain_, sheet.cells[r][c], sheet.multiline);
            }
            plain_ += L'\n';
        }
        ++text_revision_;
    }
    return true;
}

bool TableView::TabClick(float x, float y) {
    if (!spreadsheet_) return false;
    const auto inside = [&](const D2D1_RECT_F& r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
    if (inside(previous_sheet_)) { if (sheet_ > 0) SwitchSheet(sheet_ - 1); return true; }
    if (inside(next_sheet_)) { if (sheet_ + 1 < sheets_.size()) SwitchSheet(sheet_ + 1); return true; }
    for (size_t i = 0; i < tab_rects_.size(); ++i)
        if (inside(tab_rects_[i])) { SwitchSheet(first_visible_sheet_ + i); return true; }
    return false;
}

TableView::ScrollbarGeometry TableView::Scrollbar(bool horizontal) const {
    ScrollbarGeometry bar;
    const Sheet* s = Current();
    if (!s) return bar;
    const Geometry g = Measure();
    const float k = scale_;
    if (horizontal) {
        if (g.max_sx <= 0.0f) return bar;
        const float view = g.body.right - g.body.left;
        if (view <= 0.0f || g.content_w <= view) return bar;
        const bool other = g.max_sy > 0.0f;
        const float start = g.body.left + 4.0f * k;
        const float track = (std::max)(0.0f, view - (other ? 18.0f : 8.0f) * k);
        const float thumb = (std::min)(track, (std::max)(28.0f * k, track * view / g.content_w));
        bar.maximum = g.max_sx;
        bar.travel = track - thumb;
        const float offset = start + bar.travel * std::clamp(s->sx / bar.maximum, 0.0f, 1.0f);
        bar.thumb = R(offset, g.grid.bottom - 9.0f * k, offset + thumb, g.grid.bottom - 5.0f * k);
        bar.hit = R(start, (std::max)(g.body.top, g.grid.bottom - 14.0f * k), start + track, g.grid.bottom);
        return bar;
    }
    if (g.max_sy <= 0.0f) return bar;
    const float view = g.body.bottom - g.body.top;
    if (view <= 0.0f || g.content_h <= view) return bar;
    const bool other = g.max_sx > 0.0f;
    const float start = g.body.top + 4.0f * k;
    const float track = (std::max)(0.0f, view - (other ? 18.0f : 8.0f) * k);
    const float thumb = (std::min)(track, (std::max)(28.0f * k, track * view / g.content_h));
    bar.maximum = g.max_sy;
    bar.travel = track - thumb;
    const float offset = start + bar.travel * std::clamp(s->sy / bar.maximum, 0.0f, 1.0f);
    bar.thumb = R(g.grid.right - 9.0f * k, offset, g.grid.right - 5.0f * k, offset + thumb);
    bar.hit = R((std::max)(g.body.left, g.grid.right - 14.0f * k), start, g.grid.right, start + track);
    return bar;
}

TableView::Drag TableView::ScrollbarAt(float x, float y) const noexcept {
    if (!Current()) return Drag::None;
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum > 0.0f && x >= bar.hit.left && x < bar.hit.right &&
            y >= bar.hit.top && y < bar.hit.bottom)
            return horizontal ? Drag::HThumb : Drag::VThumb;
    }
    return Drag::None;
}

bool TableView::OverScrollbar(float x, float y) const noexcept {
    return ScrollbarAt(x, y) != Drag::None;
}

bool TableView::MouseDown(float x, float y, bool shift) {
    Sheet* s = Current();
    if (!s) return false;
    const auto inside = [&](const D2D1_RECT_F& r, float pad) {
        return x >= r.left - pad && x < r.right + pad && y >= r.top - pad && y < r.bottom + pad;
    };
    tip_row_ = tip_col_ = -1;
    tip_shown_ = false;
    if (spreadsheet_ && inside(previous_sheet_, 0.0f)) {
        if (sheet_ > 0) SwitchSheet(sheet_ - 1);
        return true;
    }
    if (spreadsheet_ && inside(next_sheet_, 0.0f)) {
        if (sheet_ + 1 < sheets_.size()) SwitchSheet(sheet_ + 1);
        return true;
    }
    for (size_t i = 0; i < tab_rects_.size(); ++i)
        if (inside(tab_rects_[i], 0.0f)) { SwitchSheet(first_visible_sheet_ + i); return true; }
    const Geometry g = Measure();
    if (spreadsheet_ && !footer_tabs_ && y >= g.tabs.top) return true;
    if (const Drag scrollbar = ScrollbarAt(x, y); scrollbar != Drag::None) {
        const bool horizontal = scrollbar == Drag::HThumb;
        const auto bar = Scrollbar(horizontal);
        const float point = horizontal ? x : y;
        const float start = horizontal ? bar.thumb.left : bar.thumb.top;
        const float end = horizontal ? bar.thumb.right : bar.thumb.bottom;
        if (point >= start && point < end && bar.travel > 0.0f) {
            drag_ = scrollbar;
            drag_origin_ = point;
            drag_scroll_ = horizontal ? s->sx : s->sy;
        } else {
            drag_ = Drag::None;
            const float view = horizontal ? (g.body.right - g.body.left) : (g.body.bottom - g.body.top);
            float& scroll = horizontal ? s->sx : s->sy;
            scroll += (point < start ? -1.0f : 1.0f) * view * 0.9f;
            Clamp();
        }
        return true;
    }
    const int rows = static_cast<int>(BodyRows()), cols = static_cast<int>(s->cols);
    if (rows <= 0 || cols <= 0) return true;
    // Corner selects all; header selects a column; row numbers a row.
    const bool in_head = y >= g.grid.top && y < g.body.top;
    const bool in_numbers = x >= g.grid.left && x < g.body.left;
    if (in_head && in_numbers) { SelectAll(); return true; }
    int r = 0, c = 0;
    if (in_head) {
        if (!CellAt(x, g.body.top, r, c, true)) return true;
        if (shift && sel_valid_) { sel_c1_ = c; } else { sel_c0_ = sel_c1_ = c; }
        sel_r0_ = 0; sel_r1_ = rows - 1;
        sel_valid_ = true;
        return true;
    }
    if (in_numbers) {
        if (!CellAt(g.body.left, y, r, c, true)) return true;
        if (shift && sel_valid_) { sel_r1_ = r; } else { sel_r0_ = sel_r1_ = r; }
        sel_c0_ = 0; sel_c1_ = cols - 1;
        sel_valid_ = true;
        return true;
    }
    if (!CellAt(x, y, r, c, false)) {
        ClearSelection();
        return true;
    }
    if (shift && sel_valid_) { sel_r1_ = r; sel_c1_ = c; }
    else { sel_r0_ = sel_r1_ = r; sel_c0_ = sel_c1_ = c; }
    sel_valid_ = true;
    drag_ = Drag::Cells;
    drag_x_ = x; drag_y_ = y;
    return true;
}

bool TableView::MouseMove(float x, float y) {
    Sheet* s = Current();
    if (!s || drag_ == Drag::None) return false;
    if (drag_ == Drag::VThumb || drag_ == Drag::HThumb) {
        const bool horizontal = drag_ == Drag::HThumb;
        const auto bar = Scrollbar(horizontal);
        if (bar.travel <= 0.0f) { drag_ = Drag::None; return false; }
        float& scroll = horizontal ? s->sx : s->sy;
        const float before = scroll;
        scroll = drag_scroll_ + ((horizontal ? x : y) - drag_origin_) * bar.maximum / bar.travel;
        Clamp();
        return scroll != before;
    }
    const Geometry g = Measure();
    // Range drag; past the edges the grid scrolls.
    if (y > g.body.bottom) s->sy += (std::min)(y - g.body.bottom, 60.0f * scale_);
    else if (y < g.body.top) s->sy -= (std::min)(g.body.top - y, 60.0f * scale_);
    if (x > g.body.right) s->sx += (std::min)(x - g.body.right, 60.0f * scale_);
    else if (x < g.body.left) s->sx -= (std::min)(g.body.left - x, 60.0f * scale_);
    Clamp();
    int r = 0, c = 0;
    if (!CellAt(x, y, r, c, true)) return false;
    const bool changed = r != sel_r1_ || c != sel_c1_;
    sel_r1_ = r;
    sel_c1_ = c;
    return changed || y > g.body.bottom || y < g.body.top || x > g.body.right || x < g.body.left;
}

void TableView::MouseUp() { drag_ = Drag::None; }

bool TableView::Clipped(int row, int col) {
    const Sheet* s = Current();
    if (!s || !factory_) return false;
    const std::wstring& text = s->cells[static_cast<size_t>(row) + HeaderRows()][static_cast<size_t>(col)];
    if (text.empty()) return false;
    const size_t source = static_cast<size_t>(row) + HeaderRows(), column = static_cast<size_t>(col);
    const auto* icon = s->IconAt(source, column);
    if (icon && !icon->show_value) return false;
    const float width = s->col_x[column + 1] - s->col_x[column] - 20.f * scale_ -
                        (icon ? icon->Inset(scale_) : 0.f);
    const auto* format = FormatAt(*s, source, column);
    if (format || s->multiline || !RunsAt(*s, source, column).empty()) {
        const bool wrap = format && (format->flags & 8u);
        const auto measured = BodyLayout(*s, source, column, wrap ? width : 100000.0f, 65536.0f);
        DWRITE_TEXT_METRICS metrics{};
        if (measured && SUCCEEDED(measured->GetMetrics(&metrics))) {
            const float height = RowTop(*s, static_cast<size_t>(row) + 1) - RowTop(*s, static_cast<size_t>(row));
            return metrics.width > width + 0.5f || metrics.height > height + 0.5f;
        }
    }
    if (Estimate(text) < width * 0.8f) return false;
    WrlPtr<IDWriteTextLayout> layout;
    IDWriteTextFormat* f = (s->flags[static_cast<size_t>(row) + HeaderRows()][static_cast<size_t>(col)] & kBold) ? bold_.Get() : text_.Get();
    if (FAILED(factory_->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), f, 100000.0f,
                                          100.0f, &layout)) || !layout)
        return false;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return m.width > width + 0.5f;
}

bool TableView::Hover(float x, float y) {
    bool repaint = false;
    int tab = -1;
    for (size_t i = 0; i < tab_rects_.size(); ++i) {
        const auto& r = tab_rects_[i];
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) tab = static_cast<int>(i);
    }
    if (tab != hover_tab_) { hover_tab_ = tab; repaint = true; }
    const Drag bar_hover = drag_ == Drag::None ? ScrollbarAt(x, y) : Drag::None;
    if (bar_hover != scrollbar_hover_) { scrollbar_hover_ = bar_hover; repaint = true; }
    {
        int hr = -1, hc = -1;
        if (drag_ != Drag::None || bar_hover != Drag::None || !CellAt(x, y, hr, hc, false)) hr = hc = -1;
        if (hr != hover_row_ || hc != hover_col_) { hover_row_ = hr; hover_col_ = hc; repaint = true; }
    }
    int r = -1, c = -1;
    if (drag_ != Drag::None || bar_hover != Drag::None || !CellAt(x, y, r, c, false) || !Clipped(r, c)) r = c = -1;
    if (r != tip_row_ || c != tip_col_) {
        if (tip_shown_) repaint = true;
        tip_row_ = r;
        tip_col_ = c;
        tip_shown_ = false;
        tip_x_ = x;
        tip_y_ = y;
    }
    return repaint;
}

bool TableView::Leave() {
    const bool repaint = hover_tab_ >= 0 || tip_shown_ || hover_row_ >= 0 || scrollbar_hover_ != Drag::None;
    hover_tab_ = tip_row_ = tip_col_ = hover_row_ = hover_col_ = -1;
    scrollbar_hover_ = Drag::None;
    tip_shown_ = false;
    return repaint;
}

bool TableView::ShowTip() {
    if (tip_row_ < 0 || tip_shown_) return false;
    tip_shown_ = true;
    return true;
}

void TableView::SelectAll() {
    const Sheet* s = Current();
    if (!s || !BodyRows() || !s->cols) return;
    sel_r0_ = 0; sel_c0_ = 0;
    sel_r1_ = static_cast<int>(BodyRows()) - 1;
    sel_c1_ = static_cast<int>(s->cols) - 1;
    sel_valid_ = true;
}

bool TableView::ClearSelection() {
    const bool had = sel_valid_;
    sel_valid_ = false;
    return had;
}

std::wstring TableView::SelectionText() const {
    const Sheet* s = Current();
    if (!s) return {};
    const size_t hdr = HeaderRows();
    size_t r0 = 0, r1 = s->cells.size(), c0 = 0, c1 = s->cols;  // whole sheet incl. header
    if (sel_valid_) {
        r0 = static_cast<size_t>((std::min)(sel_r0_, sel_r1_)) + hdr;
        r1 = static_cast<size_t>((std::max)(sel_r0_, sel_r1_)) + hdr + 1;
        c0 = static_cast<size_t>((std::min)(sel_c0_, sel_c1_));
        c1 = static_cast<size_t>((std::max)(sel_c0_, sel_c1_)) + 1;
        // A whole-column selection brings its header name along.
        if (hdr && r0 == hdr && r1 == s->cells.size()) r0 = 0;
    }
    std::wstring out;
    for (size_t r = r0; r < r1 && r < s->cells.size(); ++r) {
        for (size_t c = c0; c < c1 && c < s->cols; ++c) {
            if (c > c0) out += L'\t';
            AppendSingleLine(out, s->cells[r][c], s->multiline);
        }
        if (r1 - r0 > 1 || c1 - c0 > 1) out += L"\r\n";
    }
    return out;
}

}  // namespace pulse::ui
