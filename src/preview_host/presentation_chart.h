#pragma once

#include "request_cancel.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <d2d1.h>
#include <dwrite.h>
#include <iterator>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <wrl/client.h>
#include <xmllite.h>

namespace pulse::preview::presentation_chart {

using Microsoft::WRL::ComPtr;
constexpr size_t kMaxPoints = 2048;
constexpr size_t kMaxSeries = 16;
constexpr size_t kPartBytes = 2u << 20;
constexpr size_t kPageBytes = 8u << 20;
constexpr uint32_t kPalette[] = {0x4472C4, 0xED7D31, 0xA5A5A5, 0xFFC000, 0x5B9BD5, 0x70AD47,
                                 0x264478, 0x9E480E, 0x636363, 0x997300, 0x255E91, 0x43682B};

inline bool ChartNamespace(IXmlReader* reader) {
    const wchar_t* uri = nullptr;
    UINT length = 0;
    if (FAILED(reader->GetNamespaceUri(&uri, &length)) || !uri) return false;
    const std::wstring_view ns(uri, length);
    return ns == L"http://schemas.openxmlformats.org/drawingml/2006/chart" ||
           ns == L"http://purl.oclc.org/ooxml/drawingml/chart";
}

// A bounded tree for one chart part. Only local values and point indices
// enter the model. Neither formulas nor workbook relationships are followed.
struct Node {
    std::wstring name, value;
    std::vector<Node> children;

    const Node& operator[](std::wstring_view key) const {
        static const Node empty;
        for (const auto& child : children)
            if (child.name == key) return child;
        return empty;
    }
    explicit operator bool() const { return !name.empty(); }
};

struct Tree {
    Node root;
    std::vector<Node*> stack;
    size_t count = 0;
    bool valid = true;

    void Visit(IXmlReader* r, XmlNodeType t, std::wstring_view name, auto attr) {
        if (!valid) return;
        if (t == XmlNodeType_Element) {
            if (++count > 32768 || name.size() > 96 || stack.size() >= 64 ||
                (stack.empty() && (name != L"chartSpace" || !ChartNamespace(r)))) {
                valid = false;
                return;
            }
            Node& node = stack.empty() ? root : stack.back()->children.emplace_back();
            node.name = name;
            const bool empty = r->IsEmptyElement() != FALSE;
            if (name == L"pt") node.value = attr(r, L"idx", nullptr);
            else if (name == L"numFmt") node.value = attr(r, L"formatCode", nullptr);
            else if (name != L"v" && name != L"t") node.value = attr(r, L"val", nullptr);
            if (!empty) stack.push_back(&node);
        } else if (t == XmlNodeType_EndElement) {
            if (!stack.empty()) stack.pop_back();
        } else if ((t == XmlNodeType_Text || t == XmlNodeType_CDATA || t == XmlNodeType_Whitespace) &&
                   !stack.empty() && (stack.back()->name == L"v" || stack.back()->name == L"t")) {
            const wchar_t* text = nullptr;
            UINT length = 0;
            if (SUCCEEDED(r->GetValue(&text, &length)) && text) {
                if (length > 1024 - stack.back()->value.size()) valid = false;
                else stack.back()->value.append(text, length);
            }
        }
    }
};

inline bool Index(const std::wstring& value, size_t& out, size_t limit) {
    if (value.empty() || value.size() > 10) return false;
    out = 0;
    for (wchar_t c : value) {
        if (c < L'0' || c > L'9') return false;
        out = out * 10 + static_cast<size_t>(c - L'0');
        if (out > limit) return false;
    }
    return true;
}

inline bool Number(const std::wstring& value, double& out) {
    if (value.empty() || value.size() > 64) return false;
    std::string ascii;
    for (wchar_t c : value) {
        if (c > 127) return false;
        ascii.push_back(static_cast<char>(c));
    }
    auto result = std::from_chars(ascii.data(), ascii.data() + ascii.size(), out);
    return result.ec == std::errc{} && result.ptr == ascii.data() + ascii.size() &&
           std::isfinite(out) && std::abs(out) <= 1e100 && (!out || std::abs(out) >= 1e-100);
}

inline bool Points(const Node& source, std::vector<std::wstring>& out) {
    const auto& cache = source[L"strRef"] ? source[L"strRef"][L"strCache"] :
                        source[L"numRef"] ? source[L"numRef"][L"numCache"] :
                        source[L"strLit"] ? source[L"strLit"] : source[L"numLit"];
    if (!cache) return false;
    size_t count = 0;
    if (cache[L"ptCount"] && (!Index(cache[L"ptCount"].value, count, kMaxPoints) || !count)) return false;
    out.resize(count);
    std::vector<bool> seen(kMaxPoints);
    size_t present = 0;
    for (const auto& point : cache.children) {
        if (point.name != L"pt") continue;
        size_t i = 0;
        if (!Index(point.value, i, kMaxPoints - 1) || seen[i]) return false;
        ++present;
        seen[i] = true;
        if (out.size() <= i) out.resize(i + 1);
        out[i] = point[L"v"].value;
    }
    // Some writers count cached points, others count the full range including gaps.
    return !out.empty() && (!count || out.size() == count || present == count);
}

inline std::wstring Caption(const Node& tx) {
    if (tx[L"v"]) return tx[L"v"].value;
    if (tx[L"strRef"]) return tx[L"strRef"][L"strCache"][L"pt"][L"v"].value;
    std::wstring text;
    for (const auto& para : tx[L"rich"].children) {
        if (para.name != L"p") continue;
        if (!text.empty()) text.push_back(L' ');
        for (const auto& run : para.children)
            if ((run.name == L"r" || run.name == L"fld") && text.size() < 1024) text += run[L"t"].value;
    }
    return text;
}

enum class Kind { Column, Bar, Line, Pie };
enum class Grouping { Clustered, Stacked, Percent };

struct Scale {
    double low = std::numeric_limits<double>::infinity();
    double high = -std::numeric_limits<double>::infinity();
    double step = 0;
    int ticks = 0;
    bool percent = false, reversed = false;
    double log_base = 0, first_power = 0;
    uint32_t color = 0x374151;
    std::wstring title;

    void Include(double value) {
        low = (std::min)(low, value);
        high = (std::max)(high, value);
    }

    // Logarithmic ranges are measured in exponents. Ticks, grid lines,
    // values and point labels all use this same mapping.
    double Ratio(double value) const {
        const double coordinate = log_base ? std::log(value) / std::log(log_base) : value;
        const double fraction = (std::clamp)((coordinate - low) / (high - low), 0.0, 1.0);
        return reversed ? 1.0 - fraction : fraction;
    }

    bool Contains(double value) const {
        // FitLog requires its data to be inside the logarithmic domain.
        const double tolerance = (high - low) * 1e-12;
        return log_base || (value >= low - tolerance && value <= high + tolerance);
    }

    // Intersect the segment with explicit linear bounds. Clamping just its
    // height would change the slope and move the crossing to a category centre.
    bool ClipLine(double a, double b, float& x0, float& x1) const {
        if (Contains(a) && Contains(b)) return true;
        if (a == b || (std::max)(a, b) < low || (std::min)(a, b) > high) return false;
        const float left = x0, dx = x1 - left;
        const auto x = [&](double value) {
            const auto t = ((std::clamp)(value, low, high) - a) / (b - a);
            return left + static_cast<float>(t) * dx;
        };
        x0 = x(a);
        x1 = x(b);
        return true;
    }

    bool FitLog(const Node& axis) {
        const auto& bounds = axis[L"scaling"];
        if (low <= 0 || !Number(bounds[L"logBase"].value, log_base) || log_base < 2 || log_base > 1000)
            return false;
        if (axis[L"majorUnit"]) {
            double unit = 0;
            if (!Number(axis[L"majorUnit"].value, unit) || (unit != 1 && unit != log_base)) return false;
        }
        const double data_low = low, data_high = high;
        if (bounds[L"min"] && !Number(bounds[L"min"].value, low)) return false;
        if (bounds[L"max"] && !Number(bounds[L"max"].value, high)) return false;
        if (low <= 0 || low > data_low || high < data_high) return false;
        low = std::log(low) / std::log(log_base);
        high = std::log(high) / std::log(log_base);
        if (!bounds[L"min"]) low = std::floor(low + 1e-10);
        if (!bounds[L"max"]) high = std::ceil(high - 1e-10);
        if (high == low) {
            if (!bounds[L"max"]) high += 1;
            else if (!bounds[L"min"]) low -= 1;
        }
        first_power = std::ceil(low - 1e-10);
        const double intervals = std::floor(high + 1e-10) - first_power;
        if (intervals < 1 || intervals > 64) return false;
        step = 1;
        ticks = static_cast<int>(intervals);
        return true;
    }

    bool Fit(const Node& axis, bool normalize, bool allow_log, bool stacked_line = false) {
        if (!std::isfinite(low) || !std::isfinite(high)) return false;
        title = Caption(axis[L"title"][L"tx"]);
        percent = normalize || axis[L"numFmt"].value.find(L'%') != std::wstring::npos;
        const auto& bounds = axis[L"scaling"];
        reversed = bounds[L"orientation"].value == L"maxMin";
        if (bounds[L"logBase"]) return allow_log && FitLog(axis);
        const bool mixed = stacked_line && low < 0 && high > 0 &&
                           !bounds[L"min"] && !bounds[L"max"] && !axis[L"majorUnit"];
        if (mixed && !normalize) {
            const double padding = (high - low) * .05;
            low -= padding;
            high += padding;
        }
        low = normalize ? (low < 0 ? -1.0 : 0.0) : (std::min)(low, 0.0);
        high = normalize ? (high > 0 ? 1.0 : 0.0) : (std::max)(high, 0.0);
        if (bounds[L"min"] && !Number(bounds[L"min"].value, low)) return false;
        if (bounds[L"max"] && !Number(bounds[L"max"].value, high)) return false;
        if (high == low && high == 0) {
            if (!bounds[L"max"]) high = 1;
            else if (!bounds[L"min"]) low = -1;
        }
        if (low >= high) return false;
        if (axis[L"majorUnit"]) {
            if (!Number(axis[L"majorUnit"].value, step) || step <= 0) return false;
        } else if (normalize && high - low >= 0.25) {
            step = mixed ? 0.2 : high - low > 1.0 ? 0.5 : 0.25;
        } else {
            const double raw = (high - low) / (mixed ? 10 : 4);
            const double power = std::pow(10.0, std::floor(std::log10(raw)));
            step = power * (raw <= power ? 1 : raw <= 2 * power ? 2 : raw <= 5 * power ? 5 : 10);
        }
        if (!bounds[L"min"]) low = std::floor(low / step) * step;
        if (!bounds[L"max"]) high = std::ceil(high / step) * step;
        const double intervals = (high - low) / step;
        if (!(intervals >= 1.0 - 1e-8 && intervals <= 64.000001)) return false;
        ticks = static_cast<int>(std::floor(intervals + 1e-8));
        return true;
    }
};

struct DataLabel {
    bool value = false, category = false, percent = false;
    bool share = false, outside = false, series_name = false;
    int percent_digits = -1;

    void Apply(const Node& options) {
        const auto on = [](const Node& flag) {
            return flag.value.empty() || flag.value == L"1" || flag.value == L"true";
        };
        if (options[L"showVal"]) value = on(options[L"showVal"]);
        if (options[L"showCatName"]) category = on(options[L"showCatName"]);
        if (options[L"showPercent"]) share = on(options[L"showPercent"]);
        if (options[L"showSerName"]) series_name = on(options[L"showSerName"]);
        if (options[L"dLblPos"]) outside = options[L"dLblPos"].value == L"outEnd";
        if (options[L"numFmt"]) {
            const auto& code = options[L"numFmt"].value;
            const size_t sign = code.find(L'%');
            percent = sign != std::wstring::npos;
            percent_digits = -1;
            if (percent) {
                const size_t dot = code.find(L'.');
                percent_digits = dot < sign ? static_cast<int>((std::min)(sign - dot - 1, size_t{3})) : 0;
            }
        }
        if ((options[L"delete"] && on(options[L"delete"])) || options[L"tx"])
            value = category = share = series_name = false;
    }
};

struct Series {
    size_t order = 0, axis = 0;
    bool line = false, markers = true, named = false;
    std::wstring name;
    uint32_t color = 0;
    std::map<size_t, uint32_t> point_colors;
    std::vector<double> values, bases, raw_values;
    std::vector<bool> baseline_only;
    double sum = 0;
    DataLabel label;
    std::map<size_t, DataLabel> point_labels;
};

struct Model {
    Kind kind = Kind::Column;
    std::wstring title, legend;
    std::vector<Series> series;
    std::vector<std::wstring> categories;
    Grouping grouping = Grouping::Clustered;
    Grouping line_grouping = Grouping::Clustered;
    Scale scales[2];
    bool dual = false, span_gaps = false, reverse_categories = false;
    bool labels_top = false, labels_right = false;
    double sum = 0;
    size_t first_angle = 0, hole_size = 0, bars = 0;
    bool vary_colors = true;

    uint32_t RingColor(size_t index, size_t ring) const {
        const auto& source = series[ring];
        const auto found = source.point_colors.find(index);
        if (found != source.point_colors.end()) return found->second;
        return (!vary_colors || index == 0) ? source.color : kPalette[index % std::size(kPalette)];
    }

    uint32_t PointColor(size_t index) const { return RingColor(index, 0); }
};

// Resolve both references together. Matching category names alone cannot
// distinguish a shared value axis from a second, differently scaled one.
struct Axes {
    const Node* value[2]{};
    size_t bar = 0, line = 0;
    bool dual = false, reverse_categories = false;
    const Node* category_axis = nullptr;

    bool Resolve(const Node& area, const Node* columns, const Node* lines) {
        std::vector<size_t> bar_ids, line_ids;
        auto ids = [](const Node* plot, std::vector<size_t>& out) {
            if (!plot) return true;
            for (const auto& child : plot->children) {
                if (child.name != L"axId") continue;
                size_t id = 0;
                if (out.size() == 2 || !Index(child.value, id, UINT32_MAX)) return false;
                out.push_back(id);
            }
            std::sort(out.begin(), out.end());
            return out.empty() || (out.size() == 2 && out[0] != out[1]);
        };
        if (!ids(columns, bar_ids) || !ids(lines, line_ids)) return false;
        dual = columns && lines && bar_ids != line_ids;
        if (dual && (bar_ids.empty() || line_ids.empty())) return false;
        const auto& shared = columns ? bar_ids : line_ids;
        bool has_bar_axis = false, has_line_axis = false;
        size_t category_ids[2]{};
        for (const auto& axis : area.children) {
            if (axis.name != L"valAx") continue;
            if (!dual) {
                if (value[0]) return false;
                if (!shared.empty() && axis[L"axId"]) {
                    size_t id = 0;
                    if (!Index(axis[L"axId"].value, id, UINT32_MAX) || (id != shared[0] && id != shared[1]))
                        return false;
                }
                value[0] = &axis;
                continue;
            }
            const auto& side = axis[L"axPos"].value;
            if (side != L"l" && side != L"r") return false;
            const size_t slot = side == L"r" ? 1 : 0;
            if (value[slot]) return false;
            value[slot] = &axis;
            size_t id = 0;
            if (!Index(axis[L"axId"].value, id, UINT32_MAX)) return false;
            const bool is_bar = bar_ids[0] == id || bar_ids[1] == id;
            const bool is_line = line_ids[0] == id || line_ids[1] == id;
            if (is_bar == is_line || (is_bar ? has_bar_axis : has_line_axis)) return false;
            if (is_bar) has_bar_axis = true;
            else has_line_axis = true;
            const auto& refs = is_bar ? bar_ids : line_ids;
            const size_t category = refs[0] == id ? refs[1] : refs[0];
            category_ids[slot] = category;
            if (axis[L"crossAx"]) {
                size_t cross = 0;
                if (!Index(axis[L"crossAx"].value, cross, UINT32_MAX) || cross != category) return false;
            }
            if (is_bar) bar = slot;
            else line = slot;
        }
        if (dual && (!value[0] || !value[1] || bar == line)) return false;
        const bool distinct = dual && category_ids[0] != category_ids[1];
        if (distinct && (*value[line])[L"crossBetween"].value == L"midCat") return false;
        // Separate category axes can share one set of labels only when
        // they agree on the direction and the category band centres.
        bool found[2]{};
        for (const auto& axis : area.children) {
            if (axis.name != L"catAx") continue;
            size_t id = 0;
            if (axis[L"axId"]) {
                if (!Index(axis[L"axId"].value, id, UINT32_MAX)) return false;
                if (dual && id != category_ids[0] && id != category_ids[1]) continue;
                if (!dual && !shared.empty() && id != shared[0] && id != shared[1]) continue;
            } else if (distinct) return false;
            const size_t slot = distinct && id == category_ids[1] ? 1 : 0;
            const bool reverse = axis[L"scaling"][L"orientation"].value == L"maxMin";
            if (found[slot] || (found[1 - slot] && reverse_categories != reverse)) return false;
            reverse_categories = reverse;
            if (!slot) category_axis = &axis;
            found[slot] = true;
        }
        return !distinct || (found[0] && found[1]);
    }
};

inline bool ReadSeries(const Node& plot, Model& model, size_t axis, size_t& count,
                       std::wstring_view blanks, auto read_color) {
    const size_t begin = model.series.size();
    const bool line = plot.name == L"lineChart";
    for (const auto& ser : plot.children) {
        if (ser.name != L"ser") continue;
        if (model.series.size() >= kMaxSeries || IsCurrentRequestCancelled()) return false;
        Series series;
        series.line = line;
        if (line) {
            const auto& symbol = ser[L"marker"][L"symbol"].value;
            const auto& enabled = plot[L"marker"].value;
            series.markers = symbol.empty() ? enabled != L"0" && enabled != L"false" : symbol != L"none";
        }
        series.axis = axis;
        series.order = model.series.size();
        if (ser[L"order"] && !Index(ser[L"order"].value, series.order, 65535)) return false;
        series.name = Caption(ser[L"tx"]);
        series.named = !series.name.empty();
        if (series.name.empty()) series.name = std::to_wstring(model.series.size() + 1);
        series.color = kPalette[(begin ? model.series.size() : series.order) % std::size(kPalette)];
        if (model.hole_size && model.vary_colors) series.color = kPalette[0];
        series.label.Apply(plot[L"dLbls"]);
        series.label.Apply(ser[L"dLbls"]);
        for (const auto* scope : {&plot[L"dLbls"], &ser[L"dLbls"]}) {
            for (const auto& item : scope->children) {
                if (item.name != L"dLbl") continue;
                size_t index = 0;
                if (!Index(item[L"idx"].value, index, kMaxPoints - 1)) return false;
                auto& label = series.point_labels.try_emplace(index, series.label).first->second;
                label.Apply(item);
            }
        }
        const auto& shape = ser[L"spPr"];
        const auto& fill = line && shape[L"ln"] ? shape[L"ln"][L"solidFill"] : shape[L"solidFill"];
        read_color(fill, series.color);
        std::vector<std::wstring> data;
        if (!Points(ser[L"val"], data)) return false;
        count = (std::max)(count, data.size());
        if (ser[L"cat"]) {
            std::vector<std::wstring> labels;
            if (!Points(ser[L"cat"], labels)) return false;
            count = (std::max)(count, labels.size());
            model.categories.resize(count);
            for (size_t i = 0; i < labels.size(); ++i) {
                if (labels[i].empty()) continue;
                if (!model.categories[i].empty() && model.categories[i] != labels[i]) return false;
                model.categories[i] = std::move(labels[i]);
            }
        }
        if (count * (model.series.size() + 1) > kMaxPoints) return false;
        for (const auto& item : ser.children) {
            if (item.name != L"dPt") continue;
            size_t i = 0;
            uint32_t color = 0;
            if (!Index(item[L"idx"].value, i, kMaxPoints - 1)) return false;
            if (read_color(item[L"spPr"][L"solidFill"], color)) series.point_colors[i] = color;
        }
        for (const auto& text : data) {
            double value = 0;
            // PowerPoint carries a stacked path along the previous total at
            // an empty cell. It does not supply a data point for that series.
            const bool carry = text.empty() && line && model.line_grouping != Grouping::Clustered;
            if (carry) {
                if (series.baseline_only.empty()) series.baseline_only.resize(data.size());
                series.baseline_only[series.values.size()] = true;
            }
            if (carry || (text.empty() && blanks != L"zero") || text == L"#N/A") {
                series.values.push_back(std::numeric_limits<double>::quiet_NaN());
                continue;
            }
            if (!text.empty() && !Number(text, value)) return false;
            if (model.kind == Kind::Pie) {
                if (value < 0) return false;
                series.sum += value;
            }
            series.values.push_back(value);
        }
        if (!series.baseline_only.empty() && std::none_of(series.values.begin(), series.values.end(),
                [](double v) { return std::isfinite(v); })) series.baseline_only.clear();
        model.series.push_back(std::move(series));
    }
    if (model.series.size() == begin) return false;
    // The order attribute is local to the chart group. Draw the line group
    // after all columns even if it restarts its order at zero.
    std::sort(model.series.begin() + static_cast<std::ptrdiff_t>(begin), model.series.end(),
              [](const auto& a, const auto& b) { return a.order < b.order; });
    for (size_t i = begin + 1; i < model.series.size(); ++i)
        if (model.series[i - 1].order == model.series[i].order) return false;
    return true;
}

inline bool Stack(Model& model, size_t count) {
    auto group = [&](size_t begin, size_t end, Grouping grouping) {
        if (begin == end) return true;
        const bool stacked = grouping != Grouping::Clustered;
        const bool percent = grouping == Grouping::Percent;
        std::vector<double> running(count), negative(count), total(count);
        if (percent) {
            for (size_t j = begin; j < end; ++j) {
                for (size_t i = 0; i < count; ++i) {
                    const double value = model.series[j].values[i];
                    if (std::isfinite(value)) total[i] += std::abs(value);
                }
            }
        }
        for (size_t j = begin; j < end; ++j) {
            if (IsCurrentRequestCancelled()) return false;
            auto& series = model.series[j];
            auto& scale = model.scales[series.axis];
            if (j == begin) scale.color = series.color;
            if (stacked) series.bases.resize(count);
            if (percent && (series.label.value || !series.point_labels.empty())) series.raw_values = series.values;
            for (size_t i = 0; i < count; ++i) {
                auto& value = series.values[i];
                if (!std::isfinite(value)) {
                    if (i < series.baseline_only.size() && series.baseline_only[i]) {
                        series.bases[i] = running[i];
                        scale.Include(running[i]);
                    }
                    continue;
                }
                if (!stacked) {
                    scale.Include(value);
                    continue;
                }
                // Lines accumulate signed values in series order. Only columns
                // use independent stacks above and below zero. At an all-zero
                // category the explicit zeros remain on the zero baseline.
                if (percent && total[i] > 0) value /= total[i];
                auto& top = !series.line && value < 0 ? negative[i] : running[i];
                series.bases[i] = top;
                top += value;
                if (percent) top = (std::clamp)(top, -1.0, 1.0);
                scale.Include(top);
            }
        }
        return true;
    };
    // Columns and lines have distinct baselines even on a shared axis.
    return group(0, model.bars, model.grouping) &&
           group(model.bars, model.series.size(), model.line_grouping);
}

inline bool Parse(const Tree& tree, Model& model, auto read_color) {
    if (!tree.valid || !tree.stack.empty() || IsCurrentRequestCancelled()) return false;
    const Node& chart = tree.root[L"chart"];
    const Node& area = chart[L"plotArea"];
    const Node *bars = nullptr, *lines = nullptr, *pie = nullptr;
    for (const auto& item : area.children) {
        const auto& scale = item[L"scaling"];
        const auto& direction = scale[L"orientation"].value;
        if (!direction.empty() && direction != L"minMax" && direction != L"maxMin") return false;
        if (scale[L"logBase"] && item.name != L"valAx") return false;
        if (direction == L"maxMin" && item.name != L"valAx" && item.name != L"catAx") return false;
        if (!item.name.ends_with(L"Chart")) continue;
        const auto& grouping = item[L"grouping"].value;
        if (item.name == L"barChart" && !bars) {
            if (grouping == L"stacked") model.grouping = Grouping::Stacked;
            else if (grouping == L"percentStacked") model.grouping = Grouping::Percent;
            else if (!grouping.empty() && grouping != L"clustered") return false;
            if (item[L"barDir"].value == L"bar") model.kind = Kind::Bar;
            else if (item[L"barDir"].value != L"col") return false;
            bars = &item;
        } else if (item.name == L"lineChart" && !lines) {
            if (grouping == L"stacked") model.line_grouping = Grouping::Stacked;
            else if (grouping == L"percentStacked") model.line_grouping = Grouping::Percent;
            else if (!grouping.empty() && grouping != L"standard") return false;
            lines = &item;
        } else if ((item.name == L"pieChart" || item.name == L"doughnutChart") && !pie) {
            if (item[L"firstSliceAng"] && !Index(item[L"firstSliceAng"].value, model.first_angle, 360)) return false;
            if (item.name == L"doughnutChart") {
                model.hole_size = 50;
                if (item[L"holeSize"]) {
                    auto size = item[L"holeSize"].value;
                    if (size.ends_with(L'%')) size.pop_back();
                    if (!Index(size, model.hole_size, 90) || model.hole_size < 10) return false;
                }
            }
            const auto& vary = item[L"varyColors"].value;
            model.vary_colors = vary != L"0" && vary != L"false";
            pie = &item;
        } else return false;
    }
    if ((!bars && !lines && !pie) || (pie && (bars || lines)) || (bars && lines && model.kind == Kind::Bar))
        return false;
    if (pie) model.kind = Kind::Pie;
    else if (!bars) model.kind = Kind::Line;
    Axes axes;
    if (!axes.Resolve(area, bars, lines)) return false;
    model.dual = axes.dual;
    model.reverse_categories = axes.reverse_categories;
    const Node* x = model.kind == Kind::Bar ? axes.value[0] : axes.category_axis;
    const Node* y = model.kind == Kind::Bar ? axes.category_axis : axes.value[0];
    model.labels_top = x && (*x)[L"axPos"].value == L"t";
    model.labels_right = !model.dual && y && (*y)[L"axPos"].value == L"r";
    model.title = Caption(chart[L"title"][L"tx"]);
    if (chart[L"legend"]) {
        model.legend = chart[L"legend"][L"legendPos"].value;
        if (model.legend.empty()) model.legend = L"r";
    }
    const auto& blanks = chart[L"dispBlanksAs"].value;
    if (!blanks.empty() && blanks != L"zero" && blanks != L"span" && blanks != L"gap") return false;
    model.span_gaps = blanks == L"span";
    size_t count = 0;
    if (bars && !ReadSeries(*bars, model, axes.bar, count, blanks, read_color)) return false;
    model.bars = model.series.size();
    if (lines && !ReadSeries(*lines, model, axes.line, count, blanks, read_color)) return false;
    if (pie && !ReadSeries(*pie, model, 0, count, blanks, read_color)) return false;
    if (model.categories.empty()) {
        for (size_t i = 0; i < count; ++i) model.categories.push_back(std::to_wstring(i + 1));
    } else model.categories.resize(count);
    for (auto& series : model.series) {
        if (!series.point_colors.empty() && series.point_colors.rbegin()->first >= count) return false;
        // A shorter source range ends here, even if blank cells within it are treated as zero.
        series.values.resize(count, std::numeric_limits<double>::quiet_NaN());
    }
    if (pie) {
        if (!model.hole_size && model.series.size() != 1) return false;
        model.sum = model.series.front().sum;
        return std::all_of(model.series.begin(), model.series.end(),
                           [](const Series& s) { return s.sum > 0 && std::isfinite(s.sum); });
    }
    if (!Stack(model, count)) return false;
    const Node empty;
    for (size_t i = 0; i < (model.dual ? 2u : 1u); ++i) {
        // A shared axis may carry raw values and percentages. Keep both
        // groups in their own units and apply the axis's explicit number format.
        const bool normalized = (!bars || i != axes.bar || model.grouping == Grouping::Percent) &&
                                (!lines || i != axes.line || model.line_grouping == Grouping::Percent);
        const bool line_only = model.line_grouping == Grouping::Clustered &&
                               (model.kind == Kind::Line || (model.dual && i == axes.line));
        const bool stacked_line = lines && i == axes.line && model.line_grouping != Grouping::Clustered;
        if (!model.scales[i].Fit(axes.value[i] ? *axes.value[i] : empty, normalized, line_only, stacked_line))
            return false;
    }
    return true;
}

inline std::wstring TickText(double value) {
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general, 4);
    std::wstring text;
    for (const char* c = buffer; c != result.ptr; ++c) text.push_back(static_cast<wchar_t>(*c));
    return text;
}

inline std::wstring PieCaption(const DataLabel& label, const std::wstring& category, double value, double sum,
                               bool narrow) {
    std::wstring text = label.category ? category : std::wstring{};
    if (!label.value && !label.share) return text;
    if (!text.empty()) text.push_back(L'\n');
    const auto percentage = [&](double fraction) {
        if (label.percent_digits < 0) return TickText(fraction * 100) + L"%";
        char buffer[48];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), fraction * 100,
                                          std::chars_format::fixed, label.percent_digits);
        if (result.ec != std::errc{}) return TickText(fraction * 100) + L"%";
        std::wstring digits;
        for (const char* c = buffer; c != result.ptr; ++c) digits.push_back(static_cast<wchar_t>(*c));
        return digits + L"%";
    };
    if (label.value) text += label.percent && !label.share ? percentage(value) : TickText(value);
    if (label.share) {
        if (label.value) text += narrow ? L"\n" : L" (";
        text += percentage(value / sum);
        if (label.value && !narrow) text.push_back(L')');
    }
    return text;
}

class Painter {
    ID2D1RenderTarget* rt;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> normal, heading;
    float font = 0;

    ID2D1SolidColorBrush* Ink(uint32_t rgb) const {
        brush->SetColor(D2D1::ColorF(rgb));
        return brush.Get();
    }

    void Label(const std::wstring& text, D2D1_RECT_F box, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_CENTER,
               bool title = false, uint32_t rgb = 0x374151) const {
        if (text.empty() || box.right <= box.left || box.bottom <= box.top) return;
        auto* format = title ? heading.Get() : normal.Get();
        format->SetTextAlignment(align);
        rt->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format, box, Ink(rgb), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    void Legend(const Model& m, D2D1_RECT_F& area) const {
        const bool pie = m.kind == Kind::Pie;
        const size_t count = pie ? m.categories.size() : m.series.size();
        const bool side = m.legend == L"r" || m.legend == L"l" || m.legend == L"tr";
        const float width = area.right - area.left, height = area.bottom - area.top;
        const float count_f = static_cast<float>(count);
        const float line = font * 1.65f;
        const size_t rows = static_cast<size_t>((std::clamp)((side ? height : height * 0.28f) / line, 1.0f, count_f));
        const size_t cols = (count + rows - 1) / rows;
        const float cell = side ? (std::min)(12.0f * font, width * 0.32f / static_cast<float>(cols)) :
                           (std::min)(width / count_f > 8 * font ? width / count_f : 8 * font,
                                      width / static_cast<float>(cols));
        const size_t across = side ? cols : static_cast<size_t>((std::clamp)(width / cell + 0.01f, 1.0f, count_f));
        const size_t down = side ? rows : (count + across - 1) / across;
        const float extent = side ? cell * static_cast<float>(across) : line * static_cast<float>(down);
        const float x = side ? (m.legend == L"l" ? area.left : area.right - extent) :
                        area.left + (width - cell * static_cast<float>(across)) * 0.5f;
        const float y = side ? area.top + (height - line * static_cast<float>(down)) * 0.5f :
                        m.legend == L"t" ? area.top : area.bottom - extent;
        if (cell <= 1.6f * font) return;
        const bool stacked_line = m.kind == Kind::Line && m.line_grouping != Grouping::Clustered;
        for (size_t pos = 0; pos < count; ++pos) {
            const size_t i = side && stacked_line ? count - 1 - pos : pos;
            const float left = x + cell * static_cast<float>(side ? pos / rows : pos % across);
            const float top = y + line * static_cast<float>(side ? pos % rows : pos / across);
            const auto& name = pie ? m.categories[i] : m.series[i].name;
            const uint32_t color = pie ? m.PointColor(i) : m.series[i].color;
            if (pie && m.series.size() > 1) {
                // A category may have a different explicit color on each ring.
                const float step = font / static_cast<float>(m.series.size());
                for (size_t ring = 0; ring < m.series.size(); ++ring) {
                    const float x0 = left + step * static_cast<float>(ring);
                    rt->FillRectangle(D2D1::RectF(x0, top + .45f * font, x0 + step, top + 1.25f * font),
                                      Ink(m.RingColor(i, ring)));
                }
            } else if (!pie && m.series[i].line) {
                const float mid = top + 0.85f * font;
                rt->DrawLine(D2D1::Point2F(left, mid), D2D1::Point2F(left + font, mid), Ink(color), 0.15f * font);
                if (m.series[i].markers)
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(left + 0.5f * font, mid), 0.2f * font, 0.2f * font),
                                    Ink(color));
            } else {
                rt->FillRectangle(D2D1::RectF(left, top + 0.45f * font, left + 0.8f * font, top + 1.25f * font),
                                  Ink(color));
            }
            Label(name, D2D1::RectF(left + 1.15f * font, top, left + cell - 0.25f * font, top + line),
                  DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (side && m.legend == L"l") area.left += extent;
        else if (side) area.right -= extent;
        else if (m.legend == L"t") area.top += extent;
        else area.bottom -= extent;
    }

    bool Pie(IDWriteFactory* dw, const Model& m, const D2D1_RECT_F& box) const {
        const auto center = D2D1::Point2F((box.left + box.right) / 2, (box.top + box.bottom) / 2);
        const float width = box.right - box.left, height = box.bottom - box.top;
        const float hole = static_cast<float>(m.hole_size) / 100.0f;
        float radius = (std::min)(width, height) * 0.47f;
        constexpr double tau = 6.283185307179586;
        const double start = (static_cast<double>(m.first_angle) / 360.0 - 0.25) * tau;
        const bool multiple = m.series.size() > 1;
        const float band = (1 - hole) / static_cast<float>(m.series.size());
        struct SliceLabel {
            std::wstring text;
            float x, y, width, height, clearance, middle;
            double share;
            uint32_t color;
            bool external;
        };
        std::vector<SliceLabel> labels;
        auto fits = [&](const SliceLabel& label) {
            // A disk enclosing the text must fit between the two radii and
            // the bounding rays. Adjacent slices can then never share text.
            const float reach = 0.5f * std::hypot(label.width, label.height);
            return !label.external && reach <= radius * label.clearance;
        };

        float rail = 0;
        bool needs_rails = false;
        for (size_t ring = 0; ring < m.series.size(); ++ring) {
            const auto& series = m.series[ring];
            const float middle = hole > 0 ? hole + band * (static_cast<float>(ring) + .5f) : .59f;
            double angle = start;
            for (size_t i = 0; i < m.categories.size() && labels.size() < 256; ++i) {
                if (IsCurrentRequestCancelled()) return false;
                const double value = series.values[i];
                if (!(value > 0)) continue;
                const double share = value / series.sum;
                const double mid = angle + share * tau / 2;
                angle += share * tau;
                const auto point = series.point_labels.find(i);
                const auto& options = point == series.point_labels.end() ? series.label : point->second;
                if (!options.category && !options.value && !options.share && !options.series_name) continue;
                auto text = PieCaption(options, m.categories[i], value, series.sum, width < 30 * font);
                if (options.series_name || multiple) {
                    const auto join = options.category ? L" · " : L"\n";
                    text = text.empty() ? series.name : series.name + join + text;
                }
                if (text.empty()) continue;
                ComPtr<IDWriteTextLayout> layout;
                DWRITE_TEXT_METRICS metrics{};
                if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), normal.Get(),
                                                width, height, &layout)) || FAILED(layout->GetMetrics(&metrics))) continue;
                const float angular = share >= 0.5 ? middle : middle * static_cast<float>(std::sin(share * tau / 2));
                const float clearance = (std::min)(hole > 0 ? band * .5f : 1 - middle, angular);
                labels.push_back({std::move(text), static_cast<float>(std::cos(mid)), static_cast<float>(std::sin(mid)),
                                  metrics.width + 0.5f * font, metrics.height + 0.3f * font, clearance, middle, share,
                                  m.RingColor(i, ring), options.outside});
                if (!fits(labels.back())) needs_rails = true;
                rail = (std::max)(rail, labels.back().width + 1.6f * font);
            }
        }
        if (needs_rails) radius = (std::min)(radius, width / 2 - (std::min)(rail, width * 0.27f));
        const auto point_at = [&](double a, float r) {
            return D2D1::Point2F(center.x + r * static_cast<float>(std::cos(a)),
                                  center.y + r * static_cast<float>(std::sin(a)));
        };
        ComPtr<ID2D1Factory> factory;
        rt->GetFactory(&factory);
        // In a doughnut the first series is the innermost ring. Reset the
        // angle and the denominator per series, not per chart.
        for (size_t ring = 0; ring < m.series.size(); ++ring) {
            const auto& series = m.series[ring];
            const float inner = radius * (hole + band * static_cast<float>(ring));
            const float outer = ring + 1 == m.series.size() ? radius : inner + band * radius;
            double angle = start;
            for (size_t i = 0; i < m.categories.size(); ++i) {
                if (IsCurrentRequestCancelled()) return false;
                const double value = series.values[i];
                if (!(value > 0)) continue;
                const double fraction = value / series.sum;
                if (fraction >= 1.0) {
                    if (inner > 0) {
                        const float mid = (outer + inner) / 2;
                        rt->DrawEllipse(D2D1::Ellipse(center, mid, mid), Ink(m.RingColor(i, ring)), outer - inner);
                    } else rt->FillEllipse(D2D1::Ellipse(center, outer, outer), Ink(m.RingColor(i, ring)));
                    break;
                }
                ComPtr<ID2D1PathGeometry> path;
                ComPtr<ID2D1GeometrySink> sink;
                if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return false;
                const auto arc = fraction > 0.5 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
                const double end = angle + tau * fraction;
                sink->BeginFigure(point_at(angle, inner), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(point_at(angle, outer));
                sink->AddArc(D2D1::ArcSegment(point_at(end, outer), D2D1::SizeF(outer, outer), 0,
                                              D2D1_SWEEP_DIRECTION_CLOCKWISE, arc));
                if (inner > 0) {
                    sink->AddLine(point_at(end, inner));
                    sink->AddArc(D2D1::ArcSegment(point_at(angle, inner), D2D1::SizeF(inner, inner), 0,
                                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, arc));
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if (FAILED(sink->Close())) return false;
                rt->FillGeometry(path.Get(), Ink(m.RingColor(i, ring)));
                angle = end;
            }
        }

        if (multiple) {
            // Adjacent rings can have identical category colors and proportions.
            const float stroke = (std::min)(font * .07f, radius * band * .12f);
            for (size_t ring = 1; ring < m.series.size(); ++ring) {
                const float r = radius * (hole + band * static_cast<float>(ring));
                rt->DrawEllipse(D2D1::Ellipse(center, r, r), Ink(0xFFFFFF), stroke);
            }
        }
        std::vector<const SliceLabel*> sides[2];
        for (const auto& label : labels) {
            if (!fits(label)) {
                sides[label.x < 0 ? 0 : 1].push_back(&label);
                continue;
            }
            const float x = center.x + label.middle * radius * label.x;
            const float y = center.y + label.middle * radius * label.y;
            const auto linear = [](uint32_t channel) {
                const double v = (channel & 255u) / 255.0;
                return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            };
            const double luminance = 0.2126 * linear(label.color >> 16) + 0.7152 * linear(label.color >> 8) +
                                     0.0722 * linear(label.color);
            Label(label.text, D2D1::RectF(x - label.width / 2, y - label.height / 2,
                                         x + label.width / 2, y + label.height / 2),
                  DWRITE_TEXT_ALIGNMENT_CENTER, false, luminance < 0.179 ? 0xFFFFFF : 0x000000);
        }

        // Keep text outside thin slices, preserving vertical order so the
        // leaders never cross. Reserve space for the largest slices first.
        for (size_t side = 0; side < 2; ++side) {
            auto& items = sides[side];
            std::stable_sort(items.begin(), items.end(), [](auto a, auto b) { return a->share > b->share; });
            float remaining = 0;
            size_t kept = 0;
            for (const auto* item : items) {
                if (remaining + item->height > height) continue;
                remaining += item->height;
                items[kept++] = item;
            }
            items.resize(kept);
            std::sort(items.begin(), items.end(), [](auto a, auto b) { return a->y < b->y; });
            float cursor = box.top;
            const float sign = side ? 1.0f : -1.0f;
            const float bend = center.x + sign * (radius + 0.3f * font);
            const float edge = bend + sign * 0.9f * font;
            for (const auto* label : items) {
                if (IsCurrentRequestCancelled()) return false;
                const float y = center.y + radius * label->y;
                const float limit = (std::max)(cursor, box.bottom - remaining);
                const float top = (std::clamp)(y - label->height / 2, cursor, limit);
                const auto joint = D2D1::Point2F(bend, y);
                const auto end = D2D1::Point2F(edge, top + label->height / 2);
                if (multiple) {
                    // A leader to an inner slice would cross unrelated rings.
                    // Pair the series-qualified label with its exact slice color.
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(end.x - sign * .4f * font, end.y),
                                                   .32f * font, .32f * font), Ink(label->color));
                } else {
                    rt->DrawLine(D2D1::Point2F(center.x + radius * label->x, y), joint, Ink(0x788698), font * 0.07f);
                    rt->DrawLine(joint, end, Ink(0x788698), font * 0.07f);
                }
                cursor = top + label->height;
                remaining -= label->height;
                const float at = edge + sign * 0.25f * font;
                Label(label->text, D2D1::RectF(side ? at : box.left, top, side ? box.right : at, cursor),
                      side ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }
        return true;
    }

    bool Cartesian(IDWriteFactory* dw, const Model& m, D2D1_RECT_F area) const {
        const bool horizontal = m.kind == Kind::Bar;
        const float left = area.left, right = area.right;
        const float margin = (std::min)(5.0f * font, (right - left) * 0.25f);
        const float side = horizontal ? (std::min)(8.0f * font, (right - left) * 0.25f) : margin;
        const float spare = (horizontal ? 2.5f : 0.4f) * font;
        area.left += m.labels_right ? spare : side;
        area.right -= m.dual || m.labels_right ? side : spare;
        const bool titles = !m.scales[0].title.empty() || (m.dual && !m.scales[1].title.empty());
        area.top += (titles ? 2.6f : 1.0f) * font;
        const float title_bottom = area.top - font;
        if (m.labels_top) area.top += 1.8f * font;
        else area.bottom -= 1.8f * font;
        const float label_top = m.labels_top ? area.top - 1.6f * font : area.bottom;
        const float width = area.right - area.left, height = area.bottom - area.top;
        if (width <= 0 || height <= 0) return false;
        const auto position = [&](const Scale& axis, double value) {
            const double ratio = axis.Ratio(value);
            return horizontal ? area.left + static_cast<float>(ratio) * width :
                                area.bottom - static_cast<float>(ratio) * height;
        };
        for (size_t index = 0; index < (m.dual ? 2u : 1u); ++index) {
            const auto& axis = m.scales[index];
            const bool secondary = index != 0;
            const bool on_right = secondary || m.labels_right;
            const uint32_t color = m.dual ? axis.color : 0x374151;
            const uint32_t ink = m.dual ? color - ((color & 0xFCFCFCu) >> 2) : color;
            if (titles) {
                const float mid = (left + right) * 0.5f;
                Label(axis.title, D2D1::RectF(secondary ? mid : left, title_bottom - 1.6f * font,
                                             m.dual && !secondary ? mid : right, title_bottom),
                      secondary ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING, false, ink);
            }
            if (m.dual) {
                const float x = secondary ? area.right : area.left;
                rt->DrawLine(D2D1::Point2F(x, area.top), D2D1::Point2F(x, area.bottom), Ink(color), font * 0.1f);
            }
            const float spacing = (horizontal ? width : height) * static_cast<float>(axis.step / (axis.high - axis.low));
            const int stride = (std::max)(1, static_cast<int>(std::ceil((horizontal ? 3.0f : 1.4f) * font / spacing)));
            const int origin = !axis.log_base && axis.low <= 0 && axis.high >= 0 ?
                static_cast<int>(std::round(-axis.low / axis.step)) : 0;
            for (int tick = 0; tick <= axis.ticks; ++tick) {
                double value = axis.log_base ? std::pow(axis.log_base, axis.first_power + tick) :
                                               axis.low + tick * axis.step;
                if (!axis.log_base && std::abs(value) < 1e-9 * axis.step) value = 0;
                const float at = position(axis, value);
                if (!secondary) {
                    const auto a = horizontal ? D2D1::Point2F(at, area.top) : D2D1::Point2F(area.left, at);
                    const auto b = horizontal ? D2D1::Point2F(at, area.bottom) : D2D1::Point2F(area.right, at);
                    rt->DrawLine(a, b, Ink(value != 0 ? 0xD8DEE6 : 0x8290A4), font * (value != 0 ? 0.06f : 0.1f));
                }
                if ((tick - origin) % stride) continue;
                const auto label = axis.percent ? TickText(value * 100) + L"%" : TickText(value);
                if (horizontal) {
                    const float half = (std::min)(2.5f * font, spacing * static_cast<float>(stride) * 0.5f);
                    Label(label, D2D1::RectF(at - half, label_top, at + half, label_top + 1.6f * font));
                } else {
                    Label(label, D2D1::RectF(on_right ? area.right + 0.4f * font : left, at - 0.68f * font,
                                             on_right ? right : area.left - 0.4f * font, at + 0.68f * font),
                          on_right ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_TRAILING, false, ink);
                }
            }
        }
        const size_t count = m.categories.size();
        const float slot = (horizontal ? height : width) / static_cast<float>(count);
        const float cluster = 0.72f * slot;
        const bool stacked = m.grouping != Grouping::Clustered;
        const float bar = stacked || !m.bars ? cluster : cluster / static_cast<float>(m.bars);
        const auto category = [&](size_t i) {
            const size_t band = m.reverse_categories ? count - 1 - i : i;
            const float offset = slot * (static_cast<float>(band) + 0.5f);
            return horizontal ? area.bottom - offset : area.left + offset;
        };
        size_t skip = (std::max)(size_t{1}, static_cast<size_t>(std::ceil((horizontal ? 1.4f : 3.5f) * font / slot)));
        // Short labels such as Q1..Q4 can fit even when the default tick stride
        // would omit half of them. Measure the actual font before thinning.
        if (!horizontal && skip > 1 && count <= 64 && slot >= font * .75f) {
            const auto fits = [&](const std::wstring& text) {
                if (text.empty()) return true;
                if (text.size() > 32 || IsCurrentRequestCancelled()) return false;
                ComPtr<IDWriteTextLayout> layout;
                DWRITE_TEXT_METRICS metrics{};
                return SUCCEEDED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                 normal.Get(), 1024.f * font, 2.f * font, &layout)) &&
                       SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.lineCount == 1 &&
                       metrics.widthIncludingTrailingWhitespace + font * .3f <= slot * .98f;
            };
            if (std::all_of(m.categories.begin(), m.categories.end(), fits)) skip = 1;
        }
        for (size_t i = 0; i < count; i += skip) {
            const float at = category(i);
            if (horizontal) {
                Label(m.categories[i], D2D1::RectF(m.labels_right ? area.right + font * 0.4f : left,
                      at - font * 0.68f, m.labels_right ? right : area.left - font * 0.4f, at + font * 0.68f),
                      m.labels_right ? DWRITE_TEXT_ALIGNMENT_LEADING : DWRITE_TEXT_ALIGNMENT_TRAILING);
            } else {
                const float half = slot * static_cast<float>(skip) * 0.49f;
                Label(m.categories[i], D2D1::RectF((std::max)(area.left, at - half), label_top,
                                                   (std::min)(area.right, at + half), label_top + 1.6f * font));
            }
        }
        struct Annotation { D2D1_RECT_F box; std::wstring text; uint32_t ink; };
        std::vector<Annotation> labels;
        struct Stroke {
            D2D1_POINT_2F a, b;
            size_t series, point;

            bool Intersects(float x, float y, float half_w, float half_h) const {
                if ((a.x < x - half_w && b.x < x - half_w) || (a.x > x + half_w && b.x > x + half_w) ||
                    (a.y < y - half_h && b.y < y - half_h) || (a.y > y + half_h && b.y > y + half_h)) return false;
                // After the box axes, the only remaining separating axis is the
                // segment normal. A zero-length segment represents a lone marker.
                const float dx = b.x - a.x, dy = b.y - a.y;
                return std::abs(dx * (y - a.y) - dy * (x - a.x)) <=
                       std::abs(dx) * half_h + std::abs(dy) * half_w;
            }
        };
        const bool has_labels = std::any_of(m.series.begin(), m.series.end(), [](const Series& s) {
            return s.label.value || s.label.category || (s.named && s.label.series_name) || !s.point_labels.empty();
        });
        struct BarLabel { size_t series, point; float at, end, from; uint32_t rgb; };
        std::vector<BarLabel> bars;
        std::vector<Stroke> strokes;
        size_t measures_left = 256;
        size_t checks_left = kMaxPoints * kMaxPoints;
        auto annotate = [&](const Series& series, size_t i, float at, float end, float from, uint32_t rgb) {
            if (labels.size() >= 256) return;
            const auto point = series.point_labels.find(i);
            const auto& options = point == series.point_labels.end() ? series.label : point->second;
            const bool named = options.series_name && series.named;
            if (!options.value && !options.category && !named) return;
            std::wstring text = named ? series.name : std::wstring{};
            if (options.category && !m.categories[i].empty()) {
                if (!text.empty()) text.push_back(L' ');
                text += m.categories[i];
            }
            if (options.value) {
                if (!text.empty()) text.push_back(L' ');
                const double raw = series.raw_values.empty() ? series.values[i] : series.raw_values[i];
                text += options.percent ? TickText(raw * 100) + L"%" : TickText(raw);
            }
            if (text.empty() || text.size() > 32) return;
            float w = 0.3f * font;
            for (wchar_t c : text) w += (c < 128 ? 0.7f : 1.05f) * font;
            float h = 1.45f * font;
            // The conservative ASCII estimate often rejects a series name
            // and value that actually fit side by side in a clustered column.
            if (!series.line && !horizontal && w > bar) {
                auto measure = [&] {
                    if (!measures_left || IsCurrentRequestCancelled()) return false;
                    --measures_left;
                    ComPtr<IDWriteTextLayout> layout;
                    DWRITE_TEXT_METRICS metrics{};
                    if (FAILED(dw->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                               normal.Get(), 64 * font, 4 * font, &layout)) ||
                        FAILED(layout->GetMetrics(&metrics))) return false;
                    w = metrics.width + .3f * font;
                    h = (std::max)(h, metrics.height + .1f * font);
                    return w <= bar;
                };
                if (!measure()) {
                    if (!named || text.size() <= series.name.size()) return;
                    text[series.name.size()] = L'\n';
                    if (!measure()) return;
                }
            }
            const float x = horizontal ? end : at, y = horizontal ? at : end;
            uint32_t ink = 0x273649;
            auto place = [&](float cx, float cy) {
                const auto rect = D2D1::RectF(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2);
                if (rect.left < area.left || rect.right > area.right || rect.top < area.top ||
                    rect.bottom > area.bottom) return false;
                for (const auto& prev : labels)
                    if (prev.box.left < rect.right && prev.box.right > rect.left &&
                        prev.box.top < rect.bottom && prev.box.bottom > rect.top) return false;
                if (!strokes.empty()) {
                    const float pad = 0.38f * font;
                    for (const auto& stroke : strokes) {
                        if (!checks_left) return false;
                        --checks_left;
                        if (stroke.Intersects(cx, cy, w / 2 + pad, h / 2 + pad)) return false;
                    }
                }
                labels.push_back({rect, std::move(text), ink});
                return true;
            };
            if (series.line) {
                if (w >= width || !checks_left) return;
                const float lo = area.left + w / 2, hi = area.right - w / 2;
                for (float dy : {-1.4f, 1.4f, -2.7f, 2.7f}) {
                    for (float dx : {0.0f, -w / 2, w / 2}) {
                        if (place((std::clamp)(x + dx, lo, hi), y + dy * font)) return;
                    }
                }
            } else {
                const float extent = std::abs(end - from);
                const float needed = horizontal ? w : h;
                if ((horizontal ? h : w) > bar) return;
                const float outside = end + (end > from ? 1.0f : -1.0f) * (needed * 0.5f + font * 0.2f);
                const auto along = [&](float pos) { return horizontal ? place(pos, at) : place(at, pos); };
                if (!stacked && along(outside)) return;
                if (extent < needed) return;
                if (3 * (rgb >> 16) + 6 * ((rgb >> 8) & 255u) + (rgb & 255u) < 1450u) ink = 0xFFFFFF;
                along((from + end) * 0.5f);
            }
        };
        for (size_t j = 0; j < m.series.size(); ++j) {
            const auto& series = m.series[j];
            const auto& axis = m.scales[series.axis];
            bool connected = false;
            double previous = 0;
            D2D1_POINT_2F prev{};
            for (size_t i = 0; i < count; ++i) {
                if ((i % 64) == 0 && IsCurrentRequestCancelled()) return false;
                const bool carry = i < series.baseline_only.size() && series.baseline_only[i];
                const double value = carry ? 0.0 : series.values[i];
                if (!std::isfinite(value)) {
                    if (!m.span_gaps) connected = false;
                    continue;
                }
                const double base = series.bases.empty() ? 0.0 : series.bases[i];
                const double top = base + value;
                const float at = category(i), end = position(axis, top);
                const auto item = series.point_colors.find(i);
                const uint32_t rgb = item == series.point_colors.end() ? series.color : item->second;
                if (series.line) {
                    const auto current = D2D1::Point2F(at, end);
                    const bool point = !carry && axis.Contains(top);
                    auto a = prev, b = current;
                    const bool segment = connected && axis.ClipLine(previous, top, a.x, b.x);
                    if (segment) rt->DrawLine(a, b, Ink(series.color), font * 0.18f);
                    if (point && series.markers && (slot >= font * 0.5f || !connected))
                        rt->FillEllipse(D2D1::Ellipse(current, font * 0.23f, font * 0.23f), Ink(rgb));
                    if (has_labels && (segment || point))
                        strokes.push_back({segment ? a : current, segment ? b : current, j, point ? i : count});
                    previous = top;
                    prev = current;
                    connected = true;
                } else {
                    const float start = at - cluster / 2 + (stacked ? 0.0f : static_cast<float>(j) * bar);
                    const float from = position(axis, base);
                    const float a = (std::min)(from, end), b = (std::max)(from, end);
                    if (value != 0)
                        rt->FillRectangle(horizontal ? D2D1::RectF(a, start, b, start + bar) :
                                                       D2D1::RectF(start, a, start + bar, b), Ink(rgb));
                    if (has_labels && axis.Contains(top) && (a < b || value == 0))
                        bars.push_back({j, i, start + bar * 0.5f, end, from, rgb});
                }
            }
        }
        // A line in a combination chart can cross a column's outside label.
        // Keep the original label order but wait until all strokes are known.
        for (const auto& b : bars) {
            if (IsCurrentRequestCancelled()) return false;
            if (labels.size() >= 256) break;
            annotate(m.series[b.series], b.point, b.at, b.end, b.from, b.rgb);
        }
        for (const auto& stroke : strokes) {
            if (IsCurrentRequestCancelled()) return false;
            if (!checks_left || labels.size() >= 256) break;
            if (stroke.point == count) continue;
            const auto& series = m.series[stroke.series];
            annotate(series, stroke.point, stroke.b.x, stroke.b.y, stroke.b.y, series.color);
        }
        for (const auto& label : labels) {
            if (IsCurrentRequestCancelled()) return false;
            Label(label.text, label.box, DWRITE_TEXT_ALIGNMENT_CENTER, false, label.ink);
        }
        return true;
    }

public:
    explicit Painter(ID2D1RenderTarget* target) : rt(target) {}

    bool Draw(IDWriteFactory* dw, const Model& model, D2D1_RECT_F box, float unit) {
        const float width = box.right - box.left, height = box.bottom - box.top;
        if (!dw || !std::isfinite(width) || !std::isfinite(height) || width < 12 || height < 12) return false;
        font = (std::min)({14 * unit, width / 19, height / 13});
        auto make_format = [&](bool title, IDWriteTextFormat** out) {
            if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                    title ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    title ? 1.35f * font : font, L"zh-cn", out))) return false;
            (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(*out, &ellipsis))) {
                const DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                (*out)->SetTrimming(&trim, ellipsis.Get());
            }
            return true;
        };
        if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &brush)) ||
            !make_format(false, &normal) || !make_format(true, &heading)) return false;
        rt->PushAxisAlignedClip(box, D2D1_ANTIALIAS_MODE_ALIASED);
        rt->FillRectangle(box, brush.Get());
        box.left += font; box.right -= font;
        box.top += font * 0.5f; box.bottom -= font * 0.5f;
        if (!model.title.empty()) {
            Label(model.title, D2D1::RectF(box.left, box.top, box.right, box.top + 2 * font),
                  DWRITE_TEXT_ALIGNMENT_CENTER, true);
            box.top += 2.2f * font;
        }
        if (!model.legend.empty()) Legend(model, box);
        const bool ok = model.kind == Kind::Pie ? Pie(dw, model, box) : Cartesian(dw, model, box);
        rt->PopAxisAlignedClip();
        return ok;
    }
};

} // namespace pulse::preview::presentation_chart
