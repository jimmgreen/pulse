// download_watch.h - Downloads in progress in the user's Downloads folder, for the Dock's 下载 icon:
// which files are still being written, how much has arrived, how fast, and which just finished.
//
// What a file name can tell, and nothing more: browsers and download managers write into a
// temporary name and rename it when done (Chrome / Edge / most Chromium browsers ".crdownload",
// Firefox ".part", Opera ".opdownload", 迅雷 ".xltd"). The total size is not in the file system, so
// `total_bytes` stays 0 (unknown) for those; the UI shows the bytes that arrived and the speed.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::desktop::live {

// The final name a download will get, or empty when `file_name` is not an in-progress download.
// "setup.exe.crdownload" -> "setup.exe"; "Unconfirmed 12345.crdownload" -> "" (unknown yet, but in
// progress: see IsInProgressDownloadName).
bool IsInProgressDownloadName(std::wstring_view file_name) noexcept;
std::wstring FinalDownloadName(std::wstring_view file_name);

struct DownloadProgress {
    std::wstring temp_path;   // the file being written
    std::wstring final_name;  // what it will be called; empty while the browser has not named it
    uint64_t bytes = 0;       // arrived so far
    uint64_t total_bytes = 0; // 0: unknown (file-name downloads never know it)
    double bytes_per_sec = 0; // smoothed over the last few seconds; 0 while stalled
    uint64_t started_tick = 0;
    bool operator==(const DownloadProgress&) const noexcept = default;
};

struct DownloadFinished {
    std::wstring path;        // the finished file
    uint64_t bytes = 0;
    uint64_t finished_tick = 0;
};

struct DownloadSnapshot {
    std::vector<DownloadProgress> active;
    std::vector<DownloadFinished> finished; // since the watcher started, newest last (at most 20)
    bool operator==(const DownloadSnapshot& o) const noexcept {
        return active == o.active && finished.size() == o.finished.size();
    }
};

// Smooths a speed from (time, bytes) samples: the bytes added over the last `window_ms`.
class SpeedMeter {
public:
    explicit SpeedMeter(uint64_t window_ms = 3000) noexcept : window_ms_(window_ms) {}
    void Add(uint64_t tick_ms, uint64_t bytes);
    double BytesPerSecond() const noexcept;

private:
    struct Sample { uint64_t t, b; };
    uint64_t window_ms_;
    std::vector<Sample> samples_;
};

// Watches one folder on a worker thread (change notifications, plus a 1 s re-read while something
// is downloading) and posts `notify_msg` to `notify_hwnd` when the snapshot changes.
class DownloadWatcher {
public:
    DownloadWatcher();
    ~DownloadWatcher();
    DownloadWatcher(const DownloadWatcher&) = delete;
    DownloadWatcher& operator=(const DownloadWatcher&) = delete;

    // `folder` empty: the user's Downloads known folder.
    void Start(HWND notify_hwnd, UINT notify_msg, std::wstring folder = {});
    void Stop() noexcept;
    DownloadSnapshot Snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::desktop::live
