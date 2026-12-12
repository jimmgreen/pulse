// Read-only calculation of missing XLSX cached values. Never follow external
// links, run macros, resolve names or substitute zero for unavailable data.
#pragma once

#include "xlsx_conditional.h"

namespace pulse::preview::xlsx {

struct CellAnswer {
    std::optional<double> number;
    std::wstring text;
};

template<class Lookup>
class CellFormulas {
    size_t work_ = 4u << 20;
    size_t lookups_ = 131072;
    FormulaContext local_;
    Lookup read_;
    unsigned row_ = 0, col_ = 0;

    bool Loaded(unsigned row, unsigned col) const {
        return row < row_ || (row == row_ && col < col_);
    }

    bool Ahead(unsigned row, unsigned col, std::optional<double>& number) {
        if (!lookups_ || (row == row_ && col == col_) || IsCurrentRequestCancelled()) return false;
        --lookups_;
        return read_(row, col, number);
    }

    std::optional<double> Resolve(const Reference& atom, const Region& anchor) {
        if (!atom.ref || Loaded(atom.row, atom.col))
            return atom.Resolve(history, anchor, row_, col_);
        std::optional<double> value;
        return Ahead(atom.row, atom.col, value) ? value : std::nullopt;
    }

    std::optional<double> Aggregate(char op, auto ranges, const Region& anchor) {
        // A running total can use the hot history. A range crossing the paging
        // cursor must also account for the unread suffix before showing a value.
        if (!history.complete || !history.unknown_complete || !work_) return {};
        bool future = false;
        for (const auto& part : ranges)
            if (!Loaded((std::max)(part.first.row, part.last.row), (std::max)(part.first.col, part.last.col)))
                future = true;
        if (!future) return local_.Aggregate(op, ranges, anchor, row_, col_);
        FormulaContext::Stats result;
        for (const auto& part : ranges) {
            const unsigned left = (std::min)(part.first.col, part.last.col);
            const unsigned right = (std::max)(part.first.col, part.last.col);
            const unsigned top = (std::min)(part.first.row, part.last.row);
            const unsigned bottom = (std::max)(part.first.row, part.last.row);
            const uint64_t cost = uint64_t{bottom - top + 1} * (right - left + 1);
            if (cost > work_ || cost > 131072u) return {};
            work_ -= static_cast<size_t>(cost);
            for (unsigned r = top; r <= bottom; ++r) {
                for (unsigned c = left; c <= right; ++c) {
                    if (Loaded(r, c)) {
                        Reference ref;
                        ref.ref = true;
                        ref.row = r;
                        ref.col = c;
                        if (ref.Lookup(history.unknown, anchor, row_, col_)) return {};
                        if (auto v = ref.Resolve(history, anchor, row_, col_)) result.Add(*v);
                    } else {
                        std::optional<double> v;
                        if (!Ahead(r, c, v)) return {};
                        if (v) result.Add(*v);
                    }
                }
            }
        }
        if (op == 'S') return result.sum;
        if (op == 'C') return static_cast<double>(result.count);
        if (op == 'N') return result.low;
        if (op == 'X') return result.high;
        if (op == 'A' && result.count) return result.sum / static_cast<double>(result.count);
        return {};
    }

    std::optional<CellAnswer> Branch(std::wstring_view& text, unsigned depth) {
        if (depth > 6) return {};
        Trim(text);
        if (Take(text, "IF")) {
            Predicate predicate;
            unsigned nodes = 0;
            if (!Take(text, "(") || !predicate.Parse(text, 0, nodes) || !Take(text, ",")) return {};
            const auto condition = Test(predicate);
            if (!condition) return {};
            auto yes = Branch(text, depth + 1);
            if (!Take(text, ",")) return {};
            auto no = Branch(text, depth + 1);
            if (!Take(text, ")")) return {};
            return *condition ? yes : no;
        }
        if (text.starts_with(L'"')) {
            text.remove_prefix(1);
            CellAnswer answer;
            while (!text.empty()) {
                const wchar_t ch = text.front();
                text.remove_prefix(1);
                if (ch == L'"') {
                    if (!text.starts_with(L'"')) return answer;
                    text.remove_prefix(1);
                }
                answer.text += ch;
            }
            return {};
        }
        Operand operand;
        if (!ReadOperand(text, operand)) return {};
        auto value = Numeric(operand);
        if (!value || !std::isfinite(*value)) return {};
        return CellAnswer{value, {}};
    }

    std::optional<double> Numeric(const Operand& operand) {
        const Region anchor{col_, row_, col_, row_};
        if (operand.math.code.empty()) return Resolve(operand, anchor);
        return operand.math.Evaluate(row_, col_,
            [&](const Reference& a) { return Resolve(a, anchor); },
            [&](char op, auto ranges) { return Aggregate(op, ranges, anchor); });
    }

    std::optional<bool> Test(const Predicate& predicate) {
        return predicate.Test(local_, {col_, row_, col_, row_}, row_, col_,
                              [&](const Operand& operand) { return Numeric(operand); });
    }

public:
    const NumberHistory& history;

    CellFormulas(const NumberHistory& numbers, Lookup read)
        : local_{numbers, work_, {}}, read_(read), history(numbers) {}

    std::optional<CellAnswer> Evaluate(std::wstring_view text, unsigned row, unsigned col) {
        if (text.empty() || text.size() > 8192 || !work_ || IsCurrentRequestCancelled()) return {};
        --work_;
        row_ = row;
        col_ = col;
        auto input = text;
        auto result = Branch(input, 0);
        Trim(input);
        if (result && input.empty()) return result;
        if (text.find_first_of(L"<>=") == text.npos) return {};
        unsigned nodes = 0;
        Predicate predicate;
        if (!predicate.Parse(text, 0, nodes)) return {};
        Trim(text);
        if (!text.empty()) return {};
        const auto value = Test(predicate);
        if (!value) return {};
        return CellAnswer{{}, *value ? L"TRUE" : L"FALSE"};
    }
};

} // namespace pulse::preview::xlsx
