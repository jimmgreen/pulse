// DrawingML objects for spreadsheet previews. Only internal package parts
// are eligible. Image bytes are published by the preview host, never by UI.
#pragma once

#include "doc_payload.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "xlsx_chart_cells.h"
#include "xlsx_charts.h"
#include "xlsx_conditional.h"
#include "xlsx_parts.h"
#include "zip_entry.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cwchar>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pulse::preview::xlsx {

struct Graphic {
    std::array<unsigned, 4> from{}, to{}; // col, row, colOff, rowOff
    bool two = false, bold = false;
    std::wstring kind, text;
    std::string image;
    unsigned fill = 0, stroke = 0, ink = 0, size = 1100;
};

inline unsigned DrawingNumber(std::string_view text) {
    if (text.empty()) return 0;
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} ? value : 0;
}

inline unsigned DrawingColor(std::string_view name, std::string_view value, const std::vector<unsigned>& theme) {
    if (name == "srgbClr" && value.size() == 6) {
        unsigned c = 0;
        if (std::from_chars(value.data(), value.data() + value.size(), c, 16).ec == std::errc{})
            return c | 0xFF000000u;
    }
    if (name == "schemeClr") {
        constexpr std::string_view keys[]{"lt1","dk1","lt2","dk2","accent1","accent2","accent3",
                                           "accent4","accent5","accent6","hlink","folHlink"};
        if (value == "tx1") value = "dk1";
        if (value == "bg1") value = "lt1";
        for (size_t i = 0; i < theme.size() && i < 12; ++i)
            if (value == keys[i]) return theme[i] | 0xFF000000u;
    }
    return 0;
}

template<class Reader>
std::string DrawingRel(std::string_view rels, std::string_view owner, std::string_view type,
                       std::string_view id) {
    Reader x(rels);
    using K = typename Reader::Kind;
    std::string result;
    for (auto k = x.Next(); k != K::End; k = x.Next()) {
        if (k != K::Open || x.name() != "Relationship" || !RelationshipTypeIs(x.Attr("Type"), type) ||
            (!id.empty() && x.Attr("Id") != id)) continue;
        const auto mode = x.Attr("TargetMode"), target = x.Attr("Target");
        if (!InternalPartTarget(mode, target)) continue;
        if (!result.empty()) return {};  // Ambiguous relationship.
        result = ResolvePartTarget(owner, target);
        if (!id.empty()) break;
    }
    return result;
}

template<class Reader>
Graphic ReadGraphic(Reader& x, const std::vector<unsigned>& theme) {
    using K = typename Reader::Kind;
    Graphic g;
    g.two = x.name() == "twoCellAnchor";
    if (x.self_closing()) return g;
    std::array<unsigned, 4>* marker = nullptr;
    unsigned field = 4;
    bool frame = false, chart = false;
    bool shape = false, line = false, text = false, inside_t = false, solid = false;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == "oneCellAnchor" || n == "twoCellAnchor") break;
            if (n == "graphicFrame") frame = false;
            if (n == "graphicData") chart = false;
            if (n == "from" || n == "to") marker = nullptr;
            if (n == "ln") line = false;
            if (n == "solidFill") solid = false;
            if (n == "txBody") text = false;
            if (n == "t") inside_t = false;
            field = 4;
        } else if (k == K::Text && marker && field < 4) {
            const auto value = x.Text();
            if (!value.empty() && value.size() <= 10 && value.front() != L'-')
                (*marker)[field] = std::wcstoul(value.c_str(), nullptr, 10);
        } else if (k == K::Text && inside_t && g.text.size() < 2048) {
            g.text.append(x.Text(), 0, 2048 - g.text.size());
        } else if (k == K::Open) {
            if (frame) {
                if (n == "graphicData" && !x.self_closing()) {
                    const auto uri = x.Attr("uri");
                    chart = uri == "http://schemas.openxmlformats.org/drawingml/2006/chart" ||
                            uri == "http://purl.oclc.org/ooxml/drawingml/chart";
                } else if (chart && n == "chart" && !x.Attr("id").empty() && x.Attr("id").size() <= 256) {
                    g.kind = L"chart";
                    g.image = x.Attr("id");
                }
            } else if (n == "from") marker = &g.from;
            else if (n == "to") marker = &g.to;
            else if (marker) field = n == "col" ? 0 : n == "row" ? 1 : n == "colOff" ? 2 : n == "rowOff" ? 3 : 4;
            else if (n == "ext" && !shape && !g.two) {
                g.to[2] = DrawingNumber(x.Attr("cx"));
                g.to[3] = DrawingNumber(x.Attr("cy"));
            } else if (n == "graphicFrame") {
                shape = true;
                frame = !x.self_closing();
            } else if (n == "grpSp") x.SkipElement();
            else if (n == "pic" || n == "sp" || n == "cxnSp") {
                shape = true;
                g.kind = n == "pic" ? L"pic" : n == "cxnSp" ? L"line" : L"rect";
            } else if (n == "blip" && !x.Attr("embed").empty() && x.Attr("embed").size() <= 256) {
                g.image = x.Attr("embed");
            } else if (n == "prstGeom" && g.kind != L"pic") {
                const auto kind = x.Attr("prst");
                if (kind == "rect" || kind == "ellipse" || kind == "roundRect" || kind == "line")
                    g.kind = Reader::Utf8(kind);
                else if (kind != "straightConnector1") g.kind.clear();
            } else if (n == "ln") line = !x.self_closing();
            else if (n == "solidFill") solid = !x.self_closing();
            else if (n == "txBody") text = !x.self_closing();
            else if (text && n == "p" && !g.text.empty() && g.text.size() < 2048) g.text += L'\n';
            else if (text && n == "t") inside_t = !x.self_closing();
            else if (text && (n == "rPr" || n == "defRPr")) {
                if (const auto sz = DrawingNumber(x.Attr("sz")); sz && sz <= 40900) g.size = sz;
                g.bold |= x.Attr("b") == "1" || x.Attr("b") == "true";
            } else if (solid && (n == "srgbClr" || n == "schemeClr")) {
                const auto c = DrawingColor(n, x.Attr("val"), theme);
                if (text) g.ink = c;
                else if (line) g.stroke = c;
                else g.fill = c;
            }
        }
    }
    if (!g.text.empty() && g.text.back() >= 0xD800 && g.text.back() <= 0xDBFF) g.text.pop_back();
    return g;
}

inline std::wstring_view RasterExtension(const std::vector<unsigned char>& bytes) {
    const std::string_view s(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (s.starts_with("\x89PNG\r\n\x1A\n")) return L".png";
    if (s.starts_with("\xFF\xD8\xFF")) return L".jpg";
    if (s.starts_with("GIF89a") || s.starts_with("GIF87a")) return L".gif";
    if (s.starts_with("BM")) return L".bmp";
    if (s.starts_with("RIFF") && s.size() >= 12 && s.substr(8, 4) == "WEBP") return L".webp";
    return {};
}

// Chart references have no cached points in some workbooks (e.g. openpyxl).
// Resolve only direct 1D ranges of worksheets in this package. No external
// references, expression evaluation or partial series.
struct ChartCells {
    const std::vector<SheetRef>& sheets;
    size_t current;
    const std::vector<std::vector<std::wstring>>& rows;
    const std::vector<Number>& numbers;
    size_t column_limit;
    std::optional<bool> ordered;

    bool Range(std::wstring_view formula, Region& area, size_t& source) const {
        source = current;
        if (formula.empty() || formula.size() > 512 || formula.find_first_of(L"[]") != formula.npos) return false;
        if (formula.starts_with(L'=')) formula.remove_prefix(1);
        const auto bang = formula.rfind(L'!');
        if (bang != formula.npos) {
            auto name = formula.substr(0, bang);
            std::wstring decoded;
            if (name.starts_with(L'\'')) {
                if (name.size() < 2 || !name.ends_with(L'\'')) return false;
                name = name.substr(1, name.size() - 2);
                for (size_t i = 0; i < name.size(); ++i) {
                    if (name[i] == L'\'' && (i + 1 == name.size() || name[++i] != L'\'')) return false;
                    decoded += name[i];
                }
                name = decoded;
            }
            if (name.empty()) return false;
            source = sheets.size();
            for (size_t i = 0; i < sheets.size(); ++i) {
                const auto& sheet = sheets[i];
                if (sheet.name_cut || sheet.name.empty() ||
                    CompareStringOrdinal(name.data(), static_cast<int>(name.size()), sheet.name.data(),
                                         static_cast<int>(sheet.name.size()), TRUE) != CSTR_EQUAL) continue;
                if (source != sheets.size()) return false; // Ambiguous name.
                source = i;
            }
            formula.remove_prefix(bang + 1);
        }
        std::string ref;
        for (const auto ch : formula) {
            if (ch > 127) return false;
            ref += static_cast<char>(Fold(ch));
        }
        const auto ranges = ParseAreas(ref);
        if (ranges.size() != 1) return false;
        area = ranges.front();
        return source < sheets.size() && !sheets[source].part.empty() &&
               (area.top == area.bottom || area.left == area.right);
    }

    bool Point(size_t source, unsigned row, unsigned col, bool numeric, std::string& out, auto& lookup) {
        std::wstring fetched;
        std::wstring_view value;
        const bool loaded = source == current && row < rows.size() && col < column_limit;
        if (!loaded) {
            if (!lookup(sheets[source].part, row, col, numeric, fetched)) return false;
            value = fetched;
        } else if (col < rows[row].size()) {
            value = rows[row][col];
            if (value.size() >= 9 && value.front() == L'\x0002') value.remove_prefix(9);
            if (value.starts_with(L'\x0001')) value.remove_prefix(1);
        }
        if (numeric && loaded) {
            if (!ordered.has_value())
                ordered = std::is_sorted(numbers.begin(), numbers.end(), [](const Number& a, const Number& b) {
                    return std::pair{a.row, a.col} < std::pair{b.row, b.col};
                });
            if (!*ordered) return false;
            if (const auto* n = Operand{}.Lookup(numbers, {}, row, col)) {
                char text[64];
                const auto result = std::to_chars(text, text + sizeof(text), n->value);
                if (result.ec != std::errc{}) return false;
                out.append(text, result.ptr);
                return true;
            }
            // A formula with no saved result must not turn into a zero.
            if (!value.empty() && value != L"#N/A") return false;
        }
        if (value.empty()) return true;
        if (value.size() > 1024) return false;
        char text[4096];
        const int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                            static_cast<int>(value.size()), text, sizeof(text), nullptr, nullptr);
        if (!len) return false;
        for (const char c : std::string_view(text, static_cast<size_t>(len))) {
            if (c == '&') out += "&amp;";
            else if (c == '<') out += "&lt;";
            else if (c == '>') out += "&gt;";
            else out += c;
        }
        return true;
    }
};

constexpr size_t kChartPartLimit = 2u << 20;

template<class Reader>
bool ChartXml(std::string_view xml, ChartCells& cells, auto& lookup, std::vector<unsigned char>& out, auto done) {
    Reader x(xml);
    using K = typename Reader::Kind;
    size_t copied = 0, points = 0;
    bool category = false;
    for (auto k = x.Next(); k != K::End; k = x.Next()) {
        if (done()) return false;
        if (k == K::Close && x.name() == "cat") category = false;
        if (k != K::Open || x.self_closing()) continue;
        if (x.name() == "cat") category = true;
        const auto ref = x.name();
        if (ref != "numRef" && ref != "strRef") continue;
        std::wstring formula;
        bool in_formula = false, cached = false;
        size_t start = xml.npos, end = xml.npos;
        for (;;) {
            const auto event = x.Next();
            if (event == K::End || done()) return false;
            if (event == K::Close && x.name() == ref) break;
            if (event == K::Text) {
                if (in_formula) {
                    formula += x.Text();
                    if (formula.size() > 512) return false;
                }
            } else if (x.name() == "f") {
                in_formula = event == K::Open && !x.self_closing();
            } else if (x.name() == "pt" && event == K::Open) {
                cached = true;
            } else if (x.name() == "numCache" || x.name() == "strCache") {
                if (event == K::Open) start = xml.rfind('<', x.position() - 1);
                if (event == K::Close || x.self_closing()) end = x.position();
            }
        }
        if (cached) continue;
        if (start == xml.npos) start = end = xml.rfind('<', x.position() - 1);
        if (start < copied || end < start || end > xml.size()) return false;
        Region area;
        size_t source = 0;
        if (!cells.Range(formula, area, source)) return false;
        const unsigned count = 1 + (area.bottom - area.top) + (area.right - area.left);
        points += count;
        if (count > 2048 || points > 8192) return false;
        const bool num = ref == "numRef";
        std::string cache = num ? "<numCache" : "<strCache";
        cache += " xmlns=\"http://schemas.openxmlformats.org/drawingml/2006/chart\"><ptCount val=\"";
        cache += std::to_string(count) + "\"/>";
        for (unsigned i = 0; i < count; ++i) {
            const auto row = area.top + (area.top == area.bottom ? 0 : i);
            const auto col = area.left + (area.left == area.right ? 0 : i);
            std::string point;
            if (done() || !cells.Point(source, row, col, num && !category, point, lookup)) return false;
            if (point.empty()) continue;
            cache += "<pt idx=\"" + std::to_string(i) + "\"><v>" + point + "</v></pt>";
            if (cache.size() > kChartPartLimit) return false;
        }
        cache += num ? "</numCache>" : "</strCache>";
        if (out.size() + start - copied + cache.size() > kChartPartLimit) return false;
        out.insert(out.end(), xml.data() + copied, xml.data() + start);
        out.insert(out.end(), cache.begin(), cache.end());
        copied = end;
    }
    if (out.size() + xml.size() - copied > kChartPartLimit) return false;
    out.insert(out.end(), xml.data() + copied, xml.data() + xml.size());
    return true;
}

inline bool ChartSize(const Graphic& g, unsigned& width, unsigned& height) {
    double w = g.to[2] / 9525.0, h = g.to[3] / 9525.0;
    if (g.two) {
        // The exact cell widths are measured by the view. Use its default
        // dimensions to choose the raster size and preserve anchor offsets.
        w += (static_cast<double>(g.to[0]) - g.from[0]) * 72.0 - g.from[2] / 9525.0;
        h += (static_cast<double>(g.to[1]) - g.from[1]) * 26.0 - g.from[3] / 9525.0;
    }
    if (w <= 0 || h <= 0) return false;
    const double scale = (std::min)(3.0, 2400.0 / (std::max)(w, h));
    width = static_cast<unsigned>(std::lround(w * scale));
    height = static_cast<unsigned>(std::lround(h * scale));
    return width >= 64 && height >= 64;
}

template<class Reader, class Escape>
void AppendDrawings(const std::wstring& path, const std::string& sheet, std::string_view id, bool more,
                    const std::vector<unsigned>& theme, ChartCells cells, auto& lookup, size_t budget,
                    uint64_t& total, ULONGLONG started, ULONGLONG deadline_ms, Escape escape,
                    std::wstring& records, auto& assets) {
    if (budget < 128 || (id.empty() && !more)) return;
    const auto done = [&] { return IsCurrentRequestCancelled() || GetTickCount64() - started >= deadline_ms; };
    const auto xml = [&](const std::string& name, size_t cap) {
        std::vector<unsigned char> bytes;
        if (done() || !ReadZipEntry(path, name, cap, bytes, nullptr) || bytes.empty()) return std::string{};
        total += bytes.size();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    const auto rels = xml(RelationshipsPart(sheet), 1024 * 1024);
    if (rels.empty()) return;
    // In a streamed worksheet the drawing element follows the unread rows.
    // Only use a unique internal drawing relationship before reaching that tag.
    const auto part = DrawingRel<Reader>(rels, sheet, "drawing", id);
    if (part.empty()) return;
    const auto drawing = xml(part, 4 * 1024 * 1024);
    if (drawing.empty()) return;
    const auto media = xml(RelationshipsPart(part), 1024 * 1024);
    Reader x(drawing);
    using K = typename Reader::Kind;
    PreviewImageCache cache;
    struct Image {
        std::wstring path;
        PreviewFileStamp stamp;
        std::vector<unsigned char> data;
    };
    struct Pending {
        Graphic graphic;
        Image* image = nullptr;
    };
    // Keep destinations stable until the queue has drained, even on early return.
    std::map<std::string, Image> images;
    // Excel can give repeated copies of the same chart different part names.
    // Within a sheet, identical XML, theme and pixel size share one surface.
    // Keep the full keys within the same 16 MiB chart input budget.
    std::map<std::tuple<unsigned, unsigned, std::string>, Image> charts;
    std::map<std::string, Image*> chart_sources;
    std::array<Pending, 4> batch;
    ChartRenderQueue queue(theme);
    // The view accepts 128 drawing objects per sheet. Bound raster work and
    // retained bytes independently of the number of charts on a dashboard.
    size_t count = 0, pending = 0, image_budget = 48u << 20;
    size_t chart_budget = 16u << 20, pixel_budget = 96u << 20;
    constexpr size_t image_limit = 12u << 20;
    const auto publish = [&](Graphic& g, Image* image) {
        if (done()) return false;
        uint64_t bytes = 0, modified = 0;
        if (image) {
            if (!image->data.empty()) {
                std::vector<unsigned char> data;
                data.swap(image->data);
                if (data.size() < 8 || data.size() > (std::min)(image_limit, image_budget)) return true;
                const auto ext = RasterExtension(data);
                if (ext.empty() || (g.kind == L"chart" && ext != L".png")) return true;
                image_budget -= data.size();
                image->path = g_xlsx_image_store(cache, data, ext);
                if (!image->path.empty()) image->stamp = ReadPreviewFileStamp(image->path);
                if (image->stamp.valid) assets.emplace_back(image->path, image->stamp);
            }
            if (!image->stamp.valid) return true;
            bytes = image->stamp.size;
            modified = image->stamp.write_time;
            g.kind = L"pic";
            g.text = image->path;
        }
        std::wstring record = L"G\t" + g.kind;
        for (const auto v : g.from) record += L'\t' + std::to_wstring(v);
        for (size_t i = 0; i < 4; ++i)
            record += !g.two && i < 2 ? L"\t-" : L'\t' + std::to_wstring(g.to[i]);
        wchar_t tail[144];
        swprintf_s(tail, L"\t%08X\t%08X\t%08X\t%u\t%u\t%llu\t%llu\t",
                   g.fill, g.stroke, g.ink, g.size, g.bold ? 1u : 0u,
                   static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(modified));
        record += tail;
        escape(record, g.text);
        record += L'\n';
        if (record.size() > budget) return false;
        budget -= record.size();
        records += record;
        return true;
    };
    const auto flush = [&] {
        queue.Drain();
        for (size_t i = 0; i < pending; ++i)
            if (!publish(batch[i].graphic, batch[i].image)) return false;
        pending = 0;
        return true;
    };
    for (auto k = x.Next(); k != K::End && !done() && count < 128; k = x.Next()) {
        if (k != K::Open || (x.name() != "oneCellAnchor" && x.name() != "twoCellAnchor")) continue;
        ++count;
        auto g = ReadGraphic(x, theme);
        if (g.kind.empty() || g.from[0] >= 16384 || g.from[1] >= 1048576 || g.to[0] >= 16384 || g.to[1] >= 1048576 ||
            (!g.two && (!g.to[2] || !g.to[3]))) continue;
        const bool chart = g.kind == L"chart";
        if (!chart && pending && !flush()) return;
        Image* image = nullptr;
        if (chart || g.kind == L"pic") {
            if (g.image.empty() || !g_xlsx_image_store || (chart && !g_chart_renderer)) continue;
            const auto source = DrawingRel<Reader>(media, part, chart ? "chart" : "image", g.image);
            if (source.empty()) continue;
            if (chart) {
                unsigned width = 0, height = 0;
                if (!ChartSize(g, width, height)) continue;
                const auto key = source + ":" + std::to_string(width) + "x" + std::to_string(height);
                auto [it, inserted] = chart_sources.try_emplace(key, nullptr);
                if (inserted && image_budget && chart_budget) {
                    auto part_xml = xml(source, (std::min)(kChartPartLimit, chart_budget));
                    if (part_xml.empty()) continue;
                    chart_budget -= part_xml.size();
                    auto [part_it, unique] = charts.try_emplace(std::make_tuple(width, height, std::move(part_xml)));
                    it->second = &part_it->second;
                    if (unique) {
                        const auto& content = std::get<2>(part_it->first);
                        const size_t pixels = static_cast<size_t>(width) * height;
                        if (pixels > pixel_budget) continue;
                        std::vector<unsigned char> prepared;
                        if (!ChartXml<Reader>(content, cells, lookup, prepared, done) || done()) continue;
                        pixel_budget -= pixels;
                        if (!queue.Submit(std::move(prepared), width, height, it->second->data)) continue;
                    }
                }
                image = it->second;
                if (!image) continue;
            } else {
                auto [it, inserted] = images.try_emplace(source);
                image = &it->second;
                if (inserted && image_budget) {
                    const size_t limit = (std::min)(image_budget, image_limit);
                    std::vector<unsigned char> data;
                    if (!ReadZipEntry(path, source, limit, data, nullptr)) continue;
                    total += data.size();
                    image->data.swap(data);
                }
            }
        }
        if (chart) {
            batch[pending++] = {std::move(g), image};
            if (pending == batch.size() && !flush()) return;
        } else if (!publish(g, image)) return;
    }
    if (pending) flush();
}

} // namespace pulse::preview::xlsx
