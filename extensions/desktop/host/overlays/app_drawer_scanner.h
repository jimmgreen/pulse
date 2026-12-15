// app_drawer_scanner.h - Background STA application catalog scanner (FOLDERID_AppsFolder +
// Start Menu .lnk enrichment) and visible-first async icon extraction worker (zero UI-thread I/O).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/model/app_drawer_catalog.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulse::desktop::overlays {

struct AppIconRequest {
    std::wstring app_id;
    std::wstring launch_uri;
    std::wstring target_path;
    std::wstring shortcut_path;
    bool is_uwp = false;
    bool high_priority = true;
};

struct DecodedAppIcon {
    std::wstring app_id;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pbgra; // premultiplied BGRA8, 4 bytes/pixel
    bool failed = false;
};

class AppDrawerScanner {
public:
    // Every app's icon fits (a Start menu rarely lists more), so reopening never decodes one again.
    static constexpr size_t kMaxCachedIcons = 640;
    static constexpr uint64_t kCacheTtlMs = 90000;

    AppDrawerScanner() = default;
    ~AppDrawerScanner();
    AppDrawerScanner(const AppDrawerScanner&) = delete;
    AppDrawerScanner& operator=(const AppDrawerScanner&) = delete;

    // Keeps the catalog and the decoded icons in `path` across restarts: it is read on the scan thread before
    // any scan (the drawer then opens at once and refreshes in the background) and rewritten off the UI thread
    // whenever the catalog changes or new icons are decoded. Call once, before the first scan.
    void UseDiskCache(std::wstring path);

    // Starts or reuses an asynchronous background STA scan.
    // Returns true if a new background scan was queued/started; false if fresh cache is already ready.
    bool RequestScan(HWND notify_hwnd, UINT notify_msg, bool force_refresh = false);

    // Returns a snapshot of the most recently scanned apps (non-blocking).
    std::vector<model::AppDrawerRawItem> CachedApps() const;
    bool HasCachedApps() const noexcept;
    bool IsScanning() const noexcept { return scanning_.load(std::memory_order_acquire); }
    uint32_t ScanGeneration() const noexcept { return scan_generation_.load(std::memory_order_acquire); }

    // Non-blocking lookup in the bounded decoded-pixel LRU cache (reopen hits in <1ms).
    bool LookupCachedIcon(const std::wstring& app_id, DecodedAppIcon& out_icon);

    // Enqueues missing app icons (high_priority items go to the front of the STA worker queue).
    void RequestIcons(HWND notify_hwnd, UINT notify_msg,
                      const std::vector<AppIconRequest>& requests, uint32_t icon_px);

    // Drains up to `max_count` decoded icons ready for UI-thread ID2D1Bitmap upload.
    std::vector<DecodedAppIcon> DrainReadyIcons(size_t max_count = 12);
    bool HasReadyIcons() const;

    // Clears decoded icon pixel caches (e.g. on force refresh or idle trim).
    void ClearIconCache();

    // Cleanly stops background threads before host shutdown.
    void Stop() noexcept;

private:
    void ScanWorkerLoop();
    void IconWorkerLoop();
    struct CachedIcon;
    using IconPtr = std::shared_ptr<const CachedIcon>;
    void PutCachedIconLocked(IconPtr icon);
    void LoadDiskCacheOnWorker();
    void SaveDiskCache();

    static std::vector<model::AppDrawerRawItem> ScanInstalledAppsSta(const std::atomic<bool>& stop_flag);
    static DecodedAppIcon ExtractIconSta(const AppIconRequest& req, uint32_t icon_px);

    // Scan worker state
    mutable std::mutex scan_mu_;
    std::condition_variable scan_cv_;
    std::thread scan_thread_;
    bool scan_stop_ = false;
    bool scan_requested_ = false;
    HWND scan_notify_hwnd_ = nullptr;
    UINT scan_notify_msg_ = 0;
    std::vector<model::AppDrawerRawItem> cached_apps_;
    uint64_t cache_tick_ms_ = 0;
    std::atomic<bool> scanning_{false};
    std::atomic<uint32_t> scan_generation_{0};
    std::atomic<bool> stop_flag_{false};
    std::wstring disk_path_;           // under scan_mu_
    bool disk_load_requested_ = false; // under scan_mu_
    std::mutex save_mu_;               // one writer at a time (the scan and icon threads both save)
    std::atomic<bool> icons_dirty_{false};

    // Icon worker state
    mutable std::mutex icon_mu_;
    std::condition_variable icon_cv_;
    std::thread icon_thread_;
    bool icon_stop_ = false;
    HWND icon_notify_hwnd_ = nullptr;
    UINT icon_notify_msg_ = 0;
    uint32_t icon_px_ = 64;
    std::deque<AppIconRequest> icon_queue_;
    std::unordered_set<std::wstring> icon_queued_ids_;
    std::deque<DecodedAppIcon> ready_icons_;
    std::atomic<bool> icon_notify_posted_{false};

    // Immutable entries can be expanded after dropping the LRU lock.
    struct LruEntry {
        IconPtr icon;
        std::list<std::wstring>::iterator lru_it;
    };
    std::list<std::wstring> icon_lru_order_;
    std::unordered_map<std::wstring, LruEntry> icon_cpu_cache_;
};

} // namespace pulse::desktop::overlays
