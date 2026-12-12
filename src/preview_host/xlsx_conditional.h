// XLSX numeric conditional formatting. Evaluate only rules for which the
// workbook supplied all the required input, never guess from a visible page.
#pragma once

#include "request_cancel.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <map>
#include <optional>
#include <string>
#include <string_view>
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

struct NumberHistory {
    std::vector<Number> cells;
    bool complete = true;
    void Record(size_t row, size_t col, double value) {
        if (cells.size() >= 262144) { complete = false; return; }
        cells.push_back({value, static_cast<uint32_t>(row), static_cast<uint32_t>(col)});
    }
};

struct Region {
    unsigned left = 0, top = 0, right = 0, bottom = 0;
    bool Contains(const Number& cell) const {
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

struct Threshold {
    std::string type;
    double value = 0;
};

// Parse only literal numbers, same-sheet A1 references, comparisons and
// AND/OR. Nothing is handed to a spreadsheet engine or a script evaluator.
struct Operand {
    double value = 0;
    unsigned row = 0, col = 0;
    bool ref = false, fixed_row = false, fixed_col = false;

    bool Parse(std::string_view token) {
        if (const auto v = NumericLiteral(token)) { value = *v; return true; }
        if (!CellRef(token, col, row)) return false;
        ref = true;
        fixed_col = token.starts_with('$');
        fixed_row = token.find('$', 1) != token.npos;
        return true;
    }

    std::optional<double> Resolve(const NumberHistory& history, const Region& anchor,
                                  unsigned r, unsigned c) const {
        if (!ref) return value;
        const int y = static_cast<int>(row) + (fixed_row ? 0 : static_cast<int>(r) - static_cast<int>(anchor.top));
        const int x = static_cast<int>(col) + (fixed_col ? 0 : static_cast<int>(c) - static_cast<int>(anchor.left));
        if (y < 0 || x < 0 || y >= 1048576 || x >= 16384) return {};
        const auto key = std::pair{static_cast<uint32_t>(y), static_cast<uint32_t>(x)};
        const auto it = std::lower_bound(history.cells.begin(), history.cells.end(), key,
            [](const Number& n, auto k) { return std::pair{n.row, n.col} < k; });
        if (it == history.cells.end() || it->row != key.first || it->col != key.second) return {};
        return it->value;
    }
};

inline void Trim(std::string_view& text) {
    const auto pos = text.find_first_not_of(" \t\r\n");
    text.remove_prefix(pos == text.npos ? text.size() : pos);
}

inline bool Take(std::string_view& text, std::string_view token) {
    Trim(text);
    if (!text.starts_with(token)) return false;
    text.remove_prefix(token.size());
    return true;
}

inline bool ReadOperand(std::string_view& text, Operand& operand) {
    Trim(text);
    const auto token = text.substr(0, text.find_first_of(" \t\r\n<>=(),"));
    if (!operand.Parse(token)) return false;
    text.remove_prefix(token.size());
    return true;
}

struct Predicate {
    std::string op;
    Operand left, right;
    std::vector<Predicate> terms;

    bool Parse(std::string_view& text, unsigned depth, unsigned& nodes) {
        if (depth > 6 || ++nodes > 32) return false;
        if (Take(text, "AND")) op = "AND";
        else if (Take(text, "OR")) op = "OR";
        else if (Take(text, "(")) return Parse(text, depth + 1, nodes) && Take(text, ")");
        if (!op.empty()) {
            if (!Take(text, "(")) return false;
            do {
                terms.emplace_back();
                if (!terms.back().Parse(text, depth + 1, nodes)) return false;
            } while (Take(text, ","));
            return Take(text, ")");
        }
        if (!ReadOperand(text, left)) return false;
        for (const auto cmp : {"<>", ">=", "<=", "=", ">", "<"}) {
            if (Take(text, cmp)) { op = cmp; return ReadOperand(text, right); }
        }
        return false;
    }

    std::optional<bool> Test(const NumberHistory& history, const Region& origin,
                             unsigned row, unsigned col) const {
        if (!terms.empty()) {
            bool answer = op == "AND";
            for (const auto& term : terms) {
                const auto v = term.Test(history, origin, row, col);
                if (!v) return {};
                answer = op == "AND" ? answer && *v : answer || *v;
            }
            return answer;
        }
        const auto a = left.Resolve(history, origin, row, col);
        const auto b = right.Resolve(history, origin, row, col);
        if (!a || !b) return {};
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
    Predicate predicate;
    unsigned nodes = 0, rank = 0;
    bool bottom = false, percent = false;
    std::vector<Operand> operands;

    // A cached worksheet tail may be present before all rows are decoded.
    // Comparisons need only the rows they reference. Rankings, bars and
    // scales need every number in the entire range.
    bool ReadyForRows(size_t rows) const {
        if (!rows || regions.empty()) return false;
        unsigned last = 0;
        bool visible = false;
        for (const auto& area : regions) {
            if (area.top >= rows) continue;
            visible = true;
            last = (std::max)(last, (std::min)(area.bottom, static_cast<unsigned>(rows - 1)));
        }
        if (!visible) return true;
        if (type != "cellIs" && type != "expression")
            return std::all_of(regions.begin(), regions.end(), [rows](const Region& r) { return r.bottom < rows; });
        const auto ready = [&](const Operand& value) {
            if (!value.ref) return true;
            return value.fixed_row ? value.row < rows : value.row + last < rows + regions.front().top;
        };
        const auto test = [&](const auto& self, const Predicate& node) -> bool {
            if (!ready(node.left) || !ready(node.right)) return false;
            for (const auto& term : node.terms)
                if (!self(self, term)) return false;
            return true;
        };
        return test(test, predicate) && std::all_of(operands.begin(), operands.end(), ready);
    }

    bool AddFormula(const std::wstring& formula) {
        if (formula.empty() || formula.size() > 1024) return false;
        std::string ascii;
        for (const auto ch : formula) {
            if (ch > 127) return false;
            ascii += static_cast<char>(ch >= L'a' && ch <= L'z' ? ch - L'a' + L'A' : ch);
        }
        std::string_view text(ascii);
        Take(text, "=");
        if (type == "expression") {
            if (nodes || !predicate.Parse(text, 0, nodes)) return false;
        } else if (type == "cellIs" && operands.size() < 2) {
            operands.emplace_back();
            if (!ReadOperand(text, operands.back())) return false;
        } else return false;
        Trim(text);
        return text.empty();
    }

    bool Matches(const Number& cell, const NumberHistory& history) const {
        const auto first = operands[0].Resolve(history, regions.front(), cell.row, cell.col);
        if (!first) return false;
        const double a = *first, value = cell.value;
        if (op == "greaterThan") return value > a;
        if (op == "lessThan") return value < a;
        if (op == "equal") return value == a;
        if (op == "notEqual") return value != a;
        if (op == "greaterThanOrEqual") return value >= a;
        if (op == "lessThanOrEqual") return value <= a;
        if (operands.size() != 2) return false;
        const auto last = operands[1].Resolve(history, regions.front(), cell.row, cell.col);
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
    bool active = false, formula = false;
    std::wstring expression;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Open && n == "conditionalFormatting") {
            regions = ParseAreas(x.Attr("sqref"));
        } else if (k == K::Open && n == "cfRule" && !regions.empty()) {
            if (rules.size() >= 128) break;
            rule = {};
            rule.type = x.Attr("type");
            rule.priority = parse(x.Attr("priority"));
            rule.stop = x.Attr("stopIfTrue") == "1" || x.Attr("stopIfTrue") == "true";
            rule.regions = regions;
            active = !x.self_closing();
            formula = false;
            const bool ranked = rule.type == "top10" || rule.type == "duplicateValues" || rule.type == "uniqueValues";
            if (rule.type == "cellIs" || rule.type == "expression" || ranked) {
                rule.op = x.Attr("operator");
                const auto id = parse(x.Attr("dxfId"));
                if (x.Attr("dxfId").empty() || id >= dxfs.size()) active = false;
                else {
                    rule.style = dxfs[id];
                    if (ranked) {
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
                else if (type == "min" || type == "max") rule.points.push_back({type, 0});
                else if (value && (type == "num" || type == "percentile" || type == "percent"))
                    rule.points.push_back({type, *value});
                else active = false;
            } else if (k == K::Open && n == "color") {
                const unsigned c = color(x);
                if (!c || rule.colors.size() >= 3) active = false;
                else rule.colors.push_back(c);
            }
        }
    }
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
        bool stopped = false;
    };
    std::map<std::pair<uint32_t, uint32_t>, Effect> applied;
    const size_t max_cells = (std::min)(budget / 64, size_t{32768});
    const auto by_position = [](const Number& a, const Number& b) {
        return std::pair{a.row, a.col} < std::pair{b.row, b.col};
    };
    if (!std::is_sorted(history.cells.begin(), history.cells.end(), by_position))
        std::sort(history.cells.begin(), history.cells.end(), by_position);
    const auto decorate = [](Effect& effect, const Rule& rule) {
        if (!effect.fill) effect.fill = rule.style.fill;
        if (!effect.ink) effect.ink = rule.style.ink;
        effect.bold |= rule.style.bold;
        effect.stopped = rule.stop;
    };
    size_t work = 8u * 1024u * 1024u;
    for (const auto& rule : rules) {
        if (IsCurrentRequestCancelled() || !max_cells) break;
        // Never let a lower-priority color win while an earlier rule or
        // stopIfTrue decision still depends on an unread row.
        if (partial && !rule.ReadyForRows(row_count)) break;
        if (rule.type == "expression") {
            // A numeric predicate may format a text label or blank cell. Its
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
                        if (!rule.predicate.Test(history, rule.regions.front(), r, c).value_or(false)) continue;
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
        const bool relative = rule.type == "colorScale" || rule.type == "dataBar";
        const bool ranked = !relative && rule.type != "cellIs";
        if ((relative || ranked) && !history.complete) continue;
        const size_t cost = history.cells.size() * rule.regions.size();
        if (cost > work || IsCurrentRequestCancelled()) break;
        work -= cost;
        std::vector<const Number*> hits;
        std::vector<double> samples;
        for (const auto& cell : history.cells) {
            if (!std::any_of(rule.regions.begin(), rule.regions.end(),
                             [&](const auto& area) { return area.Contains(cell); })) continue;
            if (rule.type == "cellIs" && !rule.Matches(cell, history)) continue;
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
        std::array<double, 3> stops{};
        if (relative) {
            const auto bounds = std::minmax_element(samples.begin(), samples.end());
            const double lo = *bounds.first, hi = *bounds.second;
            bool sorted = false;
            for (size_t i = 0; i < rule.points.size(); ++i) {
                const auto& point = rule.points[i];
                const double t = std::clamp(point.value / 100.0, 0.0, 1.0);
                if (point.type == "min") stops[i] = lo;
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
            if (stops[0] > stops[1] || (rule.points.size() == 3 && stops[1] > stops[2])) continue;
        }
        for (const auto* hit : hits) {
            if (IsCurrentRequestCancelled()) return {};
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
        wchar_t line[96];
        swprintf_s(line, L"J\t%u\t%u\t%08X\t%08X\t%u\t%08X\t%u\t%u\n",
                   position.first, position.second, e.fill, e.ink, e.bold ? 1u : 0u, e.bar, e.from, e.to);
        if (records.size() + std::wcslen(line) > budget) break;
        records += line;
    }
    return records;
}

} // namespace pulse::preview::xlsx
