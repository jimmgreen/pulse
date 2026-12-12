#pragma once

#include "request_cancel.h"
#include <algorithm>
#include <charconv>
#include <cmath>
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
    for (const auto& point : cache.children) {
        if (point.name != L"pt") continue;
        size_t i = 0;
        if (!Index(point.value, i, kMaxPoints - 1) || seen[i] || (count && i >= count)) return false;
        seen[i] = true;
        if (out.size() <= i) out.resize(i + 1);
        out[i] = point[L"v"].value;
    }
    return !out.empty();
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
struct Series {
    size_t order = 0;
    std::wstring name;
    uint32_t color = 0;
    std::map<size_t, uint32_t> point_colors;
    std::vector<double> values;
};
struct Model {
    Kind kind = Kind::Column;
    std::wstring title, legend;
    std::vector<Series> series;
    std::vector<std::wstring> categories;
    double low = 0, high = 0, sum = 0;
    size_t first_angle = 0;

    uint32_t PointColor(size_t index) const {
        const auto& first = series.front();
        const auto found = first.point_colors.find(index);
        if (found != first.point_colors.end()) return found->second;
        return index == 0 ? first.color : kPalette[index % std::size(kPalette)];
    }
};

inline bool Parse(const Tree& tree, Model& model, auto read_color) {
    if (!tree.valid || !tree.stack.empty()) return false;
    const Node& chart = tree.root[L"chart"];
    const Node& area = chart[L"plotArea"];
    const Node* plot = nullptr;
    for (const auto& item : area.children) {
        if (item[L"scaling"][L"logBase"] || item[L"scaling"][L"orientation"].value == L"maxMin")
            return false;
        if (!item.name.ends_with(L"Chart")) continue;
        if (plot) return false; // Combination charts need separate axes and grouping semantics.
        const auto& grouping = item[L"grouping"].value;
        if (item.name == L"barChart") {
            if (!grouping.empty() && grouping != L"clustered") return false;
            if (item[L"barDir"].value == L"bar") model.kind = Kind::Bar;
            else if (item[L"barDir"].value != L"col") return false;
        } else if (item.name == L"lineChart") {
            if (!grouping.empty() && grouping != L"standard") return false;
            model.kind = Kind::Line;
        } else if (item.name == L"pieChart") {
            model.kind = Kind::Pie;
            if (item[L"firstSliceAng"] && !Index(item[L"firstSliceAng"].value, model.first_angle, 360)) return false;
        } else return false;
        plot = &item;
    }
    if (!plot) return false;
    model.title = Caption(chart[L"title"][L"tx"]);
    if (chart[L"legend"]) {
        model.legend = chart[L"legend"][L"legendPos"].value;
        if (model.legend.empty()) model.legend = L"r";
    }
    size_t count = 0;
    bool has_number = false;
    for (const auto& ser : plot->children) {
        if (ser.name != L"ser") continue;
        if (model.series.size() >= kMaxSeries || IsCurrentRequestCancelled()) return false;
        Series series;
        series.order = model.series.size();
        if (ser[L"order"] && !Index(ser[L"order"].value, series.order, 65535)) return false;
        series.name = Caption(ser[L"tx"]);
        if (series.name.empty()) series.name = std::to_wstring(series.order + 1);
        series.color = kPalette[series.order % std::size(kPalette)];
        const auto& shape = ser[L"spPr"];
        const auto& fill = model.kind == Kind::Line && shape[L"ln"] ? shape[L"ln"][L"solidFill"] : shape[L"solidFill"];
        read_color(fill, series.color);
        std::vector<std::wstring> data;
        if (!Points(ser[L"val"], data) || (count && count != data.size())) return false;
        count = data.size();
        if (count * (model.series.size() + 1) > kMaxPoints) return false;
        if (ser[L"cat"]) {
            std::vector<std::wstring> labels;
            if (!Points(ser[L"cat"], labels) || labels.size() != count ||
                (!model.categories.empty() && model.categories != labels)) return false;
            model.categories = std::move(labels);
        }
        for (const auto& item : ser.children) {
            if (item.name != L"dPt") continue;
            size_t i = 0;
            uint32_t color = 0;
            if (!Index(item[L"idx"].value, i, count - 1)) return false;
            if (read_color(item[L"spPr"][L"solidFill"], color)) series.point_colors[i] = color;
        }
        const auto& blanks = chart[L"dispBlanksAs"].value;
        for (const auto& text : data) {
            double value = 0;
            if (text.empty() && blanks != L"zero") {
                if (!blanks.empty() && blanks != L"gap") return false;
                series.values.push_back(std::numeric_limits<double>::quiet_NaN());
                continue;
            }
            if (!text.empty() && !Number(text, value)) return false;
            if (model.kind == Kind::Pie && value < 0) return false;
            has_number = true;
            model.low = (std::min)(model.low, value);
            model.high = (std::max)(model.high, value);
            model.sum += value;
            series.values.push_back(value);
        }
        model.series.push_back(std::move(series));
    }
    if (!has_number || (model.kind == Kind::Pie && (model.series.size() != 1 || model.sum <= 0))) return false;
    std::sort(model.series.begin(), model.series.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
    for (size_t i = 1; i < model.series.size(); ++i)
        if (model.series[i - 1].order == model.series[i].order) return false;
    if (model.categories.empty()) {
        for (size_t i = 0; i < count; ++i) model.categories.push_back(std::to_wstring(i + 1));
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
        for (size_t i = 0; i < count; ++i) {
            const float left = x + cell * static_cast<float>(side ? i / rows : i % across);
            const float top = y + line * static_cast<float>(side ? i % rows : i / across);
            const auto& name = pie ? m.categories[i] : m.series[i].name;
            const uint32_t color = pie ? m.PointColor(i) : m.series[i].color;
            rt->FillRectangle(D2D1::RectF(left, top + 0.45f * font, left + 0.8f * font, top + 1.25f * font), Ink(color));
            Label(name, D2D1::RectF(left + 1.15f * font, top, left + cell - 0.25f * font, top + line),
                  DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (side && m.legend == L"l") area.left += extent;
        else if (side) area.right -= extent;
        else if (m.legend == L"t") area.top += extent;
        else area.bottom -= extent;
    }

    bool Pie(const Model& m, const D2D1_RECT_F& box) const {
        auto center = D2D1::Point2F((box.left + box.right) / 2, (box.top + box.bottom) / 2);
        const float radius = (std::min)(box.right - box.left, box.bottom - box.top) * 0.47f;
        constexpr double tau = 6.283185307179586;
        double angle = (static_cast<double>(m.first_angle) / 360.0 - 0.25) * tau;
        const auto point = [&](double a) {
            return D2D1::Point2F(center.x + radius * static_cast<float>(std::cos(a)),
                                  center.y + radius * static_cast<float>(std::sin(a)));
        };
        ComPtr<ID2D1Factory> factory;
        rt->GetFactory(&factory);
        for (size_t i = 0; i < m.categories.size(); ++i) {
            if (IsCurrentRequestCancelled()) return false;
            const double value = m.series[0].values[i];
            if (!(value > 0)) continue;
            const double fraction = value / m.sum;
            if (fraction >= 1.0) {
                rt->FillEllipse(D2D1::Ellipse(center, radius, radius), Ink(m.PointColor(i)));
                return true;
            }
            ComPtr<ID2D1PathGeometry> path;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return false;
            sink->BeginFigure(center, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(point(angle));
            angle += tau * fraction;
            sink->AddArc(D2D1::ArcSegment(point(angle), D2D1::SizeF(radius, radius), 0,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, fraction > 0.5 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (FAILED(sink->Close())) return false;
            rt->FillGeometry(path.Get(), Ink(m.PointColor(i)));
        }
        return true;
    }

    bool Cartesian(const Model& m, D2D1_RECT_F area) const {
        const bool horizontal = m.kind == Kind::Bar;
        const float left = area.left;
        area.left += (std::min)((horizontal ? 8.0f : 5.0f) * font, (area.right - area.left) * 0.25f);
        area.right -= horizontal ? 2.5f * font : 0.4f * font;
        area.top += font;
        area.bottom -= 1.8f * font;
        const float width = area.right - area.left, height = area.bottom - area.top;
        if (width <= 0 || height <= 0) return false;
        const double raw = m.high == m.low ? 0.25 : (m.high - m.low) / 4;
        const double power = std::pow(10.0, std::floor(std::log10(raw)));
        const double step = power * (raw <= power ? 1 : raw <= 2 * power ? 2 : raw <= 5 * power ? 5 : 10);
        const int lo = static_cast<int>(std::floor(m.low / step));
        const int hi = (std::max)(lo + 1, static_cast<int>(std::ceil(m.high / step)));
        auto position = [&](double value) {
            const float ratio = static_cast<float>((value / step - lo) / (hi - lo));
            return horizontal ? area.left + ratio * width : area.bottom - ratio * height;
        };
        const float spacing = (horizontal ? width : height) / static_cast<float>(hi - lo);
        const int stride = (std::max)(1, static_cast<int>(std::ceil((horizontal ? 3.0f : 1.4f) * font / spacing)));
        for (int tick = lo; tick <= hi; ++tick) {
            const double value = step * tick;
            const float at = position(value);
            const auto a = horizontal ? D2D1::Point2F(at, area.top) : D2D1::Point2F(area.left, at);
            const auto b = horizontal ? D2D1::Point2F(at, area.bottom) : D2D1::Point2F(area.right, at);
            rt->DrawLine(a, b, Ink(tick ? 0xD8DEE6 : 0x8290A4), font * (tick ? 0.06f : 0.1f));
            if (tick % stride) continue;
            if (horizontal) {
                const float half = (std::min)(2.5f * font, spacing * static_cast<float>(stride) * 0.5f);
                Label(TickText(value), D2D1::RectF(at - half, area.bottom, at + half, area.bottom + 1.6f * font));
            } else {
                Label(TickText(value), D2D1::RectF(left, at - 0.68f * font, area.left - 0.4f * font, at + 0.68f * font),
                      DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }
        const size_t count = m.categories.size();
        const float slot = (horizontal ? height : width) / static_cast<float>(count);
        const float cluster = 0.72f * slot;
        const float bar = cluster / static_cast<float>(m.series.size());
        const float zero = position(0);
        const auto category = [&](size_t i) {
            const float offset = slot * (static_cast<float>(i) + 0.5f);
            return horizontal ? area.bottom - offset : area.left + offset;
        };
        const size_t skip = (std::max)(size_t{1}, static_cast<size_t>(std::ceil((horizontal ? 1.4f : 3.5f) * font / slot)));
        for (size_t i = 0; i < count; i += skip) {
            const float at = category(i);
            if (horizontal) {
                Label(m.categories[i], D2D1::RectF(left, at - font * 0.68f, area.left - font * 0.4f, at + font * 0.68f),
                      DWRITE_TEXT_ALIGNMENT_TRAILING);
            } else {
                const float half = slot * static_cast<float>(skip) * 0.49f;
                Label(m.categories[i], D2D1::RectF((std::max)(area.left, at - half), area.bottom,
                                                   (std::min)(area.right, at + half), area.bottom + 1.6f * font));
            }
        }
        for (size_t j = 0; j < m.series.size(); ++j) {
            const auto& series = m.series[j];
            bool connected = false;
            D2D1_POINT_2F prev{};
            for (size_t i = 0; i < count; ++i) {
                if ((i % 64) == 0 && IsCurrentRequestCancelled()) return false;
                const double value = series.values[i];
                if (!std::isfinite(value)) { connected = false; continue; }
                const float at = category(i), end = position(value);
                const auto item = series.point_colors.find(i);
                const uint32_t rgb = item == series.point_colors.end() ? series.color : item->second;
                if (m.kind == Kind::Line) {
                    auto current = D2D1::Point2F(at, end);
                    if (connected) rt->DrawLine(prev, current, Ink(series.color), font * 0.18f);
                    if (slot >= font * 0.5f || !connected)
                        rt->FillEllipse(D2D1::Ellipse(current, font * 0.23f, font * 0.23f), Ink(rgb));
                    prev = current;
                    connected = true;
                } else if (value != 0) {
                    const float start = at - cluster / 2 + static_cast<float>(j) * bar;
                    const float a = (std::min)(zero, end), b = (std::max)(zero, end);
                    rt->FillRectangle(horizontal ? D2D1::RectF(a, start, b, start + bar) :
                                                   D2D1::RectF(start, a, start + bar, b), Ink(rgb));
                }
            }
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
        const bool ok = model.kind == Kind::Pie ? Pie(model, box) : Cartesian(model, box);
        rt->PopAxisAlignedClip();
        return ok;
    }
};

} // namespace pulse::preview::presentation_chart
