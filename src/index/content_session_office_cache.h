#pragma once

#include "document_file_version.h"
#include "document_source_digest.h"
#include "../fs/cloud_state.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace pulse::index {

// Owned by one foreground scope, never by the parser. The caller supplies only
// complete successful native OOXML reads and their actual child Begin.version.
class ContentSessionOfficeCache {
public:
    static constexpr uint64_t kMaxFileBytes = document::kMaximumDigestBytes;
    static constexpr size_t kMaxBodyChars = 128u * 1024;
    static constexpr size_t kMaxEntries = 16;
    static constexpr size_t kMaxOwnedBytes = 2u * 1024 * 1024;

    static bool EligiblePath(std::wstring_view path) noexcept {
        // Narrow optimization: do not probe devices, UNC, DOS streams or
        // ambiguous aliases. They retain the ordinary document reader path.
        if (path.size() < 8 || path.size() >= MAX_PATH ||
            !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) ||
            path[1] != L':' || path[2] != L'\\' || path.find_first_of(L":/*?\"<>|", 2) != path.npos ||
            path.find(L'\0') != path.npos) return false;
        for (size_t begin = 3; begin < path.size();) {
            const auto slash = path.find(L'\\', begin);
            const auto component = path.substr(begin, slash == path.npos ? path.npos : slash - begin);
            if (component.empty() || component.back() == L'.' || component.back() == L' ') return false;
            if (slash == path.npos) break;
            begin = slash + 1;
        }
        const auto ext = path.substr(path.size() - 5);
        for (const auto suffix : {L".docx", L".xlsx", L".pptx"})
            if (CompareStringOrdinal(ext.data(), 5, suffix, 5, TRUE) == CSTR_EQUAL) return true;
        return false;
    }

    void BeginGeneration(uint64_t id) noexcept {
        std::lock_guard lock(mutex_);
        if (!retired_ && id > generation_) {
            previous_generation_ = generation_;
            generation_ = id;
        }
    }

    bool CanCapture(const std::wstring& path, uint64_t generation) noexcept {
        std::lock_guard lock(mutex_);
        return Current(generation) && Fits(path, path.size() * sizeof(wchar_t));
    }

    bool TryGet(const std::wstring& path, uint64_t maximum_bytes, std::wstring& body, uint64_t& bytes,
                uint64_t generation = 0) noexcept {
        if (!EligiblePath(path)) return false;
        try {
            {
                std::lock_guard lock(mutex_);
                if (!Current(generation) || Find(path) == entries_.end()) return false;
            }
            Opened guard;
            if (!Open(path, maximum_bytes, guard)) return false;
            document::SourceDigest digest{};
            if (!document::DigestSource(guard.handle, guard.identity.version.bytes, digest)) return false;
            std::wstring copy;
            {
                std::lock_guard lock(mutex_);
                const auto i = Find(path);
                if (!Current(generation) || i == entries_.end() || !(i->identity == guard.identity) || i->digest != digest) return false;
                copy.assign(i->data.get() + i->path_chars, i->body_chars);
            }
            // Re-open for read permission (not attributes): a DACL can change
            // even when our initial handle continues to have its granted rights.
            Opened fresh;
            if (!Open(path, maximum_bytes, fresh) || !(fresh.identity == guard.identity)) return false;
            {
                std::lock_guard lock(mutex_);
                const auto i = Find(path);
                if (!Current(generation) || i == entries_.end() || !(i->identity == fresh.identity) || i->digest != digest) return false;
                i->seen = generation;
                entries_.splice(entries_.begin(), entries_, i);
                body.swap(copy);
                bytes = fresh.identity.version.bytes;
            }
            return true;
        } catch (...) { return false; }
    }

    bool StoreComplete(const std::wstring& path, const document::FileVersion& actual_source,
                       const document::SourceDigest& source_digest, std::wstring_view full_body, uint64_t generation = 0) noexcept {
        if (!EligiblePath(path) || !actual_source.bytes || actual_source.bytes > kMaxFileBytes ||
            full_body.size() > kMaxBodyChars) return false;
        try {
            if (!CanCapture(path, generation)) return false;
            Opened guard;
            document::SourceDigest current{};
            if (!Open(path, kMaxFileBytes, guard) || !(guard.identity.version == actual_source) ||
                !document::DigestSource(guard.handle, actual_source.bytes, current) || current != source_digest) return false;
            std::lock_guard lock(mutex_);
            if (!Current(generation)) return false;
            const size_t chars = path.size() + full_body.size();
            const size_t charge = chars * sizeof(wchar_t);
            if (!Fits(path, charge)) return false;
            auto old = Find(path);
            if (old != entries_.end()) { owned_ -= old->Charge(); entries_.erase(old); }
            while (entries_.size() >= kMaxEntries || charge > kMaxOwnedBytes - owned_) {
                const auto victim = std::find_if(entries_.rbegin(), entries_.rend(),
                    [this](const Entry& item) { return Evictable(item); });
                if (victim == entries_.rend()) return false;
                owned_ -= victim->Charge();
                entries_.erase(std::prev(victim.base()));
            }
            // Allocate exactly the live path/body characters, not the capacity
            // of the reader's string. No shared_ptr or borrowed body escapes.
            auto data = std::make_unique<wchar_t[]>(chars);
            std::copy(path.begin(), path.end(), data.get());
            std::copy(full_body.begin(), full_body.end(), data.get() + path.size());
            entries_.push_front({guard.identity, current, std::move(data), path.size(), full_body.size(), generation});
            owned_ += charge;
            return true;
        } catch (...) { return false; }
    }

    void Retire() noexcept {
        std::lock_guard lock(mutex_);
        retired_ = true;
        entries_.clear();
        owned_ = 0;
    }

private:
    struct Identity {
        document::FileVersion version{};
        uint64_t volume = 0;
        std::array<unsigned char, 16> id{};
        bool operator==(const Identity&) const = default;
    };
    struct Opened {
        HANDLE handle = INVALID_HANDLE_VALUE;
        Identity identity{};
        ~Opened() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        Opened() = default;
        Opened(const Opened&) = delete;
        Opened& operator=(const Opened&) = delete;
    };
    struct Entry {
        Identity identity;
        document::SourceDigest digest;
        std::unique_ptr<wchar_t[]> data;
        size_t path_chars, body_chars;
        uint64_t seen;
        size_t Charge() const noexcept { return (path_chars + body_chars) * sizeof(wchar_t); }
    };

    bool Current(uint64_t generation) const noexcept { return !retired_ && generation_ == generation; }

    // When sequential scans are larger than the cache, plain LRU can evict
    // every old hit before the next scan reaches it. Give a verified entry
    // one complete intervening generation before admitting unrelated files.
    bool Evictable(const Entry& item) const noexcept {
        return !generation_ || (item.seen != generation_ && item.seen != previous_generation_);
    }
    bool Fits(const std::wstring& path, size_t charge) const noexcept {
        size_t reserved = 0, count = 0;
        for (const auto& item : entries_) {
            if (!Evictable(item) && std::wstring_view(item.data.get(), item.path_chars) != path) {
                reserved += item.Charge();
                ++count;
            }
        }
        return count < kMaxEntries && charge <= kMaxOwnedBytes - reserved;
    }
    uint64_t generation_ = 0, previous_generation_ = 0;

    static bool Open(const std::wstring& path, uint64_t maximum_bytes, Opened& opened) {
        wchar_t drive[]{path[0], L':', L'\\', 0};
        wchar_t volume[MAX_PATH]{};
        if (GetDriveTypeW(drive) != DRIVE_FIXED ||
            !GetVolumeNameForVolumeMountPointW(drive, volume, MAX_PATH)) return false;
        // Avoid following normal junctions or cloud parents into another
        // provider; also check the actual opened object's normalized GUID path.
        constexpr DWORD unsafe = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT |
            pulse::fs::kCloudPlaceholderAttrs;
        const std::wstring canonical = std::wstring(volume) + path.substr(3);
        for (auto slash = path.find(L'\\', 3); slash != path.npos; slash = path.find(L'\\', slash + 1)) {
            const auto attrs = GetFileAttributesW(path.substr(0, slash).c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
                (attrs & (unsafe & ~FILE_ATTRIBUTE_DIRECTORY))) return false;
        }
        const auto attr = GetFileAttributesW(path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & unsafe)) return false;
        opened.handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr);
        if (opened.handle == INVALID_HANDLE_VALUE || GetFileType(opened.handle) != FILE_TYPE_DISK) return false;
        wchar_t fs_name[32]{}, actual[MAX_PATH + 64]{};
        if (!GetVolumeInformationByHandleW(opened.handle, nullptr, 0, nullptr, nullptr, nullptr, fs_name, 32) ||
            wcscmp(fs_name, L"NTFS") != 0) return false;
        const DWORD length = GetFinalPathNameByHandleW(opened.handle, actual, ARRAYSIZE(actual),
            FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
        if (!length || length >= ARRAYSIZE(actual) || CompareStringOrdinal(actual, length, canonical.c_str(), static_cast<int>(canonical.size()), TRUE) != CSTR_EQUAL)
            return false;
        FILE_ID_INFO id{};
        BY_HANDLE_FILE_INFORMATION info{};
        auto& key = opened.identity;
        if (!GetFileInformationByHandle(opened.handle, &info) || (info.dwFileAttributes & unsafe) ||
            !document::QueryFileVersion(opened.handle, info, key.version) || !key.version.volume || !key.version.modified ||
            !key.version.bytes || key.version.bytes > (std::min)(kMaxFileBytes, maximum_bytes) ||
            !GetFileInformationByHandleEx(opened.handle, FileIdInfo, &id, sizeof(id)) || !id.VolumeSerialNumber) return false;
        key.volume = id.VolumeSerialNumber;
        std::memcpy(key.id.data(), id.FileId.Identifier, key.id.size());
        // A shared, fail-immediately lock covers every byte, so an existing
        // exclusive byte-range lock cannot turn into a positive cached result.
        OVERLAPPED overlap{};
        return LockFileEx(opened.handle, LOCKFILE_FAIL_IMMEDIATELY, 0,
            static_cast<DWORD>(key.version.bytes), 0, &overlap) != FALSE;
    }

    std::list<Entry>::iterator Find(std::wstring_view path) {
        return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& item) {
            return std::wstring_view(item.data.get(), item.path_chars) == path;
        });
    }
    std::mutex mutex_;
    std::list<Entry> entries_;
    size_t owned_ = 0;
    bool retired_ = false;
};

}
