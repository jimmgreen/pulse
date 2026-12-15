// fs_snapshot.cpp
#include "fs_snapshot.h"
#include "fs_enum.h"
#include "drive_presence.h"
#include <algorithm>

namespace pulse::fs {

bool QueryDirectoryIdentity(const std::wstring& path, DirectoryIdentity& out) {
    out = {};
    if (path.empty() || IsVirtualPath(path)) return false;
    const std::wstring normalized = NormalizePath(path);
    if (normalized.empty()) return false;
    HANDLE handle = CreateFileW(
        normalized.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(handle, &info) != FALSE;
    CloseHandle(handle);
    if (!ok) return false;
    out.volume_serial = info.dwVolumeSerialNumber;
    out.file_index_high = info.nFileIndexHigh;
    out.file_index_low = info.nFileIndexLow;
    return out.valid();
}

bool SameDirectoryIdentity(const DirectoryIdentity& a,
                           const DirectoryIdentity& b) noexcept {
    return a.valid() && b.valid() &&
           a.volume_serial == b.volume_serial &&
           a.file_index_high == b.file_index_high &&
           a.file_index_low == b.file_index_low;
}

SnapshotStore::SnapshotStore(size_t capacity, size_t byte_capacity)
    : capacity_((std::max<size_t>)(1, capacity)), byte_capacity_(byte_capacity) {
}

namespace {
size_t StringHeapBytes(const std::wstring& value) {
    // The inline buffer is already included in its owning object's sizeof.
    const auto data = reinterpret_cast<uintptr_t>(value.data());
    const auto object = reinterpret_cast<uintptr_t>(&value);
    if (data >= object && data - object < sizeof(value)) return 0;
    return (value.capacity() + 1) * sizeof(wchar_t);
}
}

size_t SnapshotStore::SnapshotBytes(const std::wstring& key, const SnapshotPtr& snapshot) const {
    if (!snapshot) return 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = map_.find(key);
        // Reuse only the same immutable object. Another listing of this path
        // can have different capacities even when its contents compare equal.
        if (it != map_.end() && it->second.snapshot == snapshot) return it->second.bytes;
    }
    size_t bytes = sizeof(std::vector<DirEntry>) + snapshot->capacity() * sizeof(DirEntry);
    for (const auto& entry : *snapshot) {
        bytes += StringHeapBytes(entry.name);
        if (!entry.extra_) continue;
        const auto& extra = entry.extra_.Get();
        bytes += sizeof(DirEntryExtra) + StringHeapBytes(extra.full_path);
        if (extra.history) {
            const auto& history = extra.history.Get();
            bytes += sizeof(history) + StringHeapBytes(history.recycle_path) +
                StringHeapBytes(history.change_type_text) + StringHeapBytes(history.change_old_path);
        }
        if (extra.shell) {
            const auto& shell = extra.shell.Get();
            bytes += sizeof(shell) + StringHeapBytes(shell.link_target) + StringHeapBytes(shell.link_destination) +
                StringHeapBytes(shell.drive_fs) + StringHeapBytes(shell.shell_id);
        }
    }
    return bytes;
}

SnapshotStore::Entry& SnapshotStore::FindOrCreate(const std::wstring& key) {
    auto [it, inserted] = map_.try_emplace(key);
    if (inserted) {
        if (map_.size() > capacity_) EvictOldest();
        lru_.push_front(key);
        it->second.lru_it = lru_.begin();
    }
    return it->second;
}

void SnapshotStore::NoteStale(const std::wstring& key) {
    if (stale_.size() >= kStaleLimit) stale_.clear();  // degrade to the old behaviour, never grow
    stale_.insert(key);
}

void SnapshotStore::Evict(std::unordered_map<std::wstring, Entry>::iterator it) {
    resident_bytes_ -= (std::min)(resident_bytes_, it->second.bytes);
    if (it->second.dirty) NoteStale(it->first);
    lru_.erase(it->second.lru_it);
    map_.erase(it);
}

void SnapshotStore::EvictOldest() {
    auto old = map_.find(lru_.back());
    if (old != map_.end()) Evict(old);
    else lru_.pop_back();
}

SnapshotPtr SnapshotStore::GetOrStart(const std::wstring& path, uint64_t& out_generation,
                                      DirectoryIdentity* out_identity) {
    std::wstring key = NormalizePath(path);
    if (out_identity) *out_identity = {};
    if (!path.empty() && key.empty()) { out_generation = 0; return nullptr; }
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = FindOrCreate(key);
    if (out_identity) *out_identity = entry.identity;
    out_generation = entry.generation;
    lru_.splice(lru_.begin(), lru_, entry.lru_it);
    if (!entry.dirty && entry.snapshot) return entry.snapshot;
    entry.dirty = false;
    stale_.erase(key);  // the caller lists it now
    return nullptr;
}

SnapshotPtr SnapshotStore::Peek(const std::wstring& path) const {
    std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = map_.find(key);
    if (it == map_.end()) return nullptr;
    return it->second.snapshot;
}

DirectoryIdentity SnapshotStore::Identity(const std::wstring& path) const {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    return it == map_.end() ? DirectoryIdentity{} : it->second.identity;
}

bool SnapshotStore::IsDirty(const std::wstring& path) const {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    return (it != map_.end() && it->second.dirty) || stale_.contains(key);
}

void SnapshotStore::Update(const std::wstring& path, uint64_t generation,
                           SnapshotPtr snapshot, DirectoryIdentity identity, uint64_t listed_at) {
    Publish(path, std::move(snapshot), generation, identity, listed_at);
}

uint64_t SnapshotStore::Put(const std::wstring& path, SnapshotPtr snapshot) {
    return Publish(path, std::move(snapshot), std::nullopt);
}

uint64_t SnapshotStore::Publish(const std::wstring& path, SnapshotPtr snapshot, std::optional<uint64_t> generation,
                                DirectoryIdentity identity, uint64_t listed_at) {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return 0;
    // Snapshots are immutable; count large directories before taking the UI-facing lock.
    const size_t bytes = SnapshotBytes(key, snapshot);
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = FindOrCreate(key);
    if (generation && *generation < entry.generation && entry.snapshot) return entry.generation;
    lru_.splice(lru_.begin(), lru_, entry.lru_it);
    resident_bytes_ -= (std::min)(resident_bytes_, entry.bytes);
    // A live patch keeps the last worker's generation and directory identity.
    if (generation) {
        entry.generation = *generation;
        entry.identity = identity;
        entry.listed_at = listed_at;
    }
    stale_.erase(key);
    entry.snapshot = std::move(snapshot);
    entry.bytes = bytes;
    resident_bytes_ += bytes;
    entry.dirty = false;
    // Keep the newly published listing even if it alone exceeds the budget.
    while (byte_capacity_ && resident_bytes_ > byte_capacity_ && lru_.size() > 1) EvictOldest();
    return entry.generation;
}

void SnapshotStore::MarkDirty(const std::wstring& path) {
    std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = map_.find(key);
    if (it != map_.end()) it->second.dirty = true;
    else NoteStale(key);
}

void SnapshotStore::BeginRefresh(const std::wstring& path) {
    std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = map_.find(key);
    if (it != map_.end()) it->second.dirty = false;
    stale_.erase(key);
}

bool SnapshotStore::ListedSince(const std::wstring& path, uint64_t armed_at) const {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    return it != map_.end() && it->second.snapshot && !it->second.dirty &&
           it->second.listed_at != 0 && it->second.listed_at >= armed_at;
}

void SnapshotStore::NoteArm(const std::wstring& path, uint64_t armed_at) {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    if (it != map_.end()) it->second.arm_pending = (std::max)(it->second.arm_pending, armed_at);
}

bool SnapshotStore::TakeArmMissed(const std::wstring& path, uint64_t listed_at) {
    const std::wstring key = NormalizePath(path);
    if (!path.empty() && key.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    if (it == map_.end() || it->second.arm_pending == 0) return false;
    const bool missed = listed_at == 0 || listed_at < it->second.arm_pending;
    it->second.arm_pending = 0;
    return missed;
}

void SnapshotStore::DiscardVolumeSnapshots(DWORD mask, uint64_t through_generation) {
    if (!mask) return;
    std::lock_guard lock(mutex_);
    for (size_t i = 0; i < removed_through_.size(); ++i)
        if (mask & (1ul << i)) removed_through_[i] = (std::max)(removed_through_[i], through_generation);
    const auto discard = [mask](const std::wstring& key) { return key.empty() || (mask & DriveLetterBit(key)); };
    for (auto it = map_.begin(); it != map_.end();) {
        if (!discard(it->first)) { ++it; continue; }
        resident_bytes_ -= it->second.bytes;
        lru_.erase(it->second.lru_it);
        it = map_.erase(it);
    }
    std::erase_if(stale_, discard);
}

bool SnapshotStore::IsRemovedVolumeResult(const std::wstring& path, uint64_t generation) const {
    const wchar_t drive = DriveLetterOf(path);
    if (!drive && !path.empty()) return false;
    std::lock_guard lock(mutex_);
    const auto cutoff = drive ? removed_through_[drive - L'A'] :
        *std::max_element(removed_through_.begin(), removed_through_.end());
    return cutoff && generation <= cutoff;
}

size_t SnapshotStore::EntryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return map_.size();
}

size_t SnapshotStore::ResidentBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resident_bytes_;
}

} // namespace pulse::fs
