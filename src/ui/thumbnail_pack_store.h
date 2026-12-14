#pragma once

#include "thumbnail_bc1.h"
#include "thumbnail_decode_policy.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pulse::ui {

class MicroThumbPack {
public:
    struct PendingRecord {
        uint64_t identity_hash = 0;
        int64_t mtime = 0;
        uint64_t file_size = 0;
        MicroThumbData thumb;
    };

    MicroThumbPack() = default;
    ~MicroThumbPack() { Close(); }

    MicroThumbPack(const MicroThumbPack&) = delete;
    MicroThumbPack& operator=(const MicroThumbPack&) = delete;

    static uint64_t IdentityHash(std::wstring_view path) noexcept {
        uint64_t hash = 14695981039346656037ull;
        for (wchar_t ch : path) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
            const auto v = static_cast<uint16_t>(ch);
            hash ^= v & 0xFFu;
            hash *= 1099511628211ull;
            hash ^= (v >> 8) & 0xFFu;
            hash *= 1099511628211ull;
        }
        if (const uint32_t policy = ThumbnailDecodePolicy(path)) {
            for (unsigned shift = 0; shift < 32; shift += 8) {
                hash ^= (policy >> shift) & 0xFFu;
                hash *= 1099511628211ull;
            }
        }
        return hash;
    }

    bool Open(const std::filesystem::path& root_dir, bool read_only, bool* defer_compaction = nullptr) {
        std::lock_guard wlock(write_mutex_);
        std::unique_lock state(state_mutex_);
        if (defer_compaction) *defer_compaction = false;
        CloseLocked();
        if (root_dir.empty()) return false;

        std::error_code ec;
        if (!read_only) std::filesystem::create_directories(root_dir, ec);
        pack_path_ = root_dir / L"micro_v2.pack";
        read_only_ = read_only;

        if (!OpenHandlesLocked()) return false;
        ScanExistingLocked();
        state.unlock();
        if (!read_only_ && write_offset_ > kSoftMaxPackBytes) {
            if (defer_compaction) *defer_compaction = true;
            else CompactLocked();
        }
        return read_handle_ != INVALID_HANDLE_VALUE;
    }

    bool Compact() {
        std::lock_guard wlock(write_mutex_);
        if (!read_only_ && write_offset_ > kSoftMaxPackBytes) CompactLocked();
        return read_handle_ != INVALID_HANDLE_VALUE;
    }

    void Close() noexcept {
        std::lock_guard wlock(write_mutex_);
        std::unique_lock state(state_mutex_);
        CloseLocked();
    }

    bool Clear() noexcept {
        std::lock_guard wlock(write_mutex_);
        const auto path = pack_path_;
        std::unique_lock state(state_mutex_);
        CloseLocked();
        decltype(index_){}.swap(index_);
        state.unlock();
        if (path.empty()) return true;
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return !ec || !std::filesystem::exists(path, ec);
    }

    bool Contains(uint64_t identity_hash, int64_t mtime, uint64_t file_size) const noexcept {
        if (!identity_hash) return false;
        std::shared_lock state(state_mutex_);
        const auto it = index_.find(identity_hash);
        return it != index_.end() && it->second.mtime == mtime && it->second.file_size == file_size;
    }

    bool Read(uint64_t identity_hash, int64_t mtime, uint64_t file_size, MicroThumbData& out) const {
        // An offset and the handle it addresses must belong to the same pack.
        std::shared_lock state(state_mutex_);
        const auto it = index_.find(identity_hash);
        if (it == index_.end()) return false;
        const Entry& entry = it->second;
        if (entry.mtime != mtime || entry.file_size != file_size || !entry.block_bytes) return false;
        std::vector<uint8_t> blocks(entry.block_bytes);
        if (!ReadPositional(read_handle_, entry.offset, blocks.data(), entry.block_bytes)) return false;

        out.width = entry.width;
        out.height = entry.height;
        out.content_width = entry.content_width;
        out.content_height = entry.content_height;
        out.source_width = entry.source_width;
        out.source_height = entry.source_height;
        out.format = entry.format;
        out.blocks = std::move(blocks);
        return true;
    }

    size_t AppendBatch(const std::vector<PendingRecord>& records) {
        if (records.empty()) return 0;
        std::lock_guard wlock(write_mutex_);
        if (write_handle_ == INVALID_HANDLE_VALUE || write_offset_ >= kHardMaxPackBytes) return 0;

        uint64_t cursor = write_offset_;
        if (cursor < sizeof(PackFileHeader)) {
            PackFileHeader fh{};
            if (!WritePositional(write_handle_, 0, &fh, sizeof(fh))) return 0;
            cursor = sizeof(PackFileHeader);
            write_offset_ = cursor;
        }

        std::vector<uint8_t> buffer;
        size_t reserve_bytes = 0;
        for (const auto& rec : records) {
            if (!IsValidRecord(rec)) continue;
            reserve_bytes += sizeof(PackRecordHeader) + rec.thumb.blocks.size();
        }
        if (reserve_bytes == 0) return 0;
        buffer.reserve(reserve_bytes);

        struct StagedEntry {
            uint64_t identity_hash = 0;
            Entry entry{};
        };
        std::vector<StagedEntry> staged;
        staged.reserve(records.size());

        for (const auto& rec : records) {
            if (!IsValidRecord(rec)) continue;
            if (cursor + buffer.size() + sizeof(PackRecordHeader) + rec.thumb.blocks.size() > kHardMaxPackBytes) {
                break;
            }
            PackRecordHeader hdr{};
            hdr.magic = kRecordMagic;
            hdr.block_bytes = static_cast<uint32_t>(rec.thumb.blocks.size());
            hdr.identity_hash = rec.identity_hash;
            hdr.mtime = rec.mtime;
            hdr.file_size = rec.file_size;
            hdr.source_width = rec.thumb.source_width;
            hdr.source_height = rec.thumb.source_height;
            hdr.width = rec.thumb.width;
            hdr.height = rec.thumb.height;
            hdr.content_width = rec.thumb.content_width;
            hdr.content_height = rec.thumb.content_height;
            hdr.format = rec.thumb.format;

            const size_t hdr_pos = buffer.size();
            buffer.resize(hdr_pos + sizeof(PackRecordHeader) + hdr.block_bytes);
            std::memcpy(buffer.data() + hdr_pos, &hdr, sizeof(PackRecordHeader));
            std::memcpy(buffer.data() + hdr_pos + sizeof(PackRecordHeader),
                        rec.thumb.blocks.data(), hdr.block_bytes);

            staged.push_back({rec.identity_hash, EntryFromHeader(hdr, cursor + hdr_pos)});
        }

        if (buffer.empty()) return 0;
        if (!WritePositional(write_handle_, cursor, buffer.data(), buffer.size())) return 0;
        write_offset_ = cursor + buffer.size();

        std::unique_lock state(state_mutex_);
        for (const auto& s : staged) index_[s.identity_hash] = s.entry;
        return staged.size();
    }

    size_t EntryCount() const noexcept {
        std::shared_lock state(state_mutex_);
        return index_.size();
    }

    uint64_t FileBytes() const noexcept {
        std::lock_guard wlock(write_mutex_);
        return write_offset_;
    }

private:
    static constexpr uint64_t kFileMagic = 0x314B504F5243494Dull;  // "MICROPK1"
    // Version 1 may contain vertically inverted top-down Shell DIBs.
    static constexpr uint32_t kFileVersion = 2u;
    static constexpr uint32_t kRecordMagic = 0x4345524Du;          // "MREC"
    static constexpr size_t kChunkBytes = 256u << 10;
    static constexpr uint64_t kSoftMaxPackBytes = 64ull << 20;
    static constexpr uint64_t kHardMaxPackBytes = 96ull << 20;

    struct PackFileHeader {
        uint64_t magic = kFileMagic;
        uint32_t version = kFileVersion;
        uint32_t reserved = 0;
    };
    static_assert(sizeof(PackFileHeader) == 16);

    struct PackRecordHeader {
        uint32_t magic = kRecordMagic;
        uint32_t block_bytes = 0;
        uint64_t identity_hash = 0;
        int64_t mtime = 0;
        uint64_t file_size = 0;
        uint32_t source_width = 0;
        uint32_t source_height = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint16_t content_width = 0;
        uint16_t content_height = 0;
        uint8_t format = 0;
        uint8_t reserved[3]{};
        uint32_t reserved2 = 0;
    };
    static_assert(sizeof(PackRecordHeader) == 56);

    struct Entry {
        uint64_t offset = 0;
        int64_t mtime = 0;
        uint64_t file_size = 0;
        uint32_t source_width = 0;
        uint32_t source_height = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint16_t content_width = 0;
        uint16_t content_height = 0;
        uint32_t block_bytes = 0;
        uint8_t format = 0;
    };

    static Entry EntryFromHeader(const PackRecordHeader& header, uint64_t pos) noexcept {
        return {pos + sizeof(header), header.mtime, header.file_size, header.source_width, header.source_height,
                header.width, header.height, header.content_width, header.content_height, header.block_bytes, header.format};
    }

    struct ThreadIoEvent {
        HANDLE handle = nullptr;
        ThreadIoEvent() noexcept : handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
        ~ThreadIoEvent() noexcept {
            if (handle) CloseHandle(handle);
        }
    };

    static HANDLE ThreadEventHandle() noexcept {
        thread_local ThreadIoEvent ev;
        return ev.handle;
    }

    template<typename Image>
    static bool ValidBlocks(const Image& image, size_t bytes) noexcept {
        if (image.width < 4u || image.width > kMicroThumbMaxEdge || (image.width & 3u) != 0) return false;
        if (image.height < 4u || image.height > kMicroThumbMaxEdge || (image.height & 3u) != 0) return false;
        if (!image.content_width || image.content_width > image.width ||
            !image.content_height || image.content_height > image.height) return false;
        if (image.format != kMicroThumbFormatBc1 && image.format != kMicroThumbFormatBc3) return false;
        const size_t block_size = image.format == kMicroThumbFormatBc3 ? 16u : 8u;
        return bytes == (image.width / 4u) * (image.height / 4u) * block_size;
    }

    static bool IsValidRecord(const PendingRecord& rec) noexcept {
        return rec.identity_hash && ValidBlocks(rec.thumb, rec.thumb.blocks.size());
    }

    static bool ReadPositional(HANDLE handle, uint64_t offset, void* dst, size_t bytes) noexcept {
        HANDLE ev = ThreadEventHandle();
        if (!ev || handle == INVALID_HANDLE_VALUE) return false;
        size_t done = 0;
        while (done < bytes) {
            const uint64_t pos = offset + done;
            const DWORD want = static_cast<DWORD>((std::min<size_t>)(bytes - done, 1u << 20));
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>((pos >> 32) & 0xFFFFFFFFull);
            ov.hEvent = ev;
            DWORD got = 0;
            BOOL ok = ReadFile(handle, static_cast<uint8_t*>(dst) + done, want, &got, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    ok = GetOverlappedResult(handle, &ov, &got, TRUE);
                }
                if (!ok) return false;
            }
            if (got == 0) return false;
            done += got;
        }
        return true;
    }

    static bool WritePositional(HANDLE handle, uint64_t offset, const void* src, size_t bytes) noexcept {
        HANDLE ev = ThreadEventHandle();
        if (!ev || handle == INVALID_HANDLE_VALUE) return false;
        size_t done = 0;
        while (done < bytes) {
            const uint64_t pos = offset + done;
            const DWORD want = static_cast<DWORD>((std::min<size_t>)(bytes - done, 1u << 20));
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(pos);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            ov.hEvent = ev;
            DWORD wrote = 0;
            if (!WriteFile(handle, static_cast<const uint8_t*>(src) + done, want, &wrote, &ov) &&
                (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(handle, &ov, &wrote, TRUE))) return false;
            if (!wrote) return false;
            done += wrote;
        }
        return true;
    }

    bool OpenHandlesLocked() noexcept {
        const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED;
        HANDLE rh = CreateFileW(pack_path_.c_str(), GENERIC_READ, share, nullptr,
                                read_only_ ? OPEN_EXISTING : OPEN_ALWAYS, flags, nullptr);
        if (rh == INVALID_HANDLE_VALUE) return false;
        HANDLE wh = INVALID_HANDLE_VALUE;
        if (!read_only_) {
            wh = CreateFileW(pack_path_.c_str(), GENERIC_WRITE, share, nullptr,
                             OPEN_ALWAYS, flags, nullptr);
            if (wh == INVALID_HANDLE_VALUE) {
                CloseHandle(rh);
                return false;
            }
        }
        read_handle_ = rh;
        write_handle_ = wh;
        return true;
    }

    void CloseLocked() noexcept {
        CloseHandlesOnlyLocked();
        index_.clear();
        write_offset_ = 0;
    }

    void CloseHandlesOnlyLocked() noexcept {
        if (write_handle_ != INVALID_HANDLE_VALUE) CloseHandle(write_handle_);
        if (read_handle_ != INVALID_HANDLE_VALUE) CloseHandle(read_handle_);
        write_handle_ = read_handle_ = INVALID_HANDLE_VALUE;
    }

    void ScanExistingLocked() {
        LARGE_INTEGER size_li{};
        if (read_handle_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(read_handle_, &size_li) ||
            size_li.QuadPart < static_cast<LONGLONG>(sizeof(PackFileHeader))) {
            write_offset_ = 0;
            return;
        }
        const uint64_t total_size = static_cast<uint64_t>(size_li.QuadPart);
        PackFileHeader fh{};
        if (!ReadPositional(read_handle_, 0, &fh, sizeof(fh)) ||
            fh.magic != kFileMagic || fh.version != kFileVersion) {
            write_offset_ = 0;
            return;
        }

        // Only the header must fit in this chunk. A payload may straddle its end.
        std::vector<uint8_t> chunk(static_cast<size_t>((std::min<uint64_t>)(total_size, kChunkBytes)));
        index_.reserve(static_cast<size_t>((std::min<uint64_t>)(total_size / 2048, 4096)));
        write_offset_ = sizeof(PackFileHeader);
        while (write_offset_ + sizeof(PackRecordHeader) <= total_size) {
            const auto start = write_offset_;
            const size_t bytes = static_cast<size_t>((std::min<uint64_t>)(total_size - start, chunk.size()));
            if (!ReadPositional(read_handle_, start, chunk.data(), bytes)) break;
            while (write_offset_ + sizeof(PackRecordHeader) <= start + bytes) {
                PackRecordHeader header{};
                std::memcpy(&header, chunk.data() + (write_offset_ - start), sizeof(header));
                const auto end = write_offset_ + sizeof(header) + header.block_bytes;
                if (header.magic != kRecordMagic || !header.identity_hash || end > total_size ||
                    !ValidBlocks(header, header.block_bytes)) return;
                index_[header.identity_hash] = EntryFromHeader(header, write_offset_);
                write_offset_ = end;
            }
        }
    }

    void CompactLocked() {
        if (read_handle_ == INVALID_HANDLE_VALUE || write_handle_ == INVALID_HANDLE_VALUE || index_.empty()) return;
        // Only the writer can change the index. Keep pointers instead of duplicating
        // all entries, and copy the most recent records in original append order.
        std::vector<Entry*> entries;
        entries.reserve(index_.size());
        for (auto& [hash, entry] : index_) entries.push_back(&entry);
        std::sort(entries.begin(), entries.end(), [](const Entry* a, const Entry* b) {
            return a->offset > b->offset;
        });
        constexpr uint64_t kKeepBudget = 40ull << 20;
        uint64_t kept = sizeof(PackFileHeader);
        size_t count = 0;
        for (const auto* entry : entries) {
            kept += sizeof(PackRecordHeader) + entry->block_bytes;
            if (kept > kKeepBudget) break;
            ++count;
        }
        if (!count) return;
        entries.resize(count);
        std::reverse(entries.begin(), entries.end());

        std::vector<uint8_t> chunk(kChunkBytes);
        const auto tmp = pack_path_.wstring() + L".compact.tmp";
        HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        PackFileHeader header{};
        bool ok = WritePositional(file, 0, &header, sizeof(header));
        uint64_t dest = sizeof(header);
        // One read per chunk, closing holes left by superseded records in place.
        for (size_t i = 0; ok && i < entries.size();) {
            const uint64_t start = entries[i]->offset - sizeof(PackRecordHeader);
            const size_t bytes = static_cast<size_t>((std::min<uint64_t>)(chunk.size(), write_offset_ - start));
            ok = ReadPositional(read_handle_, start, chunk.data(), bytes);
            if (!ok) break;
            size_t used = 0;
            while (i < entries.size() && entries[i]->offset + entries[i]->block_bytes <= start + bytes) {
                const Entry& entry = *entries[i++];
                const size_t length = sizeof(PackRecordHeader) + entry.block_bytes;
                const size_t from = static_cast<size_t>(entry.offset - sizeof(PackRecordHeader) - start);
                if (used != from) std::memmove(chunk.data() + used, chunk.data() + from, length);
                used += length;
            }
            ok = used && WritePositional(file, dest, chunk.data(), used);
            dest += used;
        }
        CloseHandle(file);
        if (ok) {
            // Do not invalidate any published offsets until replacement succeeds.
            std::unique_lock state(state_mutex_);
            CloseHandlesOnlyLocked();
            if (MoveFileExW(tmp.c_str(), pack_path_.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                const uint64_t first = entries.front()->offset;
                std::erase_if(index_, [first](const auto& item) { return item.second.offset < first; });
                uint64_t offset = sizeof(header);
                for (auto* entry : entries) {
                    entry->offset = offset + sizeof(PackRecordHeader);
                    offset = entry->offset + entry->block_bytes;
                }
                write_offset_ = dest;
                OpenHandlesLocked();
                return;
            }
            OpenHandlesLocked();
        }
        DeleteFileW(tmp.c_str());
    }

    std::filesystem::path pack_path_;
    bool read_only_ = false;
    mutable std::shared_mutex state_mutex_;
    mutable std::mutex write_mutex_;
    HANDLE read_handle_ = INVALID_HANDLE_VALUE;
    HANDLE write_handle_ = INVALID_HANDLE_VALUE;
    uint64_t write_offset_ = 0;
    std::unordered_map<uint64_t, Entry> index_;
};

}  // namespace pulse::ui
