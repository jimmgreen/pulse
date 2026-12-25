#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace pulse::ops::receipt {
// Session-only. A path or a successful flush cannot identify the object at a later commit.
struct Version {
    DWORD volume = 0, high = 0, low = 0, attributes = 0;
    uint64_t bytes = 0;
    LONGLONG created = 0, written = 0, changed = 0;

    bool Valid() const { return high || low; }
    bool Directory() const { return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    bool SameIdentityAndContent(const Version& other) const {
        return Valid() && volume == other.volume && high == other.high && low == other.low &&
            created == other.created &&
            ((attributes ^ other.attributes) & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
            (Directory() || (bytes == other.bytes && written == other.written));
    }
    bool Same(const Version& other) const {
        return SameIdentityAndContent(other) && (Directory() || changed == other.changed);
    }
};

using Sources = std::unordered_map<std::wstring, Version>;
using Snapshot = std::shared_ptr<const Sources>;

struct Move {
    std::wstring source, destination;
    Version original, copy;
};
using Pending = std::shared_ptr<const Move>;
} // namespace pulse::ops::receipt
