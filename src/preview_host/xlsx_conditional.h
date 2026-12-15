// XLSX conditional formatting. Evaluate only rules for which the
// workbook supplied all the required input, never guess from a visible page.
#pragma once

#include "xlsx_conditional_formula.h"
#include "xlsx_icon_ext.h"
#include "request_cancel.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::preview::xlsx {

struct Differential {
    unsigned fill = 0, ink = 0;
    bool bold = false;
};

template<class Reader, class Color>
void ReadDifferentials(Reader& x, Color color, std::vector<Differential>& out) {
    using K = typename Reader::Kind;
    if (x.self_closing()) return;
    bool font = false, fill = false;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == "dxfs") break;
            if (n == "font") font = false;
            if (n == "fill") fill = false;
        } else if (k == K::Open && n == "dxf") {
            if (out.size() >= 65536) { x.SkipElement(); continue; }
            out.emplace_back();
        } else if (k == K::Open && !out.empty()) {
            if (n == "font") font = !x.self_closing();
            else if (n == "fill") fill = !x.self_closing();
            else if (font && n == "b") out.back().bold = x.Attr("val") != "0" && x.Attr("val") != "false";
            else if (font && n == "color") out.back().ink = color(x);
            else if (fill && (n == "fgColor" || (n == "bgColor" && !out.back().fill)))
                out.back().fill = color(x);
        }
    }
}

struct Number {
    double value;
    uint32_t row, col;
};

struct TextCell {
    uint32_t row, col, offset, length;
};

// Fold Latin letters for matching without changing the display text or
// locale. Chinese, punctuation and UTF-16 surrogate pairs pass through.
inline wchar_t Fold(wchar_t ch) {
    return ch >= L'a' && ch <= L'z' ? static_cast<wchar_t>(ch - L'a' + L'A') : ch;
}

struct NumberHistory {
    std::vector<Number> cells;
    bool complete = true;
    std::vector<Number> unknown;
    bool unknown_complete = true;
    std::vector<TextCell> labels;
    std::wstring strings;
    bool labels_complete = true;

    void RecordUnknown(size_t row, size_t col) {
        if (unknown.size() >= 65536) { unknown_complete = false; return; }
        unknown.push_back({0, static_cast<uint32_t>(row), static_cast<uint32_t>(col)});
    }

    void RecordText(size_t row, size_t col, std::wstring_view value) {
        if (value.empty()) return;
        if (labels.size() >= 131072 || value.size() > 2000 || strings.size() + value.size() > 2u * 1024u * 1024u) {
            labels_complete = false;
            return;
        }
        labels.push_back({static_cast<uint32_t>(row), static_cast<uint32_t>(col),
                          static_cast<uint32_t>(strings.size()), static_cast<uint32_t>(value.size())});
        for (const auto ch : value) strings += Fold(ch);
    }

    std::wstring_view Text(const TextCell& cell) const {
        return std::wstring_view(strings).substr(cell.offset, cell.length);
    }

    void Record(size_t row, size_t col, double value) {
        if (cells.size() >= 262144) { complete = false; return; }
        cells.push_back({value, static_cast<uint32_t>(row), static_cast<uint32_t>(col)});
    }
};

struct Region {
    unsigned left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const Region&) const = default;
    template<class Cell>
    bool Contains(const Cell& cell) const {
        return cell.row >= top && cell.row <= bottom && cell.col >= left && cell.col <= right;
    }
};

inline bool CellRef(std::string_view ref, unsigned& col, unsigned& row) {
    if (ref.starts_with('$')) ref.remove_prefix(1);
    unsigned n = 0;
    while (!ref.empty() && ref.front() >= 'A' && ref.front() <= 'Z') {
        n = n * 26 + static_cast<unsigned>(ref.front() - 'A' + 1);
        if (n > 16384) return false;
        ref.remove_prefix(1);
    }
    if (!n) return false;
    col = n - 1;
    if (ref.starts_with('$')) ref.remove_prefix(1);
    if (ref.empty()) return false;
    const auto result = std::from_chars(ref.data(), ref.data() + ref.size(), row);
    if (result.ec != std::errc{} || result.ptr != ref.data() + ref.size() || !row || row > 1048576u) return false;
    --row;
    return true;
}

inline std::vector<Region> ParseAreas(std::string_view refs) {
    std::vector<Region> out;
    while (!refs.empty()) {
        const auto sep = refs.find_first_of(" \t\r\n");
        const auto ref = refs.substr(0, sep);
        if (!ref.empty()) {
            Region area;
            const auto colon = ref.find(':');
            if (out.size() >= 64 || !CellRef(ref.substr(0, colon), area.left, area.top) ||
                !CellRef(colon == ref.npos ? ref : ref.substr(colon + 1), area.right, area.bottom) ||
                area.left > area.right || area.top > area.bottom) return {};
            out.push_back(area);
        }
        if (sep == refs.npos) break;
        refs.remove_prefix(sep + 1);
    }
    return out;
}

inline std::optional<double> NumericLiteral(std::string_view v) {
    if (v.empty() || v.size() > 96) return {};
    double number = 0;
    const auto parsed = std::from_chars(v.data(), v.data() + v.size(), number);
    if (parsed.ec != std::errc{} || parsed.ptr != v.data() + v.size() || !std::isfinite(number)) return {};
    return number;
}

// A single literal or A1 reference, never an external or executable name.
struct Reference {
    double value = 0;
    unsigned row = 0, col = 0;
    bool ref = false, fixed_row = false, fixed_col = false;
    std::optional<std::wstring> literal;
    std::wstring_view sheet; // borrowed only for the duration of cell evaluation

    bool Parse(std::string_view token) {
        if (const auto v = NumericLiteral(token)) { value = *v; return true; }
        if (!CellRef(token, col, row)) return false;
        ref = true;
        fixed_col = token.starts_with('$');
        fixed_row = token.find('$', 1) != token.npos;
        return true;
    }

    std::optional<std::pair<unsigned, unsigned>> Position(const Region& anchor, unsigned r, unsigned c) const {
        const int y = static_cast<int>(row) + (fixed_row ? 0 : static_cast<int>(r) - static_cast<int>(anchor.top));
        const int x = static_cast<int>(col) + (fixed_col ? 0 : static_cast<int>(c) - static_cast<int>(anchor.left));
        if (y < 0 || x < 0 || y >= 1048576 || x >= 16384) return {};
        return std::pair{static_cast<unsigned>(y), static_cast<unsigned>(x)};
    }

    template<class Cell>
    const Cell* Lookup(const std::vector<Cell>& cells, const Region& anchor, unsigned r, unsigned c) const {
        const auto position = Position(anchor, r, c);
        if (!position) return nullptr;
        const auto key = *position;
        const auto it = std::lower_bound(cells.begin(), cells.end(), key,
            [](const Cell& n, auto k) { return std::pair{n.row, n.col} < k; });
        if (it == cells.end() || it->row != key.first || it->col != key.second) return nullptr;
        return &*it;
    }

    std::optional<double> Resolve(const NumberHistory& history, const Region& anchor,
                                  unsigned r, unsigned c) const {
        if (literal) return {};
        if (!ref) return value;
        const auto* cell = Lookup(history.cells, anchor, r, c);
        if (!cell) return {};
        return cell->value;
    }

    std::optional<std::wstring_view> ResolveText(const NumberHistory& history, const Region& anchor,
                                                 unsigned r, unsigned c) const {
        if (literal) return std::wstring_view(*literal);
        if (!ref) return {};
        const auto* cell = Lookup(history.labels, anchor, r, c);
        if (!cell) return {};
        return history.Text(*cell);
    }
};

// One evaluation owns the cache. Absolute ranges shared by thousands of
// cells are scanned once, while moving ranges pay for the visited cells.
struct FormulaContext {
    struct Stats {
        double sum = 0, low = 0, high = 0;
        size_t count = 0;

        void Add(double v) {
            low = count ? (std::min)(low, v) : v;
            high = count ? (std::max)(high, v) : v;
            sum += v;
            ++count;
        }
    };
    const NumberHistory& history;
    size_t& work;
    std::map<std::array<unsigned, 4>, Stats> cache;

    std::optional<Stats> Summarize(const Region& area) {
        const auto key = std::array{area.top, area.left, area.bottom, area.right};
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
        if (area.right >= 256 || (area.bottom - area.top + 1u) * (area.right - area.left + 1u) > 262144u) return {};
        Stats result;
        const auto scan = [&](const std::vector<Number>& cells, bool unknown) {
            if (cells.empty()) return true;
            const auto before = [](const Number& cell, unsigned row) { return cell.row < row; };
            const auto begin = std::lower_bound(cells.begin(), cells.end(), area.top, before);
            const auto end = std::lower_bound(begin, cells.end(), area.bottom + 1u, before);
            const size_t cost = 1 + static_cast<size_t>(end - begin);
            if (cost > work) { work = 0; return false; }
            work -= cost;
            for (auto it = begin; it != end; ++it) {
                if (IsCurrentRequestCancelled()) return false;
                if (it->col < area.left || it->col > area.right) continue;
                if (unknown) return false;
                result.Add(it->value);
            }
            return true;
        };
        if (!scan(history.unknown, true) || !scan(history.cells, false)) return {};
        if (cache.size() < 1024) cache.emplace(key, result);
        return result;
    }

    std::optional<double> Aggregate(char op, auto ranges, const Region& anchor, unsigned r, unsigned c) {
        if (!history.complete || !history.unknown_complete || !work) return {};
        Stats result;
        for (const auto& range : ranges) {
            if (!range.first.ref) { result.Add(range.first.value); continue; }
            const auto from = range.first.Position(anchor, r, c);
            const auto to = range.last.Position(anchor, r, c);
            if (!from || !to) return {};
            const auto part = Summarize({(std::min)(from->second, to->second), (std::min)(from->first, to->first),
                                         (std::max)(from->second, to->second), (std::max)(from->first, to->first)});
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
};

struct Operand : Reference {
    ConditionalFormula<Reference> math;

    template<class Visit>
    void EachReference(Visit visit) const {
        if (ref) visit(*this);
        for (const auto& step : math.code)
            if (step.op == 'v' && step.atom.ref) visit(step.atom);
        for (const auto& area : math.ranges) {
            if (area.first.ref) visit(area.first);
            if (area.last.ref) visit(area.last);
        }
    }

    std::optional<double> Resolve(FormulaContext& context, const Region& anchor,
                                  unsigned r, unsigned c) const {
        if (math.code.empty()) return Reference::Resolve(context.history, anchor, r, c);
        return math.Evaluate(r, c, [&](const Reference& atom) {
            return atom.Resolve(context.history, anchor, r, c);
        }, [&](char op, auto ranges) {
            return context.Aggregate(op, ranges, anchor, r, c);
        });
    }
};

struct Threshold {
    std::string type;
    double value = 0;
    bool inclusive = true;
    std::optional<Operand> formula;
};

inline void Trim(std::wstring_view& text) {
    const auto pos = text.find_first_not_of(L" \t\r\n");
    text.remove_prefix(pos == text.npos ? text.size() : pos);
}

inline bool Take(std::wstring_view& text, std::string_view token) {
    Trim(text);
    if (text.size() < token.size()) return false;
    for (size_t i = 0; i < token.size(); ++i)
        if (Fold(text[i]) != static_cast<wchar_t>(token[i])) return false;
    text.remove_prefix(token.size());
    return true;
}

inline bool ReadOperand(std::wstring_view& text, Operand& operand, bool qualified = false) {
    Trim(text);
    if (text.starts_with(L'"')) {
        text.remove_prefix(1);
        auto& value = operand.literal.emplace();
        while (!text.empty()) {
            const auto ch = text.front();
            text.remove_prefix(1);
            if (ch == L'"') {
                if (!text.starts_with(L'"')) return true;
                text.remove_prefix(1);  // Excel encodes a literal quote as "".
            }
            value += Fold(ch);
        }
        return false;
    }
    const auto token = text.substr(0, text.find_first_of(L" \t\r\n<>=(),"));
    auto tail = text.substr(token.size());
    Trim(tail);
    if (!qualified && !token.empty() && token.size() <= 96 &&
        (tail.empty() || std::wstring_view(L"<>=),").find(tail.front()) != tail.npos)) {
        std::string ascii;
        for (const auto ch : token) {
            if (ch > 127) return false;
            ascii += static_cast<char>(Fold(ch));
        }
        if (operand.Parse(ascii)) {
            text.remove_prefix(token.size());
            return true;
        }
    }
    ConditionalFormula<Reference> math;
    auto input = text;
    math.qualified = qualified;
    if (!math.Parse(input)) return false;
    if (qualified && math.code.size() == 1 && math.code.front().op == 'v')
        static_cast<Reference&>(operand) = std::move(math.code.front().atom);
    else operand.math = std::move(math);
    text = input;
    return true;
}

struct Predicate {
    std::string op;
    Operand left, right;
    std::vector<Predicate> terms;

    bool Parse(std::wstring_view& text, unsigned depth, unsigned& nodes, bool qualified = false) {
        if (depth > 6 || ++nodes > 64) return false;
        const auto start = text;
        for (const auto name : {"AND", "OR", "NOT"}) {
            text = start;
            if (!Take(text, name) || !Take(text, "(")) continue;
            op = name;
            do {
                terms.emplace_back();
                if (!terms.back().Parse(text, depth + 1, nodes, qualified)) return false;
            } while (Take(text, ","));
            return Take(text, ")") && (op != "NOT" || terms.size() == 1);
        }
        text = start;
        if (!ReadOperand(text, left, qualified)) {
            text = start;
            return Take(text, "(") && Parse(text, depth + 1, nodes, qualified) && Take(text, ")");
        }
        for (const auto cmp : {"<>", ">=", "<=", "=", ">", "<"}) {
            if (!Take(text, cmp)) continue;
            op = cmp;
            if (!ReadOperand(text, right, qualified)) return false;
            nodes += static_cast<unsigned>(left.math.code.size() + right.math.code.size());
            return nodes <= 64;
        }
        return false;
    }

    std::optional<bool> Test(FormulaContext& context, const Region& origin,
                             unsigned row, unsigned col) const {
        return Test([&](const Operand& term) {
            return term.Resolve(context, origin, row, col);
        }, [&](const Operand& term) {
            return term.ResolveText(context.history, origin, row, col);
        });
    }

    template<class Numeric, class Text>
    std::optional<bool> Test(const Numeric& numeric, const Text& label) const {
        if (!terms.empty()) {
            bool answer = op == "AND";
            for (const auto& term : terms) {
                const auto v = term.Test(numeric, label);
                if (!v) return {};
                if (op == "NOT") return !*v;
                answer = op == "AND" ? answer && *v : answer || *v;
            }
            return answer;
        }
        const auto a = numeric(left);
        const auto b = numeric(right);
        if (!a || !b) {
            if (a || b || (op != "=" && op != "<>")) return {};
            const auto lhs = label(left);
            const auto rhs = label(right);
            if (!lhs || !rhs) return {};
            return op == "=" ? *lhs == *rhs : *lhs != *rhs;
        }
        if (op == "<>") return *a != *b;
        if (op == ">=") return *a >= *b;
        if (op == "<=") return *a <= *b;
        if (op == ">") return *a > *b;
        if (op == "<") return *a < *b;
        return *a == *b;
    }
};

struct Rule {
    std::vector<Region> regions;
    std::string type, op;
    unsigned priority = 0;
    bool stop = false;
    Differential style;
    std::vector<Threshold> points;
    std::vector<unsigned> colors;
    struct Icon { std::wstring name; unsigned level; };
    std::vector<Icon> icons;
    std::wstring icon_name, link;
    bool extended = false, has_stop = false;
    unsigned icon_count = 0;
    bool reverse = false, show_value = true;
    Predicate predicate;
    unsigned nodes = 0, rank = 0;
    bool bottom = false, percent = false;
    std::vector<Operand> operands;
    std::wstring needle;

    bool AddIconPoint(const std::string& kind, std::wstring_view input, bool inclusive) {
        if (points.size() >= icon_count) return false;
        Trim(input);
        const auto last = input.find_last_not_of(L" \t\r\n");
        if (last != input.npos) input = input.substr(0, last + 1);
        Threshold point{kind, 0, inclusive, {}};
        if (kind == "formula") {
            Take(input, "=");
            auto& value = point.formula.emplace();
            if (!ReadOperand(input, value) || value.literal) return false;
            Trim(input);
            if (!input.empty()) return false;
            // Icon boundaries belong to the whole rule, not to individual
            // cells. ROW() and COLUMN() have no unambiguous origin here.
            for (const auto& step : value.math.code)
                if (step.op == 'r' || step.op == 'c') return false;
        } else if (kind != "min" && kind != "max") {
            if (kind != "num" && kind != "percent" && kind != "percentile") return false;
            std::string token;
            for (const auto ch : input) {
                if (ch > 127) return false;
                token += static_cast<char>(ch);
            }
            const auto value = NumericLiteral(token);
            if (!value || (kind != "num" && (*value < 0 || *value > 100))) return false;
            point.value = *value;
        }
        points.push_back(std::move(point));
        return true;
    }

    bool TextFilter() const {
        return type == "containsText" || type == "notContainsText" || type == "beginsWith" || type == "endsWith";
    }

    bool MatchesText(const TextCell& cell, const NumberHistory& history) const {
        const auto value = history.Text(cell);
        if (type == "beginsWith") return value.starts_with(needle);
        if (type == "endsWith") return value.ends_with(needle);
        if (type == "containsText" || type == "notContainsText")
            return (value.find(needle) != value.npos) == (type == "containsText");
        if (type != "cellIs" || (op != "equal" && op != "notEqual")) return false;
        const auto other = operands.front().ResolveText(history, regions.front(), cell.row, cell.col);
        return other && ((value == *other) == (op == "equal"));
    }

    // A cached worksheet tail may be present before all rows are decoded.
    // Comparisons need only the rows they reference. Rankings, bars and
    // scales need every number in the entire range.
    size_t ReadyRowCount(size_t rows) const {
        if (!rows || regions.empty()) return 0;
        if (TextFilter()) return rows;
        // The first cfvo denotes the lowest bucket, not a decision boundary.
        // Fixed numeric cutoffs don't depend on values in later row packets.
        if (icon_count && points.size() == icon_count) {
            bool fixed = true;
            for (size_t i = 1; i < points.size(); ++i) {
                const auto& point = points[i];
                if (point.formula) {
                    bool ready = true;
                    point.formula->EachReference([&](const Reference& v) { if (v.row >= rows) ready = false; });
                    if (!ready) return 0;
                } else if (point.type != "num") fixed = false;
            }
            if (fixed) return rows;
        }
        if (type != "cellIs" && type != "expression")
            return std::all_of(regions.begin(), regions.end(),
                [rows](const Region& r) { return r.bottom < rows; }) ? rows : 0;
        size_t ready = rows;
        const auto constrain = [&](const Reference& value) {
            if (!value.ref) return;
            if (value.fixed_row) {
                if (value.row >= rows) ready = 0;
            } else if (value.row > regions.front().top) {
                const size_t ahead = value.row - regions.front().top;
                ready = (std::min)(ready, ahead < rows ? rows - ahead : 0);
            }
        };
        const auto visit = [&](const auto& self, const Predicate& node) -> void {
            node.left.EachReference(constrain);
            node.right.EachReference(constrain);
            for (const auto& term : node.terms) self(self, term);
        };
        visit(visit, predicate);
        for (const auto& operand : operands) operand.EachReference(constrain);
        return ready;
    }

    bool AddFormula(const std::wstring& formula) {
        if (formula.empty() || formula.size() > 1024) return false;
        std::wstring_view text(formula);
        Take(text, "=");
        if (type == "expression") {
            if (nodes || !predicate.Parse(text, 0, nodes)) return false;
        } else if (type == "cellIs" && operands.size() < 2) {
            operands.emplace_back();
            if (!ReadOperand(text, operands.back())) return false;
            nodes += static_cast<unsigned>(operands.back().math.code.size());
        } else return false;
        Trim(text);
        return text.empty();
    }

    bool Matches(const Number& cell, FormulaContext& context) const {
        const auto first = operands[0].Resolve(context, regions.front(), cell.row, cell.col);
        if (!first) return false;
        const double a = *first, value = cell.value;
        if (op == "greaterThan") return value > a;
        if (op == "lessThan") return value < a;
        if (op == "equal") return value == a;
        if (op == "notEqual") return value != a;
        if (op == "greaterThanOrEqual") return value >= a;
        if (op == "lessThanOrEqual") return value <= a;
        if (operands.size() != 2) return false;
        const auto last = operands[1].Resolve(context, regions.front(), cell.row, cell.col);
        if (!last) return false;
        const bool between = value >= (std::min)(a, *last) && value <= (std::max)(a, *last);
        return op == "between" ? between : op == "notBetween" && !between;
    }
};

template<class Reader, class Color, class UInt>
std::vector<Rule> ReadRules(Reader& x, const std::vector<Differential>& dxfs, Color color, UInt parse) {
    using K = typename Reader::Kind;
    std::vector<Rule> rules;
    std::vector<Region> regions;
    Rule rule;
    bool active = false, formula = false, delayed_range = false;
    size_t group_start = 0;
    std::wstring expression;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Open && n == "conditionalFormatting") {
            group_start = rules.size();
            regions = ParseAreas(x.Attr("sqref"));
            delayed_range = x.Attr("sqref").empty() && !x.self_closing();
        } else if (k == K::Open && n == "sqref" && delayed_range) {
            std::wstring range;
            if (!ReadSimpleText(x, range, 4096)) continue;
            std::string ascii;
            for (const auto ch : range) {
                if (ch > 127) { ascii.clear(); break; }
                ascii += static_cast<char>(Fold(ch));
            }
            regions = ParseAreas(ascii);
        } else if (k == K::Open && n == "cfRule" && (!regions.empty() || delayed_range)) {
            if (rules.size() >= 128) break;
            rule = {};
            rule.type = x.Attr("type");
            rule.priority = parse(x.Attr("priority"));
            rule.stop = x.Attr("stopIfTrue") == "1" || x.Attr("stopIfTrue") == "true";
            rule.regions = regions;
            active = !x.self_closing();
            formula = false;
            if (rule.type == "iconSet") {
                rule.extended = delayed_range || !x.Attr("id").empty();
                rule.has_stop = !x.Attr("stopIfTrue").empty();
                if (!ReadIconRule(x, rule)) rule.type.clear();
                for (auto& ch : rule.link) ch = Fold(ch);
                if (!rule.type.empty() || rule.extended) rules.push_back(std::move(rule));
                active = false;
                continue;
            }
            if (delayed_range) { active = false; continue; }
            const bool ranked = rule.type == "top10" || rule.type == "duplicateValues" || rule.type == "uniqueValues";
            if (rule.type == "cellIs" || rule.type == "expression" || ranked || rule.TextFilter()) {
                rule.op = x.Attr("operator");
                const auto id = parse(x.Attr("dxfId"));
                // A stop-only rule can suppress lower-priority icons even
                // when the workbook supplies no differential style.
                const bool styled = !x.Attr("dxfId").empty();
                if (styled ? id >= dxfs.size() : !rule.stop) active = false;
                else {
                    if (styled) rule.style = dxfs[id];
                    if (rule.TextFilter()) {
                        // Excel also writes a SEARCH/LEFT/RIGHT helper formula.
                        // The text attribute is sufficient and cannot execute anything.
                        const auto value = x.Attr("text");
                        if (!value.empty() && value.size() <= 4096) {
                            rule.needle = Reader::Unescape(Reader::Utf8(value));
                            for (auto& ch : rule.needle) ch = Fold(ch);
                            if (!rule.needle.empty()) rules.push_back(std::move(rule));
                        }
                        active = false;
                    } else if (ranked) {
                        rule.rank = parse(x.Attr("rank"));
                        rule.bottom = x.Attr("bottom") == "1" || x.Attr("bottom") == "true";
                        rule.percent = x.Attr("percent") == "1" || x.Attr("percent") == "true";
                        if (rule.type != "top10" || (rule.rank && rule.rank <= (rule.percent ? 100u : 1000u)))
                            rules.push_back(std::move(rule));
                        active = false;
                    }
                }
            } else if (rule.type != "colorScale" && rule.type != "dataBar") active = false;
        } else if (k == K::Close && n == "cfRule") {
            const bool pair = rule.op == "between" || rule.op == "notBetween";
            if (active && !formula &&
                ((rule.type == "cellIs" && rule.operands.size() == (pair ? 2u : 1u)) ||
                 (rule.type == "expression" && rule.nodes) ||
                 (rule.type == "colorScale" && rule.points.size() >= 2 && rule.colors.size() == rule.points.size()) ||
                 (rule.type == "dataBar" && rule.points.size() == 2 && rule.colors.size() == 1)))
                rules.push_back(std::move(rule));
            active = formula = false;
        } else if (k == K::Close && n == "conditionalFormatting") {
            if (delayed_range) {
                for (size_t i = group_start; i < rules.size(); ++i) rules[i].regions = regions;
                delayed_range = false;
            }
            regions.clear();
        } else if (active) {
            if (k == K::Open && n == "formula") {
                if (formula || x.self_closing()) active = false;
                formula = true;
                expression.clear();
            } else if (k == K::Close && n == "formula") {
                active = formula && rule.AddFormula(expression);
                formula = false;
            } else if (k == K::Text && formula) {
                expression += x.Text();
                if (expression.size() > 1024) active = false;
            } else if (formula) {
                active = false;
            } else if (k == K::Open && n == "cfvo") {
                const std::string type(x.Attr("type"));
                const auto value = NumericLiteral(x.Attr("val"));
                if (rule.points.size() >= 3) active = false;
                else if (type == "min" || type == "max") rule.points.push_back({type, 0, true, {}});
                else if (value && (type == "num" || type == "percentile" || type == "percent"))
                    rule.points.push_back({type, *value, true, {}});
                else active = false;
            } else if (k == K::Open && n == "color") {
                const unsigned c = color(x);
                if (!c || rule.colors.size() >= 3) active = false;
                else rule.colors.push_back(c);
            }
        }
    }
    if (IsCurrentRequestCancelled()) return {};
    MergeIconRules(rules);
    std::stable_sort(rules.begin(), rules.end(), [](const Rule& a, const Rule& b) {
        return a.priority < b.priority;
    });
    return rules;
}

inline unsigned Interpolate(unsigned a, unsigned b, double fraction) {
    unsigned result = 0xFF000000u;
    for (unsigned shift : {0u, 8u, 16u}) {
        const double start = (a >> shift) & 255u, end = (b >> shift) & 255u;
        result |= static_cast<unsigned>(std::lround(std::lerp(start, end, fraction))) << shift;
    }
    return result;
}

inline std::wstring Evaluate(const std::vector<Rule>& rules, NumberHistory& history, size_t budget,
                             size_t row_count, size_t column_count, bool partial = false) {
    if (rules.empty() || (partial && !history.complete)) return {};
    struct Effect : Differential {
        unsigned bar = 0, from = 0, to = 0;
        const Rule* icon = nullptr;
        unsigned level = 0;
        bool stopped = false;
    };
    std::map<std::pair<uint32_t, uint32_t>, Effect> applied;
    const size_t max_cells = (std::min)(budget / 64, size_t{32768});
    const auto by_position = [](const auto& a, const auto& b) {
        return std::pair{a.row, a.col} < std::pair{b.row, b.col};
    };
    if (!std::is_sorted(history.cells.begin(), history.cells.end(), by_position))
        std::sort(history.cells.begin(), history.cells.end(), by_position);
    if (!std::is_sorted(history.unknown.begin(), history.unknown.end(), by_position))
        std::sort(history.unknown.begin(), history.unknown.end(), by_position);
    if (!std::is_sorted(history.labels.begin(), history.labels.end(), by_position))
        std::sort(history.labels.begin(), history.labels.end(), by_position);
    const auto decorate = [](Effect& effect, const Rule& rule) {
        if (!effect.fill) effect.fill = rule.style.fill;
        if (!effect.ink) effect.ink = rule.style.ink;
        effect.bold |= rule.style.bold;
        effect.stopped = rule.stop;
    };
    // Only the initial streamed page needs a mask (1000 rows x 256 columns).
    // A match still contributes to a ranking or scale even if its own style
    // must wait for a higher-priority condition, including stopIfTrue.
    using ColumnMask = std::bitset<256>;
    std::vector<ColumnMask> pending;
    const auto deferred = [&](size_t row, size_t col) {
        return !pending.empty() &&
               (row >= pending.size() || col >= pending[row].size() || pending[row][col]);
    };
    size_t work = 8u * 1024u * 1024u;
    FormulaContext context{history, work, {}};
    for (const auto& rule : rules) {
        if (IsCurrentRequestCancelled() || !max_cells) break;
        if (partial) {
            const size_t ready = rule.ReadyRowCount(row_count);
            if (ready < row_count) {
                bool any_ready = false;
                for (const auto& area : rule.regions) {
                    if (area.left >= column_count || area.top >= row_count) continue;
                    if (area.top < ready) any_ready = true;
                    const size_t first = (std::max<size_t>)(area.top, ready);
                    const size_t end = (std::min<size_t>)(area.bottom + 1u, row_count);
                    if (first >= end) continue;
                    if (end - first > work || IsCurrentRequestCancelled()) { work = 0; break; }
                    work -= end - first;
                    if (pending.empty()) pending.resize(row_count);
                    ColumnMask all;
                    all.set();
                    const size_t right = (std::min<size_t>)(area.right + 1u, all.size());
                    const auto columns = (all << area.left) & (all >> (all.size() - right));
                    for (size_t r = first; r < end; ++r) pending[r] |= columns;
                }
                if (!work) break;
                if (!any_ready) continue;
            }
        }
        if (rule.type == "expression") {
            // A predicate may format a label or blank cell. Its
            // relative offsets originate at the first sqref area's top left.
            for (const auto& area : rule.regions) {
                const size_t width = (std::min<size_t>)(column_count, area.right + 1u);
                const size_t height = (std::min<size_t>)(row_count, area.bottom + 1u);
                if (area.left >= width || area.top >= height) continue;
                const size_t cost = (height - area.top) * (width - area.left) * rule.nodes;
                if (cost > work) { work = 0; break; }
                work -= cost;
                for (unsigned r = area.top; r < height; ++r) {
                    if (IsCurrentRequestCancelled()) return {};
                    for (unsigned c = area.left; c < width; ++c) {
                        if (deferred(r, c) ||
                            !rule.predicate.Test(context, rule.regions.front(), r, c).value_or(false)) continue;
                        const auto key = std::pair{r, c};
                        if (applied.size() >= max_cells && !applied.contains(key)) continue;
                        auto& effect = applied[key];
                        if (!effect.stopped) decorate(effect, rule);
                    }
                }
            }
            if (!work) break;
            continue;
        }
        const bool frequency = rule.type == "duplicateValues" || rule.type == "uniqueValues";
        const bool text_compare = rule.type == "cellIs" &&
                                  (rule.operands.front().literal || rule.operands.front().ref);
        if (!history.labels.empty() && (rule.TextFilter() || text_compare || (frequency && history.labels_complete))) {
            const size_t cost = history.labels.size() * rule.regions.size() + history.strings.size() / 16;
            if (cost > work) break;
            work -= cost;
            std::vector<const TextCell*> hits;
            std::map<std::wstring_view, unsigned> counts;
            for (const auto& cell : history.labels) {
                if (IsCurrentRequestCancelled()) return {};
                if (!std::any_of(rule.regions.begin(), rule.regions.end(),
                                 [&](const auto& area) { return area.Contains(cell); })) continue;
                if (frequency) ++counts[history.Text(cell)];
                else if (!rule.MatchesText(cell, history)) continue;
                hits.push_back(&cell);
            }
            for (const auto* hit : hits) {
                if (deferred(hit->row, hit->col)) continue;
                if (frequency && ((counts[history.Text(*hit)] > 1) != (rule.type == "duplicateValues"))) continue;
                const auto key = std::pair{hit->row, hit->col};
                if (applied.size() >= max_cells && !applied.contains(key)) continue;
                auto& effect = applied[key];
                if (!effect.stopped) decorate(effect, rule);
            }
        }
        if (rule.TextFilter()) continue;
        const bool relative = rule.type == "colorScale" || rule.type == "dataBar" || rule.icon_count;
        const bool ranked = !relative && rule.type != "cellIs";
        if ((relative || ranked) && !history.complete) continue;
        const size_t cost = history.cells.size() * (rule.regions.size() + rule.nodes);
        if (cost > work || IsCurrentRequestCancelled()) break;
        work -= cost;
        std::vector<const Number*> hits;
        std::vector<double> samples;
        for (const auto& cell : history.cells) {
            if (!std::any_of(rule.regions.begin(), rule.regions.end(),
                             [&](const auto& area) { return area.Contains(cell); })) continue;
            if (rule.type == "cellIs" && !rule.Matches(cell, context)) continue;
            hits.push_back(&cell);
            if (relative || ranked) samples.push_back(cell.value);
        }
        if (hits.empty()) continue;
        double cutoff = 0;
        if (ranked) {
            std::sort(samples.begin(), samples.end());
            if (rule.type == "top10") {
                const size_t count = rule.percent ? (samples.size() * rule.rank + 99) / 100 :
                                     (std::min<size_t>)(rule.rank, samples.size());
                cutoff = samples[rule.bottom ? count - 1 : samples.size() - count];
            }
        }
        std::array<double, 5> stops{};
        if (relative) {
            const auto bounds = std::minmax_element(samples.begin(), samples.end());
            const double lo = *bounds.first, hi = *bounds.second;
            bool sorted = false, resolved = true;
            const size_t first = rule.icon_count ? 1 : 0;
            for (size_t i = first; i < rule.points.size(); ++i) {
                const auto& point = rule.points[i];
                const double t = std::clamp(point.value / 100.0, 0.0, 1.0);
                if (point.formula) {
                    const auto& anchor = rule.regions.front();
                    const auto value = point.formula->Resolve(context, anchor, anchor.top, anchor.left);
                    if (!value) { resolved = false; break; }
                    stops[i] = *value;
                } else if (point.type == "min") stops[i] = lo;
                else if (point.type == "max") stops[i] = hi;
                else if (point.type == "percent") stops[i] = std::lerp(lo, hi, t);
                else if (point.type == "percentile") {
                    if (!sorted) { std::sort(samples.begin(), samples.end()); sorted = true; }
                    const double pos = t * static_cast<double>(samples.size() - 1);
                    const size_t j = static_cast<size_t>(pos);
                    stops[i] = std::lerp(samples[j], samples[(std::min)(j + 1, samples.size() - 1)],
                                         pos - static_cast<double>(j));
                } else stops[i] = point.value;
            }
            if (!resolved || !std::is_sorted(stops.data() + first, stops.data() + rule.points.size())) continue;
        }
        for (const auto* hit : hits) {
            if (IsCurrentRequestCancelled()) return {};
            if (deferred(hit->row, hit->col)) continue;
            if (ranked) {
                if (rule.type == "top10") {
                    if (rule.bottom ? hit->value > cutoff : hit->value < cutoff) continue;
                } else {
                    const auto range = std::equal_range(samples.begin(), samples.end(), hit->value);
                    if ((range.second - range.first > 1) != (rule.type == "duplicateValues")) continue;
                }
            }
            const auto key = std::pair{hit->row, hit->col};
            if (applied.size() >= max_cells && !applied.contains(key)) continue;
            auto& effect = applied[key];
            if (effect.stopped) continue;
            const auto fraction = [&](double v, size_t slot) {
                const double lo = stops[slot], hi = stops[slot + 1];
                if (hi == lo) return 0.5;
                const double f = (std::clamp(v, lo, hi) - lo) / (hi - lo);
                return std::isfinite(f) ? f : 0.5;
            };
            if (!relative) {
                decorate(effect, rule);
            } else if (rule.icon_count && !effect.icon) {
                effect.icon = &rule;
                for (unsigned i = 1; i < rule.icon_count; ++i) {
                    if (hit->value > stops[i] || (rule.points[i].inclusive && hit->value == stops[i]))
                        effect.level = i;
                }
                if (rule.reverse) effect.level = rule.icon_count - 1 - effect.level;
            } else if (rule.type == "colorScale" && !effect.fill) {
                const size_t i = rule.points.size() == 3 && hit->value > stops[1] ? 1 : 0;
                effect.fill = Interpolate(rule.colors[i], rule.colors[i + 1], fraction(hit->value, i));
            } else if (rule.type == "dataBar" && !effect.bar) {
                effect.bar = rule.colors.front();
                effect.from = static_cast<unsigned>(std::lround(fraction(0, 0) * 1000));
                effect.to = static_cast<unsigned>(std::lround(fraction(hit->value, 0) * 1000));
            }
            effect.stopped = rule.stop;
        }
    }
    std::wstring records;
    for (const auto& [position, e] : applied) {
        if (IsCurrentRequestCancelled()) return {};
        wchar_t line[96], icon[64];
        line[0] = icon[0] = 0;
        if (e.fill || e.ink || e.bold || e.bar)
            swprintf_s(line, L"J\t%u\t%u\t%08X\t%08X\t%u\t%08X\t%u\t%u\n",
                       position.first, position.second, e.fill, e.ink, e.bold ? 1u : 0u, e.bar, e.from, e.to);
        if (e.icon) {
            const auto* slot = e.icon->icons.empty() ? nullptr : &e.icon->icons[e.level];
            swprintf_s(icon, L"I\t%u\t%u\t%ls\t%u\t%u\n", position.first, position.second,
                       (slot ? slot->name : e.icon->icon_name).c_str(), slot ? slot->level : e.level,
                       e.icon->show_value ? 1u : 0u);
        }
        // Keep the fill, data bar and icon of a cell together at the IPC limit.
        if (records.size() + std::wcslen(line) + std::wcslen(icon) > budget) break;
        records += line;
        records += icon;
    }
    return records;
}

} // namespace pulse::preview::xlsx
