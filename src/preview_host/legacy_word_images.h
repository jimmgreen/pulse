// Inline [MS-DOC] pictures. Read only PICFs referenced by body text and
// only embedded OfficeArt pictures. Never follow a link or open an OLE object.
#pragma once
#include "compound_file.h"
#include "doc_payload.h"
#include "office_model.h"
#include "office_metafile_records.h"
#include "request_cancel.h"
#include <map>

namespace pulse::preview {

// Full previews retain the Data sector index built from the same CFB as the
// text. The four-argument thumbnail reader neither indexes nor reads Data.
bool ReadDocBinaryModel(const std::wstring& path, DocModel& model, std::wstring* error, bool* truncated,
                        CompoundFile::StreamIndex* data);

class LegacyWordImages {
public:
    struct Image {
        std::wstring path, width, height;
    };

    LegacyWordImages(const CompoundFile::StreamIndex& data, const File& file) : data_(data), file_(file) {}

    const Image* Get(uint32_t offset) {
        if (!data_.Size() || IsCurrentRequestCancelled()) return nullptr;
        auto [entry, added] = images_.try_emplace(offset);
        if (added) entry->second = Read(offset);
        return entry->second.path.empty() ? nullptr : &entry->second;
    }

private:
    static std::wstring Extent(uint16_t twips, uint16_t scale) {
        // PICF.mx/my are independent thousandths. Keep non-uniform scaling.
        const uint64_t emu = (uint64_t{twips} * scale * 635 + 500) / 1000;
        return twips <= 0x7fff && emu && emu <= 100000000 ? std::to_wstring(emu) : std::wstring{};
    }

    Image Read(uint32_t offset) {
        constexpr size_t header_size = 68;
        constexpr size_t max_record = (24u << 20) + (64u << 10);
        std::vector<uint8_t> header, bytes;
        if (!data_.ReadRange(file_, offset, header_size, header_size, header, IsCurrentRequestCancelled) ||
            CfbU16(header, 4) != header_size || CfbU16(header, 6) != 0x64) return {};
        const size_t length = CfbU32(header, 0);
        if (length <= header_size || length > max_record || length > remaining_) return {};
        remaining_ -= length;
        if (!data_.ReadRange(file_, uint64_t{offset} + header_size, length - header_size,
                             max_record, bytes, IsCurrentRequestCancelled)) return {};

        // OfficeArtInlineSpContainer: shape container followed by a BLIP or
        // an FBSE holding that BLIP. Check each enclosing length before use.
        if (bytes.size() < 8 || CfbU16(bytes, 2) != 0xF004 || CfbU32(bytes, 4) > bytes.size() - 8) return {};
        size_t at = 8u + CfbU32(bytes, 4);
        if (bytes.size() - at < 8) return {};
        if (CfbU16(bytes, at + 2) == 0xF007) {
            const size_t size = CfbU32(bytes, at + 4);
            at += 8;
            if (size < 36 || size != bytes.size() - at) return {};
            const size_t prefix = 36u + bytes[at + 33];  // FBSE and optional name
            if (prefix > size || size - prefix < 8 || CfbU32(bytes, at + 20) != size - prefix) return {};
            at += prefix;
        }
        const unsigned type = CfbU16(bytes, at + 2);
        const unsigned instance = CfbU16(bytes, at) >> 4;
        if (CfbU32(bytes, at + 4) != bytes.size() - at - 8) return {};
        const bool png = type == 0xF01E && (instance & ~1u) == 0x6E0;
        const bool jpeg = type == 0xF01D && (instance & ~1u) == 0x46A;
        const auto kind = office_art::BlipFormat(type, instance);
        at += 8 + ((instance & 1) ? 32 : 16);
        if (at >= bytes.size()) return {};
        std::wstring_view ext;
        if (kind != office_art::Metafile::None) {
            if (!office_art::ReadMetafile(kind, std::span(bytes).subspan(at), remaining_, bytes)) return {};
            ext = office_art::MetafileExtension(bytes);
        } else {
            if (!png && !jpeg) return {};
            ++at; // bitmap tag, absent from vector BLIPs
            constexpr uint8_t png_sig[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
            constexpr uint8_t jpg_sig[] = {0xff, 0xd8, 0xff};
            if (at > bytes.size() || bytes.size() - at < sizeof(png_sig) ||
                (png ? memcmp(bytes.data() + at, png_sig, sizeof(png_sig))
                     : memcmp(bytes.data() + at, jpg_sig, sizeof(jpg_sig)))) return {};
            bytes.erase(bytes.begin(), bytes.begin() + at);
            ext = png ? L".png" : L".jpg";
        }
        if (IsCurrentRequestCancelled()) return {};
        return {cache_.Store(bytes, ext),
                Extent(CfbU16(header, 28), CfbU16(header, 32)),
                Extent(CfbU16(header, 30), CfbU16(header, 34))};
    }

    const CompoundFile::StreamIndex& data_;
    const File& file_;
    size_t remaining_ = 96u << 20;
    std::map<uint32_t, Image> images_;
    PreviewImageCache cache_;
};

} // namespace pulse::preview
