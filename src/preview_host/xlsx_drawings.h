// DrawingML objects for spreadsheet previews. Only internal package parts
// are eligible. Image bytes are published by the preview host, never by UI.
#pragma once

#include "doc_payload.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "xlsx_parts.h"
#include "zip_entry.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cwchar>
#include <map>
#include <string>
#include <string_view>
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
        if ((!mode.empty() && mode != "Internal") || target.empty() || target.size() > 2048 ||
            target.starts_with("//") || target.find_first_of(":\\?#") != target.npos) continue;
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
    bool shape = false, line = false, text = false, inside_t = false, solid = false;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == "oneCellAnchor" || n == "twoCellAnchor") break;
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
            if (n == "from") marker = &g.from;
            else if (n == "to") marker = &g.to;
            else if (marker) field = n == "col" ? 0 : n == "row" ? 1 : n == "colOff" ? 2 : n == "rowOff" ? 3 : 4;
            else if (n == "ext" && !shape && !g.two) {
                g.to[2] = DrawingNumber(x.Attr("cx"));
                g.to[3] = DrawingNumber(x.Attr("cy"));
            } else if (n == "grpSp" || n == "graphicFrame") x.SkipElement();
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

template<class Reader, class Escape>
void AppendDrawings(const std::wstring& path, const std::string& sheet, std::string_view id, bool more,
                    const std::vector<unsigned>& theme, size_t budget, uint64_t& total, ULONGLONG started,
                    ULONGLONG deadline_ms, Escape escape, std::wstring& records) {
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
    struct Image { std::wstring path; PreviewFileStamp stamp; };
    std::map<std::string, Image> images;
    size_t count = 0, image_budget = 24u * 1024u * 1024u;
    for (auto k = x.Next(); k != K::End && !done() && count < 128; k = x.Next()) {
        if (k != K::Open || (x.name() != "oneCellAnchor" && x.name() != "twoCellAnchor")) continue;
        ++count;
        auto g = ReadGraphic(x, theme);
        if (g.kind.empty() || g.from[0] >= 16384 || g.from[1] >= 1048576 || g.to[0] >= 16384 || g.to[1] >= 1048576 ||
            (!g.two && (!g.to[2] || !g.to[3]))) continue;
        uint64_t bytes = 0, modified = 0;
        if (g.kind == L"pic") {
            if (g.image.empty() || !g_xlsx_image_store) continue;
            const auto source = DrawingRel<Reader>(media, part, "image", g.image);
            if (source.empty()) continue;
            auto [it, inserted] = images.try_emplace(source);
            auto& image = it->second;
            if (inserted && image_budget) {
                std::vector<unsigned char> data;
                const size_t limit = (std::min)(image_budget, size_t{12} * 1024u * 1024u);
                if (!ReadZipEntry(path, source, limit, data, nullptr) || data.size() < 8 || done()) continue;
                total += data.size();
                image_budget -= data.size();
                const auto ext = RasterExtension(data);
                if (ext.empty()) continue;
                image.path = g_xlsx_image_store(cache, data, ext);
                if (!image.path.empty()) image.stamp = ReadPreviewFileStamp(image.path);
            }
            if (!image.stamp.valid) continue;
            bytes = image.stamp.size;
            modified = image.stamp.write_time;
            g.text = image.path;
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
        if (record.size() > budget) break;
        budget -= record.size();
        records += record;
    }
}

} // namespace pulse::preview::xlsx
