#pragma once

#include <algorithm>
#include <cstdint>

namespace create_budget {

constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kDefaultBytes = 2048 * kMiB;

// The job limit is a backstop, not a reservation in the Windows memory manager.
// Give one encoder up to a third of current headroom. Also account for grants
// made to sibling jobs that may not have allocated their dictionaries yet.
inline uint64_t JobBytes(uint64_t total, uint64_t available, uint64_t commit, uint64_t granted) noexcept {
    const uint64_t free = (std::min)(available, commit);
    const uint64_t pool = free / 2;
    const uint64_t remaining = pool > granted ? pool - granted : 0;
    const uint64_t share = (std::min)({total / 4, free / 3, remaining});
    // Keep the previous limit for metadata-heavy jobs and unknown/low memory.
    // The encoder can still use fewer threads under pressure.
    return (std::max)(kDefaultBytes, share / kMiB * kMiB);
}

struct Encoder {
    unsigned threads;
    bool limit_dictionary;
};

inline Encoder Plan(unsigned level, unsigned cores, uint64_t input, uint64_t budget) noexcept {
    // Each parallel LZMA2 block owns a dictionary, match finder and buffers.
    // Allow headroom for the file list, output and IPC. For normal and higher
    // levels a block uses two threads. Fast levels use one thread per block.
    const uint64_t mib = budget / kMiB;
    const uint64_t usable = mib > 256 ? mib - 256 : 0;
    const bool ultra = level >= 8 && input > 128 * kMiB;
    const bool limit_dictionary = ultra && usable < 4608;
    const uint64_t block_mib = level <= 3 ? 224 : level <= 5 ? 768 :
        (ultra && !limit_dictionary ? 4608 : 2048);
    const uint64_t blocks = (std::max)(uint64_t{1}, usable / block_mib);
    const uint64_t threads = blocks * (level <= 3 ? 1 : 2);
    return {static_cast<unsigned>((std::min)(uint64_t{(std::max)(1u, cores)}, threads)), limit_dictionary};
}

} // namespace create_budget
