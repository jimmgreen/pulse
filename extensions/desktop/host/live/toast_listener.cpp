// toast_listener.cpp - see toast_listener.h.
#include "host/live/toast_listener.h"

#include <knownfolders.h>
#include <shlobj.h>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Notifications.Management.h>
#include <winrt/Windows.UI.Notifications.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

namespace pulse::desktop::live {

namespace wun = winrt::Windows::UI::Notifications;
namespace wunm = winrt::Windows::UI::Notifications::Management;

struct ToastListener::State {
    HWND notify = nullptr;
    UINT msg = 0;
    HANDLE wake = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<uint8_t> access{static_cast<uint8_t>(ToastAccess::Unknown)};
    std::mutex lock;
    std::vector<ToastNotice> ready;
    std::thread worker;

    ~State() {
        if (wake) CloseHandle(wake);
    }
    void Post() const {
        if (notify) PostMessageW(notify, msg, 0, 0);
    }
};

namespace {

constexpr DWORD kDeniedRecheckMs = 30000;
constexpr DWORD kWatchRetryMs = 60000;

std::wstring NotificationsDir() {
    PWSTR local = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)) && local)
        dir = std::wstring(local) + L"\\Microsoft\\Windows\\Notifications";
    CoTaskMemFree(local);
    return dir;
}

// The notification platform's directory, watched for writes to its database.
class DirWatch {
public:
    DirWatch() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~DirWatch() {
        Close();
        if (event_) CloseHandle(event_);
    }
    DirWatch(const DirWatch&) = delete;
    DirWatch& operator=(const DirWatch&) = delete;

    bool Active() const { return dir_ != INVALID_HANDLE_VALUE && pending_; }
    HANDLE Event() const { return event_; }

    bool Open() {
        Close();
        const std::wstring path = NotificationsDir();
        if (path.empty() || !event_) return false;
        dir_ = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dir_ == INVALID_HANDLE_VALUE) return false;
        if (!Issue()) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        if (dir_ != INVALID_HANDLE_VALUE) {
            if (pending_) {
                CancelIoEx(dir_, &ov_);
                DWORD ignored = 0;
                GetOverlappedResult(dir_, &ov_, &ignored, TRUE);  // the buffer must outlive the request
            }
            CloseHandle(dir_);
        }
        dir_ = INVALID_HANDLE_VALUE;
        pending_ = false;
    }

    // After Event() fired: whether the database changed (or the change list overflowed: read to be sure).
    bool Consume() {
        if (!Active()) return false;
        DWORD bytes = 0;
        if (!GetOverlappedResult(dir_, &ov_, &bytes, FALSE)) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_INCOMPLETE) return false;
            pending_ = false;
            if (err != ERROR_NOTIFY_ENUM_DIR || !Issue()) Close();
            return true;
        }
        pending_ = false;
        bool changed = bytes == 0;  // the system dropped the details: something changed
        size_t offset = 0;
        while (!changed && offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buf_.data() + offset);
            if (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + info->FileNameLength > bytes) break;
            changed = IsWpnDatabaseFile(std::wstring_view(info->FileName, info->FileNameLength / sizeof(wchar_t)));
            if (info->NextEntryOffset == 0) break;
            offset += info->NextEntryOffset;
        }
        if (!Issue()) Close();
        return changed;
    }

private:
    bool Issue() {
        ResetEvent(event_);
        ov_ = {};
        ov_.hEvent = event_;
        constexpr DWORD kMask = FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_FILE_NAME;
        if (!ReadDirectoryChangesW(dir_, buf_.data(), static_cast<DWORD>(buf_.size()), FALSE, kMask, nullptr, &ov_, nullptr) &&
            GetLastError() != ERROR_IO_PENDING)
            return false;
        pending_ = true;
        return true;
    }

    HANDLE event_ = nullptr;
    HANDLE dir_ = INVALID_HANDLE_VALUE;
    OVERLAPPED ov_{};
    alignas(DWORD) std::array<BYTE, 8192> buf_{};
    bool pending_ = false;
};

// Where Windows keeps each sender's notification settings. On every toast it adds it stamps the sender's key here
// (LastNotificationAddedTime), while the database's own log is rewritten in place and so often unseen by DirWatch:
// a change under this key is the sure sign of a new notification, and it costs nothing while none come.
constexpr wchar_t kSettingsKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings";

class RegWatch {
public:
    RegWatch() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~RegWatch() {
        Close();
        if (event_) CloseHandle(event_);
    }
    RegWatch(const RegWatch&) = delete;
    RegWatch& operator=(const RegWatch&) = delete;

    bool Active() const { return key_ != nullptr; }
    HANDLE Event() const { return event_; }

    bool Open() {
        Close();
        if (!event_ || RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_NOTIFY, &key_) != ERROR_SUCCESS) {
            key_ = nullptr;
            return false;
        }
        if (!Arm()) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        if (key_) RegCloseKey(key_);  // also ends the pending request
        key_ = nullptr;
        if (event_) ResetEvent(event_);
    }

    // After Event() fired: watch for the next change; false when that failed (the watch is closed then).
    bool Consume() {
        if (!Active()) return false;
        if (!Arm()) Close();
        return true;
    }

private:
    bool Arm() {
        ResetEvent(event_);
        constexpr DWORD kFilter = REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_THREAD_AGNOSTIC;
        return RegNotifyChangeKeyValue(key_, TRUE, kFilter, event_, TRUE) == ERROR_SUCCESS;
    }

    HANDLE event_ = nullptr;
    HKEY key_ = nullptr;
};

wun::NotificationBinding FindBinding(const wun::NotificationVisual& visual) {
    if (auto generic = visual.GetBinding(wun::KnownNotificationBindings::ToastGeneric())) return generic;
    auto bindings = visual.Bindings();
    return bindings.Size() > 0 ? bindings.GetAt(0) : nullptr;
}

// The toast's lines; senders update a toast in place, so the text is what tells a change.
std::vector<std::wstring> LinesOf(const wun::UserNotification& un) {
    std::vector<std::wstring> lines;
    try {
        if (auto binding = FindBinding(un.Notification().Visual()))
            for (const auto& text : binding.GetTextElements()) {
                std::wstring line = CleanToastLine(std::wstring(text.Text()));
                if (!line.empty()) lines.push_back(std::move(line));
            }
    } catch (const winrt::hresult_error&) {
        lines.clear();  // dismissed or malformed while reading
    }
    return lines;
}

size_t HashLines(const std::vector<std::wstring>& lines) {
    size_t h = 1469598103934665603ull;
    for (const auto& line : lines) h = (h ^ std::hash<std::wstring>{}(line)) * 1099511628211ull;
    return h;
}

ToastNotice ToNotice(const wun::UserNotification& un, std::vector<std::wstring> lines) {
    ToastNotice n;
    n.id = un.Id();
    try {
        const auto info = un.AppInfo();  // the sender's resources: only read for a toast to hand over
        n.app_id = std::wstring(info.AppUserModelId());
        n.app = CleanToastLine(std::wstring(info.DisplayInfo().DisplayName()));
    } catch (const winrt::hresult_error&) {
        // a sender Windows cannot name: the host names it from its own records, or not at all
    }
    if (!lines.empty()) {
        n.title = std::move(lines.front());
        for (size_t i = 1; i < lines.size(); ++i) n.body += (n.body.empty() ? L"" : L"\n") + lines[i];
    }
    return n;
}

class Runner {
public:
    explicit Runner(std::shared_ptr<ToastListener::State> state) : state_(std::move(state)) {}

    void Run() {
        wunm::UserNotificationListener listener = wunm::UserNotificationListener::Current();
        while (!state_->stop.load()) {
            if (!CheckAccess(listener)) {
                WaitForSingleObject(state_->wake, kDeniedRecheckMs);
                continue;
            }
            if ((!watch_.Active() || !reg_.Active()) && GetTickCount64() - last_watch_try_ >= kWatchRetryMs) {
                last_watch_try_ = GetTickCount64();
                if (!reg_.Active() && reg_.Open()) due_ = true;  // anything that came while it was closed
                if (!watch_.Active() && watch_.Open()) due_ = true;
            }
            if (first_ || due_) {
                Read(listener);
                continue;
            }
            Wait();
        }
    }

private:
    // Allowed now? Tells the host when that changed; a newly allowed listener starts over with a first read.
    bool CheckAccess(const wunm::UserNotificationListener& listener) {
        ToastAccess now = ToastAccess::Denied;
        try {
            if (listener.GetAccessStatus() == wunm::UserNotificationListenerAccessStatus::Allowed) now = ToastAccess::Allowed;
        } catch (const winrt::hresult_error&) {
            now = ToastAccess::Unknown;
        }
        const auto before = static_cast<ToastAccess>(state_->access.exchange(static_cast<uint8_t>(now)));
        if (before != now) {
            state_->Post();
            if (now != ToastAccess::Allowed) {
                seen_.clear();
                first_ = true;
                watch_.Close();
                reg_.Close();
            } else {
                last_watch_try_ = GetTickCount64();
                if (!reg_.Active()) reg_.Open();
                if (!watch_.Active()) watch_.Open();
            }
        }
        return now == ToastAccess::Allowed;
    }

    void Read(const wunm::UserNotificationListener& listener) {
        due_ = false;
        bool found = false;
        try {
            const auto list = listener.GetNotificationsAsync(wun::NotificationKinds::Toast).get();
            std::map<uint32_t, size_t> now;
            std::vector<ToastNotice> fresh;
            const auto clock = winrt::clock::now();
            for (const auto& un : list) {
                const uint32_t id = un.Id();
                const auto old = seen_.find(id);
                // Only a new toast, or one young enough to be updated in place, is read again (its XML is parsed).
                if (old != seen_.end() && clock - un.CreationTime() > std::chrono::minutes(2)) {
                    now[id] = old->second;
                    continue;
                }
                std::vector<std::wstring> lines = LinesOf(un);
                const size_t hash = HashLines(lines);
                now[id] = hash;
                if (first_ || (old != seen_.end() && old->second == hash) || lines.empty()) continue;
                fresh.push_back(ToNotice(un, std::move(lines)));
            }
            seen_ = std::move(now);
            first_ = false;
            failures_ = 0;
            if (!fresh.empty()) {
                found = true;
                {
                    std::lock_guard<std::mutex> guard(state_->lock);
                    for (auto& n : fresh) state_->ready.push_back(std::move(n));
                    if (state_->ready.size() > 64) state_->ready.erase(state_->ready.begin(), state_->ready.end() - 64);
                }
                state_->Post();
            }
        } catch (const winrt::hresult_error&) {
            // The platform was busy or restarting: try again a while later, a little longer each time in a row.
            ++failures_;
            WaitForSingleObject(state_->wake, std::min<DWORD>(1000u << std::min(failures_, 6), 60000u));
            due_ = true;
            return;
        }
        last_read_ = GetTickCount64();
        if (found) {
            idle_reads_ = 0;
            sure_ = false;
        } else if (sure_) {
            // Windows stamped a sender before its toast was in the database: look again in 1 s, then 2 s.
            if (sure_retries_ < 2) retry_at_ = last_read_ + (1000u << sure_retries_++);
            else sure_ = false;
        } else {
            ++idle_reads_;
        }
    }

    // Until a sender is stamped or the database changes (or Stop, or a due retry); then the debounce delay,
    // collecting further changes in it. Database changes alone back off while their reads find nothing.
    void Wait() {
        HANDLE handles[3] = {state_->wake, nullptr, nullptr};
        DWORD count = 1, reg_at = MAXDWORD, dir_at = MAXDWORD;
        if (reg_.Active()) handles[reg_at = count++] = reg_.Event();
        if (watch_.Active()) handles[dir_at = count++] = watch_.Event();
        ULONGLONG ready_at = retry_at_;  // 0: nothing scheduled yet
        while (!state_->stop.load()) {
            const ULONGLONG now = GetTickCount64();
            if (ready_at && now >= ready_at) break;
            const DWORD wait = ready_at ? static_cast<DWORD>(ready_at - now) : (count == 1 ? kWatchRetryMs : INFINITE);
            const DWORD r = WaitForMultipleObjects(count, handles, FALSE, wait);
            if (r == WAIT_OBJECT_0) return;  // Stop
            if (r == WAIT_TIMEOUT) {
                if (!ready_at) return;  // no watch: back to opening them
                break;
            }
            const DWORD i = r - WAIT_OBJECT_0;
            ULONGLONG at = 0;
            if (i == reg_at && reg_.Consume()) {
                sure_ = true;
                sure_retries_ = 0;
                at = now + WpnReadDelayMs(0);
            } else if (i == dir_at && watch_.Consume()) {
                at = std::max<ULONGLONG>(now + WpnReadDelayMs(0), last_read_ + WpnReadDelayMs(idle_reads_));
            }
            if (at) ready_at = ready_at ? std::min(ready_at, at) : at;
            if ((i == reg_at && !reg_.Active()) || (i == dir_at && !watch_.Active())) {
                // That watch closed (its event may stay set): read what is known; Run reopens it in a while.
                if (ready_at > now) WaitForSingleObject(state_->wake, static_cast<DWORD>(ready_at - now));
                break;
            }
        }
        retry_at_ = 0;
        due_ = true;
    }

    std::shared_ptr<ToastListener::State> state_;
    DirWatch watch_;
    RegWatch reg_;
    std::map<uint32_t, size_t> seen_;
    bool first_ = true;
    bool due_ = false;
    bool sure_ = false;          // a sender was stamped: its toast is coming, look again if the read was early
    int sure_retries_ = 0;
    ULONGLONG retry_at_ = 0;
    int idle_reads_ = 0;
    int failures_ = 0;
    ULONGLONG last_read_ = 0;
    ULONGLONG last_watch_try_ = 0;
};

} // namespace

void ToastListener::Start(HWND notify, UINT msg) {
    if (state_) return;
    state_ = std::make_shared<State>();
    state_->notify = notify;
    state_->msg = msg;
    state_->wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    state_->worker = std::thread([state = state_] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error&) {
            return;
        }
        try {
            Runner(state).Run();
        } catch (const winrt::hresult_error&) {
            // the notification platform is not available on this system: the Dock keeps its own rows
            state->access.store(static_cast<uint8_t>(ToastAccess::Unknown));
        }
        winrt::uninit_apartment();
    });
}

void ToastListener::Stop() noexcept {
    if (!state_) return;
    state_->stop.store(true);
    if (state_->wake) SetEvent(state_->wake);
    if (state_->worker.joinable()) state_->worker.join();
    state_.reset();
}

std::vector<ToastNotice> ToastListener::TakeNew() {
    std::vector<ToastNotice> out;
    if (!state_) return out;
    std::lock_guard<std::mutex> guard(state_->lock);
    out.swap(state_->ready);
    return out;
}

ToastAccess ToastListener::Access() const noexcept {
    return state_ ? static_cast<ToastAccess>(state_->access.load()) : ToastAccess::Unknown;
}

} // namespace pulse::desktop::live
