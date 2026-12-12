#pragma once

// Included inside presentation_document.cpp. Keep logical colors distinct
// from lt1/dk1 until the slide's layout, master and theme have been resolved.
void ReadColorMap(IXmlReader* r, SlideColorMap& mapping) {
    constexpr const wchar_t* keys[] = {L"bg1", L"bg2", L"tx1", L"tx2", L"accent1", L"accent2", L"accent3",
                                      L"accent4", L"accent5", L"accent6", L"hlink", L"folHlink"};
    for (size_t i = 0; i < std::size(keys); ++i) {
        const auto value = Attr(r, keys[i]);
        const auto found = std::find(kThemeSlots.begin(), kThemeSlots.end(), value);
        if (found != kThemeSlots.end()) mapping.slots[i] = static_cast<uint8_t>(found - kThemeSlots.begin() + 1);
    }
}

uint8_t ParagraphAlignment(IXmlReader* r) {
    const auto value = Attr(r, L"algn");
    return value == L"ctr" ? 1 : value == L"r" ? 2 : value == L"l" ? 3 : 0;
}

void ReadBullet(IXmlReader* r, std::wstring_view name, SlideBullet& bullet) {
    if (name == L"buFont") {
        auto face = Attr(r, L"typeface");
        if (ValidTypeface(face)) bullet.face = std::move(face);
    } else if (name == L"buChar") {
        bullet.specified = true;
        auto symbol = Attr(r, L"char");
        if (symbol.size() == 1 || (symbol.size() == 2 && symbol[0] >= 0xD800 && symbol[0] <= 0xDBFF &&
                                   symbol[1] >= 0xDC00 && symbol[1] <= 0xDFFF)) bullet.symbol = std::move(symbol);
    } else if (name == L"buNone" || name == L"buAutoNum" || name == L"buBlip") {
        // Another bullet kind also cancels an inherited glyph.
        bullet.specified = true;
        bullet.symbol.clear();
    }
}

// Read only list-level defaults. Master and layout placeholder sample text
// belongs to the editor, never to a slide's content or search index.
struct SlideDefaultsReader {
    int depth = 0;
    SlideLevels* levels = nullptr;
    SlideDefault* level = nullptr;
    bool master = false, run = false, solid = false;

    void Begin(SlideLevels* local) {
        depth = 1;
        levels = local;
        master = !local;
    }

    void Visit(IXmlReader* r, XmlNodeType type, std::wstring_view name, Slide& slide) {
        if (type != XmlNodeType_Element && type != XmlNodeType_EndElement) return;
        const int base = master ? 2 : 1;
        if (type == XmlNodeType_Element) {
            ++depth;
            if (master && depth == 2) {
                if (name == L"titleStyle") levels = &slide.title_style;
                else if (name == L"bodyStyle") levels = &slide.body_style;
                else if (name == L"otherStyle") levels = &slide.other_style;
            } else if (levels && depth == base + 1) {
                if (name == L"defPPr") level = &(*levels)[9];
                else if (name.size() == 7 && name.starts_with(L"lvl") && name.ends_with(L"pPr") &&
                         name[3] >= L'1' && name[3] <= L'9')
                    level = &(*levels)[static_cast<uint8_t>(name[3] - L'1')];
                if (level) level->align = ParagraphAlignment(r);
            } else if (level && depth == base + 2 && name.starts_with(L"bu")) {
                ReadBullet(r, name, level->bullet);
            } else if (level && depth == base + 2 && name == L"defRPr") {
                run = true;
                ReadStyleAttributes(r, level->style);
            } else if (run && depth == base + 3) {
                solid = name == L"solidFill";
                if (name == L"latin" || name == L"ea") {
                    auto face = Attr(r, L"typeface");
                    if (ValidTypeface(face))
                        (name == L"latin" ? level->style.latin : level->style.east_asian) = std::move(face);
                }
            } else if (solid && depth == base + 4) {
                auto& style = level->style;
                if (name == L"srgbClr") style.has_color = ParseHexRgb(Attr(r, L"val"), style.rgb);
                if (name == L"schemeClr") style.has_color = ParseSchemeRgb(Attr(r, L"val"), style.rgb);
            }
            if (!r->IsEmptyElement()) return;
        }
        if (depth == base + 3) solid = false;
        if (depth == base + 2) run = false;
        if (depth == base + 1) level = nullptr;
        if (master && depth == 2) levels = nullptr;
        --depth;
    }
};

void ApplyLevels(SlideShape& shape, const SlideLevels& levels) {
    if (levels.empty()) return;
    for (auto& para : shape.paragraphs) {
        for (auto key : {para.level, uint8_t{9}}) {
            auto it = levels.find(key);
            if (it == levels.end()) continue;
            const auto& from = it->second;
            if (!para.align) para.align = from.align;
            if (!para.bullet.specified && from.bullet.specified) {
                para.bullet.specified = true;
                para.bullet.symbol = from.bullet.symbol;
            }
            if (para.bullet.face.empty()) para.bullet.face = from.bullet.face;
            auto& to = para.style;
            const auto& style = from.style;
            if (!to.points) to.points = style.points;
            if (to.bold < 0) to.bold = style.bold;
            if (!to.italic_set) { to.italic = style.italic; to.italic_set = style.italic_set; }
            if (!to.underline_set) { to.underline = style.underline; to.underline_set = style.underline_set; }
            if (!to.strike_set) { to.strike = style.strike; to.strike_set = style.strike_set; }
            if (!to.has_color && style.has_color) { to.has_color = true; to.rgb = style.rgb; }
            if (to.script == SlideScript::Unspecified) to.script = style.script;
            if (to.latin.empty()) to.latin = style.latin;
            if (to.east_asian.empty()) to.east_asian = style.east_asian;
        }
    }
}

// A slide identifies its layout placeholder by idx. Master indices can
// represent a different role (e.g. column 2 in a layout and date on master).
std::wstring MasterPlaceholderKey(const DesignPart& master, const std::wstring& index, std::wstring_view type) {
    const auto role = [](std::wstring_view name) -> std::wstring_view {
        if (name == L"ctrTitle") return L"title";
        if (name.empty() || name == L"obj" || name == L"subTitle") return L"body";
        return name;
    };
    const auto wanted = role(type);
    auto same = master.placeholders.find(index);
    if (same != master.placeholders.end() && role(same->second.placeholder_type) == wanted) return index;
    const std::wstring* found = nullptr;
    for (const auto& [id, frame] : master.placeholders) {
        if (role(frame.placeholder_type) != wanted) continue;
        if (found) return {};
        found = &id;
    }
    return found ? *found : std::wstring{};
}

void InheritAppearance(SlideShape& shape, const DesignPart* layout, const DesignPart* master,
                       const std::wstring& master_key) {
    if (shape.placeholder.empty()) return;
    shape.kind = PhKind(shape.placeholder_type);
    for (const auto* part : {layout, master}) {
        if (!part) continue;
        const auto it = part->styles.find(part == master ? master_key : shape.placeholder);
        if (it == part->styles.end()) continue;
        const auto& from = part->content.shapes[it->second];
        if (!shape.has_fill && !shape.no_fill) {
            shape.no_fill = from.no_fill;
            if (from.has_fill) {
                shape.has_fill = true;
                shape.fill_rgb = from.fill_rgb;
                shape.opacity = from.opacity;
                shape.gradient = from.gradient;
            }
        }
        if (!shape.has_line && !shape.no_line) {
            shape.has_line = from.has_line;
            shape.no_line = from.no_line;
            shape.line_rgb = from.line_rgb;
        }
        if (!shape.has_width && from.has_width) { shape.line_pt = from.line_pt; shape.has_width = true; }
        if (!shape.has_anchor && from.has_anchor) { shape.anchor = from.anchor; shape.has_anchor = true; }
        ApplyLevels(shape, from.levels);
    }
    if (!master) return;
    const auto& style = master->content;
    const bool title = shape.kind == SlidePhKind::Title || shape.kind == SlidePhKind::CenterTitle;
    const bool body = shape.kind == SlidePhKind::Body || shape.kind == SlidePhKind::Subtitle;
    ApplyLevels(shape, title ? style.title_style : body ? style.body_style : style.other_style);
}
