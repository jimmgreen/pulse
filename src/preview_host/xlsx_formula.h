// Read-only calculation of missing XLSX cached values. Never follow external
// links, run macros, resolve names or substitute zero for unavailable data.
#pragma once

#include "xlsx_formula_book.h"

namespace pulse::preview::xlsx {

template<class Lookup>
class CellFormulas {
    using Stats = FormulaContext::Stats;
    size_t work_ = 4u << 20;
    FormulaContext local_;
    FormulaBook<Lookup> book_;
    std::map<std::array<unsigned, 5>, Stats> ranges_;

    bool Read(FormulaCell cell, CellAnswer& value, bool text = false) {
        return book_.Read(cell, value, text, [&](std::wstring_view expression) { return Calculate(expression); });
    }

    std::optional<CellAnswer> Value(const Reference& atom, bool text) {
        if (!atom.ref) return {};
        const auto sheet = book_.Sheet(atom.sheet);
        CellAnswer result;
        if (!sheet || !Read({*sheet, atom.row, atom.col}, result, text)) return {};
        if (!result.number && result.text.empty()) return {};
        return result;
    }

    std::optional<double> Resolve(const Reference& atom) {
        if (atom.literal) return {};
        if (!atom.ref) return atom.value;
        const auto answer = Value(atom, false);
        return answer ? answer->number : std::nullopt;
    }

    std::optional<Stats> Summarize(unsigned sheet, const Region& area) {
        if (book_.Loaded({sheet, area.bottom, area.right}) && area.right < 256)
            return local_.Summarize(area);
        const auto key = std::array{sheet, area.top, area.left, area.bottom, area.right};
        if (const auto found = ranges_.find(key); found != ranges_.end()) return found->second;
        const uint64_t cost = uint64_t{area.bottom - area.top + 1} * (area.right - area.left + 1);
        if (cost > work_ || cost > 131072u) return {};
        work_ -= static_cast<size_t>(cost);
        Stats result;
        for (unsigned r = area.top; r <= area.bottom; ++r) {
            for (unsigned c = area.left; c <= area.right; ++c) {
                CellAnswer value;
                if (!Read({sheet, r, c}, value)) return {};
                if (value.number) result.Add(*value.number);
            }
        }
        if (ranges_.size() < 1024) ranges_.emplace(key, result);
        return result;
    }

    std::optional<double> Aggregate(char op, auto ranges) {
        Stats result;
        for (const auto& range : ranges) {
            const auto& a = range.first;
            if (!a.ref) { result.Add(a.value); continue; }
            const auto& b = range.last;
            const auto sheet = book_.Sheet(a.sheet);
            if (!sheet || (a.sheet != b.sheet && book_.Sheet(b.sheet) != sheet)) return {};
            const auto part = Summarize(*sheet, {(std::min)(a.col, b.col), (std::min)(a.row, b.row),
                                                 (std::max)(a.col, b.col), (std::max)(a.row, b.row)});
            if (!part) return {};
            if (!part->count) continue;
            result.low = result.count ? (std::min)(result.low, part->low) : part->low;
            result.high = result.count ? (std::max)(result.high, part->high) : part->high;
            result.sum += part->sum;
            result.count += part->count;
        }
        if (op == 'S') return result.sum;
        if (op == 'C') return static_cast<double>(result.count);
        if (op == 'N') return result.low;
        if (op == 'X') return result.high;
        if (op == 'A' && result.count) return result.sum / static_cast<double>(result.count);
        return {};
    }

    std::optional<CellAnswer> Branch(std::wstring_view& text, unsigned depth, bool qualified) {
        if (depth > 6) return {};
        Trim(text);
        const auto start = text;
        if (Take(text, "IF") && Take(text, "(")) {
            Predicate predicate;
            unsigned nodes = 0;
            if (!predicate.Parse(text, 0, nodes, qualified) || !Take(text, ",")) return {};
            const auto condition = Test(predicate);
            if (!condition) return {};
            auto yes = Branch(text, depth + 1, qualified);
            if (!Take(text, ",")) return {};
            auto no = Branch(text, depth + 1, qualified);
            if (!Take(text, ")")) return {};
            return *condition ? yes : no;
        }
        text = start;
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
        if (!ReadOperand(text, operand, qualified)) return {};
        if (operand.ref) return Value(operand, true);
        auto value = Numeric(operand);
        if (!value || !std::isfinite(*value)) return {};
        return CellAnswer{value, {}};
    }

    std::optional<double> Numeric(const Operand& operand) {
        if (operand.math.code.empty()) return Resolve(operand);
        const auto& cell = book_.Here();
        return operand.math.Evaluate(cell.row, cell.col,
            [&](const Reference& a) { return Resolve(a); },
            [&](char op, auto ranges) { return Aggregate(op, ranges); });
    }

    std::optional<bool> Test(const Predicate& predicate) {
        return predicate.Test([&](const Operand& operand) { return Numeric(operand); },
            [&](const Operand& operand) -> std::optional<std::wstring> {
                if (operand.literal) return operand.literal;
                if (!operand.ref) return {};
                if (operand.sheet.empty() && book_.Loaded({book_.Here().sheet, operand.row, operand.col})) {
                    if (auto label = operand.ResolveText(local_.history, {}, 0, 0)) return std::wstring(*label);
                }
                auto result = Value(operand, true);
                if (!result || result->number) return {};
                for (auto& ch : result->text) ch = Fold(ch);
                return std::move(result->text);
            });
    }

    std::optional<CellAnswer> Calculate(std::wstring_view text) {
        if (text.empty() || text.size() > 8192 || text.size() > work_ || IsCurrentRequestCancelled()) return {};
        work_ -= text.size();
        Trim(text);
        if (text.starts_with(L'=')) text.remove_prefix(1);
        const bool qualified = text.find(L'!') != text.npos;
        auto input = text;
        auto result = Branch(input, 0, qualified);
        Trim(input);
        if (result && input.empty()) return result;
        if (text.find_first_of(L"<>=") == text.npos) return {};
        unsigned nodes = 0;
        Predicate predicate;
        if (!predicate.Parse(text, 0, nodes, qualified)) return {};
        Trim(text);
        if (!text.empty()) return {};
        const auto value = Test(predicate);
        if (!value) return {};
        return CellAnswer{{}, *value ? L"TRUE" : L"FALSE"};
    }

public:
    CellFormulas(const NumberHistory& numbers, const std::vector<SheetRef>& sheets, unsigned current, Lookup read)
        : local_{numbers, work_, {}}, book_(numbers, sheets, current, read) {}

    std::optional<CellAnswer> Evaluate(std::wstring_view text, unsigned row, unsigned col) {
        book_.Begin(row, col);
        return Calculate(text);
    }
};

} // namespace pulse::preview::xlsx
