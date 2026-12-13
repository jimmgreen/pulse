#pragma once

// A PowerPoint 97-2003 shape can have a picture as its down-level view
// and its only editable text in the OfficeArt properties of that same shape.
struct LegacyShapeText {
    size_t packages = 0, packed_left = 16u << 20, xml_left = 16u << 20;
    size_t added = 0;
    size_t shapes_left = 8192, paragraphs_left = 16384, properties_left = 262144;
    size_t style_bytes = kTotalLimit - (4u << 20);
    double width = 0, height = 0;
    std::map<uint16_t, std::wstring> fonts;

    struct Frame {
        Rec primary, tertiary, anchor, style, child_space;
        SlideBox box;
        uint32_t flags = 0;
        size_t first = 0, last = 0;
        uint16_t kind = 0;
        uint32_t text_type = 4;
        std::unique_ptr<SlideShape> imported;

        void Observe(const std::vector<uint8_t>& s, const Rec& r) {
            if (r.type == 0xF009) child_space = r;
            if (r.type == 0xF00A) {
                kind = r.instance;
                if (r.end - r.body >= 8) flags = CfbU32(s, r.body + 4);
            }
            if (r.type == 0xF00B) primary = r;
            if (r.type == 0xF122) tertiary = r;
            if (r.type == 0xF010 || r.type == 0xF00F) anchor = r;
            if (r.type == 4001) style = r;
            if (r.type == 3999 && r.end - r.body >= 4) text_type = CfbU32(s, r.body);
        }
    };
    std::vector<Frame> frames;
    std::vector<SlideGroup> groups;

    void Environment(const std::vector<uint8_t>& s, const Rec& env) {
        for (size_t i = env.body, n = 0; i < env.end && n < 256; ++n) {
            Rec table;
            if (!Record(s, i, env.end, table)) return;
            i = table.end;
            if (table.type != 2005) continue;
            for (size_t j = table.body, k = 0; j < table.end && k < 256; ++k) {
                Rec font;
                if (!Record(s, j, table.end, font)) return;
                j = font.end;
                if (font.type != 4023 || font.end - font.body < 64) continue;
                auto& name = fonts[font.instance];
                name.clear();
                for (size_t p = font.body; p < font.body + 64 && CfbU16(s, p); p += 2)
                    name.push_back(static_cast<wchar_t>(CfbU16(s, p)));
            }
            break;
        }
    }

    // Complex OfficeArt properties follow the fixed six-byte entries in table order.
    static bool Property(const std::vector<uint8_t>& s, const Rec& table, uint16_t wanted,
                         size_t& start, size_t& length) {
        if (table.container || table.instance > (table.end - table.body) / 6) return false;
        size_t data = table.body + size_t{6} * table.instance;
        for (size_t i = 0; i < table.instance; ++i) {
            const size_t field = table.body + i * 6;
            const auto flags = CfbU16(s, field);
            if (!(flags & 0x8000)) continue;
            const size_t size = CfbU32(s, field + 2);
            if (size > table.end - data) return false;
            if ((flags & 0x3fff) == wanted) {
                start = data;
                length = size;
                return size != 0;
            }
            data += size;
        }
        return false;
    }

    bool ShapeXml(const uint8_t* bytes, size_t size, std::vector<uint8_t>& xml) {
        if (size < 4 || size > (2u << 20) || size > packed_left || !xml_left ||
            ++packages > 512 || IsCurrentRequestCancelled()) return false;
        packed_left -= size;
        auto& api = codec_utils::SharedLibArchiveApi();
        using OpenMemory = int (*)(codec_utils::archive*, const void*, size_t);
        static const auto open_bytes = codec_utils::ResolveSystemDll<OpenMemory>(
            L"archiveint.dll", "archive_read_open_memory");
        if (!api.ready_zip || !open_bytes) return false;
        std::unique_ptr<codec_utils::archive, decltype(api.read_free)> reader(api.read_new(), api.read_free);
        if (!reader || api.support_format_zip_seekable(reader.get()) != codec_utils::kArchiveOk ||
            open_bytes(reader.get(), bytes, size) != codec_utils::kArchiveOk) return false;
        std::vector<uint8_t> relationships;
        for (size_t i = 0; i < 32; ++i) {
            if (IsCurrentRequestCancelled()) return false;
            codec_utils::archive_entry* entry = nullptr;
            const int result = api.next_header(reader.get(), &entry);
            if (result == codec_utils::kArchiveEof) {
                SlideRels links;
                return !xml.empty() && Rels(relationships, links) &&
                       LinkedPart(links, L"", L"/shapeXml") == L"drs/shapexml.xml";
            }
            if (result != codec_utils::kArchiveOk || !entry) return false;
            const auto* path = api.pathname_utf8(entry);
            if (!path) return false;
            const std::string_view name(path);
            const bool rels = name == "_rels/.rels";
            if (!rels && name != "drs/shapexml.xml") continue;
            auto& out = rels ? relationships : xml;
            const int64_t length = api.entry_size(entry);
            if (!out.empty() || !api.size_is_set(entry) || length <= 0 ||
                length > (rels ? 65536 : 524288) || static_cast<size_t>(length) > xml_left) return false;
            xml_left -= static_cast<size_t>(length);
            out.resize(static_cast<size_t>(length));
            for (size_t at = 0; at < out.size();) {
                if (IsCurrentRequestCancelled()) return false;
                const auto room = (std::min)(out.size() - at, size_t{32768});
                const auto got = api.read_data(reader.get(), out.data() + at, room);
                if (got <= 0 || static_cast<size_t>(got) > room) return false;
                at += static_cast<size_t>(got);
            }
            uint8_t extra = 0;
            if (api.read_data(reader.get(), &extra, 1) != 0) return false;
        }
        return false;
    }

    void Recover(const std::vector<uint8_t>& s, Frame& frame, Slide& slide, size_t& budget, bool& cut) {
        size_t start = 0, length = 0;
        if (!budget || IsCurrentRequestCancelled()) return;
        if (Property(s, frame.primary, 0x00C0, start, length) && !(length % 2) &&
            length <= (1u << 20) && length <= packed_left) {
            packed_left -= length;
            auto text = AtomText(s, Rec{4000, 0, false, start, start + length}, budget, cut);
            if (HasVisibleText(text)) {
                slide.text.push_back(std::move(text));
                ++added;
                return;
            }
        }
        if (!Property(s, frame.tertiary, 0x03A9, start, length)) return;
        std::vector<uint8_t> xml;
        if (!ShapeXml(s.data() + start, length, xml)) return;
        std::vector<std::wstring> lines;
        SlideTextIndex index{lines, budget};
        if (!ReadSlideText(xml, index, nullptr, L"sp")) return;
        if (index.clipped) cut = true;
        budget = index.remaining;
        // Some PowerPoint versions retain the editable DrawingML even for
        // shapes without text. Check that fallback for unsupported styling too.
        if (!index.clipped && width && height && frames.size() < 256 && shapes_left) {
            Slide drawing;
            bool partial = false;
            if (ReadSlideTree(xml, drawing, L"sp", width * 12700, height * 12700, style_bytes, partial) &&
                drawing.shapes.size() == 1 && drawing.shapes[0].box.Valid() && !partial &&
                drawing.pictures.empty() && drawing.layers.size() == 1) {
                auto& shape = drawing.shapes.front();
                // An empty a:p in a solid or gradient shape produces no
                // searchable text. It must not disqualify the painted shape.
                if (lines.empty() && std::none_of(shape.paragraphs.begin(), shape.paragraphs.end(),
                        [](const auto& para) { return HasVisibleText(para.text); })) shape.paragraphs.clear();
                if (shape.paragraphs.size() == lines.size() &&
                    (!lines.empty() || shape.has_fill || shape.has_line || !shape.gradient.stops.empty()))
                    frame.imported = std::make_unique<SlideShape>(std::move(shape));
            }
            if (frame.imported) {
                // Preserve the original typeface on a single full-length run.
                for (auto& para : frame.imported->paragraphs) {
                    if (para.runs.size() == 1 && para.runs[0].range.startPosition == 0 &&
                        para.runs[0].range.length == para.text.size()) {
                        para.style = std::move(para.runs[0].style);
                        para.runs.clear();
                    } else if (!para.runs.empty()) frame.imported->text_outline_pt = 0;
                }
            }
        }
        for (auto& line : lines) {
            if (!HasVisibleText(line)) continue;
            slide.text.push_back(std::move(line));
            ++added;
        }
    }

    // Client anchors are in eighths of a point, top first. Child anchors
    // and the group's coordinate rectangle are in the same local space, left first.
    SlideBox Coordinates(const std::vector<uint8_t>& s, const Rec& a) const {
        const size_t length = a.end - a.body;
        const bool client = a.type == 0xF010;
        if (!width || !height || (length != 16 && !(client && length == 8))) return {};
        const auto coord = [&](size_t i) -> double {
            return length == 8 ? static_cast<int16_t>(CfbU16(s, a.body + i * 2)) :
                                 static_cast<int32_t>(CfbU32(s, a.body + i * 4));
        };
        const double x = coord(client ? 1 : 0), y = coord(client ? 0 : 1);
        const double unit = client ? 8.0 : 12700.0;
        return {x / (width * unit), y / (height * unit), (coord(2) - x) / (width * unit),
                (coord(3) - y) / (height * unit)};
    }

    void Add(const std::vector<uint8_t>& s, Frame& frame, Slide& slide, size_t& budget, bool& cut) {
        const size_t cost = static_cast<size_t>(frame.primary.instance) + frame.tertiary.instance;
        if (cost > properties_left) { cut = true; return; }
        properties_left -= cost;
        auto& box = frame.box;
        box = Coordinates(s, frame.anchor);
        box.flip_h = (frame.flags & 0x40) != 0;
        box.flip_v = (frame.flags & 0x80) != 0;
        const auto& t = frame.primary;
        if (!t.container && t.instance <= (t.end - t.body) / 6) {
            for (size_t j = 0; j < t.instance; ++j) {
                const size_t off = t.body + j * 6;
                if (CfbU16(s, off) == 4) box.degrees = static_cast<int32_t>(CfbU32(s, off + 2)) / 65536.;
            }
        }
        if (width && height) box.Orient(width / height);
        if (frame.child_space.type) {
            if (groups.empty() || (frame.flags & 4)) return; // the drawing's root group
            auto& group = groups.back();
            group.child = Coordinates(s, frame.child_space);
            group.outer = box;
            group.hidden = !(group.child.w > 0 && group.child.h > 0 && box.w > 0 && box.h > 0);
            if (group.hidden) cut = true;
            return;
        }
        if (frame.first == slide.text.size()) Recover(s, frame, slide, budget, cut);
        if (frame.tertiary.instance && !frame.imported) cut = true;
        if (!width || !height || (!frame.anchor.type && !frame.imported)) {
            if (frame.primary.instance || frame.tertiary.instance) cut = true;
            return;
        }
        if (frame.anchor.type == 0xF00F) {
            if (groups.empty() || groups.back().child.w <= 0) return;
            for (auto it = groups.rbegin(); it != groups.rend(); ++it) {
                if (it->hidden) return;
                it->Apply(box);
            }
            if (frame.imported) frame.imported->box = box;
        }
        if (frame.imported) box = frame.imported->box;
        if (!box.Valid() || box.x >= 1 || box.y >= 1 || box.y + box.h <= 0) return;
        const auto& m = box.transform;
        if (!std::isfinite(m._11) || !std::isfinite(m._12) || !std::isfinite(m._21) ||
            !std::isfinite(m._22) || !std::isfinite(m._31) || !std::isfinite(m._32)) return;
        if (!shapes_left || frames.size() >= 256) { cut = true; return; }
        --shapes_left;
        frame.last = slide.text.size();
        frames.push_back(std::move(frame));
    }

    static uint32_t Rgb(uint32_t color) {
        return ((color & 255u) << 16) | (color & 0xff00u) | ((color >> 16) & 255u);
    }

    void Place(const std::vector<uint8_t>& s, const Frame& frame, SlideShape& shape, Slide& slide, bool& cut) const {
        shape.box = frame.box;
        const bool textbox = frame.kind == 202;
        if (frame.kind != 1 && frame.kind != 2 && frame.kind != 3 && frame.kind != 75 && !textbox) {
            if (frame.primary.instance) cut = true;
            return;
        }
        shape.geometry = frame.kind == 3 ? SlideGeometry::Ellipse :
                         frame.kind == 2 ? SlideGeometry::Rounded : SlideGeometry::Rectangle;
        SlidePicture pic;
        const auto& t = frame.primary;
        if (t.container || t.instance > (t.end - t.body) / 6) { cut = true; return; }
        bool fill = true, line = true, solid = true;
        for (size_t j = 0; j < t.instance; ++j) {
            const size_t off = t.body + j * 6;
            const auto v = CfbU32(s, off + 2);
            switch (CfbU16(s, off)) {
            case 4: // rotation handled by Add
            case 0x7F: case 0x80: case 0xBF: // protection, text ID and text flags
            case 0x13F: case 0x33F: case 0xC380: case 0x3BF: // image flags, shape name and metadata
                break;
            case 0x87: if (v <= 5) shape.anchor = static_cast<uint8_t>(v % 3); break;
            case 0x100: pic.top = static_cast<int32_t>(v) / 65536.; break;
            case 0x101: pic.bottom = static_cast<int32_t>(v) / 65536.; break;
            case 0x102: pic.left = static_cast<int32_t>(v) / 65536.; break;
            case 0x103: pic.right = static_cast<int32_t>(v) / 65536.; break;
            case 0x4104: pic.legacy_id = v; break;
            case 0x180: solid = !v; break;
            case 0x181: shape.has_fill = !(v >> 24); shape.fill_rgb = Rgb(v); break;
            case 0x1BF: if (v & 0x100000) fill = (v & 16) != 0; break;
            case 0x1C0: shape.has_line = !(v >> 24); shape.line_rgb = Rgb(v); break;
            case 0x1CB: if (v && v <= 1270000) shape.line_pt = v / 12700.; break;
            case 0x1FF: if (v & 0x80000) line = (v & 8) != 0; break;
            default: cut = true; break;
            }
        }
        if (fill && !solid) cut = true;
        shape.has_fill = shape.has_fill && fill && solid && frame.kind != 75;
        shape.has_line = shape.has_line && line;
        if (frame.kind == 75 && pic.legacy_id && slide.pictures.size() < 64 &&
            pic.left + pic.right < 1 && pic.top + pic.bottom < 1) {
            pic.box = shape.box;
            slide.layers.push_back({SlideLayer::Picture, slide.pictures.size()});
            slide.pictures.push_back(std::move(pic));
        } else if (frame.kind == 75 || pic.legacy_id) {
            cut = true;
        }
    }

    // A uniform paragraph has a paragraph run followed by a character run.
    // Leave complex runs at the default style when fields cannot be located safely.
    void Style(const std::vector<uint8_t>& s, const Rec& r, SlidePara& para) const {
        if (auto it = fonts.find(0); it != fonts.end())
            para.style.latin = para.style.east_asian = it->second;
        para.style.has_color = true;
        if (r.end - r.body < 18 || CfbU32(s, r.body) != para.text.size() + 1) return;
        size_t pos = r.body + 10;
        const auto mask = CfbU32(s, r.body + 6);
        if (mask == 0x800) {
            const auto align = CfbU16(s, pos);
            para.align = align == 1 ? 1 : align == 2 ? 2 : 3;
            pos += 2;
        } else if (mask) return;
        if (r.end - pos < 8 || CfbU32(s, pos) < para.text.size()) return;
        const auto flags = CfbU32(s, pos + 4);
        pos += 8;
        if (flags & 0xffffu) {
            if (r.end - pos < 2) return;
            const auto bits = CfbU16(s, pos);
            para.style.bold = (bits & 1) ? 1 : 0;
            para.style.italic = (bits & 2) != 0;
            para.style.underline = (bits & 4) != 0;
            pos += 2;
        }
        for (uint32_t bit : {0x10000u, 0x200000u, 0x400000u, 0x800000u}) {
            if (!(flags & bit)) continue;
            if (r.end - pos < 2) return;
            auto it = fonts.find(CfbU16(s, pos));
            if (it != fonts.end() && bit != 0x800000)
                (bit == 0x200000 ? para.style.east_asian : para.style.latin) = it->second;
            pos += 2;
        }
        if (flags & 0x20000) {
            if (r.end - pos < 2) return;
            const auto points = CfbU16(s, pos);
            if (points && points <= 1000) para.style.points = points;
            pos += 2;
        }
        if ((flags & 0x40000) && r.end - pos >= 4 && s[pos + 3] == 0xFE) para.style.rgb = Rgb(CfbU32(s, pos));
    }

    void Finish(const std::vector<uint8_t>& s, Slide& slide, bool& cut) {
        std::vector<bool> covered(slide.text.size());
        for (auto& frame : frames) {
            if (IsCurrentRequestCancelled()) return;
            SlideShape shape;
            if (frame.imported) shape = std::move(*frame.imported);
            else Place(s, frame, shape, slide, cut);
            if (frame.last - frame.first > paragraphs_left) { cut = true; break; }
            paragraphs_left -= frame.last - frame.first;
            shape.legacy_frame = true;
            for (size_t j = frame.first; j < frame.last; ++j) {
                if (covered[j] || !HasVisibleText(slide.text[j])) continue;
                covered[j] = true;
                if (frame.imported) continue;
                auto& para = shape.paragraphs.emplace_back();
                para.text = slide.text[j];
                if (frame.text_type == 0 || frame.text_type == 6) shape.kind = SlidePhKind::Title;
                Style(s, frame.style, para);
            }
            if (!shape.has_line && !shape.has_fill && shape.paragraphs.empty()) continue;
            slide.layers.push_back({SlideLayer::Shape, slide.shapes.size()});
            slide.shapes.push_back(std::move(shape));
        }
        // A partial canvas would hide the unplaced text in the reading view.
        slide.legacy_canvas = !slide.layers.empty();
        for (size_t j = 0; j < covered.size(); ++j)
            if (!covered[j] && HasVisibleText(slide.text[j])) {
                if (slide.legacy_canvas) cut = true;
                slide.legacy_canvas = false;
                break;
            }
        if (!slide.legacy_canvas) { slide.layers.clear(); slide.shapes.clear(); slide.pictures.clear(); }
        frames.clear();
        added = 0;
    }
};
