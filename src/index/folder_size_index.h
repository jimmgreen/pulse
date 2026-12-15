#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace pulse::index {
// Retain totals for directories only. File metadata stays in the existing MFT
// index; an edit touches just the old and new ancestor chains.
// Totals are sorted by ID. Dense snapshots locate a directory by its rank in
// a bitmap, sparse ones by sorted IDs. New directories live in a small map.
class FolderSizeIndex {
public:
    struct Item { int32_t parent = -1; uint64_t bytes = 0; bool directory = false, alive = false; };
    void Reset() {
        valid_ = false; live_ = 0;
        std::vector<int32_t>().swap(ids_);
        std::vector<Block>().swap(blocks_);
        std::vector<uint32_t>().swap(starts_);
        std::vector<uint64_t>().swap(totals_);
        ClearExtra();
    }
    bool Valid() const { return valid_; }
    uint64_t Builds() const { return builds_; }
    // Background builds fill a private copy that is published under the engine's
    // write lock; both outcomes count as one aggregation attempt.
    void Adopt(FolderSizeIndex&& built) {
        ids_ = std::move(built.ids_); blocks_ = std::move(built.blocks_); starts_ = std::move(built.starts_);
        totals_ = std::move(built.totals_); extra_ = std::move(built.extra_);
        live_ = built.live_; valid_ = built.valid_; ++builds_;
    }
    void NoteFailedBuild() { Reset(); ++builds_; }
    std::optional<uint64_t> Get(int32_t id) const {
        const uint64_t* total = valid_ ? Find(id) : nullptr;
        return total ? std::optional(*total) : std::nullopt;
    }
    template<class Read> bool Build(int32_t count, Read read) {
        Reset(); ++builds_;
        if (count < 0) return false;
        if (count == 0) { live_ = 0; valid_ = true; return true; }

        // Pass 1: check parent bounds and collect live directory IDs.
        for (int32_t i = 0; i < count; ++i) {
            const auto n = read(i);
            if (!n.alive) continue;
            if (n.parent >= count || n.parent == i) { Reset(); return false; }
            if (!n.directory) continue;
            // Limit heap fragmentation before allocating the bitmap. Start
            // only on the first directory and cap this reservation at 1 MiB.
            if (ids_.empty()) ids_.reserve((std::min)(static_cast<size_t>(count) / 16, size_t{1} << 18));
            ids_.push_back(i);
        }

        const size_t dir_count = ids_.size();
        const size_t blocks = ids_.empty() ? 0 : static_cast<size_t>(ids_.back() >> 6) + 1;
        const auto id_capacity = ids_.capacity();
        if (blocks * sizeof(Block) <= dir_count * sizeof(int32_t)) {
            blocks_.resize(blocks);
            for (uint32_t d = 0; d < dir_count; ++d) {
                const auto id = ids_[d];
                auto& b = blocks_[id >> 6];
                if (!b.bits[0] && !b.bits[1]) b.first = d;
                b.bits[(id >> 5) & 1] |= uint32_t{1} << (id & 31);
            }
        } else {
            // Narrow binary searches during the full scan, even on sparse volumes.
            ids_.shrink_to_fit();
            starts_.reserve(static_cast<size_t>(ids_.back() >> 8) + 2);
            for (uint32_t d = 0; d < dir_count; ++d)
                while (starts_.size() <= static_cast<size_t>(ids_[d] >> 8)) starts_.push_back(d);
            starts_.push_back(static_cast<uint32_t>(dir_count));
        }

        totals_.assign(dir_count, 0);
        std::vector<uint32_t> dir_children(dir_count, 0);

        // Pass 2: fold leaf file sizes straight into their live parent directory
        // and count directory-to-directory edges only.
        for (int32_t i = 0; i < count; ++i) {
            const auto n = read(i);
            if (!n.alive || n.parent < 0) continue;
            const auto p_slot = Position(n.parent);
            if (p_slot == kInvalidSlot) {
                if (read(n.parent).alive) { Reset(); return false; }
                continue;
            }
            if (n.directory) {
                ++dir_children[p_slot];
            } else {
                if (UINT64_MAX - totals_[p_slot] < n.bytes) { Reset(); return false; }
                totals_[p_slot] += n.bytes;
            }
        }

        // Once a count hits zero no further child can decrement it. Reuse
        // that slot as the link to the next ready directory.
        uint32_t ready = kInvalidSlot;
        auto push = [&](uint32_t d) { dir_children[d] = ready; ready = d; };
        for (uint32_t d = 0; d < dir_count; ++d)
            if (!dir_children[d]) push(d);
        size_t done = 0;
        while (ready != kInvalidSlot) {
            const uint32_t d = ready;
            ready = dir_children[d]; ++done;
            const auto n = read(ids_[d]);
            if (n.parent >= 0) {
                const auto p_slot = Position(n.parent);
                if (p_slot != kInvalidSlot) {
                    if (UINT64_MAX - totals_[p_slot] < totals_[d]) { Reset(); return false; }
                    totals_[p_slot] += totals_[d];
                    if (--dir_children[p_slot] == 0) push(p_slot);
                }
            }
        }
        if (done != dir_count) { Reset(); return false; }
        for (uint64_t total : totals_) {
            if (total == kRemoved) { Reset(); return false; }
        }
        if (!blocks_.empty()) std::vector<int32_t>().swap(ids_);
        // Keep sparse lookup hints only if they fit in the space saved by
        // trimming IDs. A few widely scattered folders need no large table.
        if (starts_.capacity() > (std::min)(dir_count / 4, id_capacity - ids_.capacity()))
            std::vector<uint32_t>().swap(starts_);
        live_ = dir_count;
        valid_ = true;
        return true;
    }
    template<class Read> void Replace(int32_t id, Item before, Item after, Read read) {
        if (!valid_) return;
        if (before.alive && after.alive && before.directory != after.directory) { Reset(); return; }
        const uint64_t old_size = before.directory ? Get(id).value_or(0) : before.bytes;
        const uint64_t new_size = after.directory ? (before.alive ? old_size : 0) : after.bytes;
        auto adjust = [&](int32_t parent, uint64_t bytes, bool add) {
            // Malformed chains must never hang the index service.
            for (size_t depth = 0; parent >= 0; ++depth) {
                if (depth > live_) return false;
                const auto n = read(parent);
                if (!n.alive) return true;
                uint64_t* total = Find(parent);
                if (!total) return false;
                // kRemoved marks an erased slot, so a total stays below it.
                if (add ? kRemoved - 1 - *total < bytes : *total < bytes) return false;
                if (add) *total += bytes; else *total -= bytes;
                parent = n.parent;
            }
            return true;
        };
        if ((before.alive && !adjust(before.parent, old_size, false)) ||
            (after.alive && !adjust(after.parent, new_size, true))) { Reset(); return; }
        if (after.alive && after.directory) Set(id, new_size);
        else Erase(id);
    }
private:
    static constexpr uint64_t kRemoved = UINT64_MAX;
    static constexpr uint32_t kInvalidSlot = UINT32_MAX;
    struct Block {
        uint32_t first = 0;
        uint32_t bits[2]{};
    };
    uint32_t Position(int32_t id) const {
        if (id < 0) return kInvalidSlot;
        if (!blocks_.empty()) {
            const size_t block = static_cast<size_t>(id >> 6);
            if (block >= blocks_.size()) return kInvalidSlot;
            const auto& b = blocks_[block];
            const uint64_t bits = b.bits[0] | (static_cast<uint64_t>(b.bits[1]) << 32);
            const uint64_t bit = uint64_t{1} << (id & 63);
            if (!(bits & bit)) return kInvalidSlot;
            return b.first + std::popcount(bits & (bit - 1));
        }
        auto begin = ids_.begin(), end = ids_.end();
        if (!starts_.empty()) {
            const size_t block = static_cast<size_t>(id >> 8);
            if (block + 1 >= starts_.size()) return kInvalidSlot;
            begin += starts_[block]; end = ids_.begin() + starts_[block + 1];
        }
        const auto it = std::lower_bound(begin, end, id);
        return it != end && *it == id ? static_cast<uint32_t>(it - ids_.begin()) : kInvalidSlot;
    }
    uint64_t* Slot(int32_t id) {
        const auto d = Position(id);
        return d == kInvalidSlot ? nullptr : &totals_[d];
    }
    uint64_t* Find(int32_t id) {
        if (uint64_t* slot = Slot(id)) return *slot == kRemoved ? nullptr : slot;
        const auto it = extra_.find(id);
        return it == extra_.end() ? nullptr : &it->second;
    }
    const uint64_t* Find(int32_t id) const { return const_cast<FolderSizeIndex*>(this)->Find(id); }
    void Set(int32_t id, uint64_t total) {
        if (uint64_t* slot = Slot(id)) {
            if (*slot == kRemoved) ++live_;
            *slot = total;
        } else if (extra_.insert_or_assign(id, total).second) {
            ++live_;
        }
    }
    void ClearExtra() {
        if (extra_.bucket_count() >= 4096) decltype(extra_)().swap(extra_);
        else extra_.clear();
    }
    void Erase(int32_t id) {
        if (uint64_t* slot = Slot(id)) {
            if (*slot != kRemoved) { *slot = kRemoved; --live_; }
        } else if (extra_.erase(id)) {
            --live_;
            if (extra_.empty()) ClearExtra();
        }
    }
    bool valid_ = false;
    uint64_t builds_ = 0;
    size_t live_ = 0;
    std::vector<int32_t> ids_;
    std::vector<Block> blocks_;
    std::vector<uint32_t> starts_;
    std::vector<uint64_t> totals_;
    std::unordered_map<int32_t, uint64_t> extra_;
};
}
