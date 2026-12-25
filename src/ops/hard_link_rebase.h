#pragma once
#include "operation_receipt.h"
#include "interactive_links.h"
#include "../common/path_utils.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::ops::receipt {

// Keep a read handle across disposition/rename and the final ChangeTime read.
// Attribute-only opens do not exclude writers. FILE_SHARE_DELETE lets the
// backend remove this name while the guard continues to identify the file.
class LinkRebase {
public:
    LinkRebase(const Snapshot& base, const std::vector<std::wstring>& sources) : base_(base) {
        if (!base_ || sources.size() < 2) return;
        std::unordered_map<FileId, size_t, FileIdHash> first;
        first.reserve(sources.size());
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& path = sources[i];
            const Version* version = receipt::Find(base_, path);
            if (!version || !version->Valid() || version->Directory() ||
                (version->attributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const FileId id{version->volume, version->high, version->low};
            const auto [it, inserted] = first.try_emplace(id, i);
            if (inserted) continue;
            const auto& prior = sources[it->second];
            // A snapshot taken across a concurrent change can contain two
            // versions of one file. Never rebase a stale member onto a newer one.
            if (!version->Same(*receipt::Find(base_, prior)) || SameName(prior, path)) continue;
            const auto [entry, added] = lookup_.try_emplace(prior, groups_.size());
            if (added) groups_.push_back(Group{*version, {prior}});
            const size_t group = entry->second;
            if (lookup_.try_emplace(path, group).second) groups_[group].members.push_back(path);
        }
    }

    bool Active() const noexcept { return !groups_.empty(); }

    const Version* Find(const std::wstring& path) const {
        const auto it = lookup_.find(path);
        return it == lookup_.end() ? receipt::Find(base_, path) : &groups_[it->second].expected;
    }

    const Version* Updated(const std::wstring& path) const {
        const auto it = lookup_.find(path);
        if (it == lookup_.end() || !groups_[it->second].updated) return nullptr;
        return &groups_[it->second].expected;
    }

    void Begin(const std::wstring& path, bool recycle = false) {
        guard_.reset();
        const auto it = lookup_.find(path);
        if (it == lookup_.end()) return;
        auto& group = groups_[it->second];
        // Opening the name being deleted delays its final ChangeTime update
        // until that handle closes. Pin a different name while it still exists.
        for (size_t i = group.next; i < group.members.size(); ++i) {
            const auto& sibling = group.members[i];
            if (sibling == path) continue;
            guard_.emplace(sibling, FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE);
            if (*guard_ && group.expected.Same(guard_->Read())) return;
            guard_.reset();
            if (i == group.next) ++group.next;
        }
        // The last rename must still update the versions of earlier payloads.
        if (recycle) {
            guard_.emplace(path, FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE);
            if (!*guard_ || !group.expected.Same(guard_->Read())) guard_.reset();
        }
    }

    bool Finish(const std::wstring& path, const std::vector<std::wstring>& completed) {
        const bool confirmed = completed.size() == 1 && completed.front() == path;
        if (!guard_) return confirmed;
        const auto it = lookup_.find(path);
        if (confirmed && it != lookup_.end()) {
            auto& group = groups_[it->second];
            // Keep failed members available as guards for later deletions and retries.
            if (group.next < group.members.size() && group.members[group.next] == path) ++group.next;
            const Version after = guard_->Read();
            if (group.expected.SameIdentityAndContent(after)) {
                group.expected = after;
                group.updated = true;
            }
        }
        guard_.reset();
        return confirmed;
    }

private:
    struct FileId {
        DWORD volume = 0;
        DWORD high = 0;
        DWORD low = 0;
        bool operator==(const FileId&) const = default;
    };

    struct FileIdHash {
        size_t operator()(const FileId& id) const noexcept {
            uint64_t h = (static_cast<uint64_t>(id.high) << 32) | id.low;
            h ^= static_cast<uint64_t>(id.volume) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 33;
            return static_cast<size_t>(h);
        }
    };

    static bool SameName(const std::wstring& a, const std::wstring& b) {
        if (a == b) return true;
        const auto normalize = [](const std::wstring& raw) {
            auto key = pulse::path::StripExtendedPathPrefix(raw);
            for (auto& c : key) if (c == L'/') c = L'\\';
            while (key.size() > 3 && key.back() == L'\\') key.pop_back();
            return key;
        };
        const auto left = normalize(a), right = normalize(b);
        if (left == right) return true;
        if (pulse::path::FoldedKey(left) != pulse::path::FoldedKey(right)) return false;
        // Only probe ambiguous spellings. NTFS directories can be case-sensitive.
        const auto name = ResolveInteractiveLink(ApiPath(a));
        return !name.empty() && name == ResolveInteractiveLink(ApiPath(b));
    }

    struct Group {
        Version expected;
        std::vector<std::wstring> members;
        size_t next = 0;
        bool updated = false;
    };

    Snapshot base_;
    std::vector<Group> groups_;
    std::unordered_map<std::wstring, size_t> lookup_;
    std::optional<File> guard_;
};

} // namespace pulse::ops::receipt
