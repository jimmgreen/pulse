#pragma once
// Folder card item counts (卡片式文件夹 › 显示项目数): one background worker
// lists the folders the cards show, newest request first, cached by path
// and modified time (a folder's time changes as its own children come and
// go). The UI thread never touches the disk.
#include <windows.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace pulse::ui {

class FolderItemCounter {
public:
    FolderItemCounter() : state_(std::make_shared<State>()) {}
    ~FolderItemCounter() {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->stop = true;
            state_->queue.clear();
            state_->notify = nullptr;
        }
        state_->cv.notify_all();
        // A listing stuck on a dead share must not hold up exit: the worker
        // keeps the state alive on its own and ends after its listing.
        if (worker_.joinable()) worker_.detach();
    }
    FolderItemCounter(const FolderItemCounter&) = delete;
    FolderItemCounter& operator=(const FolderItemCounter&) = delete;

    // Items in `path` (hidden ones aside), or -1 while unknown. A changed
    // folder keeps its old count until the new one is in.
    int Get(const std::wstring& path, uint64_t modified, HWND notify) {
        if (path.size() < 3 || path.starts_with(L"pulse:") || path.find(L"://") != std::wstring::npos) return -1;
        std::lock_guard<std::mutex> lock(state_->mu);
        if (notify) state_->notify = notify;
        int known = -1;
        if (const auto it = state_->done.find(path); it != state_->done.end()) {
            if (it->second.modified == modified) return it->second.count;
            known = it->second.count;
        }
        if (state_->pending.insert(path).second) {
            state_->queue.push_back({path, modified});
            if (state_->queue.size() > 512) {
                state_->pending.erase(state_->queue.front().path);
                state_->queue.pop_front();
            }
            if (!started_) {
                started_ = true;
                worker_ = std::thread(Run, state_);
            }
            state_->cv.notify_one();
        }
        return known;
    }

private:
    struct Job {
        std::wstring path;
        uint64_t modified = 0;
    };
    struct Count {
        uint64_t modified = 0;
        int count = -1;
    };
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Job> queue;
        std::unordered_set<std::wstring> pending;
        std::unordered_map<std::wstring, Count> done;
        HWND notify = nullptr;
        bool stop = false;
    };

    static int CountItems(const std::wstring& folder) {
        std::wstring pattern = folder;
        if (pattern.size() > 240 && !pattern.starts_with(L"\\\\?\\"))
            pattern = pattern.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + pattern.substr(2) : L"\\\\?\\" + pattern;
        if (pattern.back() != L'\\') pattern += L'\\';
        pattern += L'*';
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                       FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
        int count = 0;
        do {
            const wchar_t* name = data.cFileName;
            if (name[0] == L'.' && (name[1] == 0 || (name[1] == L'.' && name[2] == 0))) continue;
            if (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
            if (++count >= 99999) break;
        } while (FindNextFileW(find, &data));
        FindClose(find);
        return count;
    }

    static void Run(std::shared_ptr<State> state) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ULONGLONG last_notify = 0;
        std::unique_lock<std::mutex> lock(state->mu);
        for (;;) {
            state->cv.wait(lock, [&] { return state->stop || !state->queue.empty(); });
            if (state->stop) return;
            Job job = std::move(state->queue.back());  // newest first: what is on screen now
            state->queue.pop_back();
            lock.unlock();
            const int count = CountItems(job.path);
            lock.lock();
            if (state->stop) return;
            state->pending.erase(job.path);
            if (state->done.size() >= 8192) state->done.clear();
            state->done[job.path] = {job.modified, count};
            const ULONGLONG now = GetTickCount64();
            if (state->notify && (state->queue.empty() || now - last_notify > 80)) {
                last_notify = now;
                InvalidateRect(state->notify, nullptr, FALSE);
            }
        }
    }

    std::shared_ptr<State> state_;
    std::thread worker_;
    bool started_ = false;
};

}  // namespace pulse::ui
