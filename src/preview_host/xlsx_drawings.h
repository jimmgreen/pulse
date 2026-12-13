// DrawingML objects for spreadsheet previews. Only internal package parts
// are eligible. Image bytes are published by the preview host, never by UI.
#pragma once

#include "../common/worksheet_drawings.h"
#include "doc_payload.h"
#include "office_metafile.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "xlsx_chart_cells.h"
#include "xlsx_charts.h"
#include "xlsx_conditional.h"
#include "xlsx_parts.h"
#include "xlsx_shapes.h"
#include "zip_entry.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cwchar>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pulse::preview::xlsx {

inline std::wstring_view RasterExtension(const std::vector<unsigned char>& bytes) {
    const std::string_view s(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (s.starts_with("\x89PNG\r\n\x1A\n")) return L".png";
    if (s.starts_with("\xFF\xD8\xFF")) return L".jpg";
    if (s.starts_with("GIF89a") || s.starts_with("GIF87a")) return L".gif";
    if (s.starts_with("BM")) return L".bmp";
    if (s.starts_with("RIFF") && s.size() >= 12 && s.substr(8, 4) == "WEBP") return L".webp";
    return office_art::MetafileExtension(bytes);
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
    w *= static_cast<double>(g.box[2] - g.box[0]) / 1000000.0;
    h *= static_cast<double>(g.box[3] - g.box[1]) / 1000000.0;
    if (w <= 0 || h <= 0) return false;
    const double scale = (std::min)(3.0, 2400.0 / (std::max)(w, h));
    width = static_cast<unsigned>(std::lround(w * scale));
    height = static_cast<unsigned>(std::lround(h * scale));
    return width >= 64 && height >= 64;
}

inline void AppendGraphicRecord(std::wstring& record, const Graphic& g, std::wstring_view kind,
                                std::wstring_view text, uint64_t bytes, uint64_t modified, auto escape) {
    record += L"G\t";
    record += kind;
    for (const auto v : g.from) record += L'\t' + std::to_wstring(v);
    for (size_t i = 0; i < 4; ++i)
        record += !g.two && i < 2 ? L"\t-" : L'\t' + std::to_wstring(g.to[i]);
    wchar_t tail[144];
    swprintf_s(tail, L"\t%08X\t%08X\t%08X\t%u\t%u\t%llu\t%llu\t",
               g.fill, g.stroke, g.ink, g.size, g.bold ? 1u : 0u,
               static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(modified));
    record += tail;
    escape(record, text);
    const bool extended = !g.rotations.empty() || !g.path.empty() ||
        g.box[0] < 0 || g.box[1] < 0 || g.box[2] > 1000000 || g.box[3] > 1000000;
    if (g.box != Graphic::full || g.flags || g.line_width || extended) {
        for (const auto v : g.box) record += L'\t' + std::to_wstring(v);
        record += L'\t' + std::to_wstring(g.flags) + L'\t' + std::to_wstring(g.line_width);
    }
    if (extended) {
        record += L'\t';
        record += g.rotations.empty() ? L"-" : g.rotations;
        record += L'\t';
        // Deferred geometry needs only its overflow bounds for viewport queries.
        if (kind == L"custom") record += g.path;
        else if (kind == L"defer" && g.path.starts_with(L"B ")) record.append(g.path, 0, g.path.find(L" P "));
        else record += L'-';
    }
    record += L'\n';
}

template<class Reader, class Escape>
bool RenderDrawings(const std::wstring& path, std::span<const Graphic> objects,
                    const std::vector<unsigned>& theme, ChartCells cells, auto& lookup, size_t budget,
                    uint64_t& total, ULONGLONG started, ULONGLONG deadline_ms, Escape escape,
                    std::wstring& records, auto& assets) {
    static_assert(kDrawingBatch <= kInitialDrawings);
    if (objects.size() > kInitialDrawings) return false;
    const auto done = [&] { return IsCurrentRequestCancelled() || GetTickCount64() - started >= deadline_ms; };
    const auto xml = [&](const std::string& name, size_t cap) {
        std::vector<unsigned char> bytes;
        if (done() || !ReadZipEntry(path, name, cap, bytes, nullptr) || bytes.empty()) return std::string{};
        total += bytes.size();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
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
    // In one batch, identical XML, theme and pixel size share one surface.
    std::map<std::tuple<unsigned, unsigned, std::string>, Image> charts;
    std::map<std::string, Image*> chart_sources;
    std::array<Pending, 4> batch;
    ChartRenderQueue queue(theme);
    // Each slot gets its own allowance. Even a batch full of large pictures
    // cannot use the next slot's budget or affect a later group.
    size_t pending = 0;
    constexpr size_t image_limit = 12u << 20;
    size_t image_budget = 96u << 20; // PreviewImageCache per-document limit.
    static_assert(kDrawingBatch * image_limit <= (96u << 20));
    const auto publish = [&](Graphic& g, Image* image) {
        if (done()) return false;
        uint64_t bytes = 0, modified = 0;
        if (image) {
            if (!image->data.empty()) {
                std::vector<unsigned char> data;
                data.swap(image->data);
                if (data.size() < 8 || data.size() > image_limit) return true;
                const auto ext = RasterExtension(data);
                if (ext.empty() || (g.kind == L"chart" && ext != L".png")) return true;
                if (data.size() > image_budget) return false;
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
        AppendGraphicRecord(records, g, g.kind, g.text, bytes, modified, escape);
        return records.size() <= budget;
    };
    const auto flush = [&] {
        queue.Drain();
        for (size_t i = 0; i < pending; ++i)
            if (!publish(batch[i].graphic, batch[i].image)) return false;
        pending = 0;
        return true;
    };
    for (auto g : objects) {
        if (done()) return false;
        const bool chart = g.kind == L"chart";
        if (!chart && pending && !flush()) return false;
        Image* image = nullptr;
        if (chart || g.kind == L"pic") {
            if (g.image.empty() || !g_xlsx_image_store || (chart && !g_chart_renderer)) continue;
            const auto& source = g.image;
            if (chart) {
                unsigned width = 0, height = 0;
                if (!ChartSize(g, width, height)) continue;
                const auto key = source + ":" + std::to_string(width) + "x" + std::to_string(height);
                auto [it, inserted] = chart_sources.try_emplace(key, nullptr);
                if (inserted) {
                    auto part_xml = xml(source, kChartPartLimit);
                    if (part_xml.empty()) continue;
                    auto [part_it, unique] = charts.try_emplace(std::make_tuple(width, height, std::move(part_xml)));
                    it->second = &part_it->second;
                    if (unique) {
                        const auto& content = std::get<2>(part_it->first);
                        std::vector<unsigned char> prepared;
                        if (!ChartXml<Reader>(content, cells, lookup, prepared, done) || done()) continue;
                        if (!queue.Submit(std::move(prepared), width, height, it->second->data)) continue;
                    }
                }
                image = it->second;
                if (!image) continue;
            } else {
                auto [it, inserted] = images.try_emplace(source);
                image = &it->second;
                if (inserted) {
                    std::vector<unsigned char> data;
                    if (!ReadZipEntry(path, source, image_limit, data, nullptr)) continue;
                    total += data.size();
                    image->data.swap(data);
                }
            }
        }
        if (chart) {
            batch[pending++] = {std::move(g), image};
            if (pending == batch.size() && !flush()) return false;
        } else if (!publish(g, image)) return false;
    }
    return (!pending || flush()) && !done();
}

} // namespace pulse::preview::xlsx
