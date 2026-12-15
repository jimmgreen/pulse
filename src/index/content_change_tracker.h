#pragma once
#include "../fs/fs_watch.h"
#include "content_config_storage.h"
#include "content_scope.h"
#include "../../third_party/sqlite/sqlite3.h"
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>

namespace pulse::index {
// One bounded observation per active search session. A new process has no
// continuity proof and always reconciles the directory before reuse.
class ContentChangeTracker {
public:
    std::timed_mutex mutex;
    uint64_t Sequence() const { return sequence_; }

    // At most one idle reader per search session. A NOMUTEX connection has
    // exactly one owner, even when replacement generations overlap.
    sqlite3* TakeReader(const std::wstring& path) {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || !reader_) return nullptr;
        if (reader_path_ == path) return reader_.release();
        reader_.reset();
        return nullptr;
    }
    // Caller holds mutex through Prepare/Commit and has ended the snapshot.
    void KeepReader(const std::wstring& path, sqlite3*& db) {
        reader_path_ = path;
        reader_.reset(db);
        db = nullptr;
    }

    bool Prepare(const ContentIndexConfig& live, const ContentIndexConfig& indexed,
                 const ContentSearchRequest& request, const std::wstring& database,
                 const std::wstring& root, const std::wstring& native, uint64_t sequence) {
        ipc::PayloadWriter writer;
        content::PutConfig(writer, live);
        content::PutConfig(writer, indexed);
        writer.PutString(database);
        writer.PutU64(request.maximum_file_bytes);
        writer.PutU64(request.maximum_document_bytes);
        writer.PutU32(request.skip_system_locations);
        bool reuse = valid_ && key_ == writer.data() &&
            sequence >= sequence_ && sequence - sequence_ <= 512;
        sequence_ = sequence;
        valid_ = false;

        // Only borrow the handle for identification. DirWatch owns the
        // long-lived handle and releases it for ancestor moves and ejects.
        HANDLE current = CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION id{};
        const bool local = current != INVALID_HANDLE_VALUE && GetFileInformationByHandle(current, &id) &&
            (id.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(id.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
        const bool same = local && root == root_ && id.dwVolumeSerialNumber == identity_.dwVolumeSerialNumber &&
            id.nFileIndexHigh == identity_.nFileIndexHigh && id.nFileIndexLow == identity_.nFileIndexLow;
        wchar_t filesystem[32]{};
        const bool eligible = same || (local && GetVolumeInformationByHandleW(current, nullptr, 0, nullptr,
            nullptr, nullptr, filesystem, ARRAYSIZE(filesystem)) && _wcsicmp(filesystem, L"NTFS") == 0);
        if (current != INVALID_HANDLE_VALUE) CloseHandle(current);
        if (!eligible) {
            watch_.Stop();
            root_.clear();
            return false;
        }
        if (!same || !watch_.Armed()) {
            watch_.Stop();
            root_ = root;
            identity_ = id;
            reset_ = false;
            if (!watch_.Start(root_, [this](bool overflow, auto events) { Record(overflow, events); }, true))
                return false;
            // Only the first read needs an arming barrier. A busy or unavailable
            // watch never delays a search indefinitely.
            std::unique_lock lock(inbox_mutex_);
            armed_.wait_for(lock, std::chrono::milliseconds(30), [&] { return reset_; });
            reuse = false;
        }
        key_ = writer.data();
        // Never hold the inbox lock while entering the watch callback lock.
        reuse = reuse && watch_.CaughtUp();
        std::vector<std::wstring> changes;
        {
            std::lock_guard lock(inbox_mutex_);
            reuse = reuse && !reset_;
            changes.swap(pending_);
            pending_chars_ = 0;
            reset_ = false;
        }
        if (reuse) {
            for (const auto& path : changes) {
                const DWORD attr = GetFileAttributesW((L"\\\\?\\" + path).c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
                    reuse = false;
                    break;
                }
                Include(path);
            }
        }
        if (!reuse) {
            dirty_.clear();
            path_chars_ = 0;
            overflow_ = false;
        }
        return reuse;
    }

    // Unindexed files stay in the supplement until the writer publishes them.
    void Include(const std::wstring& path) {
        if (overflow_) return;
        if (dirty_.insert(path).second) path_chars_ += path.size();
        overflow_ = dirty_.size() > max_paths || path_chars_ > max_chars;
    }
    std::vector<std::wstring> Candidates() const { return {dirty_.begin(), dirty_.end()}; }
    bool HasChanges() const { return !dirty_.empty() || overflow_; }
    bool Overflowed() const { return overflow_; }
    void Confirm(const std::wstring& path) {
        if (dirty_.erase(path)) path_chars_ -= path.size();
    }
    void Commit() { valid_ = !overflow_ && watch_.Armed(); }

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> reader_{nullptr, sqlite3_close_v2};
    std::wstring reader_path_;
    static constexpr size_t max_paths = 512, max_chars = 128 * 1024;
    BY_HANDLE_FILE_INFORMATION identity_{};
    bool valid_ = false, overflow_ = false;
    std::wstring root_;
    std::vector<uint8_t> key_;
    std::set<std::wstring> dirty_;
    size_t path_chars_ = 0;
    uint64_t sequence_ = 0;
    std::mutex inbox_mutex_;
    std::condition_variable armed_;
    std::vector<std::wstring> pending_;
    size_t pending_chars_ = 0;
    bool reset_ = false;
    fs::DirWatch watch_; // quiesce callbacks before the inbox is destroyed

    void Record(bool overflow, const std::vector<fs::DirNotifyEvent>& events) {
        std::lock_guard lock(inbox_mutex_);
        if (overflow) {
            reset_ = true;
            armed_.notify_one();
            return;
        }
        if (reset_) return;
        try {
            for (const auto& event : events) {
                if (event.name.empty()) continue; // removed paths are verified against the live filesystem
                pending_chars_ += root_.size() + 1 + event.name.size();
                if (pending_.size() == max_paths || pending_chars_ > max_chars) {
                    reset_ = true;
                    return;
                }
                pending_.push_back(root_ + L"\\" + event.name);
            }
        } catch (const std::bad_alloc&) { reset_ = true; }
    }
};
} // namespace pulse::index
