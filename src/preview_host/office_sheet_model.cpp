// office_sheet_model.cpp - see office_sheet_model.h. Record layouts follow
// [MS-XLS] (the reading order of Apache POI HSSF's record stream).
#include "office_sheet_model.h"
#include "compound_file.h"
#include "request_cancel.h"
#include "preview_file_stamp.h"
#include <memory>
#include "xls_format.h"
#include "xls_images.h"
#include "../ipc/preview_protocol.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace pulse::preview {
namespace {

constexpr size_t kWorkbookBytes = 64u << 20;
constexpr size_t kMaxSharedStrings = 1u << 20;
constexpr size_t kMaxStringChars = 32768; // one extra character detects the BIFF8 cell limit
constexpr size_t kMaxCells = 20000;
struct XlsValue {
    std::wstring text;
    unsigned format;
};
constexpr int kMaxRow = 5000, kMaxCol = 256;

constexpr uint16_t kFormula = 0x0006;
constexpr uint16_t kEof = 0x000A;
constexpr uint16_t kFilePass = 0x002F;
constexpr uint16_t kContinue = 0x003C;
constexpr uint16_t kCodePage = 0x0042;
constexpr uint16_t kBoundSheet = 0x0085;
constexpr uint16_t kMulRk = 0x00BD;
constexpr uint16_t kSst = 0x00FC;
constexpr uint16_t kLabelSst = 0x00FD;
constexpr uint16_t kNumber = 0x0203;
constexpr uint16_t kLabel = 0x0204;
constexpr uint16_t kBoolErr = 0x0205;
constexpr uint16_t kString = 0x0207;
constexpr uint16_t kArray = 0x0221;
constexpr uint16_t kTable = 0x0236;
constexpr uint16_t kRk = 0x027E;
constexpr uint16_t kShrFmla = 0x04BC;
constexpr uint16_t kBof = 0x0809;

void SetError(std::wstring* error, const wchar_t* text) {
    if (error) *error = text;
}

struct Record {
    uint16_t type = 0;
    size_t body = 0, size = 0;
};

bool RecordAt(const std::vector<uint8_t>& s, size_t at, Record& r) {
    if (at + 4 > s.size()) return false;
    r.type = CfbU16(s, at);
    r.size = CfbU16(s, at + 2);
    r.body = at + 4;
    return r.body + r.size <= s.size();
}

std::wstring FormatDouble(double v) {
    if (!std::isfinite(v)) return L"#NUM!";
    wchar_t buffer[48];
    swprintf_s(buffer, L"%.15g", v);
    return buffer;
}

double DecodeRk(uint32_t rk) {
    double v = 0;
    if (rk & 2) {
        v = static_cast<double>(static_cast<int32_t>(rk) >> 2);
    } else {
        const uint64_t bits = static_cast<uint64_t>(rk & 0xFFFFFFFCu) << 32;
        std::memcpy(&v, &bits, sizeof(v));
    }
    return (rk & 1) ? v / 100.0 : v;
}

const wchar_t* ErrorText(uint8_t code) {
    switch (code) {
    case 0x00: return L"#NULL!";
    case 0x07: return L"#DIV/0!";
    case 0x0F: return L"#VALUE!";
    case 0x17: return L"#REF!";
    case 0x1D: return L"#NAME?";
    case 0x24: return L"#NUM!";
    case 0x2A: return L"#N/A";
    default: return L"#ERR";
    }
}

std::wstring Decode8Bit(const uint8_t* data, size_t count, UINT codepage) {
    if (!count) return {};
    const int n = MultiByteToWideChar(codepage, 0, reinterpret_cast<const char*>(data), static_cast<int>(count),
                                      nullptr, 0);
    std::wstring out(static_cast<size_t>((std::max)(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(codepage, 0, reinterpret_cast<const char*>(data), static_cast<int>(count), out.data(), n);
    return out;
}

// Record payloads read as one byte stream, where a string's characters may
// continue in the next CONTINUE record behind a fresh option byte.
class SegmentReader {
public:
    explicit SegmentReader(std::vector<std::pair<const uint8_t*, size_t>> segments)
        : segments_(std::move(segments)) {}

    bool U8(uint8_t& v) {
        if (!Ensure()) return false;
        v = segments_[seg_].first[pos_++];
        return true;
    }
    bool U16(uint16_t& v) {
        uint8_t a = 0, b = 0;
        if (!U8(a) || !U8(b)) return false;
        v = static_cast<uint16_t>(a | (b << 8));
        return true;
    }
    bool U32(uint32_t& v) {
        uint16_t a = 0, b = 0;
        if (!U16(a) || !U16(b)) return false;
        v = static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 16);
        return true;
    }
    bool Skip(size_t n) {
        while (n) {
            if (!Ensure()) return false;
            const size_t step = (std::min)(n, segments_[seg_].second - pos_);
            pos_ += step;
            n -= step;
        }
        return true;
    }
    // cch characters, 8- or 16-bit; a segment boundary inside the characters
    // is followed by an option byte whose bit 0 gives the new width.
    bool Chars(size_t cch, bool wide, std::wstring& out) {
        out.clear();
        for (size_t i = 0; i < cch; ++i) {
            if (pos_ >= segments_[seg_].second) {
                if (++seg_ >= segments_.size()) return false;
                pos_ = 0;
                uint8_t option = 0;
                if (!U8(option)) return false;
                wide = (option & 1) != 0;
            }
            wchar_t c = 0;
            if (wide) {
                uint16_t v = 0;
                if (!U16(v)) return false;
                c = static_cast<wchar_t>(v);
            } else {
                uint8_t v = 0;
                if (!U8(v)) return false;
                c = static_cast<wchar_t>(v);
            }
            if (out.size() < kMaxStringChars) out += c;
        }
        return true;
    }

private:
    bool Ensure() {
        while (seg_ < segments_.size() && pos_ >= segments_[seg_].second) {
            ++seg_;
            pos_ = 0;
        }
        return seg_ < segments_.size();
    }

    std::vector<std::pair<const uint8_t*, size_t>> segments_;
    size_t seg_ = 0, pos_ = 0;
};

// XLUnicodeRichExtendedString list of the shared string table.
void ReadSst(const std::vector<uint8_t>& s, const Record& sst, std::vector<std::wstring>& strings) {
    std::vector<std::pair<const uint8_t*, size_t>> segments{{s.data() + sst.body, sst.size}};
    Record next;
    for (size_t at = sst.body + sst.size; RecordAt(s, at, next) && next.type == kContinue;
         at = next.body + next.size)
        segments.emplace_back(s.data() + next.body, next.size);
    SegmentReader in(std::move(segments));
    uint32_t total = 0, unique = 0;
    if (!in.U32(total) || !in.U32(unique)) return;
    const size_t count = (std::min<size_t>)(unique, kMaxSharedStrings);
    strings.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if ((i & 1023u) == 0 && IsCurrentRequestCancelled()) return;
        uint16_t cch = 0;
        uint8_t flags = 0;
        if (!in.U16(cch) || !in.U8(flags)) return;
        uint16_t runs = 0;
        uint32_t ext = 0;
        if ((flags & 0x08) && !in.U16(runs)) return;
        if ((flags & 0x04) && !in.U32(ext)) return;
        std::wstring text;
        if (!in.Chars(cch, (flags & 1) != 0, text)) return;
        strings.push_back(std::move(text));
        if (!in.Skip(static_cast<size_t>(runs) * 4) || !in.Skip(ext)) return;
    }
}

// XLUnicodeString (BIFF8) or a codepage string (BIFF5) inside one record.
std::wstring RecordString(const std::vector<uint8_t>& s, size_t at, size_t end, bool biff8, UINT codepage) {
    if (at + 2 > end) return {};
    const size_t cch = CfbU16(s, at);
    if (!biff8) return Decode8Bit(s.data() + at + 2, (std::min)(cch, end - at - 2), codepage);
    if (at + 3 > end) return {};
    const bool wide = (s[at + 2] & 1) != 0;
    std::wstring out;
    for (size_t i = 0, p = at + 3; i < cch && out.size() < kMaxStringChars; ++i) {
        if (wide) {
            if (p + 2 > end) break;
            out += static_cast<wchar_t>(CfbU16(s, p));
            p += 2;
        } else {
            if (p + 1 > end) break;
            out += static_cast<wchar_t>(s[p]);
            p += 1;
        }
    }
    return out;
}

bool Blank(const std::wstring& text) {
    for (wchar_t c : text)
        if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n' && c != 0x3000) return false;
    return true;
}

// Each row owns only offsets into the immutable Workbook stream. Shared
// string references and RK numbers are materialized one visible page at a time.
struct SheetIndex {
    std::vector<uint8_t> stream;
    std::vector<std::wstring> strings;
    std::vector<std::vector<uint32_t>> records;
    XlsWorkbookInfo book;
    xls::SheetStyles styles;
    xls::SheetImages images;
    UINT codepage = 1252;
    bool biff8 = true;
    size_t columns = 0, count = 0;
};

bool IndexSheet(const std::wstring& path, uint32_t sheet_index, SheetIndex& index, bool formatted,
                std::wstring* error) {
    auto& s = index.stream;
    auto& workbook = index.book;
    auto& strings = index.strings;
    auto& codepage = index.codepage;
    auto& biff8 = index.biff8;
    auto* styles = formatted ? &index.styles : nullptr;
    CompoundFile cfb;
    if (!cfb.Open(path)) {
        SetError(error, L"not-compound-file");
        return false;
    }
    if (!cfb.ReadStream(L"Workbook", kWorkbookBytes, s)) {
        if (!cfb.ReadStream(L"Book", kWorkbookBytes, s)) {
            SetError(error, L"xls-stream-missing");
            return false;
        }
        biff8 = false;
    }
    Record r;
    if (!RecordAt(s, 0, r) || (r.type != kBof && r.type != 0x0409 && r.type != 0x0209)) {
        SetError(error, L"xls-not-biff");
        return false;
    }
    if (r.size >= 2 && CfbU16(s, r.body) < 0x0600) biff8 = false;
    if (!biff8) styles = nullptr;

    // Workbook globals: codepage, encryption, shared strings and worksheet order.
    std::vector<size_t> sheet_offsets;
    workbook.bytes_read = static_cast<uint32_t>(s.size());
    unsigned checked = 0;
    for (size_t at = r.body + r.size; RecordAt(s, at, r); at = r.body + r.size) {
        if ((++checked & 1023u) == 0 && IsCurrentRequestCancelled()) return false;
        if (r.type == kEof) break;
        if (r.type == kFilePass) {
            SetError(error, L"xls-encrypted");
            return false;
        }
        if (formatted) index.images.Observe(s, r.type, r.body, r.size, true);
        if (styles) {
            styles->Global(s, r.type, r.body, r.size);
            if (r.type == 0x041e && r.size >= 5 && styles->custom.size() < 4096)
                styles->custom[CfbU16(s, r.body)] = RecordString(s, r.body + 2, r.body + r.size, true, codepage);
        }
        if (r.type == kCodePage && r.size >= 2) {
            const UINT cp = CfbU16(s, r.body);
            codepage = cp == 1200 ? 1252 : cp;   // 1200 marks BIFF8 Unicode; the value is unused then
        } else if (r.type == kSst && biff8) {
            ReadSst(s, r, strings);
        } else if (r.type == kBoundSheet && r.size >= 8) {
            const uint8_t sheet_type = s[r.body + 5];
            if (sheet_type == 0) {    // worksheet (not chart / macro sheet)
                if (sheet_offsets.size() >= 256) { workbook.truncated = true; continue; }
                const size_t count = s[r.body + 6];
                const bool wide = biff8 && (s[r.body + 7] & 1) != 0;
                const size_t begin = r.body + (biff8 ? 8 : 7);
                const size_t length = count * (wide ? 2 : 1);
                if (begin + length > r.body + r.size) {
                    SetError(error, L"xls-sheet-name");
                    return false;
                }
                std::wstring name;
                if (!biff8) name = Decode8Bit(s.data() + begin, count, codepage);
                else for (size_t i = 0; i < count; ++i)
                    name += wide ? static_cast<wchar_t>(CfbU16(s, begin + i * 2))
                                 : static_cast<wchar_t>(s[begin + i]);
                workbook.sheet_names.push_back(std::move(name));
                sheet_offsets.push_back(CfbU32(s, r.body));
            }
        }
    }

    if (sheet_index >= sheet_offsets.size() ||
        !RecordAt(s, sheet_offsets[sheet_index], r) || r.type != kBof) {
        SetError(error, L"xls-sheet-invalid");
        return false;
    }
    size_t formula_row = SIZE_MAX;
    unsigned depth = 0;
    for (size_t at = r.body + r.size; RecordAt(s, at, r); at = r.body + r.size) {
        if ((++checked & 1023u) == 0 && IsCurrentRequestCancelled()) return false;
        if (r.type == kBof) {
            index.images.join = 0;
            index.images.object = 0;
            ++depth;
            continue;
        }
        if (r.type == kEof) {
            if (depth) { --depth; continue; }
            if (formatted) index.images.Finish(s);
            for (const auto& m : index.styles.merges) {
                if (m[0] >= index.records.size() || index.records[m[0]].empty()) continue;
                if (index.records.size() <= m[2]) index.records.resize(m[2] + 1);
                index.columns = (std::max<size_t>)(index.columns, m[3] + 1);
            }
            return true;
        }
        if (depth) continue; // chart substream inside the sheet
        const size_t b = r.body;
        if (formatted) index.images.Observe(s, r.type, b, r.size, false);
        if (styles) styles->Geometry(s, r.type, b, r.size);
        if (r.type == kShrFmla || r.type == kArray || r.type == kTable) continue;
        if (r.type == kString && formula_row != SIZE_MAX)
            index.records[formula_row].push_back(static_cast<uint32_t>(at));
        formula_row = SIZE_MAX;
        if (r.size < 6) continue;
        switch (r.type) {
        case kLabelSst: case kLabel: case kNumber: case kRk: case kMulRk: case kBoolErr: case kFormula:
            break;
        default: continue;
        }
        const size_t row = CfbU16(s, b), col = CfbU16(s, b + 2);
        if (col >= kMaxCol) { workbook.truncated = true; continue; }
        size_t last = col;
        if (r.type == kMulRk) {
            if (r.size < 12) continue;
            last = (std::min<size_t>)({CfbU16(s, b + r.size - 2), col + (r.size - 6) / 6 - 1, kMaxCol - 1});
            if (last < col) continue;
        }
        index.columns = (std::max)(index.columns, last + 1);
        if (index.records.size() <= row) index.records.resize(row + 1);
        index.records[row].push_back(static_cast<uint32_t>(at));
        index.count += last - col + 1;
        if (r.type == kFormula && r.size >= 14 && CfbU16(s, b + 12) == 0xFFFF && !s[b + 6])
            formula_row = row;
    }
    SetError(error, L"xls-sheet-incomplete");
    return false;
}

using XlsRow = std::map<size_t, XlsValue>;

bool DecodeRow(const SheetIndex& index, size_t row_index, bool formatted, XlsRow& cells, bool& clipped) {
    const auto& s = index.stream;
    const auto& strings = index.strings;
    const auto* styles = formatted && index.biff8 ? &index.styles : nullptr;
    const auto codepage = index.codepage;
    const bool biff8 = index.biff8;
    unsigned xf = 0, pending_xf = 0;
    const auto number = [&](double v) {
        const auto raw = FormatDouble(v);
        return styles ? styles->Number(raw, xf) : raw;
    };
    const auto put = [&](size_t col, std::wstring text) {
        if (col >= kMaxCol || Blank(text)) return;
        const size_t limit = formatted ? 32767 : 2000;
        if (text.size() > limit) {
            size_t n = limit;
            if (text[n - 1] >= 0xd800 && text[n - 1] <= 0xdbff) --n;
            text.resize(n);
            clipped = true;
        }
        cells[col] = {std::move(text), xf};
    };
    bool pending_string = false;
    size_t pending_col = 0;
    unsigned checked = 0;
    for (auto at : index.records[row_index]) {
        Record r;
        if (!RecordAt(s, at, r) || ((++checked & 1023u) == 0 && IsCurrentRequestCancelled())) return false;
        const size_t b = r.body, end = r.body + r.size;
        const size_t col = r.size >= 4 ? CfbU16(s, b + 2) : 0;
        xf = r.size >= 6 ? CfbU16(s, b + 4) : 0;
        switch (r.type) {
        case kLabelSst:
            if (r.size >= 10) {
                const uint32_t id = CfbU32(s, b + 6);
                if (id < strings.size()) put(col, strings[id]);
                else clipped = true;
            }
            break;
        case kLabel:
            put(col, RecordString(s, b + 6, end, biff8, codepage));
            break;
        case kNumber:
            if (r.size >= 14) {
                double v = 0;
                std::memcpy(&v, s.data() + b + 6, sizeof(v));
                put(col, number(v));
            }
            break;
        case kRk:
            if (r.size >= 10) put(col, number(DecodeRk(CfbU32(s, b + 6))));
            break;
        case kMulRk:
            if (r.size >= 6) {
                const size_t last = CfbU16(s, end - 2);
                for (size_t c = col, p = b + 4; c <= last && p + 6 <= end - 2; ++c, p += 6) {
                    xf = CfbU16(s, p);
                    put(c, number(DecodeRk(CfbU32(s, p + 2))));
                }
            }
            break;
        case kBoolErr:
            if (r.size >= 8)
                put(col, s[b + 7] ? ErrorText(s[b + 6]) : (s[b + 6] ? L"TRUE" : L"FALSE"));
            break;
        case kFormula:
            if (r.size >= 14) {
                if (CfbU16(s, b + 12) != 0xFFFF) {
                    double v = 0;
                    std::memcpy(&v, s.data() + b + 6, sizeof(v));
                    put(col, number(v));
                } else if (s[b + 6] == 0) {
                    pending_string = true;
                    pending_xf = xf;
                    pending_col = col;
                    continue;
                } else if (s[b + 6] == 1) {
                    put(col, s[b + 8] ? L"TRUE" : L"FALSE");
                } else if (s[b + 6] == 2) {
                    put(col, ErrorText(s[b + 8]));
                }
            }
            break;
        case kString:
            xf = pending_xf;
            if (pending_string) put(pending_col, RecordString(s, b, end, biff8, codepage));
            break;
        default:
            break;
        }
        pending_string = false;
    }
    return true;
}

} // namespace

bool ReadXlsSheet(const std::wstring& path, int rows, int cols, SheetModel& model,
                  std::wstring* error, uint32_t sheet_index, XlsWorkbookInfo& workbook) {
    model = {};
    workbook = {};
    SheetIndex index;
    if (!IndexSheet(path, sheet_index, index, false, error)) return false;
    workbook = std::move(index.book);
    rows = std::clamp(rows, 1, kMaxRow);
    cols = std::clamp(cols, 1, kMaxCol);
    model.grid.assign(rows, std::vector<std::wstring>(cols));
    // The thumbnail starts at the first occupied row/column. Do not allocate
    // a dense worksheet to find this small rectangular window.
    std::vector<std::pair<size_t, XlsRow>> selected;
    size_t left = kMaxCol, top = 0, total = 0;
    for (size_t r = 0; r < index.records.size(); ++r) {
        if (index.records[r].empty()) continue;
        if (r >= kMaxRow || total >= kMaxCells) { workbook.truncated = true; break; }
        if (!selected.empty() && r >= top + rows) break;
        XlsRow cells;
        if (IsCurrentRequestCancelled() || !DecodeRow(index, r, false, cells, workbook.truncated)) return false;
        if (cells.empty()) continue;
        if (selected.empty()) top = r;
        left = (std::min)(left, cells.begin()->first);
        total += cells.size();
        selected.emplace_back(r, std::move(cells));
    }
    if (selected.empty()) return true;
    model.first_row = static_cast<int>(top + 1);
    model.first_col = static_cast<int>(left + 1);
    for (auto& [r, row] : selected)
        for (auto& [c, v] : row)
            if (c - left < static_cast<size_t>(cols)) model.grid[r - top][c - left] = std::move(v.text);
    return true;
}

bool ReadXlsModel(const std::wstring& path, int rows, int cols, SheetModel& model, std::wstring* error) {
    XlsWorkbookInfo workbook;
    return ReadXlsSheet(path, rows, cols, model, error, 0, workbook);
}

#include "xls_stream.h"

bool ReadSheetModel(const std::wstring& path, int rows, int cols, SheetModel& model, std::wstring* error) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        SetError(error, L"open-failed");
        return false;
    }
    unsigned char head[4]{};
    DWORD got = 0;
    const BOOL ok = ReadFile(file, head, sizeof(head), &got, nullptr);
    CloseHandle(file);
    if (ok && got == 4 && head[0] == 0xD0 && head[1] == 0xCF && head[2] == 0x11 && head[3] == 0xE0)
        return ReadXlsModel(path, rows, cols, model, error);
    return ReadXlsxModel(path, rows, cols, model, error);
}

} // namespace pulse::preview
