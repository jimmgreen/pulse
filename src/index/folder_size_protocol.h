#pragma once
#include "../ipc/protocol.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::index {
inline constexpr uint32_t kFolderSizeRequest = 9, kFolderSizeResponse = 109;
inline constexpr uint32_t kFolderSizeV2Request = 10, kFolderSizeV2Response = 110;
inline constexpr uint32_t kFolderSizeChildrenRequest = 11, kFolderSizeChildrenResponse = 111;
inline constexpr uint32_t kFolderSizeV2Capability = 0x46535632u; // 'FSV2'
inline constexpr size_t kFolderSizeBatch = 128;
inline constexpr size_t kFolderSizeChildrenCap = 8192;

enum FolderSizeEntryFlags : uint32_t {
    kFolderSizeAvailable = 1u << 0,    // logical bytes valid
    kFolderSizeHasAllocated = 1u << 1, // allocated_bytes valid (physical, deduped hard links, sparse/compressed/cloud aware)
    kFolderSizeIsReparse = 1u << 2,    // name-surrogate reparse point (junction/symlink/mount point); not a false 0 B
    kFolderSizeExcluded = 1u << 3,     // excluded from filename search (e.g. C:\Windows), size still valid from MFT
};

// Keeps C++20 aggregate status so legacy `{true, bytes}` initializers remain valid.
struct IndexedFolderSize {
    bool available = false;
    uint64_t bytes = 0;
    uint64_t allocated_bytes = 0;
    uint32_t flags = 0;
    bool HasAllocated() const noexcept { return (flags & kFolderSizeHasAllocated) != 0; }
    bool IsReparse() const noexcept { return (flags & kFolderSizeIsReparse) != 0; }
    bool IsExcluded() const noexcept { return (flags & kFolderSizeExcluded) != 0; }
};

struct IndexedFolderChild {
    std::wstring name;
    IndexedFolderSize size;
};

struct IndexedFolderChildrenResult {
    bool supported = false;
    bool covered = false;
    bool unchanged = false;
    uint64_t revision = 0;
    std::vector<IndexedFolderChild> children;
};

inline void PutFolderSizes(ipc::PayloadWriter& w, const std::vector<IndexedFolderSize>& values) {
    w.PutU32(1);
    w.PutU32(static_cast<uint32_t>(values.size()));
    for (const auto& value : values) {
        w.PutU32(value.available ? 1u : 0u);
        w.PutU64(value.bytes);
    }
}

inline bool ReadFolderSizes(ipc::PayloadReader& r, size_t expected, std::vector<IndexedFolderSize>& values) {
    uint32_t version = 0, count = 0;
    if (!r.GetU32(version) || version != 1 || !r.GetU32(count) || count != expected || count > kFolderSizeBatch)
        return false;
    std::vector<IndexedFolderSize> result;
    result.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t available = 0;
        uint64_t bytes = 0;
        if (!r.GetU32(available) || available > 1 || !r.GetU64(bytes)) return false;
        IndexedFolderSize entry;
        entry.available = available != 0;
        entry.bytes = bytes;
        entry.flags = entry.available ? kFolderSizeAvailable : 0u;
        result.push_back(entry);
    }
    if (r.remaining()) return false;
    values = std::move(result);
    return true;
}

inline void PutFolderSizesV2(ipc::PayloadWriter& w, uint64_t revision, const std::vector<IndexedFolderSize>& values) {
    w.PutU32(2);
    w.PutU64(revision);
    w.PutU32(static_cast<uint32_t>(values.size()));
    for (const auto& value : values) {
        uint32_t flags = value.flags;
        if (value.available) flags |= kFolderSizeAvailable;
        else flags &= ~kFolderSizeAvailable;
        w.PutU32(flags);
        w.PutU64(value.bytes);
        w.PutU64(value.allocated_bytes);
    }
}

inline bool ReadFolderSizesV2(ipc::PayloadReader& r, size_t expected, uint64_t& revision,
                              std::vector<IndexedFolderSize>& values) {
    uint32_t version = 0, count = 0;
    uint64_t rev = 0;
    if (!r.GetU32(version) || version != 2 || !r.GetU64(rev) || !r.GetU32(count) ||
        count != expected || count > kFolderSizeBatch)
        return false;
    std::vector<IndexedFolderSize> result;
    result.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t flags = 0;
        uint64_t bytes = 0, allocated = 0;
        if (!r.GetU32(flags) || !r.GetU64(bytes) || !r.GetU64(allocated)) return false;
        IndexedFolderSize entry;
        entry.available = (flags & kFolderSizeAvailable) != 0;
        entry.bytes = bytes;
        entry.allocated_bytes = allocated;
        entry.flags = flags;
        result.push_back(entry);
    }
    if (r.remaining()) return false;
    revision = rev;
    values = std::move(result);
    return true;
}

inline void PutFolderSizeChildren(ipc::PayloadWriter& w, const IndexedFolderChildrenResult& result) {
    w.PutU32(1);
    const uint32_t hdr_flags = (result.covered ? 1u : 0u) | (result.unchanged ? 2u : 0u);
    w.PutU32(hdr_flags);
    w.PutU64(result.revision);
    const size_t count = (std::min)(result.children.size(), kFolderSizeChildrenCap);
    w.PutU32(static_cast<uint32_t>(count));
    for (size_t i = 0; i < count; ++i) {
        const auto& child = result.children[i];
        w.PutString(child.name);
        uint32_t flags = child.size.flags;
        if (child.size.available) flags |= kFolderSizeAvailable;
        else flags &= ~kFolderSizeAvailable;
        w.PutU32(flags);
        w.PutU64(child.size.bytes);
        w.PutU64(child.size.allocated_bytes);
    }
}

inline bool ReadFolderSizeChildren(ipc::PayloadReader& r, IndexedFolderChildrenResult& result) {
    uint32_t version = 0, hdr_flags = 0, count = 0;
    uint64_t rev = 0;
    if (!r.GetU32(version) || version != 1 || !r.GetU32(hdr_flags) || (hdr_flags & ~3u) != 0 ||
        !r.GetU64(rev) || !r.GetU32(count) || count > kFolderSizeChildrenCap)
        return false;
    std::vector<IndexedFolderChild> children;
    children.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        IndexedFolderChild child;
        uint32_t flags = 0;
        uint64_t bytes = 0, allocated = 0;
        if (!r.GetString(child.name) || !r.GetU32(flags) || !r.GetU64(bytes) || !r.GetU64(allocated))
            return false;
        child.size.available = (flags & kFolderSizeAvailable) != 0;
        child.size.bytes = bytes;
        child.size.allocated_bytes = allocated;
        child.size.flags = flags;
        children.push_back(std::move(child));
    }
    if (r.remaining()) return false;
    result.supported = true;
    result.covered = (hdr_flags & 1u) != 0;
    result.unchanged = (hdr_flags & 2u) != 0;
    result.revision = rev;
    result.children = std::move(children);
    return true;
}
} // namespace pulse::index
