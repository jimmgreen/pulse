// Header-only bounded serializers for plugin-contributed rich preview payloads
// (HEX dump, PULSETBL\t1 CSV/TSV tables, and PULSETREE\t1 JSON/XML/indented trees).
// No file I/O or UI dependencies; safe to run on preview worker threads.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::preview::rich_serialization {

inline constexpr size_t kMaxTextInputBytes = 512u * 1024u;
inline constexpr size_t kMaxHexInputBytes = 256u * 1024u;
inline constexpr size_t kMaxMarkdownChars = 192u * 1024u;
inline constexpr size_t kMaxTableRows = 5000u;
inline constexpr size_t kMaxTableColumns = 256u;
inline constexpr size_t kMaxTableCellChars = 2000u;
inline constexpr size_t kMaxTablePayloadChars = 1536u * 1024u;
inline constexpr size_t kMaxTreeNodes = 50000u;
inline constexpr int kMaxTreeDepth = 128;
inline constexpr size_t kMaxTreeValueChars = 400u;
inline constexpr size_t kMaxTreePayloadChars = 1536u * 1024u;
inline constexpr size_t kMaxSourceChars = 64u * 1024u;

inline size_t SafePrefix(std::wstring_view text, size_t limit) noexcept {
    size_t count = (std::min)(text.size(), limit);
    if (count < text.size() && count > 0 &&
        text[count - 1] >= 0xD800 && text[count - 1] <= 0xDBFF &&
        text[count] >= 0xDC00 && text[count] <= 0xDFFF) {
        --count;
    }
    return count;
}

inline std::wstring AsciiLower(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        out.push_back(c);
    }
    return out;
}

inline void AppendTableEscaped(std::wstring& out, std::wstring_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\n') out += L"\\n";
        else if (c == L'\r') {
            if (i + 1 == text.size() || text[i + 1] != L'\n') out += L"\\n";
        } else if (c != L'\x0001') {
            out += c;
        }
    }
}

inline void AppendTreeEscaped(std::wstring& out, std::wstring_view text, bool attribute = false) {
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c != L'\\' && c != L'\t' && c != L'\n' && c != L'\r') continue;
        out.append(text.substr(start, i - start));
        if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\n') out += L"\\n";
        else if (attribute) out += L"\\r";
        start = i + 1u;
    }
    out.append(text.substr(start));
}

// ---------------------------------------------------------------- HEX ----

// Exact 76-character row format matching preview_decoders.cpp::MakeHex so
// QuickPreviewWindow::HexFocus byte inspection stays aligned.
inline std::wstring FormatHexDump(const uint8_t* bytes, size_t size) {
    if (!bytes || size == 0) return {};
    std::wstring out;
    out.reserve(((size + 15u) / 16u) * 76u);
    wchar_t line[128]{};
    for (size_t base = 0; base < size; base += 16u) {
        int pos = swprintf_s(line, L"%08llX  ", static_cast<unsigned long long>(base));
        if (pos < 0) pos = 0;
        for (size_t i = 0; i < 16u; ++i) {
            if (base + i < size) {
                const int n = swprintf_s(line + pos, std::size(line) - static_cast<size_t>(pos),
                                         L"%02X ", static_cast<unsigned>(bytes[base + i]));
                if (n > 0) pos += n;
            } else {
                const int n = swprintf_s(line + pos, std::size(line) - static_cast<size_t>(pos), L"   ");
                if (n > 0) pos += n;
            }
        }
        line[pos++] = L' ';
        for (size_t i = 0; i < 16u && base + i < size; ++i) {
            const uint8_t c = bytes[base + i];
            line[pos++] = (c >= 0x20u && c < 0x7Fu) ? static_cast<wchar_t>(c) : L'.';
        }
        line[pos++] = L'\n';
        line[pos] = L'\0';
        out.append(line, static_cast<size_t>(pos));
    }
    return out;
}

// -------------------------------------------------------------- TABLE ----

namespace detail {

inline bool TableLooksNumeric(std::wstring_view s) noexcept {
    size_t i = 0;
    while (i < s.size() && s[i] == L' ') ++i;
    if (i < s.size() && (s[i] == L'-' || s[i] == L'+')) ++i;
    if (i < s.size() && (s[i] == L'$' || s[i] == L'\x00A5' || s[i] == L'\x20AC' || s[i] == L'\xFFE5')) ++i;
    bool digit = false;
    for (; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c >= L'0' && c <= L'9') digit = true;
        else if (c != L'.' && c != L',' && c != L'%' && c != L' ' && c != L'e' && c != L'E')
            return false;
    }
    return digit;
}

inline wchar_t DetectTableDelimiter(std::wstring_view text, std::wstring_view format_hint) {
    const std::wstring hint = AsciiLower(format_hint);
    if (hint == L"tsv" || hint == L"tab" || hint == L".tsv" || hint == L".tab") return L'\t';
    if (hint == L"psv" || hint == L"pipe" || hint == L".psv") return L'|';
    if (hint == L"semicolon" || hint == L"ssv") return L';';
    if (hint == L"comma") return L',';

    constexpr wchar_t kCandidates[4] = {L',', L';', L'\t', L'|'};
    std::array<std::map<size_t, size_t>, 4> histograms;
    std::array<size_t, 4> counts{};
    auto finish_line = [&] {
        for (size_t idx = 0; idx < counts.size(); ++idx) {
            if (counts[idx] > 0) ++histograms[idx][counts[idx]];
        }
        counts.fill(0);
    };
    size_t lines = 0;
    bool quoted = false;
    for (size_t i = 0; i < text.size() && lines < 30u; ++i) {
        const wchar_t c = text[i];
        if (c == L'"') {
            quoted = !quoted;
        } else if (!quoted) {
            switch (c) {
            case L',': ++counts[0]; break;
            case L';': ++counts[1]; break;
            case L'\t': ++counts[2]; break;
            case L'|': ++counts[3]; break;
            case L'\r':
                if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
                [[fallthrough]];
            case L'\n':
                finish_line();
                ++lines;
                break;
            default:
                break;
            }
        }
    }
    finish_line();

    size_t best_score = 0;
    wchar_t best = L',';
    for (size_t idx = 0; idx < histograms.size(); ++idx) {
        size_t mode = 0;
        size_t freq = 0;
        for (const auto& [col_count, frequency] : histograms[idx]) {
            if (frequency > freq) {
                mode = col_count;
                freq = frequency;
            }
        }
        const size_t score = freq * 1000u + mode;
        if (mode > 0 && score > best_score) {
            best_score = score;
            best = kCandidates[idx];
        }
    }
    return best;
}

inline bool GuessTableHeader(const std::vector<std::vector<std::wstring>>& rows) noexcept {
    if (rows.size() < 2u || rows[0].empty()) return false;
    size_t filled = 0;
    for (const auto& cell : rows[0]) {
        if (TableLooksNumeric(cell)) return false;
        if (!cell.empty()) ++filled;
    }
    if (filled * 2u < rows[0].size()) return false;
    const size_t scan_limit = (std::min)(rows.size(), size_t{20});
    for (size_t r = 1u; r < scan_limit; ++r) {
        for (const auto& cell : rows[r]) {
            if (TableLooksNumeric(cell)) return true;
        }
    }
    return filled == rows[0].size();
}

} // namespace detail

inline wchar_t DetectTableDelimiter(std::wstring_view text, std::wstring_view format_hint) {
    return detail::DetectTableDelimiter(text, format_hint);
}

inline bool GuessTableHeader(const std::vector<std::vector<std::wstring>>& rows) noexcept {
    return detail::GuessTableHeader(rows);
}

inline bool ParseDelimitedTable(std::wstring_view text, wchar_t delimiter,
                                size_t max_rows, size_t max_columns, size_t max_cell_chars,
                                std::vector<std::vector<std::wstring>>& rows,
                                size_t& columns, bool& truncated) {
    std::vector<std::wstring> row;
    std::wstring cell;
    bool quoted = false;
    bool cell_started = false;
    bool capped = false;

    auto end_cell = [&] {
        if (row.size() < max_columns) row.push_back(std::move(cell));
        else truncated = true;
        cell.clear();
        cell_started = false;
        capped = false;
    };
    auto end_row = [&] {
        const bool blank = row.empty() && !cell_started;
        end_cell();
        if (!blank) {
            columns = (std::max)(columns, row.size());
            rows.push_back(std::move(row));
        }
        row.clear();
        return rows.size() < max_rows;
    };
    auto push_char = [&](wchar_t c) {
        if (c == L'\x0001') return;
        if (cell.size() < max_cell_chars) {
            cell.push_back(c);
        } else if (!capped) {
            if (!cell.empty() && cell.back() >= 0xD800 && cell.back() <= 0xDBFF &&
                c >= 0xDC00 && c <= 0xDFFF) {
                cell.pop_back();
            }
            cell.push_back(L'\x2026');
            capped = true;
            truncated = true;
        }
    };

    size_t i = 0;
    for (; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (quoted) {
            if (c == L'"') {
                if (i + 1 < text.size() && text[i + 1] == L'"') {
                    push_char(L'"');
                    ++i;
                } else {
                    quoted = false;
                }
            } else if (c == L'\r') {
                if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
                push_char(L'\n');
            } else {
                push_char(c);
            }
            continue;
        }
        if (c == L'"' && !cell_started) {
            quoted = true;
            cell_started = true;
        } else if (c == delimiter) {
            end_cell();
        } else if (c == L'\r' || c == L'\n') {
            if (c == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;
            if (!end_row()) {
                ++i;
                break;
            }
        } else {
            push_char(c);
            cell_started = true;
        }
    }
    if (i < text.size()) {
        for (; i < text.size(); ++i) {
            if (text[i] != L'\r' && text[i] != L'\n' && text[i] != L' ') {
                truncated = true;
                break;
            }
        }
    } else if (!cell.empty() || !row.empty() || cell_started) {
        end_row();
    }
    return !rows.empty();
}

// Serializes UTF-16 delimited text (CSV/TSV/PSV/semicolon) into PULSETBL\t1.
inline bool SerializeTable(std::wstring_view text, std::wstring_view sheet_name,
                           std::wstring_view format_hint, bool& out_truncated,
                           std::wstring& out_payload) {
    out_truncated = false;
    out_payload.clear();
    if (!text.empty() && text.front() == L'\xFEFF') text.remove_prefix(1);
    if (text.empty()) return false;

    const wchar_t delimiter = DetectTableDelimiter(text, format_hint);
    std::vector<std::vector<std::wstring>> rows;
    size_t columns = 0;
    bool truncated = false;
    if (!ParseDelimitedTable(text, delimiter, kMaxTableRows, kMaxTableColumns, kMaxTableCellChars,
                             rows, columns, truncated) ||
        columns == 0) {
        return false;
    }

    const wchar_t* detail_name = delimiter == L'\t' ? L"tab"
                               : delimiter == L';'  ? L"semicolon"
                               : delimiter == L'|'  ? L"pipe"
                                                    : L"comma";
    const std::wstring_view title = sheet_name.empty() ? std::wstring_view(L"Table") : sheet_name;

    std::wstring source;
    AppendTableEscaped(source, text.substr(0, SafePrefix(text, kMaxSourceChars)));
    if (text.size() > kMaxSourceChars) truncated = true;

    const size_t body_budget =
        kMaxTablePayloadChars > source.size() + 512u ? kMaxTablePayloadChars - source.size() - 512u : 0u;
    std::wstring body;
    size_t written = 0;
    for (const auto& r : rows) {
        const size_t mark = body.size();
        body.push_back(L'R');
        for (size_t c = 0; c < columns; ++c) {
            body.push_back(L'\t');
            if (c < r.size()) AppendTableEscaped(body, r[c]);
        }
        body.push_back(L'\n');
        if (body.size() > body_budget) {
            body.resize(mark);
            truncated = true;
            break;
        }
        ++written;
    }

    const bool has_header = detail::GuessTableHeader(rows);
    out_payload = L"PULSETBL\t1\nS\tcsv\t";
    AppendTableEscaped(out_payload, title);
    out_payload += L'\t' + std::to_wstring(columns) + L'\t' + std::to_wstring(written) + L'\t' +
                   (truncated ? L"1" : L"0") + L'\t';
    AppendTableEscaped(out_payload, detail_name);
    out_payload += has_header ? L"\t1\n" : L"\t0\n";
    out_payload += body;
    out_payload += L"X\t";
    out_payload += source;
    out_payload.push_back(L'\n');
    out_truncated = truncated;
    return true;
}

// --------------------------------------------------------------- TREE ----

namespace detail {

struct TreeFailure {
    std::wstring reason;
    size_t offset = 0;
};

inline void AppendTreeValue(std::wstring& out, std::wstring_view value) {
    AppendTreeEscaped(out, value.substr(0, SafePrefix(value, kMaxTreeValueChars)));
    if (value.size() > kMaxTreeValueChars) out.push_back(L'\x2026');
}

inline void AppendTreeNumber(std::wstring& out, size_t number) {
    if (number < 10u) {
        out.push_back(static_cast<wchar_t>(L'0' + number));
        return;
    }
    wchar_t digits[3 * sizeof(size_t)];
    auto p = std::end(digits);
    do {
        *--p = static_cast<wchar_t>(L'0' + number % 10u);
        number /= 10u;
    } while (number);
    out.append(p, static_cast<size_t>(std::end(digits) - p));
}

// Keep only the encoded prefix. Parsing continues past both limits so a later
// syntax error or a parent's full child count is still reported.
class TreeBody {
public:
    static constexpr size_t kMissing = std::wstring_view::npos;

    TreeBody(size_t budget, size_t input_size) : budget_(budget) {
        data_.reserve((std::min)(budget, input_size));
    }

    size_t size() const noexcept { return nodes_; }
    size_t Remaining() const noexcept { return full_ ? 0u : budget_ - data_.size(); }
    void MarkFull() noexcept { full_ = true; }

    size_t Add(int depth, wchar_t type, std::wstring_view key, std::wstring_view value,
               std::wstring_view attributes = {}) {
        ++nodes_;
        if (full_) return kMissing;
        const size_t mark = data_.size();
        if (type == L'e' && key.size() > Remaining()) {
            full_ = true;
            return kMissing;
        }
        data_ += L"N\t";
        AppendTreeNumber(data_, static_cast<size_t>(depth));
        data_.push_back(L'\t');
        data_.push_back(type);
        data_.push_back(L'\t');
        if (type == L'e') data_.append(key); // XML names cannot contain protocol escapes.
        else AppendTreeValue(data_, key);
        data_.push_back(L'\t');
        AppendTreeValue(data_, value);
        data_.push_back(L'\t');
        const size_t count_at = data_.size();
        data_ += L"0\t";
        if (type == L'e') data_ += L"\tattributes-v1";
        data_.push_back(L'\n');
        if (data_.size() > budget_ || attributes.size() > budget_ - data_.size()) {
            data_.resize(mark);
            full_ = true;
            return kMissing;
        }
        data_.append(attributes);
        ends_.push_back(data_.size());
        return count_at;
    }

    void SetChildren(size_t count_at, size_t children) {
        if (count_at == kMissing) return;
        if (children < 10u) data_[count_at] = static_cast<wchar_t>(L'0' + children);
        else counts_.push_back({count_at, children});
    }

    // A sole XML text child belongs in the element row, before its attributes.
    void FoldText(size_t count_at, std::wstring_view decoded) {
        if (count_at == kMissing) return;
        folded_.clear();
        AppendTreeValue(folded_, decoded);
        if (folded_.size() > Remaining()) {
            ends_.pop_back();
            data_.resize(ends_.empty() ? 0u : ends_.back());
            full_ = true;
            return;
        }
        data_.insert(count_at + 2u, folded_);
        ends_.back() = data_.size();
    }

    // The placeholder is one digit. Expand longer counts in preorder in a
    // single copy, dropping only complete rows (including their attributes).
    size_t Finish(bool& more) {
        std::sort(counts_.begin(), counts_.end(), [](const Count& a, const Count& b) {
            return a.offset < b.offset;
        });
        for (auto& count : counts_) {
            for (size_t n = count.value; n >= 10u; n /= 10u) ++extra_;
            count.extra = extra_;
        }
        while (extra_ > budget_ - data_.size()) {
            full_ = true;
            ends_.pop_back();
            data_.resize(ends_.empty() ? 0u : ends_.back());
            while (!counts_.empty() && counts_.back().offset >= data_.size()) counts_.pop_back();
            extra_ = counts_.empty() ? 0u : counts_.back().extra;
        }
        more = more || full_;
        return ends_.size();
    }

    void AppendTo(std::wstring& out, size_t source_size) const {
        out.reserve(out.size() + data_.size() + extra_ + source_size + 3u);
        size_t start = 0;
        for (const auto& count : counts_) {
            out.append(data_, start, count.offset - start);
            AppendTreeNumber(out, count.value);
            start = count.offset + 1u;
        }
        out.append(data_, start, std::wstring::npos);
    }

private:
    struct Count {
        size_t offset;
        size_t value;
        size_t extra = 0;
    };
    size_t budget_;
    size_t nodes_ = 0;
    size_t extra_ = 0;
    bool full_ = false;
    std::wstring data_;
    std::wstring folded_;
    std::vector<size_t> ends_;
    std::vector<Count> counts_;
};

inline bool TreeAlnum(wchar_t c) noexcept {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
           (c >= L'A' && c <= L'Z') || (c >= 128 && std::iswalnum(c));
}

inline void ComputeLineColumn(std::wstring_view text, size_t offset, size_t& out_line, size_t& out_col) noexcept {
    out_line = 1u;
    out_col = 1u;
    const size_t bound = (std::min)(offset, text.size());
    for (size_t i = 0; i < bound; ++i) {
        if (text[i] == L'\n') {
            ++out_line;
            out_col = 1u;
        } else if (text[i] != L'\r') {
            ++out_col;
        }
    }
}

inline bool IsJsonNumber(std::wstring_view word) noexcept {
    size_t i = 0;
    const auto is_digit = [&]() noexcept { return i < word.size() && word[i] >= L'0' && word[i] <= L'9'; };
    if (i < word.size() && word[i] == L'-') ++i;
    if (!is_digit()) return false;
    if (word[i] == L'0') ++i;
    else while (is_digit()) ++i;
    if (i < word.size() && word[i] == L'.') {
        ++i;
        if (!is_digit()) return false;
        while (is_digit()) ++i;
    }
    if (i < word.size() && (word[i] == L'e' || word[i] == L'E')) {
        ++i;
        if (i < word.size() && (word[i] == L'+' || word[i] == L'-')) ++i;
        if (!is_digit()) return false;
        while (is_digit()) ++i;
    }
    return i == word.size();
}

class JsonTreeParser {
public:
    JsonTreeParser(std::wstring_view text, TreeBody& nodes,
                   size_t max_nodes = kMaxTreeNodes, int max_depth = kMaxTreeDepth)
        : s_(text), nodes_(nodes), max_nodes_(max_nodes), max_depth_(max_depth) {}

    bool Parse(TreeFailure& failure, bool& truncated, int start_depth = 0) {
        Skip();
        if (!Value(start_depth, {}, failure)) return false;
        Skip();
        if (pos_ < s_.size() && ok_) {
            Fail(L"trailing", failure);
            return false;
        }
        truncated = truncated_;
        return true;
    }

private:
    void Fail(const wchar_t* reason, TreeFailure& failure) {
        if (!ok_) return;
        ok_ = false;
        failure.reason = reason;
        failure.offset = pos_;
    }

    void Skip() noexcept {
        while (pos_ < s_.size()) {
            const wchar_t c = s_[pos_];
            if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'\xFEFF') {
                ++pos_;
                continue;
            }
            if (c == L'/' && pos_ + 1 < s_.size() && s_[pos_ + 1] == L'/') {
                while (pos_ < s_.size() && s_[pos_] != L'\n') ++pos_;
                continue;
            }
            if (c == L'/' && pos_ + 1 < s_.size() && s_[pos_ + 1] == L'*') {
                const size_t end = s_.find(L"*/", pos_ + 2u);
                pos_ = (end == std::wstring_view::npos) ? s_.size() : end + 2u;
                continue;
            }
            break;
        }
    }

    size_t Emit(int depth, wchar_t type, std::wstring_view key, std::wstring_view value) {
        if (nodes_.size() >= max_nodes_) {
            truncated_ = true;
            return TreeBody::kMissing;
        }
        return nodes_.Add(depth, type, key, value);
    }

    bool String(std::wstring_view& out, std::wstring& decoded_text, TreeFailure& failure) {
        size_t start = ++pos_; // opening quote
        bool escaped = false;
        const size_t limit = nodes_.size() < max_nodes_ && nodes_.Remaining() ? kMaxTreeValueChars + 1u : 0u;
        while (pos_ < s_.size()) {
            const wchar_t c = s_[pos_++];
            if (c != L'"' && c != L'\\') continue;
            const size_t length = pos_ - 1u - start;
            if (!escaped && c == L'"') {
                out = s_.substr(start, length);
                return true;
            }
            if (!escaped) {
                decoded_text.clear();
                escaped = true;
            }
            decoded_text.append(s_.substr(start, (std::min)(length, limit - decoded_text.size())));
            if (c == L'"') {
                out = decoded_text;
                return true;
            }
            if (pos_ >= s_.size()) break;
            const wchar_t esc = s_[pos_++];
            wchar_t decoded = esc;
            switch (esc) {
            case L'n': decoded = L'\n'; break;
            case L't': decoded = L'\t'; break;
            case L'r': decoded = L'\r'; break;
            case L'b': decoded = L'\b'; break;
            case L'f': decoded = L'\f'; break;
            case L'u': {
                if (pos_ + 4u > s_.size()) {
                    Fail(L"escape", failure);
                    return false;
                }
                unsigned unit = 0;
                for (int n = 0; n < 4; ++n) {
                    const wchar_t h = s_[pos_++];
                    unsigned digit = 0;
                    if (h >= L'0' && h <= L'9') digit = static_cast<unsigned>(h - L'0');
                    else if (h >= L'A' && h <= L'F') digit = static_cast<unsigned>(h - L'A' + 10);
                    else if (h >= L'a' && h <= L'f') digit = static_cast<unsigned>(h - L'a' + 10);
                    else {
                        Fail(L"escape", failure);
                        return false;
                    }
                    unit = (unit << 4u) | digit;
                }
                decoded = static_cast<wchar_t>(unit);
                break;
            }
            default:
                break;
            }
            if (decoded_text.size() < limit) decoded_text.push_back(decoded);
            start = pos_;
        }
        Fail(L"string", failure);
        return false;
    }

    bool Value(int depth, std::wstring_view key, TreeFailure& failure) {
        if (depth > max_depth_) {
            Fail(L"depth", failure);
            return false;
        }
        if (pos_ >= s_.size()) {
            Fail(L"eof", failure);
            return false;
        }
        const wchar_t c = s_[pos_];
        if (c == L'{' || c == L'[') {
            const bool object = (c == L'{');
            const wchar_t close = object ? L'}' : L']';
            const size_t index = Emit(depth, object ? L'o' : L'a', key, {});
            ++pos_;
            size_t count = 0;
            Skip();
            while (pos_ < s_.size() && s_[pos_] != close) {
                std::wstring_view member;
                if (object) {
                    if (s_[pos_] != L'"') {
                        Fail(L"key", failure);
                        return false;
                    }
                    if (!String(member, key_buffer_, failure)) return false;
                    Skip();
                    if (pos_ >= s_.size() || s_[pos_] != L':') {
                        Fail(L"colon", failure);
                        return false;
                    }
                    ++pos_;
                    Skip();
                }
                if (!Value(depth + 1, member, failure)) return false;
                ++count;
                Skip();
                if (pos_ < s_.size() && s_[pos_] == L',') {
                    ++pos_;
                    Skip();
                } else if (pos_ < s_.size() && s_[pos_] != close) {
                    Fail(L"comma", failure);
                    return false;
                }
            }
            if (pos_ >= s_.size()) {
                Fail(L"eof", failure);
                return false;
            }
            ++pos_;
            nodes_.SetChildren(index, count);
            return true;
        }
        if (c == L'"') {
            std::wstring_view value;
            if (!String(value, value_buffer_, failure)) return false;
            Emit(depth, L's', key, value);
            return true;
        }
        const size_t start = pos_;
        while (pos_ < s_.size() && (TreeAlnum(s_[pos_]) || s_[pos_] == L'-' || s_[pos_] == L'+' || s_[pos_] == L'.')) {
            ++pos_;
        }
        const std::wstring_view word = s_.substr(start, pos_ - start);
        if (word == L"true" || word == L"false") {
            Emit(depth, L'b', key, word);
        } else if (word == L"null") {
            Emit(depth, L'z', key, word);
        } else if (IsJsonNumber(word)) {
            Emit(depth, L'n', key, word);
        } else {
            pos_ = start;
            Fail(L"value", failure);
            return false;
        }
        return true;
    }

    std::wstring_view s_;
    TreeBody& nodes_;
    // Each key is consumed by Emit before descending into its children.
    std::wstring key_buffer_;
    std::wstring value_buffer_;
    size_t max_nodes_ = kMaxTreeNodes;
    int max_depth_ = kMaxTreeDepth;
    size_t pos_ = 0;
    bool ok_ = true;
    bool truncated_ = false;
};

inline void AppendXmlSummary(std::wstring& out, std::wstring_view name, std::wstring_view value) {
    if (out.size() > kMaxTreeValueChars) return;
    if (!out.empty()) out.push_back(L' ');
    out.append(name.substr(0, kMaxTreeValueChars + 1u - out.size()));
    out += L"=\"";
    for (const wchar_t ch : value) {
        if (out.size() > kMaxTreeValueChars) break;
        switch (ch) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'"': out += L"&quot;"; break;
        case L'\t': out += L"&#9;"; break;
        case L'\r': out += L"&#13;"; break;
        case L'\n': out += L"&#10;"; break;
        default: out.push_back(ch); break;
        }
    }
    out.push_back(L'"');
}

inline std::wstring_view XmlUnescape(std::wstring_view s, std::wstring& out,
                                     size_t limit = kMaxTreeValueChars + 1u, bool attribute = false) {
    size_t first = 0;
    while (first < s.size() && first < limit) {
        const wchar_t c = s[first];
        if (c == L'&' || (attribute && (c == L'\r' || c == L'\n' || c == L'\t'))) break;
        ++first;
    }
    if (first == s.size() || first == limit) return s.substr(0, first);
    out.assign(s.substr(0, first));
    for (size_t i = first; i < s.size() && out.size() < limit; ++i) {
        if (s[i] != L'&') {
            const wchar_t c = s[i];
            if (attribute && (c == L'\r' || c == L'\n' || c == L'\t')) {
                if (c == L'\r' && i + 1u < s.size() && s[i + 1u] == L'\n') ++i;
                out.push_back(L' ');
            } else {
                out.push_back(c);
            }
            continue;
        }
        const size_t length = s.substr(i + 1u, 10u).find(L';');
        if (length == std::wstring_view::npos) {
            out.push_back(L'&');
            continue;
        }
        const size_t semi = i + 1u + length;
        const std::wstring_view ent = s.substr(i + 1u, length);
        if (ent == L"amp") { out.push_back(L'&'); i = semi; }
        else if (ent == L"lt") { out.push_back(L'<'); i = semi; }
        else if (ent == L"gt") { out.push_back(L'>'); i = semi; }
        else if (ent == L"quot") { out.push_back(L'"'); i = semi; }
        else if (ent == L"apos") { out.push_back(L'\''); i = semi; }
        else if (ent.size() >= 2u && ent[0] == L'#') {
            uint32_t cp = 0;
            bool ok = true;
            if (ent[1] == L'x' || ent[1] == L'X') {
                if (ent.size() < 3u) ok = false;
                for (size_t k = 2u; k < ent.size() && ok; ++k) {
                    const wchar_t h = ent[k];
                    if (h >= L'0' && h <= L'9') cp = (cp << 4u) | static_cast<uint32_t>(h - L'0');
                    else if (h >= L'A' && h <= L'F') cp = (cp << 4u) | static_cast<uint32_t>(h - L'A' + 10);
                    else if (h >= L'a' && h <= L'f') cp = (cp << 4u) | static_cast<uint32_t>(h - L'a' + 10);
                    else ok = false;
                }
            } else {
                for (size_t k = 1u; k < ent.size() && ok; ++k) {
                    const wchar_t d = ent[k];
                    if (d >= L'0' && d <= L'9') cp = cp * 10u + static_cast<uint32_t>(d - L'0');
                    else ok = false;
                }
            }
            if (ok && cp > 0 && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                if (cp <= 0xFFFFu) {
                    out.push_back(static_cast<wchar_t>(cp));
                } else {
                    const uint32_t v = cp - 0x10000u;
                    out.push_back(static_cast<wchar_t>(0xD800u + (v >> 10u)));
                    out.push_back(static_cast<wchar_t>(0xDC00u + (v & 0x3FFu)));
                }
                i = semi;
            } else {
                out.push_back(L'&');
            }
        } else {
            out.push_back(L'&');
        }
    }
    return out;
}

inline bool ParseXmlTree(std::wstring_view s, TreeBody& nodes, TreeFailure& failure, bool& truncated,
                         size_t max_nodes = kMaxTreeNodes, int max_depth = kMaxTreeDepth) {
    size_t pos = 0;
    auto skip_ws = [&]() noexcept {
        while (pos < s.size() && (s[pos] == L' ' || s[pos] == L'\t' || s[pos] == L'\r' ||
                                  s[pos] == L'\n' || s[pos] == L'\xFEFF')) {
            ++pos;
        }
    };
    auto is_name_char = [](wchar_t c) noexcept {
        return TreeAlnum(c) || c == L'_' || c == L'-' || c == L':' || c == L'.';
    };

    // Skip prolog declarations, PIs, comments, and DOCTYPE before root element.
    while (pos < s.size()) {
        skip_ws();
        if (pos + 2u <= s.size() && s[pos] == L'<' && s[pos + 1u] == L'?') {
            const size_t end = s.find(L"?>", pos + 2u);
            if (end == std::wstring_view::npos) {
                failure = {L"pi", pos};
                return false;
            }
            pos = end + 2u;
        } else if (pos + 4u <= s.size() && s.substr(pos, 4u) == L"<!--") {
            const size_t end = s.find(L"-->", pos + 4u);
            if (end == std::wstring_view::npos) {
                failure = {L"comment", pos};
                return false;
            }
            pos = end + 3u;
        } else if (pos + 2u <= s.size() && s[pos] == L'<' && s[pos + 1u] == L'!') {
            size_t depth = 1u;
            pos += 2u;
            while (pos < s.size() && depth > 0) {
                if (s[pos] == L'<') ++depth;
                else if (s[pos] == L'>') --depth;
                ++pos;
            }
            if (depth != 0) {
                failure = {L"declaration", pos};
                return false;
            }
        } else {
            break;
        }
    }

    if (pos >= s.size() || s[pos] != L'<') {
        failure = {L"tag", pos};
        return false;
    }

    struct OpenElem {
        std::wstring_view tag;
        size_t node_index = TreeBody::kMissing;
        size_t children = 0;
        std::wstring_view sole_text;
    };
    std::vector<OpenElem> stack;
    bool saw_root = false;
    std::wstring decoded, attr_summary, attrs;
    auto emit_text = [&](std::wstring_view raw) {
        nodes.Add(static_cast<int>(stack.size()), L't', {},
                  nodes.Remaining() ? XmlUnescape(raw, decoded) : std::wstring_view{});
    };
    // Delay a first text child until we know whether it folds into its parent.
    // It still needs a free node slot, just like a standalone text row.
    auto begin_child = [&]() {
        auto& parent = stack.back();
        if (!parent.sole_text.empty()) {
            emit_text(parent.sole_text);
            parent.sole_text = {};
        }
        ++parent.children;
    };

    while (pos < s.size()) {
        if (s[pos] != L'<') {
            const size_t start = pos;
            const size_t next = s.find(L'<', pos);
            pos = (next == std::wstring_view::npos) ? s.size() : next;
            std::wstring_view chunk = s.substr(start, pos - start);
            while (!chunk.empty() && (chunk.front() == L' ' || chunk.front() == L'\t' ||
                                      chunk.front() == L'\r' || chunk.front() == L'\n')) {
                chunk.remove_prefix(1);
            }
            while (!chunk.empty() && (chunk.back() == L' ' || chunk.back() == L'\t' ||
                                      chunk.back() == L'\r' || chunk.back() == L'\n')) {
                chunk.remove_suffix(1);
            }
            if (!chunk.empty()) {
                if (stack.empty()) {
                    failure = {L"trailing", start};
                    return false;
                }
                begin_child();
                if (nodes.size() >= max_nodes) truncated = true;
                else if (stack.back().children == 1u) stack.back().sole_text = chunk;
                else emit_text(chunk);
            }
            continue;
        }

        if (pos + 4u <= s.size() && s.substr(pos, 4u) == L"<!--") {
            const size_t end = s.find(L"-->", pos + 4u);
            if (end == std::wstring_view::npos) {
                failure = {L"comment", pos};
                return false;
            }
            if (!stack.empty()) {
                begin_child();
                if (nodes.size() < max_nodes) {
                    nodes.Add(static_cast<int>(stack.size()), L'c', {}, s.substr(pos + 4u, end - (pos + 4u)));
                } else {
                    truncated = true;
                }
            }
            pos = end + 3u;
            continue;
        }
        if (pos + 9u <= s.size() && s.substr(pos, 9u) == L"<![CDATA[") {
            const size_t end = s.find(L"]]>", pos + 9u);
            if (end == std::wstring_view::npos) {
                failure = {L"cdata", pos};
                return false;
            }
            if (stack.empty()) {
                failure = {L"cdata", pos};
                return false;
            }
            begin_child();
            if (nodes.size() < max_nodes) {
                nodes.Add(static_cast<int>(stack.size()), L'd', {}, s.substr(pos + 9u, end - (pos + 9u)));
            } else {
                truncated = true;
            }
            pos = end + 3u;
            continue;
        }
        if (pos + 2u <= s.size() && s[pos + 1u] == L'?') {
            const size_t end = s.find(L"?>", pos + 2u);
            if (end == std::wstring_view::npos) {
                failure = {L"pi", pos};
                return false;
            }
            pos = end + 2u;
            continue;
        }
        if (pos + 2u <= s.size() && s[pos + 1u] == L'/') {
            const size_t close_start = pos;
            pos += 2u;
            const size_t name_start = pos;
            while (pos < s.size() && is_name_char(s[pos])) ++pos;
            const std::wstring_view close_name = s.substr(name_start, pos - name_start);
            skip_ws();
            if (pos >= s.size() || s[pos] != L'>') {
                failure = {L"close", close_start};
                return false;
            }
            ++pos;
            if (stack.empty() || stack.back().tag != close_name) {
                failure = {L"mismatch", close_start};
                return false;
            }
            const OpenElem finished = stack.back();
            stack.pop_back();
            if (finished.node_index != TreeBody::kMissing) {
                if (!finished.sole_text.empty()) {
                    nodes.FoldText(finished.node_index, XmlUnescape(finished.sole_text, decoded));
                } else {
                    nodes.SetChildren(finished.node_index, finished.children);
                }
            }
            continue;
        }

        if (saw_root && stack.empty()) {
            failure = {L"trailing", pos};
            return false;
        }
        if (static_cast<int>(stack.size()) > max_depth) {
            failure = {L"depth", pos};
            return false;
        }
        const size_t tag_open = pos;
        ++pos; // '<'
        const size_t name_start = pos;
        while (pos < s.size() && is_name_char(s[pos])) ++pos;
        if (pos == name_start) {
            failure = {L"tag", tag_open};
            return false;
        }
        if (!stack.empty()) begin_child();
        const std::wstring_view tag = s.substr(name_start, pos - name_start);
        attr_summary.clear();
        attrs.clear();
        size_t attr_count = 0;
        bool self_closing = false;
        bool closed_tag = false;
        while (pos < s.size()) {
            skip_ws();
            if (pos >= s.size()) break;
            if (s[pos] == L'>') {
                ++pos;
                closed_tag = true;
                break;
            }
            if (s[pos] == L'/' && pos + 1u < s.size() && s[pos + 1u] == L'>') {
                self_closing = true;
                closed_tag = true;
                pos += 2u;
                break;
            }
            const size_t attr_start = pos;
            while (pos < s.size() && is_name_char(s[pos])) ++pos;
            if (pos == attr_start) {
                failure = {L"attr", pos};
                return false;
            }
            const std::wstring_view attr_name = s.substr(attr_start, pos - attr_start);
            skip_ws();
            if (pos >= s.size() || s[pos] != L'=') {
                failure = {L"attr", pos};
                return false;
            }
            ++pos;
            skip_ws();
            if (pos >= s.size() || (s[pos] != L'"' && s[pos] != L'\'')) {
                failure = {L"attr", pos};
                return false;
            }
            const wchar_t quote = s[pos++];
            const size_t val_start = pos;
            const size_t val_end = s.find(quote, pos);
            if (val_end == std::wstring_view::npos) {
                failure = {L"attr", val_start};
                return false;
            }
            pos = val_end + 1u;
            if (nodes.size() >= max_nodes || !nodes.Remaining()) continue;
            const bool keep = attr_count++ < 64u;
            if (!keep && attr_summary.size() > kMaxTreeValueChars) continue;
            const size_t remaining = nodes.Remaining() - attrs.size();
            if (keep && attr_name.size() >= remaining) {
                nodes.MarkFull();
                continue;
            }
            const auto raw = s.substr(val_start, val_end - val_start);
            const auto value = XmlUnescape(raw, decoded, keep ? remaining : kMaxTreeValueChars + 1u, true);
            AppendXmlSummary(attr_summary, attr_name, value);
            if (keep) {
                if (value.size() >= remaining - attr_name.size()) {
                    nodes.MarkFull();
                    continue;
                }
                attrs += L"A\t";
                attrs.append(attr_name);
                attrs.push_back(L'\t');
                AppendTreeEscaped(attrs, value, true);
                attrs.push_back(L'\n');
                if (attrs.size() > nodes.Remaining()) nodes.MarkFull();
            }
        }
        if (!closed_tag) {
            failure = {L"eof", tag_open};
            return false;
        }

        saw_root = true;
        size_t node_index = TreeBody::kMissing;
        if (nodes.size() < max_nodes) {
            node_index = nodes.Add(static_cast<int>(stack.size()), L'e', tag, attr_summary, attrs);
        } else {
            truncated = true;
        }
        if (!self_closing) {
            stack.push_back(OpenElem{tag, node_index, 0u, {}});
        }
    }

    if (!saw_root || !stack.empty()) {
        failure = {L"eof", pos};
        return false;
    }
    return true;
}

struct IndentNode {
    std::wstring key;
    std::wstring value;
    bool has_value = false;
    std::vector<size_t> children;
};

inline std::wstring_view TrimWs(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r')) s.remove_suffix(1);
    return s;
}

inline void EmitIndentPreorder(const std::vector<IndentNode>& arena, size_t idx, int depth,
                               bool parent_is_array, TreeBody& out, bool& truncated) {
    if (depth > kMaxTreeDepth || out.size() >= kMaxTreeNodes) {
        truncated = true;
        return;
    }
    const IndentNode& cur = arena[idx];
    if (!cur.children.empty()) {
        bool any_keyed = false;
        for (const size_t child_idx : cur.children) {
            if (arena[child_idx].has_value || !arena[child_idx].children.empty()) {
                any_keyed = true;
                break;
            }
        }
        const wchar_t kind = any_keyed ? L'o' : L'a';
        std::wstring key = parent_is_array ? std::wstring{} : cur.key;
        if (!parent_is_array && cur.has_value && !cur.value.empty()) {
            key += L" (" + cur.value + L")";
        }
        const size_t emit_idx = out.Add(depth, kind, key, {});
        size_t emitted_children = 0;
        for (const size_t child_idx : cur.children) {
            if (out.size() >= kMaxTreeNodes || depth + 1 > kMaxTreeDepth) {
                truncated = true;
                break;
            }
            EmitIndentPreorder(arena, child_idx, depth + 1, kind == L'a', out, truncated);
            ++emitted_children;
        }
        out.SetChildren(emit_idx, emitted_children);
        return;
    }

    std::wstring key = parent_is_array ? std::wstring{} : cur.key;
    std::wstring value = cur.has_value ? cur.value : (parent_is_array ? cur.key : std::wstring{});
    wchar_t kind = L's';
    if (cur.has_value) {
        if (value == L"true" || value == L"false") kind = L'b';
        else if (value == L"null") kind = L'z';
        else if (IsJsonNumber(value)) kind = L'n';
    }
    out.Add(depth, kind, key, value);
}

inline bool ParseIndentedTree(std::wstring_view text, TreeBody& out, bool& truncated) {
    if (!text.empty() && text.front() == L'\xFEFF') text.remove_prefix(1);
    std::vector<IndentNode> arena;
    arena.push_back(IndentNode{}); // index 0 = synthetic root

    struct StackItem {
        int indent = -1;
        size_t node_idx = 0;
    };
    std::vector<StackItem> stack;
    stack.push_back({-1, 0u});

    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find(L'\n', pos);
        if (end == std::wstring_view::npos) end = text.size();
        std::wstring_view line = text.substr(pos, end - pos);
        pos = (end < text.size()) ? end + 1u : text.size();
        if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);

        int indent = 0;
        size_t cursor = 0;
        while (cursor < line.size()) {
            if (line[cursor] == L' ') { ++indent; ++cursor; }
            else if (line[cursor] == L'\t') { indent += 4; ++cursor; }
            else break;
        }
        std::wstring_view content = TrimWs(line.substr(cursor));
        if (content.empty()) continue;

        if (content.size() >= 2u && (content[0] == L'-' || content[0] == L'*') && content[1] == L' ') {
            content = TrimWs(content.substr(2u));
            if (content.empty()) continue;
        }

        if (arena.size() >= kMaxTreeNodes) {
            truncated = true;
            break;
        }

        while (stack.size() > 1u && stack.back().indent >= indent) {
            stack.pop_back();
        }
        if (static_cast<int>(stack.size()) > kMaxTreeDepth) {
            truncated = true;
            continue;
        }

        IndentNode node;
        const size_t colon_space = content.find(L": ");
        if (colon_space != std::wstring_view::npos && colon_space > 0) {
            node.key = std::wstring(TrimWs(content.substr(0, colon_space)));
            node.value = std::wstring(TrimWs(content.substr(colon_space + 2u)));
            node.has_value = true;
        } else if (content.size() > 1u && content.back() == L':') {
            node.key = std::wstring(TrimWs(content.substr(0, content.size() - 1u)));
            node.has_value = false;
        } else {
            const size_t eq_pos = content.find(L" = ");
            if (eq_pos != std::wstring_view::npos && eq_pos > 0) {
                node.key = std::wstring(TrimWs(content.substr(0, eq_pos)));
                node.value = std::wstring(TrimWs(content.substr(eq_pos + 3u)));
                node.has_value = true;
            } else {
                node.key = std::wstring(content);
                node.has_value = false;
            }
        }

        const size_t idx = arena.size();
        arena.push_back(std::move(node));
        arena[stack.back().node_idx].children.push_back(idx);
        stack.push_back({indent, idx});
    }

    if (arena[0].children.empty()) return false;
    EmitIndentPreorder(arena, 0u, 0, false, out, truncated);
    return out.size() != 0u;
}

} // namespace detail

struct TreeSerializeOptions {
    size_t max_nodes = kMaxTreeNodes;
    int max_depth = kMaxTreeDepth;
    size_t max_payload_chars = kMaxTreePayloadChars;
    bool allow_indented = true;
    bool ndjson = false;
    bool input_cut = false;
    bool force_json = false;
    bool force_xml = false;
};

inline bool SerializeTreeWithOptions(std::wstring_view text, std::wstring_view format_hint,
                                     const TreeSerializeOptions& opts,
                                     bool& out_truncated, std::wstring& out_payload) {
    out_truncated = false;
    out_payload.clear();
    size_t first = 0;
    while (first < text.size() && (text[first] == L' ' || text[first] == L'\t' ||
                                   text[first] == L'\r' || text[first] == L'\n' ||
                                   text[first] == L'\xFEFF')) {
        ++first;
    }
    if (first >= text.size() && !opts.ndjson) return false;

    const std::wstring hint = AsciiLower(format_hint);
    const wchar_t first_ch = first < text.size() ? text[first] : L'\0';
    const bool explicit_json = opts.force_json || (hint == L"json" || hint == L"jsonc" || hint == L".json" || hint == L".jsonc");
    const bool explicit_xml = opts.force_xml || (hint == L"xml" || hint == L".xml");
    const bool explicit_indent = opts.allow_indented && (hint == L"tree" || hint == L"indent" || hint == L"outline" || hint == L"yaml");

    const bool use_xml = !opts.ndjson && (explicit_xml || (!explicit_json && !explicit_indent && first_ch == L'<'));
    const bool use_json = opts.ndjson || explicit_json || (!use_xml && !explicit_indent && (first_ch == L'{' || first_ch == L'['));
    if (!opts.allow_indented && !use_json && first_ch != L'<') return false;

    std::wstring source;
    const size_t prefix = SafePrefix(text, kMaxSourceChars);
    source.reserve(prefix);
    AppendTreeEscaped(source, text.substr(0, prefix));
    const size_t body_budget =
        opts.max_payload_chars > source.size() + 256u ? opts.max_payload_chars - source.size() - 256u : 0u;
    detail::TreeBody nodes(body_budget, text.size());
    detail::TreeFailure failure;
    bool more = false;
    bool parsed = false;

    if (opts.ndjson) {
        const size_t root = nodes.Add(0, L'a', {}, {});
        size_t records = 0;
        parsed = true;
        more = opts.input_cut;
        for (size_t pos = 0; pos < text.size();) {
            const size_t end = text.find(L'\n', pos);
            if (end == std::wstring_view::npos && opts.input_cut) break;  // Never present a partial record.
            const std::wstring_view record =
                text.substr(pos, end == std::wstring_view::npos ? std::wstring_view::npos : end - pos);
            if (record.find_first_not_of(L" \t\r") != std::wstring_view::npos) {
                if (records >= 512u) {
                    more = true;
                    break;
                }
                detail::JsonTreeParser parser(record, nodes, opts.max_nodes, opts.max_depth);
                bool limited = false;
                if (!parser.Parse(failure, limited, 1)) {
                    failure.offset += pos;
                    parsed = false;
                    break;
                }
                ++records;
                if (limited) {
                    more = true;
                    break;
                }
            }
            if (end == std::wstring_view::npos) break;
            pos = end + 1u;
        }
        nodes.SetChildren(root, records);
    } else if (opts.input_cut) {
        failure.reason = L"too-large";
        failure.offset = text.size();
    } else if (use_xml) {
        parsed = detail::ParseXmlTree(text, nodes, failure, more, opts.max_nodes, opts.max_depth);
    } else if (use_json) {
        detail::JsonTreeParser parser(text, nodes, opts.max_nodes, opts.max_depth);
        parsed = parser.Parse(failure, more, 0);
    } else {
        parsed = detail::ParseIndentedTree(text, nodes, more);
        if (!parsed) return false;
    }

    const size_t written = parsed ? nodes.Finish(more) : 0u;

    size_t err_line = 0;
    size_t err_col = 0;
    if (!parsed) detail::ComputeLineColumn(text, failure.offset, err_line, err_col);

    out_payload = L"PULSETREE\t1\nH\t";
    out_payload += use_xml ? L"xml" : L"json";
    out_payload += L'\t' + std::to_wstring(written) + L'\t' + (more ? L"1" : L"0") + L'\t';
    AppendTreeEscaped(out_payload, failure.reason);
    out_payload += L'\t' + std::to_wstring(err_line) + L'\t' + std::to_wstring(err_col) + L'\n';
    if (parsed) nodes.AppendTo(out_payload, source.size());
    out_payload += L"X\t";
    out_payload += source;
    out_payload.push_back(L'\n');
    out_truncated = more || opts.input_cut;
    return true;
}

// Serializes UTF-16 JSON/JSONC, XML, or indented tree text into PULSETREE\t1.
inline bool SerializeTree(std::wstring_view text, std::wstring_view format_hint,
                          bool& out_truncated, std::wstring& out_payload) {
    return SerializeTreeWithOptions(text, format_hint, TreeSerializeOptions{}, out_truncated, out_payload);
}

} // namespace pulse::preview::rich_serialization
