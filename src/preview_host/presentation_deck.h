#pragma once

// Included inside presentation_document.cpp. The ordered directory and search
// text outlive the visual tree, which is materialized for just one page.
constexpr size_t kPptxPages = 16384;
constexpr size_t kParagraphCost = std::wstring_view(L"B\tp\t\t0\t0\t\t\t\n").size();

bool LoadPptxSession(const std::wstring& path, const PreviewFileStamp& stamp, PptxSession& session) {
    session.path = path;
    session.stamp = stamp;
    std::vector<uint8_t> bytes;
    auto part = [&](const std::wstring& name) {
        if (IsCurrentRequestCancelled() || !ReadZipEntry(path, ToUtf8(name), kPartLimit, bytes, nullptr) ||
            bytes.size() > kTotalLimit - session.read) return false;
        session.read += static_cast<uint32_t>(bytes.size());
        return true;
    };
    SlideRels roots;
    if (!part(L"_rels/.rels") || !Rels(bytes, roots)) return false;
    const auto main = LinkedPart(roots, L"", L"/officeDocument");
    if (main.empty() || !part(main)) return false;
    std::vector<std::wstring> ids;
    bool presentation = false, in_list = false;
    size_t depth = 0;
    if (!Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view name) {
            if (type == XmlNodeType_EndElement) {
                if (depth) --depth;
                if (depth == 1) in_list = false;
                return;
            }
            if (type != XmlNodeType_Element) return;
            const bool empty = r->IsEmptyElement() != FALSE;
            if (depth == 0) presentation = name == L"presentation";
            if (depth == 1 && name == L"sldSz") {
                const double cx = ToDouble(Attr(r, L"cx")), cy = ToDouble(Attr(r, L"cy"));
                if (std::isfinite(cx) && std::isfinite(cy) && cx > 12700 && cy > 12700) {
                    session.slide_w_pt = cx / 12700;
                    session.slide_h_pt = cy / 12700;
                }
            }
            // Extension lists can repeat sldId elements for sections and shows.
            if (depth == 1) in_list = name == L"sldIdLst" && !empty;
            if (depth == 2 && in_list && name == L"sldId") {
                ++session.total;
                if (ids.size() < kPptxPages) ids.push_back(RelIdAttr(r));
                else session.cut = true;
            }
            if (!empty) ++depth;
        }) || !presentation || ids.empty()) return false;

    SlideRels rels;
    if (!part(RelsName(main)) || !Rels(bytes, rels)) return false;
    const auto dir = PartDir(main);
    session.slides.reserve(ids.size());
    size_t names = 0;
    for (const auto& id : ids) {
        const auto it = rels.find(id);
        if (IsCurrentRequestCancelled() || it == rels.end() || !it->second.type.ends_with(L"/slide")) return false;
        const auto& target = it->second.target;
        if (target.empty() || target.size() > 4096 || target.find(L':') != std::wstring::npos ||
            target.starts_with(L"//")) return false;
        auto resolved = ResolvePartName(dir, target);
        names += resolved.size();
        if (resolved.empty() || names > (4u << 20)) return false;
        session.slides.emplace_back().part_w = std::move(resolved);
    }
    return !IsCurrentRequestCancelled() && ReadPreviewFileStamp(path) == stamp;
}

bool LoadSlideDrawing(PptxSession& session, const SlidePage& page) {
    if (session.drawing.part_w == page.part_w) return true;
    std::vector<uint8_t> bytes;
    if (IsCurrentRequestCancelled() ||
        !ReadZipEntry(session.path, ToUtf8(page.part_w), kPartLimit, bytes, nullptr)) return false;
    session.drawing = {};
    size_t styles = 0;
    bool partial = false;
    Slide drawing;
    if (!ReadSlideTree(bytes, drawing, L"sld", session.slide_w_pt * 12700, session.slide_h_pt * 12700,
                       styles, partial) || IsCurrentRequestCancelled() ||
        ReadPreviewFileStamp(session.path) != session.stamp) return false;
    drawing.part_w = page.part_w;
    session.drawing = std::move(drawing);
    session.drawing_bytes = static_cast<uint32_t>(bytes.size());
    session.drawing_partial = partial;
    return true;
}

bool RenderPresentationSlide(PptxSession& session, size_t index, UINT edge, bool* missing_content_out = nullptr) {
    if (IsCurrentRequestCancelled() || index >= session.PageCount()) return false;
    auto& slide = session.Page(index);
    const bool legacy = !session.legacy.empty();
    if (legacy && !slide.legacy_canvas) return false;
    if (!slide.rendered_image.empty() && slide.rendered_edge >= edge) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(slide.rendered_image.c_str(), GetFileExInfoStandard, &data) &&
            !(data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
            data.nFileSizeLow >= 8) {
            FILETIME now{};
            GetSystemTimeAsFileTime(&now);
            const auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
            if (ticks(now) > ticks(data.ftLastWriteTime) + 5ull * 60 * 10000000) {
                HANDLE file = CreateFileW(slide.rendered_image.c_str(), FILE_WRITE_ATTRIBUTES,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                          OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    SetFileTime(file, nullptr, nullptr, &now);
                    CloseHandle(file);
                }
            }
            if (missing_content_out) *missing_content_out = slide.rendered_partial;
            return !IsCurrentRequestCancelled() && ReadPreviewFileStamp(session.path) == session.stamp;
        }
    }
    bool missing_content = false;
    std::vector<unsigned char> png;
    SlideResources resources;
    if (legacy) {
        const auto& page = session.legacy[index];
        if (page.layers.empty()) return false;
        missing_content = session.cut;
        resources.paper = page.bg_rgb;
        resources.painted = true;
        for (auto layer : page.layers) resources.layers.push_back({&page, layer});
    } else {
        if (!LoadSlideDrawing(session, slide)) return false;
        missing_content = session.drawing_partial;
        PrepareSlide(session, session.drawing, resources, missing_content);
        if (!index && !session.indexed) slide.diagram_text = std::move(session.drawing.diagram_text);
    }
    if (IsCurrentRequestCancelled()) return false;
    const bool rendered = RenderSlideToPng(session.path, session.slide_w_pt, session.slide_h_pt,
                                            edge, resources, png, missing_content);
    if (missing_content_out) *missing_content_out = missing_content;
    if (!rendered || IsCurrentRequestCancelled() || ReadPreviewFileStamp(session.path) != session.stamp) return false;
    auto file = session.image_cache.Store(png, L".png", true);
    if (file.empty()) return false;
    slide.rendered_image = std::move(file);
    slide.rendered_edge = edge;
    slide.rendered_partial = missing_content;
    return true;
}

bool LoadPresentation(const std::wstring& path, const PreviewFileStamp& stamp, PptxSession& session);

// Keep a few recent lightweight presentations when the user moves back and
// forth. Sessions own layout data and validated image paths, never source handles.
bool SelectPresentation(const std::wstring& path, const PreviewFileStamp& stamp) {
    auto& active = g_pptx_session;
    if (!stamp.valid || IsCurrentRequestCancelled()) return false;
    if (active.path == path && active.stamp == stamp && active.PageCount()) return true;
    static std::deque<PptxSession> recent;
    PptxSession found;
    for (auto it = recent.begin(); it != recent.end(); ++it) {
        if (it->path != path) continue;
        if (it->stamp == stamp) found = std::move(*it);
        recent.erase(it);
        break;
    }
    if (active.path != path && active.stamp.valid && active.PageCount() && active.PageCount() <= 2048 &&
        active.read <= (8u << 20) && active.layout_bytes <= (4u << 20)) {
        if (recent.size() >= 3) recent.pop_back();
        active.drawing = {};
        recent.push_front(std::move(active));
    }
    active = std::move(found);
    if (active.PageCount()) return true;
    if (!LoadPresentation(path, stamp, active)) {
        active = {};
        return false;
    }
    return true;
}

// Keep a second payload's worth of slack while indexing. An exceptionally
// verbose slide cannot consume the allowance reserved for all remaining pages.
struct SlideTextIndex {
    std::vector<std::wstring>& lines;
    size_t remaining;
    bool paragraph = false, clipped = false;

    void Append(std::wstring_view text) {
        if (text.empty() || clipped) return;
        if (!paragraph) {
            if (remaining <= kParagraphCost) { clipped = true; return; }
            remaining -= kParagraphCost;
            lines.emplace_back();
            paragraph = true;
        }
        size_t n = (std::min)(text.size(), remaining);
        if (n < text.size()) {
            clipped = true;
            if (n && text[n - 1] >= 0xD800 && text[n - 1] <= 0xDBFF) --n;
        }
        lines.back().append(text.substr(0, n));
        remaining -= n;
    }
};

// Search needs the visible paragraphs, not geometry, style runs, pictures,
// masters or charts. Keep the same paragraph and hidden-group boundaries.
bool ReadSlideText(const std::vector<uint8_t>& bytes, SlideTextIndex& text,
                   std::vector<std::wstring>* diagrams, std::wstring_view root_name = L"sld") {
    bool root = false, in_text = false, frame = false;
    std::vector<bool> hidden;
    return Xml(bytes, [&](IXmlReader* r, XmlNodeType type, std::wstring_view n) {
        if (text.clipped && !diagrams) return;
        if (type == XmlNodeType_Element || type == XmlNodeType_EndElement) {
            const bool start = type == XmlNodeType_Element;
            const bool open = start && !r->IsEmptyElement();
            if (n == root_name && start) root = true;
            if (n == L"graphicFrame") frame = open;
            if (n == L"spTree" || n == L"grpSp" || n == L"sp" || n == L"cxnSp" ||
                n == L"graphicFrame" || n == L"pic") {
                if (open) hidden.push_back(!hidden.empty() && hidden.back());
                else if (!start && !hidden.empty()) hidden.pop_back();
            } else if (n == L"cNvPr" && start && !hidden.empty() && XmlTrue(Attr(r, L"hidden"))) {
                hidden.back() = true;
            } else if (n == L"relIds" && start && frame && diagrams && !hidden.empty() && !hidden.back()) {
                auto id = DiagramRelation(r, L"dm");
                if (!id.empty() && diagrams->size() < 8) diagrams->push_back(std::move(id));
            } else if (n == L"t") in_text = open && (hidden.empty() || !hidden.back());
            else if (n == L"br" && start && (hidden.empty() || !hidden.back())) text.Append(L"\n");
            else if (n == L"p" && !open) text.paragraph = false;
        } else if (in_text && (type == XmlNodeType_Text || type == XmlNodeType_CDATA ||
                               type == XmlNodeType_Whitespace)) {
            const wchar_t* p = nullptr;
            UINT len = 0;
            if (SUCCEEDED(r->GetValue(&p, &len)) && p) text.Append({p, len});
        }
    }) && root;
}

// Follow only diagram relations collected on visible frames. Resolve names
// by owner in one pass, then read unique data parts without building canvases.
struct DiagramSearch {
    static constexpr size_t kFrames = 2048;
    struct Owner {
        size_t page;
        std::vector<std::wstring> ids;
        std::vector<size_t> data;
    };
    struct Data {
        std::wstring part, drawing_id;
        std::vector<std::wstring> labels;
        bool parsed = false;
    };
    std::vector<Owner> owners;
    size_t frames = 0;

    void Add(size_t page, std::vector<std::wstring> ids, bool& cut) {
        if (ids.empty()) return;
        if (frames + ids.size() > kFrames) {
            ids.resize(kFrames - frames);
            cut = true;
        }
        frames += ids.size();
        if (!ids.empty()) owners.push_back({page, std::move(ids), {}});
    }

    void Read(PptxSession& session, uint32_t& read, bool& cut) {
        if (owners.empty() || IsCurrentRequestCancelled()) return;
        size_t budget = (std::min)(kTotalLimit - read, kPartLimit);
        auto charge = [&](size_t size) {
            if (IsCurrentRequestCancelled() || size > budget) return false;
            read += static_cast<uint32_t>(size);
            budget -= size;
            return true;
        };
        auto visit = [&](const std::vector<std::string>& entries, size_t cap, auto consume) {
            if (entries.empty()) return;
            if (!budget) { cut = true; return; }
            std::vector<bool> seen(entries.size());
            const bool complete = VisitZipEntries(session.path, entries, (std::min)(cap, budget),
                [&](size_t i, const auto& bytes) {
                    if (seen[i]) return true;
                    if (!charge(bytes.size())) return false;
                    seen[i] = true;
                    consume(i, bytes);
                    return true;
                });
            // A malformed sibling can interrupt archive-order iteration.
            std::vector<uint8_t> bytes;
            for (size_t i = 0; i < entries.size(); ++i) {
                if (seen[i]) continue;
                if (IsCurrentRequestCancelled()) return;
                if (!complete && budget && ReadZipEntry(session.path, entries[i], (std::min)(cap, budget), bytes, nullptr)
                    && charge(bytes.size())) consume(i, bytes);
                else cut = true;
            }
        };

        std::vector<std::string> names;
        for (const auto& owner : owners) names.push_back(ToUtf8(RelsName(session.slides[owner.page].part_w)));
        std::map<std::wstring, size_t> parts;
        std::vector<Data> data;
        visit(names, 1u << 20, [&](size_t i, const auto& bytes) {
            SlideRels rels;
            if (!Rels(bytes, rels)) { cut = true; return; }
            auto& owner = owners[i];
            for (const auto& id : owner.ids) {
                auto part = LinkedPart(rels, session.slides[owner.page].part_w, L"/diagramData", id);
                if (part.empty()) { cut = true; continue; }
                const auto [it, fresh] = parts.try_emplace(part, data.size());
                if (fresh) data.push_back({std::move(part), {}, {}});
                if (std::find(owner.data.begin(), owner.data.end(), it->second) == owner.data.end())
                    owner.data.push_back(it->second);
            }
        });
        if (data.empty() || IsCurrentRequestCancelled()) return;
        names.clear();
        for (const auto& item : data) names.push_back(ToUtf8(item.part));
        visit(names, 4u << 20, [&](size_t i, const auto& bytes) {
            diagram_preview::Model model;
            if (!model.Parse(bytes)) { cut = true; return; }
            if (model.invalid || model.clipped) cut = true;
            auto& entry = data[i];
            entry.parsed = true;
            entry.drawing_id = std::move(model.drawing_id);
            for (size_t j : model.order) entry.labels.push_back(std::move(model.nodes[j].text));
        });
        for (auto& entry : data) {
            if (entry.parsed && entry.labels.empty() && budget && !IsCurrentRequestCancelled()) {
                // Some producers put all text in the optional drawing.
                std::vector<uint8_t> xml;
                SlideRels links;
                auto get = [&](const std::wstring& part, size_t cap) {
                    return !part.empty() && budget && !IsCurrentRequestCancelled() &&
                           ReadZipEntry(session.path, ToUtf8(part), (std::min)(budget, cap), xml, nullptr) &&
                           charge(xml.size());
                };
                if (!get(RelsName(entry.part), 1u << 20) || !Rels(xml, links) ||
                    !get(LinkedPart(links, entry.part, L"/diagramDrawing", entry.drawing_id), 4u << 20)) continue;
                SlideTextIndex text{entry.labels, 131072};
                if (!ReadSlideText(xml, text, nullptr, L"drawing")) entry.labels.clear();
                if (text.clipped) cut = true;
            }
        }
        size_t room = ipc::kPreviewMaxTableChars;
        const size_t reserve = room / (2 * owners.size());
        size_t left = owners.size();
        for (const auto& owner : owners) {
            if (IsCurrentRequestCancelled()) return;
            --left;
            const size_t allowance = room - left * reserve;
            SlideTextIndex text{session.slides[owner.page].text, allowance};
            for (size_t index : owner.data) {
                for (const auto& line : data[index].labels) {
                    text.Append(line);
                    text.paragraph = false;
                    if (text.clipped) { cut = true; break; }
                }
            }
            room -= allowance - text.remaining;
        }
    }
};

bool IndexPptx(PptxSession& session) {
    DiagramSearch diagrams;
    auto& slides = session.slides;
    bool cut = session.cut;
    uint32_t read = session.read;
    size_t storage = 2ull * ipc::kPreviewMaxTableChars;
    const size_t reserve = ipc::kPreviewMaxTableChars / slides.size();
    size_t pending = slides.size();
    std::vector<bool> indexed(slides.size());
    auto collect = [&](size_t i, const std::vector<uint8_t>* bytes, bool prefix) {
        if (IsCurrentRequestCancelled()) return false;
        if (indexed[i]) return true;
        indexed[i] = true;
        --pending;
        const size_t allowance = storage - pending * reserve;
        auto& page = slides[i];
        page.text.clear();
        SlideTextIndex text{page.text, allowance};
        if (bytes) {
            if (bytes->size() > kTotalLimit - read) return false;
            read += static_cast<uint32_t>(bytes->size());
            std::vector<std::wstring> ids;
            if (!ReadSlideText(*bytes, text, &ids) && !prefix) {
                page.text.clear();
                cut = true;
            } else diagrams.Add(i, std::move(ids), cut);
        } else {
            read += session.drawing_bytes;
            for (const auto* paragraphs : {&session.drawing.text, &page.diagram_text}) {
                for (const auto& line : *paragraphs) {
                    if (text.clipped) break;
                    text.Append(line);
                    text.paragraph = false;
                }
            }
        }
        if (prefix || text.clipped) cut = true;
        storage -= allowance - text.remaining;
        return !IsCurrentRequestCancelled();
    };

    std::vector<std::string> parts;
    if (session.drawing.part_w == slides.front().part_w && !collect(0, nullptr, false)) return false;
    const size_t begin = indexed.front() ? 1 : 0;
    for (size_t i = begin; i < slides.size(); ++i) parts.push_back(ToUtf8(slides[i].part_w));
    if (!parts.empty()) {
        // Use one traversal for ordinary packages. When a member is too
        // large for the batch, finish the remaining index from bounded prefixes.
        const bool large = slides.size() > 128;
        const size_t budget = (std::min)(kTotalLimit - read, large ? size_t{32} << 20 : kTotalLimit);
        const size_t batch_limit = (std::min)(budget / parts.size(), large ? size_t{64} << 10 : kPartLimit);
        const size_t end = read + budget;
        VisitZipEntries(session.path, parts, batch_limit, [&](size_t i, const auto& bytes) {
            return collect(begin + i, &bytes, false);
        });
        std::vector<uint8_t> bytes;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (IsCurrentRequestCancelled()) return false;
            if (indexed[begin + i]) continue;
            const size_t minimum = (std::min)(batch_limit, size_t{16} << 10);
            const size_t room = end - read - (pending - 1) * minimum;
            const size_t limit = (std::min)(room, large ? size_t{64} << 10 : kPartLimit);
            bool prefix = false;
            if (!ReadZipEntryPrefix(session.path, parts[i], limit, bytes, &prefix, nullptr)) {
                cut = true;
                bytes.clear();
            }
            if (!collect(begin + i, &bytes, prefix)) return false;
        }
    }
    diagrams.Read(session, read, cut);
    if (IsCurrentRequestCancelled() || ReadPreviewFileStamp(session.path) != session.stamp) return false;
    session.read = read;
    session.cut = cut;
    session.indexed = true;
    return true;
}

bool Pptx(PptxSession& session, size_t& total, uint32_t& read, bool& cut) {
    auto& first = session.slides.front();
    if (!session.indexed && !LoadSlideDrawing(session, first) && session.slides.size() == 1) return false;
    bool partial = false;
    const bool rendered = RenderPresentationSlide(session, 0, kSlideBaseEdge, &partial);
    if (!rendered && !IsCurrentRequestCancelled()) first.rendered_image.clear();
    if (!session.indexed && !IndexPptx(session)) return false;
    total = session.total;
    read = session.read;
    cut = session.cut || partial || !rendered;
    return !IsCurrentRequestCancelled() && ReadPreviewFileStamp(session.path) == session.stamp;
}

size_t FieldCost(wchar_t c) {
    return c == L'\\' || c == L'\t' || c == L'\n' ? 2 : 1;
}

// Give short pages their complete text and split the remaining space evenly
// among long ones, independent of slide order and ZIP member order.
size_t SlideTextShare(const auto& slides, size_t space) {
    std::vector<size_t> demand;
    demand.reserve(slides.size());
    for (const auto& slide : slides) {
        if (IsCurrentRequestCancelled()) return 0;
        size_t chars = 0;
        for (const auto& line : slide.text) {
            if (line.empty()) continue;
            chars += (1 + (line.size() - 1) / DocPayload::kMaxBlockChars) * kParagraphCost;
            for (wchar_t c : line) chars += FieldCost(c);
        }
        demand.push_back(chars);
    }
    std::sort(demand.begin(), demand.end());
    for (size_t i = 0; i < demand.size(); ++i) {
        const size_t share = space / (demand.size() - i);
        if (demand[i] > share) return share;
        space -= demand[i];
    }
    return demand.empty() ? 0 : demand.back();
}

bool AppendSlideText(DocPayload& out, const std::vector<std::wstring>& lines, size_t share) {
    for (std::wstring_view line : lines) {
        while (!line.empty()) {
            if (share <= kParagraphCost || IsCurrentRequestCancelled()) return false;
            size_t cost = kParagraphCost, length = 0;
            while (length < line.size() && length < DocPayload::kMaxBlockChars) {
                const size_t next = cost + FieldCost(line[length]);
                if (next > share) break;
                cost = next;
                ++length;
            }
            if (length && length < line.size() && line[length - 1] >= 0xD800 && line[length - 1] <= 0xDBFF)
                --length;
            if (!length) return false;
            out.Begin(L'p');
            out.Text(line.substr(0, length));
            out.End();
            share -= cost;
            line.remove_prefix(length);
        }
    }
    return true;
}

bool WritePresentation(const auto& slides, bool zip, size_t total, std::wstring& payload, bool& truncated) {
    constexpr size_t limit = ipc::kPreviewMaxTableChars - 256;
    DocPayload out(limit);
    out.Record(std::wstring(L"M\t") + (zip ? L"pptx" : L"ppt") + L"\t" + std::to_wstring(total));
    size_t loaded = 0, share = 0;
    for (size_t i = 0; i < slides.size(); ++i) {
        if (IsCurrentRequestCancelled()) return false;
        const std::wstring title = std::to_wstring(i + 1);
        out.Record(L"P\t" + title);
        out.Record(L"C\t1\t" + std::to_wstring(i) + L"\t0\t" + title);
        if (!i && !slides[i].rendered_image.empty()) out.Image(slides[i].rendered_image, L"Slide " + title);
        else if (zip || (i && slides[i].legacy_canvas)) out.Record(L"D\t" + std::to_wstring(i));
        if (out.full()) break;
        if (!i) {
            // Each later P/C/D triplet fits in 40 characters at five-digit indices.
            const size_t reserved = out.str().size() + 40 * (slides.size() - 1);
            if (reserved < limit) share = SlideTextShare(slides, limit - reserved);
        }
        if (!AppendSlideText(out, slides[i].text, share)) truncated = true;
        if (out.full()) break;
        ++loaded;
    }
    truncated = truncated || out.full() || loaded < total;
    payload = std::move(out.str());
    payload += L"V\tchapters\t" + std::to_wstring(loaded) + L"\t" + std::to_wstring(total) + L"\n";
    return loaded != 0 && !IsCurrentRequestCancelled();
}
