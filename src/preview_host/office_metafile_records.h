// OfficeArtMetafileHeader and its zlib payload. Included by the host codec only.
#pragma once
#include "office_metafile.h"

#if PULSE_HAS_RUST_ARCHIVE
#include "pulse_archive.h"
#endif
#include <algorithm>
#include <array>

namespace pulse::preview::office_art {

// Office strips the placeable WMF prefix. Recover its logical bounds and
// units per inch from rcBounds and ptSize so the host can scale it at any DPI.
inline bool AddPlaceableHeader(std::span<const uint8_t> header, std::vector<uint8_t>& bytes) {
    std::array<uint16_t, 11> place{0xcdd7, 0x9ac6};
    for (size_t i = 0; i < 4; ++i) {
        const auto coordinate = Field<int32_t>(header, 4 + i * 4);
        if (coordinate < INT16_MIN || coordinate > INT16_MAX) return false;
        place[3 + i] = static_cast<uint16_t>(coordinate);
    }
    const int width = Field<int32_t>(header, 12) - Field<int32_t>(header, 4);
    const int height = Field<int32_t>(header, 16) - Field<int32_t>(header, 8);
    const auto cx = Field<int32_t>(header, 20);
    if (width <= 0 || height <= 0 || cx <= 0) return false;
    const auto inch = (int64_t{width} * 914400 + cx / 2) / cx;
    place[7] = static_cast<uint16_t>(std::clamp<int64_t>(inch, 1, UINT16_MAX));
    for (size_t i = 0; i < 10; ++i) place[10] ^= place[i];
    const auto* p = reinterpret_cast<const uint8_t*>(place.data());
    bytes.insert(bytes.begin(), p, p + sizeof(place));
    return true;
}

inline bool ReadMetafile(Metafile kind, std::span<const uint8_t> record, size_t& remaining,
                         std::vector<uint8_t>& out) {
    constexpr size_t prefix = 34;
    if (kind == Metafile::None || record.size() < prefix || record[33] != 0xfe) return false;
    const size_t size = Field<uint32_t>(record, 0), saved = Field<uint32_t>(record, 28);
    const auto compression = record[32];
    if (!size || size > (24u << 20) || !saved || saved != record.size() - prefix ||
        (compression != 0 && (compression != 0xfe || size != saved))) return false;
    // The caller has charged the record itself. Count any expansion before
    // inflating, including failed streams, against the same document budget.
    const size_t extra = size > saved ? size - saved : 0;
    if (extra > remaining) return false;
    remaining -= extra;
    auto data = record.subspan(prefix);
    std::vector<uint8_t> decoded;
    if (compression == 0) {
#if PULSE_HAS_RUST_ARCHIVE
        decoded.resize(size);
        if (!pulse_zlib_decode_exact(data.data(), data.size(), decoded.data(), size)) return false;
#else
        return false;
#endif
    } else {
        decoded.assign(data.begin(), data.end());
    }
    if (kind == Metafile::Wmf && StandardWmf(decoded) && !AddPlaceableHeader(record, decoded)) return false;
    if (MetafileExtension(decoded) != (kind == Metafile::Emf ? L".emf" : L".wmf")) return false;
    out.swap(decoded);
    return true;
}

} // namespace pulse::preview::office_art
