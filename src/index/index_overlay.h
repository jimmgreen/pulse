#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pulse::index {

// Scans probe every base node. One exact bit per ID avoids hash probes for both
// hits and misses, and a lone high ID commits only one page of bits.
class OverlaySet {
    static constexpr uint32_t kPageBits = 32768;
    static constexpr uint64_t kEnd = uint64_t{1} << 32;
    struct Page {
        uint64_t words[kPageBits / 64]{};
        uint32_t used = 0;
    };
    // Wrap the page containing -1 to the front, next to the usual small IDs.
    static uint32_t Key(int32_t id) noexcept { return static_cast<uint32_t>(id) + kPageBits; }
    static uint64_t Mask(uint32_t key) noexcept { return uint64_t{1} << (key % 64); }
    static size_t Word(uint32_t key) noexcept { return key % kPageBits / 64; }
    std::vector<std::unique_ptr<Page>> pages_;
    size_t size_ = 0;

    uint64_t Next(uint64_t key) const noexcept {
        while (key / kPageBits < pages_.size()) {
            const auto& page = pages_[key / kPageBits];
            if (!page) {
                key = (key / kPageBits + 1) * kPageBits;
                continue;
            }
            const auto bits = page->words[Word(static_cast<uint32_t>(key))] >> (key % 64);
            if (bits) return key + std::countr_zero(bits);
            key = (key / 64 + 1) * 64;
        }
        return kEnd;
    }

public:
    struct const_iterator {
        using iterator_category = std::forward_iterator_tag;
        using value_type = int32_t;
        using difference_type = std::ptrdiff_t;
        const OverlaySet* owner = nullptr;
        uint64_t key = kEnd;
        int32_t operator*() const noexcept { return static_cast<int32_t>(static_cast<uint32_t>(key) - kPageBits); }
        const_iterator& operator++() noexcept { key = owner->Next(key + 1); return *this; }
        const_iterator operator++(int) noexcept { auto old = *this; ++*this; return old; }
        bool operator==(const const_iterator&) const = default;
    };
    using iterator = const_iterator;

    std::pair<iterator, bool> insert(int32_t id) {
        const uint32_t key = Key(id);
        const size_t index = key / kPageBits;
        if (index >= pages_.size()) pages_.resize(index + 1);
        auto& page = pages_[index];
        if (!page) page = std::make_unique<Page>();
        auto& word = page->words[Word(key)];
        const bool added = !(word & Mask(key));
        if (added) {
            word |= Mask(key);
            ++page->used;
            ++size_;
        }
        return {{this, key}, added};
    }
    bool contains(int32_t id) const noexcept {
        const uint32_t key = Key(id);
        const size_t index = key / kPageBits;
        return index < pages_.size() && pages_[index] && (pages_[index]->words[Word(key)] & Mask(key));
    }
    size_t count(int32_t id) const noexcept { return contains(id); }
    size_t erase(int32_t id) noexcept {
        if (!contains(id)) return 0;
        const uint32_t key = Key(id);
        auto& page = pages_[key / kPageBits];
        page->words[Word(key)] &= ~Mask(key);
        if (!--page->used) page.reset();
        if (!--size_) clear();
        return 1;
    }
    void clear() noexcept {
        decltype(pages_){}.swap(pages_);
        size_ = 0;
    }
    bool empty() const noexcept { return size_ == 0; }
    size_t size() const noexcept { return size_; }
    const_iterator begin() const noexcept { return {this, Next(0)}; }
    const_iterator end() const noexcept { return {this, kEnd}; }
};

template <class Value>
class OverlayMap {
    struct IdHash {
        size_t operator()(int32_t id) const noexcept {
            // Keep adjacent base IDs close during a posting scan. Mix the
            // high bits so the same offset in different runs uses new buckets.
            const uint32_t x = static_cast<uint32_t>(id);
            const uint32_t group = (x >> 8) * 0x9e3779b1u;
            return (x & 255u) ^ group ^ (group >> 16);
        }
    };
public:
    using Map = std::pmr::unordered_map<int32_t, Value, IdHash>;
    using iterator = typename Map::iterator;
    using const_iterator = typename Map::const_iterator;

    Value& operator[](int32_t id) {
        if (!entries_) entries_.emplace();
        bits_.insert(id);
        return entries_->map[id];
    }
    iterator find(int32_t id) { return entries_ && bits_.contains(id) ? entries_->map.find(id) : end(); }
    const_iterator find(int32_t id) const { return entries_ && bits_.contains(id) ? entries_->map.find(id) : end(); }
    bool contains(int32_t id) const { return find(id) != end(); }
    size_t count(int32_t id) const { return contains(id) ? 1u : 0u; }
    size_t erase(int32_t id) {
        if (!bits_.erase(id)) return 0;
        const auto removed = entries_->map.erase(id);
        if (entries_->map.empty()) clear();
        return removed;
    }
    void clear() noexcept {
        entries_.reset();
        bits_.clear();
    }
    bool empty() const noexcept { return size() == 0; }
    size_t size() const noexcept { return entries_ ? entries_->map.size() : 0; }
    iterator begin() noexcept { return entries_ ? entries_->map.begin() : iterator{}; }
    iterator end() noexcept { return entries_ ? entries_->map.end() : iterator{}; }
    const_iterator begin() const noexcept { return entries_ ? entries_->map.begin() : const_iterator{}; }
    const_iterator end() const noexcept { return entries_ ? entries_->map.end() : const_iterator{}; }
private:
    // Writers already hold the engine lock. Recycle nodes during a replay
    // and destroy the map before returning all its blocks on snapshot change.
    struct Entries {
        // Pool nodes only. Bucket arrays must be returned as the hash table grows.
        std::pmr::unsynchronized_pool_resource pool{std::pmr::pool_options{1024, 64}};
        Map map{&pool};
        Entries() { map.max_load_factor(2.0f); }
    };
    std::optional<Entries> entries_;
    OverlaySet bits_;
};

} // namespace pulse::index
