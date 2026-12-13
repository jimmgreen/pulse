// On-demand dependencies for ordinary worksheet formulas. The sheet list is
// supplied by the package relationship reader. No names become file paths.
#pragma once

#include "xlsx_chart_cells.h"
#include <array>
#include <climits>
#include <map>
#include <optional>

namespace pulse::preview::xlsx {

struct CellAnswer {
    std::optional<double> number;
    std::wstring text;
};

struct FormulaCell {
    unsigned sheet, row, col;
    bool operator==(const FormulaCell&) const = default;
    auto Key() const { return std::array{sheet, row, col}; }
};

template<class Lookup>
class FormulaBook {
    struct Less {
        bool operator()(std::wstring_view a, std::wstring_view b) const {
            return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                        static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
        }
    };
    const NumberHistory& history_;
    const std::vector<SheetRef>& sheets_;
    Lookup read_;
    std::map<std::wstring_view, unsigned, Less> names_;
    std::array<FormulaCell, 24> chain_{};
    size_t depth_ = 0, lookups_ = 131072, chars_left_ = 1u << 20;
    std::map<std::array<unsigned, 3>, CellAnswer> results_;

public:
    FormulaBook(const NumberHistory& history, const std::vector<SheetRef>& sheets, unsigned current, Lookup lookup)
        : history_(history), sheets_(sheets), read_(lookup) { chain_[0].sheet = current; }

    void Begin(unsigned row, unsigned col) {
        chain_[0].row = row;
        chain_[0].col = col;
    }

    const FormulaCell& Here() const { return chain_[depth_]; }

    std::optional<unsigned> Sheet(std::wstring_view raw) {
        if (raw.empty()) return Here().sheet;
        if (names_.empty()) {
            for (size_t i = 0; i < sheets_.size(); ++i) {
                const auto& sheet = sheets_[i];
                if (sheet.name_cut || sheet.name.empty()) continue;
                auto [it, inserted] = names_.try_emplace(sheet.name, static_cast<unsigned>(i));
                if (!inserted) it->second = UINT_MAX; // ambiguous
            }
        }
        std::wstring name;
        if (raw.starts_with(L'\'')) {
            if (raw.size() < 3 || !raw.ends_with(L'\'')) return {};
            raw = raw.substr(1, raw.size() - 2);
            for (size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == L'\'' && (++i == raw.size() || raw[i] != L'\'')) return {};
                name += raw[i];
            }
            raw = name;
        }
        if (raw.empty() || raw.size() > 256) return {};
        const auto it = names_.find(raw);
        if (it == names_.end() || it->second >= sheets_.size() || sheets_[it->second].part.empty()) return {};
        return it->second;
    }

    bool Loaded(FormulaCell key) const {
        // The stream cursor stays at the root even while reading a dependency
        // several sheets or pages ahead. Never treat that gap as blank.
        const auto& root = chain_.front();
        return history_.complete && history_.unknown_complete && key.sheet == root.sheet &&
               (key.row < root.row || (key.row == root.row && key.col < root.col));
    }

    bool Read(FormulaCell key, CellAnswer& answer, bool text, auto evaluate) {
        if (IsCurrentRequestCancelled()) return false;
        if (Loaded(key)) {
            const Reference ref;
            if (ref.Lookup(history_.unknown, {}, key.row, key.col)) return false;
            if (const auto* cell = ref.Lookup(history_.cells, {}, key.row, key.col)) {
                answer.number = cell->value;
                return true;
            }
            // History folds text for comparisons. Fetch the original spelling
            // only when the caller needs a string result.
            if (!text) return true;
        }
        for (size_t i = 0; i <= depth_; ++i)
            if (chain_[i] == key) return false;
        if (const auto found = results_.find(key.Key()); found != results_.end()) {
            answer = found->second;
            return true;
        }
        if (!lookups_ || key.sheet >= sheets_.size()) return false;
        --lookups_;
        std::wstring expression;
        if (!read_(sheets_[key.sheet].part, key.row, key.col, text, answer, expression)) return false;
        if (expression.empty()) return true; // saved value, literal or confirmed blank
        if (depth_ + 1 >= chain_.size()) return false;
        chain_[++depth_] = key;
        auto value = evaluate(expression);
        --depth_;
        if (!value) return false;
        answer = std::move(*value);
        if (results_.size() < 16384 && answer.text.size() <= chars_left_) {
            chars_left_ -= answer.text.size();
            results_.emplace(key.Key(), answer);
        }
        return true;
    }
};

} // namespace pulse::preview::xlsx
