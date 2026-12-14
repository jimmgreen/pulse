#pragma once
#include "change_tracking.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <deque>
#include <memory>
#include <stdexcept>

namespace pulse::index {
// In-memory only. The engine mutex protects readers and the single writer.
// Keep the same event-count horizon without a heap object/string per event.
class ChangeFeedHistory {
public:
    static constexpr size_t kMaxRecords = 100000;
    explicit ChangeFeedHistory(size_t limit = kMaxRecords) : limit_(limit) {}
    size_t Size() const { return count_; }
    size_t PageCapacityBytes() const {
        size_t bytes = 0;
        for (const auto& page : pages_) bytes += page.capacity * sizeof(wchar_t);
        return bytes;
    }
    bool Empty() const { return count_ == 0; }
    uint64_t FirstId() const { return Empty() ? 0 : HeaderAt(pages_.front(), pages_.front().begin).id; }
    void Clear() { pages_.clear(); count_ = 0; }

    void Append(const ChangeRecord& record, uint64_t id) {
        if (!limit_) return;
        assert(pages_.empty() || id > pages_.back().last_id);
        if (record.path.size() > UINT32_MAX || record.old_path.size() > UINT32_MAX)
            throw std::length_error("change feed path too long");
        Header h{id, record.time, record.file_id, record.kind, record.source,
            static_cast<uint32_t>(record.path.size()), static_cast<uint32_t>(record.old_path.size()),
            0, 0, record.is_dir};
        if (!record.old_path.empty()) h.old_prefix = Shared(record.path, record.old_path);
        Page* tail = pages_.empty() ? nullptr : &pages_.back();
        // For a tiny path the prefix search costs more than copying it.
        if (tail && record.path.size() >= 8) h.prefix = Shared(tail->Base(), record.path);
        if (!tail || Units(h) > tail->capacity - tail->used) {
            h.prefix = 0; // No reference may cross a page boundary.
            tail = &pages_.emplace_back((std::max)(kPageUnits, Units(h)), h.path_chars);
        }
        Write(*tail, h, record);
        ++count_;
        if (count_ > limit_) {
            auto& page = pages_.front();
            page.begin += Units(HeaderAt(page, page.begin));
            --count_;
            if (page.begin == page.used) pages_.pop_front();
        }
    }

    // Append at most limit events; skip whole pages before the requested cursor.
    void ReadAfter(uint64_t cursor, size_t limit, std::vector<ChangeRecord>& out) const {
        auto page = std::lower_bound(pages_.begin(), pages_.end(), cursor,
            [](const Page& p, uint64_t value) { return p.last_id <= value; });
        for (; page != pages_.end() && limit; ++page) {
            for (size_t offset = page->begin; offset < page->used && limit;) {
                const auto h = HeaderAt(*page, offset);
                const auto* strings = page->data.get() + offset + kHeaderUnits;
                offset += Units(h);
                if (h.id <= cursor) continue;
                ChangeRecord record;
                record.id = h.id; record.time = h.time; record.file_id = h.file_id;
                record.kind = h.kind; record.source = h.source; record.is_dir = h.is_dir;
                Decode(record.path, page->Base().data(), h.prefix, strings, h.path_chars);
                if (h.old_chars)
                    Decode(record.old_path, record.path.data(), h.old_prefix,
                           strings + (h.path_chars - h.prefix), h.old_chars);
                out.push_back(std::move(record));
                --limit;
            }
        }
    }
private:
    struct Header {
        uint64_t id, time, file_id;
        ChangeKind kind;
        ChangeSource source;
        uint32_t path_chars, old_chars;
        uint16_t prefix, old_prefix;
        bool is_dir;
    };
    static_assert(sizeof(Header) == 48);
    static constexpr size_t kHeaderUnits = sizeof(Header) / sizeof(wchar_t);
    static constexpr size_t kPageUnits = 64 * 1024 / sizeof(wchar_t);
    struct Page {
        Page(size_t units, uint32_t chars)
            : data(std::make_unique_for_overwrite<wchar_t[]>(units)), capacity(units), base_chars(chars) {}
        std::unique_ptr<wchar_t[]> data;
        size_t capacity, used = 0, begin = 0;
        uint64_t last_id = 0;
        uint32_t base_chars;
        // The first path stays literal even when its event has rolled off.
        // Readers need neither earlier pages nor a chain of decoded records.
        std::wstring_view Base() const { return {data.get() + kHeaderUnits, base_chars}; }
    };
    static uint16_t Shared(std::wstring_view a, std::wstring_view b) {
        const auto n = (std::min)((std::min)(a.size(), b.size()), size_t{UINT16_MAX});
        return static_cast<uint16_t>(std::mismatch(a.data(), a.data() + n, b.data()).first - a.data());
    }
    static void Decode(std::wstring& path, const wchar_t* base, uint16_t prefix,
                       const wchar_t* suffix, uint32_t chars) {
        if (prefix) {
            path.reserve(chars);
            path.assign(base, prefix);
        }
        path.append(suffix, chars - prefix);
    }
    static size_t Units(const Header& h) {
        return kHeaderUnits + size_t(h.path_chars - h.prefix) + (h.old_chars - h.old_prefix);
    }
    static Header HeaderAt(const Page& page, size_t offset) {
        Header h;
        std::memcpy(&h, page.data.get() + offset, sizeof(h));
        return h;
    }
    static void Write(Page& page, const Header& h, const ChangeRecord& record) {
        assert(Units(h) <= page.capacity - page.used);
        auto* dest = page.data.get() + page.used;
        std::memcpy(dest, &h, sizeof(h));
        const size_t suffix = h.path_chars - h.prefix;
        std::memcpy(dest + kHeaderUnits, record.path.data() + h.prefix, suffix * sizeof(wchar_t));
        if (h.old_chars > h.old_prefix)
            std::memcpy(dest + kHeaderUnits + suffix, record.old_path.data() + h.old_prefix,
                        (h.old_chars - h.old_prefix) * sizeof(wchar_t));
        page.used += Units(h);
        page.last_id = h.id;
    }
    size_t limit_, count_ = 0;
    std::deque<Page> pages_;
};
}
