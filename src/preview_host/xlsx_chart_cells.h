// Spreadsheet data for charts that contain formulas but no cached points.
#pragma once

#include "request_cancel.h"
#include "xlsx_conditional.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::preview::xlsx {

struct SheetRef {
    std::wstring name;
    std::string part;
    bool hidden, name_cut;
};

// An independent cursor per referenced worksheet. Index cell offsets through
// the last requested row and decode only the values needed by a chart. The
// main preview's paging cursor and conditional-format history never move.
template<class Reader, class Stream>
class ChartCellIndex {
    using K = typename Reader::Kind;
    struct Cell {
        uint64_t key;
        uint32_t offset;
        unsigned style;
    };
    struct Source {
        Stream xml;
        std::vector<Cell> cells;
        size_t pos = 0;
        unsigned next = 0;
        bool in_data = false, finished = false, failed = false;
    };
    std::map<std::string, Source> sources_;
    size_t bytes_left_ = 48u << 20, cells_left_ = 1u << 20;

    static uint64_t Key(unsigned row, unsigned col) {
        return (static_cast<uint64_t>(row) << 14) | col;
    }

    static bool Unsigned(std::string_view text, unsigned& value) {
        if (text.empty()) return false;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end;
    }

    bool Advance(Source& s, unsigned row, ULONGLONG started, uint64_t& total) {
        Reader x(s.xml.buf);
        x.Rebind(s.xml.buf, s.pos);
        const size_t limit = s.xml.buf.size() + bytes_left_;
        unsigned r = 0, col = 0, style = 0;
        bool in_row = false;
        while (!s.finished && s.next <= row) {
            const size_t before = x.position(), old = s.xml.buf.size();
            const auto k = s.xml.Next(x, started, total, limit);
            bytes_left_ -= s.xml.buf.size() - old;
            if (k == K::End || IsCurrentRequestCancelled()) return false;
            const auto n = x.name();
            if (k == K::Open && n == "sheetData") {
                s.in_data = true;
                s.finished = x.self_closing();
            } else if (s.in_data && k == K::Close && n == "sheetData") {
                if (in_row) return false;
                s.finished = true;
            } else if (s.in_data && k == K::Open && n == "row") {
                if (in_row) return false;
                r = s.next + 1;
                if (!x.Attr("r").empty() && !Unsigned(x.Attr("r"), r)) return false;
                if (r <= s.next || r > 1048576) return false;
                style = 0;
                if (!x.Attr("s").empty() && !Unsigned(x.Attr("s"), style)) return false;
                col = 0;
                in_row = !x.self_closing();
                if (!in_row) s.next = r;
            } else if (in_row && k == K::Close && n == "row") {
                in_row = false;
                s.next = r;
            } else if (in_row && k == K::Open && n == "c") {
                unsigned c = col, y = 0;
                const auto ref = x.Attr("r");
                if (!ref.empty() && (!CellRef(ref, c, y) || y != r - 1)) return false;
                if (c < col || c >= 16384) return false;
                col = c + 1;
                if (x.self_closing()) continue;
                if (!cells_left_) return false;
                --cells_left_;
                s.cells.push_back({Key(r - 1, c), static_cast<uint32_t>(before), style});
            }
        }
        s.pos = x.position();
        if (s.finished) s.xml.zip.Close();
        return true;
    }

public:
    bool Full() const { return !bytes_left_ || !cells_left_; }

    bool Read(const std::wstring& path, const std::string& part, unsigned row, unsigned col,
              ULONGLONG started, uint64_t& total, std::wstring& value, auto decode) {
        if (part.empty() || (sources_.size() >= 32 && !sources_.contains(part))) return false;
        auto [it, first] = sources_.try_emplace(part);
        auto& s = it->second;
        // A corrupt or over-budget tail cannot invalidate already indexed rows.
        if (s.failed && row >= s.next) return false;
        if ((first && !s.xml.zip.Open(path, part)) ||
            (!s.finished && s.next <= row && !Advance(s, row, started, total))) {
            s.failed = true;
            s.xml.zip.Close();
            return false;
        }

        const auto key = Key(row, col);
        const auto cell = std::lower_bound(s.cells.begin(), s.cells.end(), key,
            [](const Cell& c, uint64_t wanted) { return c.key < wanted; });
        if (cell == s.cells.end() || cell->key != key) return true; // A blank cell.
        Reader x(std::string_view(s.xml.buf).substr(cell->offset));
        if (x.Next() != K::Open || x.name() != "c") return false;
        const auto type = x.Attr("t");
        unsigned style = cell->style;
        if (!x.Attr("s").empty() && !Unsigned(x.Attr("s"), style)) return false;
        bool text = false, phonetic = false, formula = false;
        for (auto k = x.Next(); k != K::End; k = x.Next()) {
            if (x.position() > (128u << 10) || IsCurrentRequestCancelled()) return false;
            const auto n = x.name();
            if (k == K::Open) {
                if (n == "f") formula = true;
                else if (n == "rPh") phonetic = !x.self_closing();
                else if (n == "v" || (n == "t" && type == "inlineStr")) text = !x.self_closing();
                else if (n == "c" || n == "row") return false;
            } else if (k == K::Text && text && !phonetic) {
                value += x.Text();
                if (value.size() > 1024) return false;
            } else if (k == K::Close) {
                if (n == "c") return value.empty() ? !formula : decode(type, style, value);
                if (n == "rPh") phonetic = false;
                if (n == "v" || n == "t") text = false;
            }
        }
        return false;
    }
};

} // namespace pulse::preview::xlsx
