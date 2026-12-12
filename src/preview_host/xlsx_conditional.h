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

struct Rule {
    std::vector<Region> regions;
    std::string type, op;
    unsigned priority = 0;
    bool stop = false;
    Differential style;
    std::vector<Threshold> points;
    std::vector<unsigned> colors;
    bool Matches(double value) const {
        const double a = points[0].value;
        if (op == "greaterThan") return value > a;
        if (op == "lessThan") return value < a;
        if (op == "equal") return value == a;
        if (op == "notEqual") return value != a;
        if (op == "greaterThanOrEqual") return value >= a;
        if (op == "lessThanOrEqual") return value <= a;
        if (points.size() != 2) return false;
        const bool between = value >= a && value <= points[1].value;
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
            if (rule.type == "cellIs") {
                rule.op = x.Attr("operator");
                const auto id = parse(x.Attr("dxfId"));
                if (x.Attr("dxfId").empty() || id >= dxfs.size()) active = false;
                else rule.style = dxfs[id];
            } else if (rule.type != "colorScale" && rule.type != "dataBar") active = false;
        } else if (k == K::Close && n == "cfRule") {
            if (active && !rule.points.empty() &&
                ((rule.type == "cellIs" && rule.points.size() <= 2) ||
                 (rule.type == "colorScale" && rule.points.size() >= 2 && rule.colors.size() == rule.points.size()) ||
                 (rule.type == "dataBar" && rule.points.size() == 2 && rule.colors.size() == 1)))
                rules.push_back(std::move(rule));
            active = formula = false;
        } else if (k == K::Close && n == "conditionalFormatting") {
            regions.clear();
        } else if (active) {
            if (k == K::Open && n == "formula") formula = !x.self_closing();
            else if (k == K::Close && n == "formula") formula = false;
            else if (k == K::Text && formula) {
                const auto text = x.Text();
                wchar_t* end = nullptr;
                const double value = std::wcstod(text.c_str(), &end);
                if (text.empty() || !end || *end || !std::isfinite(value) || rule.points.size() >= 2) active = false;
                else rule.points.push_back({"num", value});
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

inline std::wstring Evaluate(const std::vector<Rule>& rules, const NumberHistory& history, size_t budget) {
    struct Effect : Differential {
        unsigned bar = 0, from = 0, to = 0;
        bool stopped = false;
    };
    std::map<std::pair<uint32_t, uint32_t>, Effect> applied;
    const size_t max_cells = (std::min)(budget / 64, size_t{32768});
    size_t work = 8u * 1024u * 1024u;
    for (const auto& rule : rules) {
        const bool relative = rule.type != "cellIs";
        if (relative && !history.complete) continue;
        const size_t cost = history.cells.size() * rule.regions.size();
        if (cost > work || IsCurrentRequestCancelled()) break;
        work -= cost;
        std::vector<const Number*> hits;
        std::vector<double> samples;
        for (const auto& cell : history.cells) {
            if (!std::any_of(rule.regions.begin(), rule.regions.end(),
                             [&](const auto& area) { return area.Contains(cell); })) continue;
            if (!relative && !rule.Matches(cell.value)) continue;
            hits.push_back(&cell);
            if (relative) samples.push_back(cell.value);
        }
        if (hits.empty()) continue;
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
                if (!effect.fill) effect.fill = rule.style.fill;
                if (!effect.ink) effect.ink = rule.style.ink;
                effect.bold |= rule.style.bold;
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
