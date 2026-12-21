#pragma once
#include "operation_receipt.h"
#include "../common/path_utils.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pulse::ops::receipt {

// Reconciles ChangeTime across sibling NTFS hard links deleted in the same
// batch. Removing or renaming one link updates the shared MFT ChangeTime;
// after each confirmed own mutation, probe one surviving sibling (amortized
// O(1) across the batch) and rebase the remaining siblings only when its
// identity and content still match the pre-batch snapshot.
class LinkRebase {
public:
    LinkRebase(const Snapshot& base, const std::vector<std::wstring>& sources) : base_(base) {
        if (!base_ || sources.size() < 2) return;

        struct Bucket {
            size_t first = 0;
            std::vector<size_t> rest;
        };
        std::unordered_map<FileId, Bucket, FileIdHash> buckets;
        buckets.reserve(sources.size());

        for (size_t i = 0; i < sources.size(); ++i) {
            const Version* version = receipt::Find(base_, sources[i]);
            if (!version || !version->Valid() || version->Directory() ||
                (version->attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                continue;
            }
            const FileId id{version->volume, version->high, version->low};
            auto [it, inserted] = buckets.try_emplace(id, Bucket{i, {}});
            if (!inserted) it->second.rest.push_back(i);
        }

        for (const auto& [id, bucket] : buckets) {
            (void)id;
            if (bucket.rest.empty()) continue;

            Group group;
            std::unordered_map<std::wstring, size_t> dedup_to_member;
            std::vector<std::pair<size_t, size_t>> source_bindings;
            source_bindings.reserve(1 + bucket.rest.size());

            const auto add_index = [&](size_t source_index) {
                const std::wstring& path = sources[source_index];
                const std::wstring key = NormalizeDedupKey(path);
                auto [it, inserted] = dedup_to_member.try_emplace(key, group.members.size());
                if (inserted) {
                    const Version* version = receipt::Find(base_, path);
                    if (!version) return;
                    group.members.push_back(Member{path, *version, *version, false, false});
                }
                source_bindings.emplace_back(source_index, it->second);
            };

            add_index(bucket.first);
            for (const size_t idx : bucket.rest) add_index(idx);
            if (group.members.size() < 2) continue;

            const size_t group_index = groups_.size();
            groups_.push_back(std::move(group));
            for (const auto& [source_index, member_index] : source_bindings) {
                lookup_.try_emplace(sources[source_index], MemberRef{group_index, member_index});
            }
        }
    }

    LinkRebase(const LinkRebase&) = delete;
    LinkRebase& operator=(const LinkRebase&) = delete;

    bool Active() const noexcept { return !groups_.empty(); }

    const Version* Find(const std::wstring& path) {
        if (!Active()) return receipt::Find(base_, path);
        const auto it = lookup_.find(path);
        if (it == lookup_.end()) return receipt::Find(base_, path);

        Group& group = groups_[it->second.group];
        Member& member = group.members[it->second.member];
        if (member.probe_rejected) {
            member.effective = member.original;
            return &member.effective;
        }
        if (group.has_rebased) {
            member.effective = member.original;
            member.effective.changed = group.rebased_changed;
            if (group.rebased_readonly) member.effective.attributes |= FILE_ATTRIBUTE_READONLY;
            else member.effective.attributes &= ~FILE_ATTRIBUTE_READONLY;
        }
        return &member.effective;
    }

    void AfterOwnMutation(const std::wstring& path) {
        if (!Active()) return;
        const auto it = lookup_.find(path);
        if (it == lookup_.end()) return;

        Group& group = groups_[it->second.group];
        group.members[it->second.member].mutated = true;

        while (group.probe_cursor < group.members.size()) {
            Member& candidate = group.members[group.probe_cursor];
            if (candidate.mutated || candidate.probe_rejected) {
                ++group.probe_cursor;
                continue;
            }
            const Version actual = receipt::Read(candidate.path);
            if (candidate.original.SameIdentityAndContent(actual)) {
                group.rebased_changed = actual.changed;
                group.rebased_readonly = (actual.attributes & FILE_ATTRIBUTE_READONLY) != 0;
                group.has_rebased = true;
                break;
            }
            candidate.probe_rejected = true;
            ++group.probe_cursor;
        }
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

    struct Member {
        std::wstring path;
        Version original;
        Version effective;
        bool mutated = false;
        bool probe_rejected = false;
    };

    struct Group {
        std::vector<Member> members;
        size_t probe_cursor = 0;
        LONGLONG rebased_changed = 0;
        bool rebased_readonly = false;
        bool has_rebased = false;
    };

    struct MemberRef {
        size_t group = 0;
        size_t member = 0;
    };

    static std::wstring NormalizeDedupKey(std::wstring_view raw) {
        std::wstring normalized = pulse::path::StripExtendedPathPrefix(raw);
        for (wchar_t& ch : normalized) {
            if (ch == L'/') ch = L'\\';
        }
        while (normalized.size() > 3 && normalized.back() == L'\\') {
            normalized.pop_back();
        }
        return pulse::path::FoldedKey(normalized);
    }

    Snapshot base_;
    std::vector<Group> groups_;
    std::unordered_map<std::wstring, MemberRef> lookup_;
};

} // namespace pulse::ops::receipt
