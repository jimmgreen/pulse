#pragma once

// Included inside presentation_document.cpp. Each layer owns its relationship
// namespace. Even rId1 may point to a different member in each of these parts.
std::wstring PartDir(const std::wstring& part) {
    return part.substr(0, part.find_last_of(L'/') + 1);
}

std::wstring RelsName(const std::wstring& part) {
    const auto dir = PartDir(part);
    return dir + L"_rels/" + part.substr(dir.size()) + L".rels";
}

SlideRels ReadPartRels(const std::wstring& path, const std::wstring& part) {
    std::vector<uint8_t> bytes;
    SlideRels rels;
    if (!IsCurrentRequestCancelled() && ReadZipEntry(path, ToUtf8(RelsName(part)), 1 << 20, bytes, nullptr) &&
        !Rels(bytes, rels)) rels.clear();
    return rels;
}

std::wstring LinkedPart(const SlideRels& rels, const std::wstring& part,
                        std::wstring_view type, std::wstring_view id = {}) {
    const Rel* found = nullptr;
    for (const auto& [key, rel] : rels) {
        if ((!id.empty() && id != key) || !rel.type.ends_with(type)) continue;
        if (found) return {};
        found = &rel;
    }
    if (!found || found->target.empty() || found->target.size() > 4096 ||
        found->target.find(L':') != std::wstring::npos || found->target.starts_with(L"//")) return {};
    return ResolvePartName(PartDir(part), found->target);
}

bool ReadDesignXml(PptxSession& session, const std::wstring& part, std::vector<uint8_t>& bytes) {
    constexpr size_t limit = 32u << 20;
    if (IsCurrentRequestCancelled() || session.layout_bytes >= limit ||
        !ReadZipEntry(session.path, ToUtf8(part), (std::min)(size_t{2} << 20, limit - session.layout_bytes),
                      bytes, nullptr)) return false;
    session.layout_bytes += bytes.size();
    return true;
}

const DesignPart* LoadDesign(PptxSession& session, const std::wstring& part, bool master) {
    if (part.empty()) return nullptr;
    if (auto it = session.designs.find(part); it != session.designs.end())
        return it->second.content.part_w.empty() ? nullptr : &it->second;
    if (session.designs.size() >= 128) return nullptr;
    auto& design = session.designs[part];
    std::vector<uint8_t> bytes;
    size_t style_bytes = 0;
    bool cut = false;
    auto& tree = design.content;
    if (!ReadDesignXml(session, part, bytes) ||
        !ReadSlideTree(bytes, tree, master ? L"sldMaster" : L"sldLayout",
                       session.slide_w_pt * 12700, session.slide_h_pt * 12700, style_bytes, cut)) {
        tree = Slide{};
        if (IsCurrentRequestCancelled()) session.designs.erase(part);
        return nullptr;
    }
    tree.part_w = part;
    auto remember = [&](const auto& shape) {
        if (!shape.placeholder.empty() && (shape.box.Valid() || shape.explicit_geometry))
            design.placeholders.try_emplace(shape.placeholder, static_cast<const SlideFrame&>(shape));
    };
    for (const auto& shape : tree.shapes) remember(shape);
    for (const auto& picture : tree.pictures) remember(picture);
    design.rels = ReadPartRels(session.path, part);
    if (IsCurrentRequestCancelled()) {
        session.designs.erase(part);
        return nullptr;
    }
    design.parent = LinkedPart(design.rels, part, master ? L"/theme" : L"/slideMaster");
    return &design;
}

SlidePalette LoadPalette(PptxSession& session, const std::wstring& part) {
    if (part.empty()) return {};
    if (auto it = session.themes.find(part); it != session.themes.end()) return it->second;
    std::vector<uint8_t> bytes;
    if (session.themes.size() >= 128 || !ReadDesignXml(session, part, bytes)) return {};
    SlidePalette palette;
    bool scheme = false;
    size_t index = kThemeSlots.size();
    if (!Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view n) {
            if (n == L"clrScheme") {
                scheme = type == XmlNodeType_Element && !r->IsEmptyElement();
            } else if (scheme && type == XmlNodeType_Element) {
                if (n == L"srgbClr" || n == L"sysClr") {
                    if (index < kThemeSlots.size())
                        ParseHexRgb(Attr(r, n == L"sysClr" ? L"lastClr" : L"val"), palette.colors[index]);
                } else {
                    const auto it = std::find(kThemeSlots.begin(), kThemeSlots.end(), n);
                    if (it != kThemeSlots.end()) index = it - kThemeSlots.begin();
                }
            } else if (type == XmlNodeType_EndElement && index < kThemeSlots.size() && n == kThemeSlots[index]) {
                index = kThemeSlots.size();
            }
        })) return {};
    session.themes.emplace(part, palette);
    return palette;
}

// SmartArt's saved drawing contains the producer's final layout, including
// manual node positions. Never substitute a guessed arrangement for a missing drawing.
bool ReadDiagram(PptxSession& session, const Slide& source, const SlideChart& frame,
                 const SlideRels& rels, Slide& diagram, size_t& budget, std::vector<std::wstring>* text) {
    auto read = [&](const std::wstring& part, std::vector<uint8_t>& bytes) {
        if (part.empty() || !budget || IsCurrentRequestCancelled() ||
            !ReadZipEntry(session.path, ToUtf8(part), (std::min)(budget, size_t{4} << 20), bytes, nullptr))
            return false;
        budget -= bytes.size();
        return true;
    };
    const auto data = LinkedPart(rels, source.part_w, L"/diagramData", frame.rel_id);
    std::vector<uint8_t> bytes;
    std::wstring rid;
    std::vector<std::wstring> labels;
    bool node = false, run = false;
    if (!read(data, bytes) || !Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view n) {
            if (type == XmlNodeType_Element && n == L"dataModelExt") {
                rid = Attr(r, L"relId");
                if (rid.empty()) rid = RelIdAttr(r);
            } else if (text && n == L"pt") {
                const auto kind = type == XmlNodeType_Element ? Attr(r, L"type") : L"";
                node = type == XmlNodeType_Element && !r->IsEmptyElement() &&
                       (kind.empty() || kind == L"node" || kind == L"asst");
            } else if (node && n == L"t") {
                run = type == XmlNodeType_Element && !r->IsEmptyElement();
            } else if (node && type == XmlNodeType_Element && n == L"p") {
                labels.emplace_back();
            } else if (node && run && !labels.empty() && (type == XmlNodeType_Text || type == XmlNodeType_CDATA)) {
                const wchar_t* p = nullptr;
                UINT len = 0;
                if (SUCCEEDED(r->GetValue(&p, &len)) && p) labels.back().append(p, len);
            }
        })) return false;
    const size_t initial = text ? text->size() : 0;
    if (text) {
        for (auto& label : labels)
            if (HasVisibleText(label)) text->push_back(std::move(label));
    }
    const auto data_rels = ReadPartRels(session.path, data);
    diagram.part_w = LinkedPart(data_rels, data, L"/diagramDrawing", rid);
    if (diagram.part_w.empty() && !rid.empty())
        diagram.part_w = LinkedPart(rels, source.part_w, L"/diagramDrawing", rid);
    if (!read(diagram.part_w, bytes)) return false;
    size_t style_bytes = 0;
    bool cut = false;
    const auto box = frame.box;
    if (!ReadSlideTree(bytes, diagram, L"drawing", session.slide_w_pt * 12700 * box.w,
                       session.slide_h_pt * 12700 * box.h, style_bytes, cut) || diagram.layers.empty())
        return false;
    if (text && initial == text->size())
        text->insert(text->end(), diagram.text.begin(), diagram.text.end());
    auto place = [box](SlideBox& b) {
        if (b.x < 0) return;
        b.Place(box, box.w, box.h, box.x, box.y);
    };
    for (auto& shape : diagram.shapes) place(shape.box);
    for (auto& pic : diagram.pictures) place(pic.box);
    for (auto& table : diagram.tables) place(table.box);
    for (auto& chart : diagram.charts) place(chart.box);
    return true;
}

void AddLayer(SlideResources& resources, const Slide& source, SlideLayer layer, const SlideRels& rels) {
    if (layer.kind == SlideLayer::Picture) {
        resources.Place(source.pictures[layer.index], rels, PartDir(source.part_w));
    } else if (layer.kind == SlideLayer::Chart) {
        const auto& chart = source.charts[layer.index];
        resources.chart_parts.emplace(&chart, ToUtf8(LinkedPart(rels, source.part_w, L"/chart", chart.rel_id)));
    } else if (layer.kind == SlideLayer::Shape || layer.kind == SlideLayer::Table) {
        resources.painted = true;
    }
    resources.layers.push_back({&source, layer});
}

void PrepareSlide(PptxSession& session, Slide& slide, SlideResources& resources) {
    const auto rels = ReadPartRels(session.path, slide.part_w);
    const auto* layout = LoadDesign(session, LinkedPart(rels, slide.part_w, L"/slideLayout"), false);
    const auto* master = layout ? LoadDesign(session, layout->parent, true) : nullptr;
    if (master) resources.palette = LoadPalette(session, master->parent);
    auto inherit_frame = [&](auto& shape) {
        if (shape.placeholder.empty()) return;
        for (const auto* part : {layout, master}) {
            if (!part) continue;
            const auto it = part->placeholders.find(shape.placeholder);
            if (it == part->placeholders.end()) continue;
            // A placeholder can supply only the transform or only the outline.
            // An explicit rect on the slide also overrides a shaped template.
            const auto& frame = it->second;
            if (!shape.explicit_geometry && frame.explicit_geometry) {
                shape.geometry = frame.geometry;
                shape.paths = frame.paths;
                shape.explicit_geometry = true;
            }
            const bool allow_flat = shape.paths != nullptr;
            if (!shape.box.Valid(allow_flat) && frame.box.Valid(allow_flat)) shape.box = frame.box;
            if (shape.box.Valid(allow_flat) && shape.explicit_geometry) break;
        }
    };
    for (auto& shape : slide.shapes) inherit_frame(shape);
    for (auto& picture : slide.pictures) inherit_frame(picture);
    auto background = [&](const Slide& source, const SlideRels& links) {
        if (source.has_bg) {
            resources.paper = resources.palette.Resolve(source.bg_rgb);
            if (!source.bg_gradient.stops.empty()) resources.paper_gradient = &source.bg_gradient;
            resources.painted = true;
        }
        if (!source.background.rel_id.empty()) {
            resources.background = &source.background;
            resources.Place(source.background, links, PartDir(source.part_w));
            return true;
        }
        return source.has_bg;
    };
    if (!background(slide, rels) && layout && !background(layout->content, layout->rels) && master)
        background(master->content, master->rels);

    // The render list borrows these objects until EndDraw. Reserve before recording pointers.
    resources.diagrams.reserve(8);
    slide.diagram_text.clear();
    size_t budget = kPartLimit;
    auto add = [&](const Slide& source, const SlideRels& links) {
        for (auto layer : source.layers) {
            if (IsCurrentRequestCancelled()) return;
            if (&source != &slide && layer.kind == SlideLayer::Shape &&
                !source.shapes[layer.index].placeholder.empty()) continue;
            if (&source != &slide && layer.kind == SlideLayer::Picture &&
                !source.pictures[layer.index].placeholder.empty()) continue;
            if (layer.kind == SlideLayer::Diagram && resources.diagrams.size() < 8) {
                auto& drawing = resources.diagrams.emplace_back();
                if (ReadDiagram(session, source, source.diagrams[layer.index], links, drawing, budget,
                                &source == &slide ? &slide.diagram_text : nullptr)) {
                    const auto images = ReadPartRels(session.path, drawing.part_w);
                    for (auto child : drawing.layers) AddLayer(resources, drawing, child, images);
                    continue;
                }
            }
            AddLayer(resources, source, layer, links);
        }
    };
    if (master && layout->content.show_master && slide.show_master) add(master->content, master->rels);
    if (layout) add(layout->content, layout->rels);
    add(slide, rels);
    // A genuinely empty slide still has a visible page. Do this after resolving
    // layout and master artwork, never on a failed picture or chart decode.
    if (resources.layers.empty() && !resources.background && !slide.has_text) resources.painted = true;
    if (!IsCurrentRequestCancelled()) resources.Prepare(session.path);
}
