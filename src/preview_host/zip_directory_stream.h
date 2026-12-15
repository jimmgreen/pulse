// Reads ZIP directory bytes only. Rust borrows each record from the current
// window; the synchronous visitor must copy anything it wants to keep.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>
#include "pulse_archive.h"

namespace pulse::preview {
struct ZipVisitResult {
    bool ok = false;
    bool complete = false;
};

template<class Read, class Visitor>
ZipVisitResult VisitZipDirectory(uint64_t size, uint64_t count, size_t limit, Read read, Visitor visit) {
    constexpr size_t kWindow = 256 * 1024; // exceeds 46 + 3 * UINT16_MAX
    constexpr uint64_t kReadLimit = 64ull << 20;
    const uint64_t available = (std::min)(size, kReadLimit);
    const size_t target = static_cast<size_t>((std::min)(count, static_cast<uint64_t>(limit)));
    if (!target) return {count == 0 && size == 0, count == 0 && size == 0};

    struct Context { Visitor& visit; size_t entries = 0; bool failed = false; } ctx{visit};
    auto callback = [](void* opaque, const PulseUnzipEntry* entry) noexcept -> uint32_t {
        auto& c = *static_cast<Context*>(opaque);
        try {
            c.visit(*entry);
            ++c.entries;
            return 1;
        } catch (...) {
            c.failed = true;
            return 0; // no C++ exception crosses the Rust frame
        }
    };
    std::vector<uint8_t> buffer(static_cast<size_t>((std::min)(uint64_t{kWindow}, available)));
    uint64_t fetched = 0, parsed = 0;
    size_t pending = 0;
    while (fetched < available && ctx.entries < target) {
        const size_t chunk = static_cast<size_t>((std::min)(available - fetched,
            static_cast<uint64_t>(buffer.size() - pending)));
        if (!chunk || !read(fetched, buffer.data() + pending, chunk)) return {};
        fetched += chunk;
        pending += chunk;
        size_t consumed = 0;
        const auto result = pulse_unzip_visit_central(buffer.data(), pending, target - ctx.entries,
            callback, &ctx, &consumed);
        if (ctx.failed || consumed > pending) return {};
        parsed += consumed;
        pending -= consumed;
        if (result == PULSE_UNZIP_VISIT_STOP) break;
        if (result == PULSE_UNZIP_VISIT_INVALID) return {ctx.entries != 0, false};
        if (result != PULSE_UNZIP_VISIT_OK && result != PULSE_UNZIP_VISIT_MORE) return {};
        if (pending && consumed) std::memmove(buffer.data(), buffer.data() + consumed, pending);
    }
    return {ctx.entries != 0, ctx.entries == count && parsed == size};
}
} // namespace pulse::preview

