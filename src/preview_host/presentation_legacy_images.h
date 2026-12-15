#pragma once

// The persist directory refers to a one-based OfficeArt blip store. Only read
// the native image records needed by this page. Never resolve linked file names.
struct LegacyImages {
    struct Blip {
        size_t offset = 0, size = 0;
        size_t uid = 0;
        bool embedded = false;
    };
    std::vector<Blip> entries;
    CompoundFile::StreamIndex pictures;

    static bool Find(const std::vector<uint8_t>& s, const Rec& parent, uint16_t type, Rec& found) {
        for (size_t p = parent.body, n = 0; p < parent.end && n < 65536; ++n) {
            if ((n % 256 == 0 && IsCurrentRequestCancelled()) || !Record(s, p, parent.end, found)) return false;
            if (found.type == type && found.container) return true;
            p = found.end;
        }
        return false;
    }

    void Index(const std::vector<uint8_t>& s, const Rec& group, const CompoundFile& file) {
        Rec drawing, store;
        if (!entries.empty() || !Find(s, group, 0xF000, drawing) || !Find(s, drawing, 0xF001, store)) return;
        bool delayed = false;
        for (size_t p = store.body; p < store.end && entries.size() < 65536;) {
            Rec entry;
            if (IsCurrentRequestCancelled() || !Record(s, p, store.end, entry) || entry.type != 0xF007) break;
            p = entry.end;
            auto& item = entries.emplace_back();
            if (entry.end - entry.body < 36) continue;
            const auto type = s[entry.body];
            if (type != 2 && type != 3 && type != 5 && type != 6) continue;
            const size_t size = CfbU32(s, entry.body + 20);
            if (size < 25 || size > kMediaLimit) continue;
            const size_t inline_data = entry.body + 36 + s[entry.body + 33];
            if (inline_data <= entry.end && size <= entry.end - inline_data) {
                item = {inline_data, size, entry.body + 2, true};
            } else {
                const auto off = CfbU32(s, entry.body + 28);
                if (off == UINT32_MAX) continue;
                item = {off, size, entry.body + 2, false};
                delayed = true;
            }
        }
        if (delayed) file.IndexRootStream(L"Pictures", 1u << 30, pictures, IsCurrentRequestCancelled);
    }

    bool Read(const std::vector<uint8_t>& s, const File& file, uint32_t id, size_t& budget,
              std::vector<uint8_t>& bytes) const {
        if (!id || id > entries.size() || IsCurrentRequestCancelled()) return false;
        const auto& item = entries[id - 1];
        if (!item.size || item.size > budget) return false;
        budget -= item.size;
        if (item.embedded) {
            bytes.assign(s.data() + item.offset, s.data() + item.offset + item.size);
        } else if (!pictures.ReadRange(file, item.offset, item.size, kMediaLimit, bytes, IsCurrentRequestCancelled))
            return false;
        Rec image;
        if (!Record(bytes, 0, bytes.size(), image) || image.container || image.end != bytes.size()) return false;
        const bool png = image.type == 0xF01E && (image.instance & ~1u) == 0x6E0;
        const bool jpeg = image.type == 0xF01D && (image.instance & ~1u) == 0x46A;
        const auto kind = office_art::BlipFormat(image.type, image.instance);
        if (!png && !jpeg && kind == office_art::Metafile::None) return false;
        const size_t start = image.body + ((image.instance & 1) ? 32 : 16) + (png || jpeg);
        if (start + 8 > image.end || (memcmp(s.data() + item.uid, bytes.data() + image.body, 16) != 0 &&
            (!(image.instance & 1) || memcmp(s.data() + item.uid, bytes.data() + image.body + 16, 16) != 0)))
            return false;
        if (kind != office_art::Metafile::None)
            return office_art::ReadMetafile(kind, std::span(bytes).subspan(start), budget, bytes);
        if (png ? memcmp(bytes.data() + start, "\x89PNG\r\n\x1A\n", 8) != 0 :
                  memcmp(bytes.data() + start, "\xFF\xD8\xFF", 3) != 0) return false;
        bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(start));
        return true;
    }

    void Prepare(const std::vector<uint8_t>& s, const std::wstring& path, const Slide& slide,
                 SlideResources& resources) const {
        if (slide.pictures.empty()) return;
        File file;
        if (!file.Open(path)) return;
        std::map<uint32_t, size_t> loaded;
        size_t budget = kTotalLimit - kMediaLimit;
        for (const auto& pic : slide.pictures) {
            if (IsCurrentRequestCancelled()) return;
            const auto [it, inserted] = loaded.try_emplace(pic.legacy_id, resources.sources.size());
            if (inserted) {
                auto& image = resources.sources.emplace_back();
                image.failed = !Read(s, file, pic.legacy_id, budget, image.bytes);
            }
            resources.sources[it->second].Use(pic);
            resources.placements.emplace(&pic, it->second);
        }
    }
};

struct LegacyDeck {
    struct Page {
        Rec slide;
        size_t list_begin = 0, list_end = 0;
    };
    std::vector<Page> pages;
    std::vector<uint8_t> records;
    LegacyImages images;
    std::map<uint16_t, std::wstring> fonts;
    size_t current = SIZE_MAX;
};
