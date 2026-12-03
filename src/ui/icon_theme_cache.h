#pragma once
// icon_theme_cache.h - Active icon theme snapshot and asynchronous SVG/icon
// rendering cache for file-list entries (manifest contributes.iconThemes).
//
// UI thread TryDraw never performs disk I/O:
// - "icon:<id>" rules draw immediately via DrawExtensionIcon.
// - Package-relative ".svg" rules look up the in-memory cache; on a miss they
//   enqueue a bounded read on a single background worker and return false so
//   the caller falls back to the system shell icon without stalling.
// - When the worker finishes reading a validated SVG file, Revision() bumps
//   and registered notify windows are invalidated to repaint.
#include "ui_compositor.h"
#include "repaint_targets.h"
#include "../app/extensions/manifest.h"

#include <d2d1svg.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace pulse::ui {

struct Theme;

// Immutable snapshot of the active icon theme, published atomically by
// icon_themes.cpp and read lock-free via revision tracking on the UI thread.
struct ActiveIconTheme {
    std::wstring key;               // "package.id/icon-theme.id"
    std::string package_id;
    std::wstring package_dir;       // verified package root directory on disk
    uint64_t package_generation = 0;
    extensions::ManifestIconThemeBase base = extensions::ManifestIconThemeBase::Fallback;

    struct Entry {
        enum class Kind : uint8_t { None, ExtensionIcon, SvgAsset };
        Kind kind = Kind::None;
        uint32_t extension_icon_id = 0;  // built-in (0..67) or custom (>= 0x10000)
        std::string svg_rel_path;        // normalized relative .svg path inside package_dir

        bool Valid() const noexcept { return kind != Kind::None; }
    };

    struct Match {
        Entry entry;
        bool specific = false;  // true for fileNames / fileExtensions / folderNames
    };

    Entry default_file;
    Entry default_folder;
    Entry default_folder_open;
    std::unordered_map<std::string, Entry> file_extensions;  // lowercased dotted, e.g. ".rs", ".tar.gz"
    std::unordered_map<std::string, Entry> file_names;       // lowercased filename
    std::unordered_map<std::string, Entry> folder_names;     // lowercased folder name

    // Pure in-memory matching (zero disk I/O):
    // - Directories: folderNames > (is_open ? defaultFolderOpen : none) > defaultFolder
    // - Files: fileNames > fileExtensions (longest dotted suffix first, e.g. .tar.gz > .gz) > defaultFile
    // - Under base == Fallback, files with embedded per-file OS icons (.exe/.ico/.lnk/.cur/.ani/.scr/.url)
    //   skip defaultFile unless matched by an explicit fileNames or fileExtensions rule.
    Match Resolve(std::wstring_view name, bool is_dir, bool is_open = false) const;
};

// Active icon theme publication (mirrors ActiveThemePalette in FluentTokens.h).
uint64_t ActiveIconThemeRevision() noexcept;
std::shared_ptr<const ActiveIconTheme> ActiveIconThemeSnapshot();
void SetActiveIconTheme(std::shared_ptr<const ActiveIconTheme> theme);

class IconThemeCache {
public:
    enum class AssetLoadState : uint8_t { Missing, Pending, Ready, Failed };

    IconThemeCache();
    ~IconThemeCache();
    IconThemeCache(const IconThemeCache&) = delete;
    IconThemeCache& operator=(const IconThemeCache&) = delete;

    void SetDeviceContext(ID2D1DeviceContext* dc);
    void SetNotifyWindow(HWND hwnd);
    void AddNotifyWindow(HWND hwnd);
    void RemoveNotifyWindow(HWND hwnd);
    void Reset();

    // Monotonically increases whenever an SVG finishes loading (or fails) on
    // the background worker or when the active icon theme changes.
    uint64_t Revision() const noexcept;

    // UI-thread non-blocking draw entry point.
    // Returns true when drawn by the active icon theme, false to fall back to
    // the system shell icon (e.g. no active icon theme, unmatched entry, or
    // SVG still loading asynchronously on the worker thread).
    bool TryDraw(ID2D1DeviceContext* dc,
                 const D2D1_RECT_F& dest,
                 std::wstring_view name,
                 bool is_dir,
                 bool is_open,
                 const Theme& theme,
                 float opacity = 1.0f,
                 ID2D1Effect* color_effect = nullptr);

    // Whether the active icon theme has its own icon for this entry (no drawing):
    // a folder it covers keeps that icon instead of a content composite.
    bool Covers(std::wstring_view name, bool is_dir);

    // Explicit async prefetch and headless inspection helpers (also used by unit tests).
    bool RequestSvgAsync(const std::wstring& package_dir, std::string_view svg_rel_path);
    AssetLoadState InspectSvgState(const std::wstring& package_dir,
                                   std::string_view svg_rel_path,
                                   size_t* out_bytes = nullptr) const;
    bool WaitIdle(uint32_t timeout_ms = 5000);

private:
    struct LoadedSvg {
        AssetLoadState state = AssetLoadState::Pending;
        std::string bytes;
    };

    struct ParsedSvg {
        ComPtr<ID2D1SvgDocument> doc;
        float view_width = 24.0f;
        float view_height = 24.0f;
        bool failed = false;
    };

    struct PendingJob {
        std::wstring cache_key;
        std::wstring package_dir;
        std::string rel_path;
        uint64_t epoch = 0;
    };

    static std::wstring MakeAssetKey(const std::wstring& package_dir, std::string_view rel_path);
    void SyncActiveTheme();
    void ClearDeviceResources();
    void StartWorkerLocked();
    void StopWorker();
    void WorkerLoop();
    ID2D1DeviceContext5* EnsureRasterContext(ID2D1DeviceContext* dc);
    ParsedSvg* EnsureParsedSvg(ID2D1DeviceContext5* dc5, const std::wstring& cache_key, const std::string& bytes);
    bool DrawSvgDocument(ID2D1DeviceContext* dc,
                         ID2D1DeviceContext5* dc5,
                         const ParsedSvg& svg,
                         const D2D1_RECT_F& dest,
                         float opacity,
                         ID2D1Effect* color_effect);
    bool DrawExtensionWithOptionalEffect(ID2D1DeviceContext* dc,
                                         uint32_t icon_id,
                                         const D2D1_RECT_F& dest,
                                         D2D1_COLOR_F foreground,
                                         const Theme& theme,
                                         float opacity,
                                         ID2D1Effect* color_effect);

    RepaintTargets repaint_;
    std::atomic<uint64_t> load_revision_{0};

    // UI-thread state.
    std::shared_ptr<const ActiveIconTheme> active_theme_;
    uint64_t observed_theme_rev_ = 0;
    ID2D1DeviceContext* bound_dc_ = nullptr;
    ComPtr<ID2D1DeviceContext5> bound_dc5_;
    ComPtr<ID2D1DeviceContext5> raster_dc_;
    std::unordered_map<std::wstring, ParsedSvg> parsed_svgs_;

    // Shared state between UI thread and single background worker.
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    std::thread worker_;
    bool worker_started_ = false;
    bool stop_ = false;
    bool worker_busy_ = false;
    uint64_t queue_epoch_ = 1;
    std::deque<PendingJob> queue_;
    std::unordered_set<std::wstring> queued_keys_;
    std::unordered_map<std::wstring, LoadedSvg> svg_bytes_;
};

}  // namespace pulse::ui
