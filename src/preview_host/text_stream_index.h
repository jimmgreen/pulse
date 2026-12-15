#pragma once

// 4-slot LRU chunk-offset index for streamed Text and Markdown previews.
// Eliminates O(N^2) byte-0 rescanning when scrolling backward or interleaving
// continuation chunk requests across files.

#include "../ipc/preview_protocol.h"
#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pulse::preview {

struct TextStreamStamp {
    uint64_t size = 0;
    uint32_t write_low = 0;
    uint32_t write_high = 0;
    // A replacement can preserve both size and mtime but change encoding.
    uint32_t volume = 0;
    uint64_t file_index = 0;
    bool operator==(const TextStreamStamp&) const = default;
};

class TextStreamIndex {
public:
    static constexpr size_t kMaxSlots = 4;

    enum class LookupKind {
        Miss,
        Hit,
        ExtendFrom,
        PastEof,
    };

    struct LookupResult {
        LookupKind kind = LookupKind::Miss;
        ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Utf8;
        uint32_t token = 0;
        uint64_t offset = 0;
    };

    void Clear() noexcept {
        slots_.clear();
        use_seq_ = 0;
    }

    void RecordBootstrap(const std::wstring& path, const TextStreamStamp& stamp,
                         bool align_paragraph, ipc::PreviewTextEncoding encoding,
                         uint64_t chunk0_start_offset, uint64_t chunk0_end_offset, bool eof) {
        Slot* slot = FindSlot(path, align_paragraph);
        if (!slot) {
            if (slots_.size() < kMaxSlots) {
                slots_.emplace_back();
                slot = &slots_.back();
            } else {
                auto oldest = std::min_element(slots_.begin(), slots_.end(),
                    [](const Slot& a, const Slot& b) { return a.last_used < b.last_used; });
                slot = &*oldest;
            }
        }
        slot->path = path;
        slot->stamp = stamp;
        slot->align_paragraph = align_paragraph;
        slot->encoding = encoding;
        slot->reached_eof = eof;
        slot->offsets.clear();
        slot->offsets.push_back(chunk0_start_offset);
        if (!eof) {
            slot->offsets.push_back(chunk0_end_offset);
        }
        slot->last_used = ++use_seq_;
    }

    LookupResult LookupOffset(const std::wstring& path, const TextStreamStamp& stamp,
                              bool align_paragraph, uint32_t token) noexcept {
        Slot* slot = FindSlot(path, align_paragraph);
        if (!slot || !(slot->stamp == stamp) || slot->offsets.empty()) {
            return {};
        }
        slot->last_used = ++use_seq_;
        LookupResult out;
        out.encoding = slot->encoding;
        if (token < slot->offsets.size()) {
            out.kind = LookupKind::Hit;
            out.token = token;
            out.offset = slot->offsets[token];
            return out;
        }
        if (slot->reached_eof) {
            out.kind = LookupKind::PastEof;
            out.token = static_cast<uint32_t>(slot->offsets.size() - 1);
            out.offset = slot->offsets.back();
            return out;
        }
        out.kind = LookupKind::ExtendFrom;
        out.token = static_cast<uint32_t>(slot->offsets.size() - 1);
        out.offset = slot->offsets.back();
        return out;
    }

    bool RecordNextOffset(const std::wstring& path, const TextStreamStamp& stamp,
                          bool align_paragraph, uint32_t produced_token,
                          uint64_t next_offset, bool eof) {
        Slot* slot = FindSlot(path, align_paragraph);
        if (!slot || !(slot->stamp == stamp)) return false;
        slot->last_used = ++use_seq_;
        if (eof) {
            slot->reached_eof = true;
            return true;
        }
        if (slot->offsets.empty()) return false;
        const size_t next_idx = static_cast<size_t>(produced_token) + 1u;
        if (next_idx == slot->offsets.size() && next_offset >= slot->offsets.back()) {
            slot->offsets.push_back(next_offset);
            return true;
        }
        return next_idx < slot->offsets.size();
    }

private:
    struct Slot {
        std::wstring path;
        TextStreamStamp stamp{};
        bool align_paragraph = false;
        ipc::PreviewTextEncoding encoding = ipc::PreviewTextEncoding::Utf8;
        std::vector<uint64_t> offsets;
        bool reached_eof = false;
        uint64_t last_used = 0;
    };

    Slot* FindSlot(const std::wstring& path, bool align_paragraph) noexcept {
        for (auto& s : slots_) {
            if (s.align_paragraph == align_paragraph && s.path == path) return &s;
        }
        return nullptr;
    }

    std::vector<Slot> slots_;
    uint64_t use_seq_ = 0;
};

} // namespace pulse::preview
