// Image formats shared by DrawingML parts and the older OfficeArt BLIP store.
#pragma once
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace pulse::preview::office_art {

enum class Metafile { None, Emf, Wmf };

inline Metafile BlipFormat(unsigned type, unsigned instance) {
    if (type == 0xf01a && (instance & ~1u) == 0x3d4) return Metafile::Emf;
    if (type == 0xf01b && (instance & ~1u) == 0x216) return Metafile::Wmf;
    return Metafile::None;
}

template <class T>
inline T Field(std::span<const uint8_t> bytes, size_t offset) {
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

inline bool StandardWmf(std::span<const uint8_t> bytes) {
    if (bytes.size() < 18) return false;
    const auto type = Field<uint16_t>(bytes, 0), version = Field<uint16_t>(bytes, 4);
    const auto words = Field<uint32_t>(bytes, 6);
    return (type == 1 || type == 2) && Field<uint16_t>(bytes, 2) == 9 &&
           (version == 0x100 || version == 0x300) && words >= 12 && words <= bytes.size() / 2;
}

inline std::wstring_view MetafileExtension(std::span<const uint8_t> bytes) {
    if (bytes.size() >= 88 && Field<uint32_t>(bytes, 0) == 1 && Field<uint32_t>(bytes, 40) == 0x464d4520) {
        const auto header = Field<uint32_t>(bytes, 4), size = Field<uint32_t>(bytes, 48);
        if (header >= 88 && header <= size && size <= bytes.size()) return L".emf";
    }
    if (bytes.size() >= 40 && Field<uint32_t>(bytes, 0) == 0x9ac6cdd7 &&
        Field<uint16_t>(bytes, 14) && StandardWmf(bytes.subspan(22))) return L".wmf";
    return {};
}

} // namespace pulse::preview::office_art
