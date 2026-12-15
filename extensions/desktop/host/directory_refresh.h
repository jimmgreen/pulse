#pragma once

#include "host/desktop_mount.h"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace pulse::desktop::refresh {
// 映射文件夹 (#24): a folder's identity (volume + file index) so a rename or move inside the same parent
// can be followed. Kept in memory only; the first check after start records it.
struct FolderIdentity {
    DWORD volume = 0;
    uint64_t index = 0;
    bool operator==(const FolderIdentity&) const = default;
};
inline std::optional<FolderIdentity> QueryFolderIdentity(const std::wstring& dir) {
    if (dir.empty()) return std::nullopt;
    HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) return std::nullopt;
    return FolderIdentity{info.dwVolumeSerialNumber,
                          (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

inline std::wstring FindFolderByIdentity(const std::wstring& parent, const FolderIdentity& want,
                                          const std::atomic_bool& cancelled) {
    if (parent.empty()) return {};
    std::wstring base = parent;
    if (base.back() != L'\\' && base.back() != L'/') base += L'\\';
    WIN32_FIND_DATAW fd{};
    HANDLE fh = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories,
                                 nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (fh == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    do {
        if (cancelled) break;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring cand = base + fd.cFileName;
        if (const auto id = QueryFolderIdentity(cand); id && *id == want) {
            found = cand;
            break;
        }
    } while (FindNextFileW(fh, &fd));
    FindClose(fh);
    return found;
}


struct Request {
    std::string group; // empty means the union of desktop and public desktop
    std::wstring path;
    std::optional<FolderIdentity> identity;
    bool probe = false;
    bool missing = false;
};

struct Result {
    Request request;
    std::vector<model::DesktopItem> items;
    DWORD error = ERROR_SUCCESS;
    std::wstring renamed;
    std::optional<FolderIdentity> identity;
};

inline bool ReadDirectory(Result& out, const std::atomic_bool& cancelled) {
    const auto& q = out.request;
    if (q.group.empty()) {
        out.items = mount::EnumerateDesktopItems();
        return true;
    }
    out.identity = QueryFolderIdentity(q.path);
    if (q.probe && out.identity && !q.missing && q.identity == out.identity) return false;
    if (!out.identity && q.identity && !q.missing) {
        const size_t cut = q.path.find_last_of(L"\\/");
        if (cut != std::wstring::npos && !cancelled) {
            const auto parent = q.path.substr(0, cut <= 2 ? cut + 1 : cut);
            out.renamed = FindFolderByIdentity(parent, *q.identity, cancelled);
            if (!out.renamed.empty()) out.identity = q.identity;
        }
    }
    if (cancelled) return false;
    out.items = mount::EnumerateDirectoryItems(out.renamed.empty() ? q.path : out.renamed,
                                              q.group, SIZE_MAX, &out.error, &cancelled);
    return true;
}

// The watcher and workers notify by message only. Neither a file name nor a pointer
// crosses the HWND boundary. Each group owns an independent cancellation token.
class DirectoryRefresh {
public:
    using Reader = bool (*)(Result&, const std::atomic_bool&);
    explicit DirectoryRefresh(Reader reader = ReadDirectory) : reader_(reader) {}
    DirectoryRefresh(const DirectoryRefresh&) = delete;
    DirectoryRefresh& operator=(const DirectoryRefresh&) = delete;
    ~DirectoryRefresh() { Stop(); }

    void Changed(const std::vector<std::wstring>& paths, HWND window, UINT message) {
        std::lock_guard guard(lock_);
        if (stopping_) return;
        const bool wake = changed_.empty();
        for (const auto& path : paths) {
            if (std::find(changed_.begin(), changed_.end(), path) == changed_.end()) changed_.push_back(path);
        }
        if (wake && !PostMessageW(window, message, 1, 0)) changed_.clear();
    }

    std::vector<std::wstring> Changes() {
        std::lock_guard guard(lock_);
        std::vector<std::wstring> out;
        out.swap(changed_);
        return out;
    }

    void Cancel(const std::string& group) {
        std::lock_guard guard(lock_);
        CancelLocked(group);
    }

    void Queue(Request request, HWND window, UINT message) {
        std::lock_guard guard(lock_);
        if (stopping_) return;
        if (request.probe && current_.contains(request.group)) return;
        CancelLocked(request.group);
        auto token = std::make_shared<std::atomic_bool>(false);
        current_[request.group] = token;
        auto& lane = request.group.empty() ? desktop_ : folders_;
        lane.jobs.push_back({std::move(request), token, window, message});
        if (!lane.worker.joinable()) lane.worker = std::thread([this, &lane] { Run(lane); });
        cv_.notify_all();
    }

    std::vector<Result> Take() {
        std::lock_guard guard(lock_);
        std::vector<Result> out;
        out.swap(completed_);
        for (const auto& r : out) current_.erase(r.request.group);
        return out;
    }

    void Stop() noexcept {
        {
            std::lock_guard guard(lock_);
            if (stopping_) return;
            stopping_ = true;
            for (auto& [_, token] : current_) *token = true;
        }
        cv_.notify_all();
        for (auto* lane : {&desktop_, &folders_}) {
            if (lane->worker.joinable()) {
                CancelSynchronousIo(lane->worker.native_handle());
                lane->worker.join();
            }
        }
    }

private:
    struct Job {
        Request request;
        std::shared_ptr<std::atomic_bool> token;
        HWND window;
        UINT message;
    };
    struct Lane {
        std::thread worker;
        std::deque<Job> jobs;
    };
    void CancelLocked(const std::string& group) {
        const auto it = current_.find(group);
        if (it == current_.end()) return;
        *it->second = true;
        current_.erase(it);
        auto& lane = group.empty() ? desktop_ : folders_;
        std::erase_if(lane.jobs, [&](const Job& job) { return job.request.group == group; });
        std::erase_if(completed_, [&](const Result& r) { return r.request.group == group; });
    }

    void Run(Lane& lane) {
        for (;;) {
            std::unique_lock guard(lock_);
            cv_.wait(guard, [&] { return stopping_ || !lane.jobs.empty(); });
            if (stopping_) return;
            Job job = std::move(lane.jobs.front());
            lane.jobs.pop_front();
            guard.unlock();
            Result result;
            result.request = std::move(job.request);
            bool ready = true;
            try {
                ready = reader_(result, *job.token);
            } catch (...) {
                result.items.clear();
                result.error = ERROR_GEN_FAILURE;
            }
            guard.lock();
            if (stopping_) return;
            if (*job.token) continue;
            if (!ready) {
                current_.erase(result.request.group);
                continue;
            }
            completed_.push_back(std::move(result));
            if (job.window && !PostMessageW(job.window, job.message, 0, 0)) {
                current_.erase(completed_.back().request.group);
                completed_.pop_back();
            }
        }
    }

    Reader reader_;
    std::mutex lock_;
    std::condition_variable cv_;
    Lane desktop_, folders_;
    bool stopping_ = false;
    std::unordered_map<std::string, std::shared_ptr<std::atomic_bool>> current_;
    std::vector<Result> completed_;
    std::vector<std::wstring> changed_;
};

inline bool Accepts(const model::DesktopGroup& g, const Request& q) {
    return g.id == q.group && !q.path.empty() && g.mapped_folder_path == q.path;
}

} // namespace pulse::desktop::refresh
