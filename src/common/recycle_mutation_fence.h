#pragma once
#include <atomic>
#include <cstdint>
#include <optional>

namespace pulse::recycle {
// The foreground never waits for a quota scan. Within this process, a recycle
// or restore invalidates pending quota decisions instead. At the filesystem
// boundary the actual victim is separately opened by identity and pinned.
inline std::atomic<uint64_t> bin_revision{0}, bin_insertions{0};
inline std::atomic<unsigned> active_bin_mutations{0};

class BinMutation {
public:
    explicit BinMutation(bool adds_entry = false) : adds_entry_(adds_entry) {
        active_bin_mutations.fetch_add(1);
        bin_revision.fetch_add(1);
        if (adds_entry_) bin_insertions.fetch_add(1);
    }
    ~BinMutation() {
        if (adds_entry_) bin_insertions.fetch_add(1);
        bin_revision.fetch_add(1);
        active_bin_mutations.fetch_sub(1);
    }
    BinMutation(const BinMutation&) = delete;
    BinMutation& operator=(const BinMutation&) = delete;
private:
    const bool adds_entry_;
};

inline bool QuotaRevisionStillCurrent(uint64_t revision) {
    return active_bin_mutations.load() == 0 && bin_revision.load() == revision;
}
inline std::optional<uint64_t> CaptureQuotaRevision() {
    const auto revision = bin_revision.load();
    if (!QuotaRevisionStillCurrent(revision)) return {};
    return revision;
}
} // namespace pulse::recycle
