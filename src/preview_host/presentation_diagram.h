#pragma once

// Included by presentation_layers.h. This is a fallback for a data model
// without a usable producer drawing, not a SmartArt layout interpreter.
namespace diagram_preview {

struct Node {
    std::wstring id, text;
    uint32_t color = UINT32_MAX;
    size_t ordinal = 0, level = 0;
    bool attached = false, placeholder = false;
    std::vector<size_t> children;
    std::vector<SlideTextRun> runs;
    SlideBox box;
};

struct Link {
    std::wstring from, to;
    size_t order;
};

struct Model {
    std::wstring drawing_id, layout_id, document_id;
    std::vector<Node> nodes;
    std::vector<Link> links;
    std::vector<size_t> order;
    std::vector<uint32_t> colors;
    size_t leaves = 0, levels = 1;
    bool connected = false, ordered = false, invalid = false, clipped = false;

    static bool Color(IXmlReader* r, std::wstring_view name, uint32_t& color) {
        if (name == L"srgbClr") return ParseHexRgb(Attr(r, L"val"), color);
        return name == L"schemeClr" && ParseSchemeRgb(Attr(r, L"val"), color);
    }

    bool Parse(const std::vector<uint8_t>& bytes, bool formatting = false) {
        std::vector<std::wstring> path;
        Node* node = nullptr;
        bool root = false, document = false;
        size_t chars = 0, run_start = 0, style_count = 0;
        SlideTextStyle style;
        auto under = [&](std::wstring_view name) { return !path.empty() && path.back() == name; };
        if (!Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view name) {
            if (type == XmlNodeType_EndElement) {
                if (formatting && node && (name == L"r" || name == L"fld") && path.size() == 6 &&
                    node->text.size() > run_start && style != SlideTextStyle{}) {
                    if (style_count < 4096 && node->runs.size() < 256) {
                        ++style_count;
                        node->runs.push_back({{static_cast<UINT32>(run_start),
                                               static_cast<UINT32>(node->text.size() - run_start)}, std::move(style)});
                    } else clipped = true;
                }
                if (name == L"pt" && path.size() == 3) { node = nullptr; document = false; }
                if (!path.empty()) path.pop_back();
                return;
            }
            if (type != XmlNodeType_Element) {
                if (node && under(L"t") && path.size() >= 6 &&
                    (type == XmlNodeType_Text || type == XmlNodeType_CDATA || type == XmlNodeType_Whitespace)) {
                    const wchar_t* p = nullptr;
                    UINT length = 0;
                    if (SUCCEEDED(r->GetValue(&p, &length)) && p) {
                        size_t add = (std::min)({size_t(length), 8192 - node->text.size(), 131072 - chars});
                        if (add && add < length && p[add - 1] >= 0xD800 && p[add - 1] <= 0xDBFF) --add;
                        node->text.append(p, add);
                        chars += add;
                        if (add < length) clipped = true;
                    } else clipped = true;
                }
                return;
            }
            const bool empty = r->IsEmptyElement() != FALSE;
            if (path.empty()) root = name == L"dataModel";
            if (name == L"dataModelExt") {
                drawing_id = Attr(r, L"relId");
                if (drawing_id.empty()) drawing_id = RelIdAttr(r);
                if (drawing_id.size() > 256) { drawing_id.clear(); clipped = true; }
            } else if (name == L"pt" && path.size() == 2 && under(L"ptLst")) {
                const auto kind = Attr(r, L"type");
                auto id = Attr(r, L"modelId");
                if (id.size() > 128) { id.clear(); clipped = true; }
                document = !empty && kind == L"doc";
                if (kind == L"doc") document_id = std::move(id);
                else if (!empty && (kind.empty() || kind == L"node" || kind == L"asst")) {
                    if (nodes.size() < 128) {
                        node = &nodes.emplace_back();
                        node->id = std::move(id);
                    } else invalid = true;
                }
            } else if (name == L"prSet" && under(L"pt")) {
                if (document) {
                    layout_id = Attr(r, L"loTypeId");
                    if (layout_id.size() > 512) { layout_id.clear(); clipped = true; }
                }
                if (node) node->placeholder = XmlTrue(Attr(r, L"phldr"));
            } else if (formatting && node && path.size() == 5 && (name == L"r" || name == L"fld")) {
                style = {};
                run_start = node->text.size();
            } else if (formatting && node && path.size() == 6 && name == L"rPr") {
                ReadStyleAttributes(r, style);
            } else if (formatting && node && path.size() == 7 && under(L"rPr") && (name == L"latin" || name == L"ea")) {
                auto face = Attr(r, L"typeface");
                if (ValidTypeface(face)) (name == L"latin" ? style.latin : style.east_asian) = std::move(face);
            } else if (formatting && node && path.size() == 8 && path[6] == L"rPr" && under(L"solidFill")) {
                if (Color(r, name, style.rgb)) style.has_color = true;
            } else if (node && under(L"solidFill") && path.size() == 5 && path[3] == L"spPr") {
                Color(r, name, node->color);
            } else if (node && (name == L"p" || name == L"br") && !node->text.empty() &&
                       node->text.back() != L'\n') {
                if (node->text.size() >= 8192 || chars >= 131072) clipped = true;
                else { node->text.push_back(L'\n'); ++chars; }
            } else if (name == L"cxn" && under(L"cxnLst")) {
                const auto kind = Attr(r, L"type");
                if (kind.empty() || kind == L"parOf") {
                    const auto from = Attr(r, L"srcId"), to = Attr(r, L"destId"), rank = Attr(r, L"srcOrd");
                    size_t ordinal = 0;
                    if (links.size() < 512 && !from.empty() && !to.empty() && from.size() <= 128 &&
                        to.size() <= 128 && rank.size() <= 9 && rank.find_first_not_of(L"0123456789") == std::wstring::npos) {
                        for (wchar_t c : rank) ordinal = ordinal * 10 + static_cast<size_t>(c - L'0');
                        links.push_back({from, to, ordinal});
                    } else invalid = true;
                }
            }
            if (!empty) path.emplace_back(name.substr(0, 32));
        }) || !root || IsCurrentRequestCancelled()) return false;
        Arrange();
        return true;
    }

    void Arrange() {
        std::map<std::wstring, size_t> ids;
        std::vector<size_t> visible;
        for (size_t i = 0; i < nodes.size(); ++i) {
            auto& n = nodes[i];
            if (n.placeholder || !HasVisibleText(n.text)) continue;
            if (!n.id.empty() && !ids.emplace(n.id, i).second) { invalid = true; continue; }
            visible.push_back(i);
        }
        auto compare = [&](size_t a, size_t b) { return nodes[a].ordinal < nodes[b].ordinal; };
        std::vector<size_t> roots;
        std::set<size_t> children;
        ordered = !visible.empty();
        for (const auto& link : links) {
            auto target = ids.find(link.to);
            if (target == ids.end()) continue;
            const auto parent = ids.find(link.from);
            if (parent == ids.end() && link.from != document_id) continue;
            auto& child = nodes[target->second];
            if (child.attached) { invalid = true; continue; }
            child.attached = true;
            child.ordinal = link.order;
            if (parent != ids.end()) {
                nodes[parent->second].children.push_back(target->second);
                children.insert(target->second);
            }
        }
        for (size_t i : visible) {
            if (!nodes[i].attached) ordered = false;
            if (!children.contains(i)) roots.push_back(i);
        }
        // Never invent a parent for an orphan, or a connector for a cycle.
        auto visit = [&](auto&& self, size_t i, size_t depth) -> void {
            auto& n = nodes[i];
            n.level = depth;
            levels = (std::max)(levels, depth + 1);
            order.push_back(i);
            const size_t first = leaves;
            if (n.children.empty()) ++leaves;
            std::stable_sort(n.children.begin(), n.children.end(), compare);
            for (auto j : n.children) self(self, j, depth + 1);
            n.box.x = static_cast<double>(first) + .5 * static_cast<double>(leaves - first);
        };
        std::stable_sort(roots.begin(), roots.end(), compare);
        // Equal or omitted ranks can still be listed in source order, but
        // the data does not specify a direction for a process or cycle.
        for (size_t i = 1; i < roots.size(); ++i)
            if (nodes[roots[i - 1]].ordinal == nodes[roots[i]].ordinal) ordered = false;
        for (auto i : roots) visit(visit, i, 0);
        if (invalid || order.size() != visible.size()) {
            order = std::move(visible);
            invalid = true;
            ordered = false;
        } else connected = !children.empty();
    }

    bool Layout(const std::vector<uint8_t>& bytes) {
        bool found = false;
        return Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view n) {
            if (type == XmlNodeType_Element && n == L"layoutDef") {
                auto id = Attr(r, L"uniqueId");
                if (!id.empty() && id.size() <= 512) { layout_id = std::move(id); found = true; }
            }
        }) && found;
    }

    bool Colors(const std::vector<uint8_t>& bytes) {
        bool node_style = false, fill = false;
        return Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view n) {
            const bool start = type == XmlNodeType_Element;
            if (n == L"styleLbl")
                node_style = start && Attr(r, L"name").starts_with(L"node");
            if (n == L"fillClrLst") fill = node_style && start && !r->IsEmptyElement() && colors.empty();
            uint32_t rgb = 0;
            if (fill && start && Color(r, n, rgb)) {
                if (colors.size() < 16) colors.push_back(rgb);
                else clipped = true;
            }
        }) && !colors.empty();
    }

    bool Draw(Slide& slide, double width, double height, bool& partial) {
        if (order.empty() || !(width > 0 && height > 0 && width < 1e6 && height < 1e6)) return false;
        if (!ordered || order.size() != links.size()) partial = true;
        auto shape = [&](SlideGeometry geometry, SlideBox box, uint32_t color) -> SlideShape& {
            slide.layers.push_back({SlideLayer::Shape, slide.shapes.size()});
            auto& item = slide.shapes.emplace_back();
            item.geometry = geometry;
            item.box = box;
            item.has_fill = geometry != SlideGeometry::Line;
            item.has_line = !item.has_fill;
            item.line_pt = 1.5;
            item.fill_rgb = item.line_rgb = color;
            return item;
        };
        const double count = static_cast<double>(order.size());
        const double columns = static_cast<double>(leaves), rows = static_cast<double>(levels);
        for (auto& c : layout_id) c = static_cast<wchar_t>(std::towlower(c));
        const bool process = !connected && ordered && (layout_id.find(L"process") != std::wstring::npos ||
                             layout_id.find(L"flow") != std::wstring::npos || layout_id.find(L"chevron") != std::wstring::npos);
        const bool cycle = !connected && ordered && count >= 3 && count <= 10 &&
                           layout_id.find(L"cycle") != std::wstring::npos;
        const bool matrix = !connected && !invalid && count >= 2 && count <= 16 &&
                            layout_id.find(L"matrix") != std::wstring::npos;
        if (cycle) {
            // Position the first ordered sibling at twelve o'clock. Only a
            // cycle layout plus an ordered sibling set implies a closing arrow.
            const double step = 2 * std::numbers::pi / count;
            const double w = (std::min)(.30, 1.55 / count), h = (std::min)(.23, 1.45 / count);
            for (size_t j = 0; j < order.size(); ++j) {
                const double a = static_cast<double>(j) * step;
                nodes[order[j]].box = {.5 + (.47 - w / 2) * std::sin(a) - w / 2,
                                       .5 - (.47 - h / 2) * std::cos(a) - h / 2, w, h};
            }
            for (size_t j = 0; j < order.size(); ++j) {
                const auto& a = nodes[order[j]].box;
                const auto& b = nodes[order[(j + 1) % order.size()]].box;
                const double dx = (b.x - a.x) * width, dy = (b.y - a.y) * height;
                const double length = std::hypot(dx, dy);
                // Reserve a corridor clear of both labels, including the
                // arrowhead's thickness after the rotation.
                const double gap = (std::max)(std::abs(dx) - w * width, std::abs(dy) - h * height);
                if (gap < 5 || length < 10) { partial = true; continue; }
                const double arrow = (std::min)(length * .36, gap * .75);
                const double aw = arrow / width, ah = (std::min)(arrow * .58, height * .065) / height;
                SlideBox box{(a.x + b.x + w - aw) / 2, (a.y + b.y + h - ah) / 2, aw, ah};
                box.degrees = std::atan2(dy, dx) * 180 / std::numbers::pi;
                box.Orient(width / height);
                shape(SlideGeometry::Right, box, 0x60748A);
            }
        } else if (matrix) {
            const double cols = std::ceil(std::sqrt(count)), lines = std::ceil(count / cols);
            for (size_t j = 0; j < order.size(); ++j) {
                const double i = static_cast<double>(j);
                nodes[order[j]].box = {(std::fmod(i, cols) + .035) / cols,
                                       (std::floor(i / cols) + .04) / lines, .93 / cols, .92 / lines};
            }
        } else if (connected && width / columns >= 52 && height / rows >= 22) {
            if (layout_id.find(L"hierarch") == std::wstring::npos && layout_id.find(L"orgchart") == std::wstring::npos &&
                layout_id.find(L"organization") == std::wstring::npos) partial = true;
            for (auto i : order) {
                auto& n = nodes[i];
                n.box = {(n.box.x - .44) / columns, (static_cast<double>(n.level) + .1) / rows,
                         .88 / columns, .68 / rows};
            }
            auto link = [&](double x, double y, double w, double h) {
                if (w > 0 || h > 0) shape(SlideGeometry::Line, {x, y, w, h}, 0x77879A);
            };
            for (auto i : order) {
                const auto& n = nodes[i];
                if (n.children.empty()) continue;
                const auto center = [](const SlideBox& b) { return b.x + b.w * .5; };
                const double y = n.box.y + n.box.h, joint = y + .16 / rows;
                link(center(n.box), y, 0, joint - y);
                const double x = center(nodes[n.children.front()].box);
                link(x, joint, center(nodes[n.children.back()].box) - x, 0);
                for (auto j : n.children) {
                    const auto& b = nodes[j].box;
                    link(center(b), joint, 0, b.y - joint);
                }
            }
        } else if (process && ((width >= height && width / count >= 56) || height / count >= 30)) {
            const bool across = width >= height && width / count >= 56;
            const double step = 1 / count;
            for (size_t j = 0; j < order.size(); ++j) {
                const double pos = static_cast<double>(j) * step;
                nodes[order[j]].box = across ? SlideBox{pos + .09 * step, .19, .82 * step, .62}
                                              : SlideBox{.08, pos + .1 * step, .84, .8 * step};
                if (!j) continue;
                if (across) {
                    const double h = (std::min)(.16, .18 * step * width / height);
                    shape(SlideGeometry::Right, {pos - .07 * step, .5 - h / 2, .14 * step, h}, 0x60748A);
                } else {
                    const double w = (std::min)(.12, .2 * step * height / width);
                    shape(SlideGeometry::Down, {.5 - w / 2, pos - .08 * step, w, .16 * step}, 0x60748A);
                }
            }
        } else {
            if (connected || layout_id.find(L"list") == std::wstring::npos) partial = true;
            const double cols = (std::min)(count, std::ceil(count / (std::max)(1., std::floor(height / 42))));
            const double lines = std::ceil(count / cols);
            for (size_t j = 0; j < order.size(); ++j) {
                auto& n = nodes[order[j]];
                const double index = static_cast<double>(j);
                const double indent = connected ? (std::min)(.4, static_cast<double>(n.level) * .055) : 0;
                n.box = {(std::floor(index / lines) + .035 + indent) / cols,
                         (std::fmod(index, lines) + .07) / lines, (.93 - indent) / cols, .86 / lines};
            }
        }
        uint32_t accent = 0;
        ParseSchemeRgb(L"accent1", accent);
        for (size_t j = 0; j < order.size(); ++j) {
            if (IsCurrentRequestCancelled()) return false;
            auto& n = nodes[order[j]];
            const auto fill = n.color != UINT32_MAX ? n.color : colors.empty() ? accent : colors[j % colors.size()];
            auto& card = shape(matrix ? SlideGeometry::Rectangle : SlideGeometry::Rounded, n.box, fill);
            card.anchor = 1;
            card.diagram_label = true;
            auto& p = card.paragraphs.emplace_back();
            p.text = n.text;
            p.align = 1;
            if (n.runs.size() == 1 && !n.runs.front().range.startPosition &&
                n.runs.front().range.length == p.text.size()) p.style = std::move(n.runs.front().style);
            else p.runs = std::move(n.runs);
            if (!p.style.points) p.style.points = (std::clamp)(height * n.box.h * .36, 6., 24.);
            if (p.style.bold < 0) p.style.bold = connected && !n.level ? 1 : 0;
        }
        return true;
    }
};

} // namespace diagram_preview
