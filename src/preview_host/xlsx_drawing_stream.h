// Drawing anchors are cheap to parse. Images and chart values are read only
// for the requested group, after resolving their internal relationships.
#pragma once

#include "xlsx_drawings.h"

namespace pulse::preview::xlsx {

struct DrawingList {
    std::string id;
    std::vector<Graphic> objects;

    void Defer(std::wstring& records, auto escape) const {
        records.clear();
        records.reserve(objects.size() * 96);
        for (size_t i = 0; i < objects.size(); ++i) {
            const auto token = kDrawingChunkBase + i / kDrawingBatch;
            AppendGraphicRecord(records, objects[i], L"defer", std::to_wstring(token), 0, 0, escape);
        }
    }

    std::span<const Graphic> Group(uint32_t token) const {
        if (token < kDrawingChunkBase || token - kDrawingChunkBase > (kSheetDrawingLimit - 1) / kDrawingBatch)
            return {};
        const size_t first = (token - kDrawingChunkBase) * kDrawingBatch;
        if (first >= objects.size()) return {};
        return std::span<const Graphic>(objects).subspan(first, (std::min<size_t>)(kDrawingBatch, objects.size() - first));
    }
};

template<class Reader>
bool ReadDrawingList(const std::wstring& path, const std::string& sheet, const std::vector<unsigned>& theme,
                     uint64_t& total, ULONGLONG started, ULONGLONG deadline_ms, DrawingList& list) {
    using K = typename Reader::Kind;
    const auto done = [&] { return IsCurrentRequestCancelled() || GetTickCount64() - started >= deadline_ms; };
    const auto xml = [&](const std::string& name, size_t cap) {
        std::vector<unsigned char> bytes;
        if (done() || !ReadZipEntry(path, name, cap, bytes, nullptr) || bytes.empty()) return std::string{};
        total += bytes.size();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    // A sheet's drawing tag follows sheetData and may not be available for
    // many row pages. Accept only the unique internal drawing relationship.
    std::string part;
    const auto rels = xml(RelationshipsPart(sheet), 1u << 20);
    if (rels.empty()) return !done();
    Reader r(rels);
    for (auto k = r.Next(); k != K::End; k = r.Next()) {
        if (done()) return false;
        if (k != K::Open || r.name() != "Relationship" || !RelationshipTypeIs(r.Attr("Type"), "drawing") ||
            !InternalPartTarget(r.Attr("TargetMode"), r.Attr("Target"))) continue;
        const auto id = r.Attr("Id");
        if (id.empty() || id.size() > 256) continue;
        if (!part.empty()) return true;
        list.id = id;
        part = ResolvePartTarget(sheet, r.Attr("Target"));
    }
    if (part.empty()) return !done();
    const auto drawing = xml(part, 16u << 20);
    if (drawing.empty()) return !done();

    // Resolve each media relationship once. Scanning the complete relationship
    // XML for each object is quadratic on large dashboards.
    struct Target {
        bool chart;
        std::string part;
    };
    std::map<std::string, Target> targets;
    const auto media = xml(RelationshipsPart(part), 4u << 20);
    Reader links(media);
    for (auto k = links.Next(); k != K::End; k = links.Next()) {
        if (done()) return false;
        if (k != K::Open || links.name() != "Relationship" ||
            !InternalPartTarget(links.Attr("TargetMode"), links.Attr("Target"))) continue;
        const auto id = links.Attr("Id"), type = links.Attr("Type");
        const bool chart = RelationshipTypeIs(type, "chart");
        if (id.empty() || id.size() > 256 || (!chart && !RelationshipTypeIs(type, "image"))) continue;
        auto [it, inserted] = targets.emplace(std::string(id), Target{chart, ResolvePartTarget(part, links.Attr("Target"))});
        if (!inserted) it->second.part.clear();
    }
    const auto finished = [&] { return list.objects.size() >= kSheetDrawingLimit || done(); };
    size_t path_chars = 0;
    const auto emit = [&](Graphic&& g) {
        if (finished() || g.kind.empty() || g.from[0] >= 16384 || g.from[1] >= 1048576 ||
            g.to[0] >= 16384 || g.to[1] >= 1048576 ||
            g.from[2] > 128000000 || g.from[3] > 128000000 || g.to[2] > 128000000 || g.to[3] > 128000000)
            return;
        if (!g.two && (!g.to[2] || !g.to[3]) && (!IsConnector(g.kind) || (!g.to[2] && !g.to[3]))) return;
        if (g.kind == L"chart" || g.kind == L"pic") {
            const auto found = targets.find(g.image);
            if (found == targets.end() || found->second.part.empty() || found->second.chart != (g.kind == L"chart"))
                return;
            g.image = found->second.part;
        }
        if (g.path.size() > (4u << 20) - path_chars) return;
        path_chars += g.path.size();
        list.objects.push_back(std::move(g));
    };
    Reader x(drawing);
    for (auto k = x.Next(); k != K::End && !finished(); k = x.Next()) {
        if (k != K::Open) continue;
        if (x.name() == "oneCellAnchor" || x.name() == "twoCellAnchor" || x.name() == "absoluteAnchor")
            ReadDrawingAnchor(x, theme, emit, finished);
    }
    return !done();
}

} // namespace pulse::preview::xlsx
