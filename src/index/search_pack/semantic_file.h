#pragma once
#include <windows.h>
#include <cstring>
#include <string_view>

namespace pulse::index::enhanced {
inline constexpr wchar_t kVectorFile[] = L"semantic-v1.pvec";
inline constexpr char kVectorMagic[] = "Pulse.Semantic.Vectors/1\r\n";

// Both the writer and the purge command check the opened handle. A matching
// name alone does not authorize replacing or deleting an unrelated file.
inline bool HasVectorHeader(HANDLE file) {
    char header[sizeof(kVectorMagic) - 1]{};
    DWORD bytes = 0;
    return ReadFile(file, header, sizeof(header), &bytes, nullptr) && bytes == sizeof(header) &&
        std::memcmp(header, kVectorMagic, sizeof(header)) == 0;
}
} // namespace pulse::index::enhanced
