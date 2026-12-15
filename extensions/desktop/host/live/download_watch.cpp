#include "host/live/download_watch.h"

#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace pulse::desktop::live {

namespace {
// Temporary names of downloads in progress. Each tool renames the file to its final name when done.
constexpr std::wstring_view kInProgressSuffixes[] = {
    L".crdownload", // Chrome, Edge and other Chromium browsers
    L".part",       // Firefox
    L".partial",    // legacy Edge
    L".opdownload", // Opera (pre-Chromium)
    L".xltd",       // 迅雷
};

bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix) noexcept {
    return s.size() > suffix.size() && _wcsnicmp(s.data() + s.size() - suffix.size(), suffix.data(), suffix.size()) == 0;
}

std::wstring_view MatchedSuffix(std::wstring_view name) noexcept {
    for (const auto suf : kInProgressSuffixes) {
        if (EndsWithNoCase(name, suf)) return suf;
    }
    return {};
}

uint64_t OpenFileSize(const std::wstring& path) noexcept {
    // The size in a directory listing can lag while the writer keeps the file open; the file's own
    // size does not.
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz{};
    const bool ok = GetFileSizeEx(h, &sz) != FALSE;
    CloseHandle(h);
    return ok && sz.QuadPart > 0 ? static_cast<uint64_t>(sz.QuadPart) : 0;
}

std::wstring DownloadsFolder() {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p)) && p) out = p;
    CoTaskMemFree(p);
    return out;
}
} // namespace

bool IsInProgressDownloadName(std::wstring_view file_name) noexcept {
    return !MatchedSuffix(file_name).empty();
}

std::wstring FinalDownloadName(std::wstring_view file_name) {
    const auto suf = MatchedSuffix(file_name);
    if (suf.empty()) return {};
    std::wstring_view stem = file_name.substr(0, file_name.size() - suf.size());
    // Chromium names a download "Unconfirmed 12345" (localised, e.g. 未确认 12345) until the user or
    // the server decides the name: in progress, final name not known yet.
    const size_t sp = stem.find_last_of(L' ');
    if (sp != std::wstring_view::npos && sp + 1 < stem.size() &&
        std::all_of(stem.begin() + static_cast<std::ptrdiff_t>(sp) + 1, stem.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
        const std::wstring_view word = stem.substr(0, sp);
        if (word == L"Unconfirmed" || word == L"未确认" || word == L"未確認") return {};
    }
    return std::wstring(stem);
}

void SpeedMeter::Add(uint64_t tick_ms, uint64_t bytes) {
    samples_.push_back({tick_ms, bytes});
    while (samples_.size() > 2 && tick_ms - samples_.front().t > window_ms_) samples_.erase(samples_.begin());
}

double SpeedMeter::BytesPerSecond() const noexcept {
    if (samples_.size() < 2) return 0.0;
    const auto& a = samples_.front();
    const auto& b = samples_.back();
    if (b.t <= a.t || b.b <= a.b) return 0.0;
    return static_cast<double>(b.b - a.b) * 1000.0 / static_cast<double>(b.t - a.t);
}

struct DownloadWatcher::Impl {
    HWND hwnd = nullptr;
    UINT msg = 0;
    std::wstring folder;
    HANDLE stop = nullptr;
    std::thread worker;
    mutable std::mutex mtx;
    DownloadSnapshot latest;

    struct Track {
        DownloadProgress p;
        SpeedMeter speed;
        bool seen = false;
    };
    std::unordered_map<std::wstring, Track> tracks; // key: lowercase temp path
    std::vector<DownloadFinished> finished;

    void Scan() {
        const uint64_t now = GetTickCount64();
        for (auto& [k, t] : tracks) t.seen = false;
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = folder + L"\\*";
        HANDLE f = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (f != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (!IsInProgressDownloadName(fd.cFileName)) continue;
                const std::wstring path = folder + L"\\" + fd.cFileName;
                std::wstring key = path;
                for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
                auto& t = tracks[key];
                if (t.p.temp_path.empty()) {
                    t.p.temp_path = path;
                    t.p.started_tick = now;
                }
                t.p.final_name = FinalDownloadName(fd.cFileName);
                t.p.bytes = OpenFileSize(path);
                t.speed.Add(now, t.p.bytes);
                t.p.bytes_per_sec = t.speed.BytesPerSecond();
                t.seen = true;
            } while (FindNextFileW(f, &fd));
            FindClose(f);
        }
        // A temporary file that went away was either renamed to its final name (finished) or deleted
        // (cancelled): only a final file that exists counts as finished.
        for (auto it = tracks.begin(); it != tracks.end();) {
            if (it->second.seen) {
                ++it;
                continue;
            }
            const auto& p = it->second.p;
            if (!p.final_name.empty()) {
                const std::wstring done = folder + L"\\" + p.final_name;
                const DWORD attrs = GetFileAttributesW(done.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                    finished.push_back({done, OpenFileSize(done), now});
                    if (finished.size() > 20) finished.erase(finished.begin());
                }
            }
            it = tracks.erase(it);
        }
        DownloadSnapshot snap;
        for (const auto& [k, t] : tracks) snap.active.push_back(t.p);
        std::sort(snap.active.begin(), snap.active.end(),
                  [](const DownloadProgress& a, const DownloadProgress& b) { return a.started_tick < b.started_tick; });
        snap.finished = finished;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!(snap == latest)) {
                latest = std::move(snap);
                changed = true;
            }
        }
        if (changed && hwnd && IsWindow(hwnd)) PostMessageW(hwnd, msg, 0, 0);
    }

    void Run() noexcept {
        try {
            if (folder.empty()) folder = DownloadsFolder();
            if (folder.empty()) return;
            HANDLE change = FindFirstChangeNotificationW(
                folder.c_str(), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
            for (;;) {
                Scan();
                HANDLE waits[2] = {stop, change};
                const bool active = !tracks.empty();
                const DWORD r = WaitForMultipleObjects(change != INVALID_HANDLE_VALUE ? 2 : 1, waits, FALSE,
                                                       active ? 1000 : 30000);
                if (r == WAIT_OBJECT_0) break;
                if (r == WAIT_OBJECT_0 + 1) {
                    FindNextChangeNotification(change);
                    Sleep(100); // a burst of writes: read once they settle
                }
            }
            if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
        } catch (...) {
        }
    }
};

DownloadWatcher::DownloadWatcher() : impl_(std::make_unique<Impl>()) {}
DownloadWatcher::~DownloadWatcher() { Stop(); }

void DownloadWatcher::Start(HWND notify_hwnd, UINT notify_msg, std::wstring folder) {
    if (impl_->worker.joinable()) return;
    impl_->hwnd = notify_hwnd;
    impl_->msg = notify_msg;
    impl_->folder = std::move(folder);
    impl_->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->stop) return;
    impl_->worker = std::thread([this] { impl_->Run(); });
}

void DownloadWatcher::Stop() noexcept {
    if (!impl_ || !impl_->worker.joinable()) return;
    SetEvent(impl_->stop);
    impl_->worker.join();
    CloseHandle(impl_->stop);
    impl_->stop = nullptr;
}

DownloadSnapshot DownloadWatcher::Snapshot() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->latest;
}

} // namespace pulse::desktop::live
