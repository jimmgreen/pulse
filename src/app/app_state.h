#include "pane_close.h"
// app_state.h — Window process state, shot request, and WM_APP message ids.
#pragma once
#include <algorithm>
#include "tray_compare_metadata.h"
#include "../common/path_utils.h"

#include "../ui/ui_compositor.h"
#ifdef PULSE_WINDOW_GLASS
#include "../ui/window_glass_thread.h"
#endif
#include "../ui/notification_toast.h"
#include "../ui/ui_view_model.h"
#include "../ui/fluent_menu.h"
#include "../ui/drag_drop.h"
#include "../ui/file_operation_dialog.h"
#include "../ui/quick_preview_window.h"
#include "list_type_ahead.h"
#include "preview_selection_follow.h"
#include "list_selection_gesture.h"
#include "file_click_gesture.h"
#include "button_press.h"
#include "../ui/text_diff_window.h"

#include "../ui/layout_panel.h"
#include "../ui/bloom_accent_picker.h"
#include "../fs/fs_enum.h"
#include "../fs/fs_recycle.h"
#include "../fs/fs_snapshot.h"
#include "../fs/fs_watch.h"
#include "app_model.h"
#include "window_identity.h"
#include "window_overview.h"
#include "window_switcher.h"
#include "tab_mru.h"
#include "live_network_search.h"
#include "tray_compare_metadata.h"
#include "frame_pump.h"
#include "ui_timer_pacer.h"
#include <deque>
#include <atomic>
#include <memory>
#include <mutex>
#include "content_results_ui.h"
#include "app_worker.h"
#include "places.h"
#include "app_network_locations.h"
#include "details_meta.h"
#include "folder_sizes.h"
#include "context_menu_prefs.h"
#include "context_menu_controller.h"
#include "shell_verbs.h"
#include "app_prefs.h"
#include "ai_assistant.h"
#include "explorer_window_takeover.h"
#include "shell_window_registry.h"
#include "saved_search.h"
#include "search_history.h"
#include "settings_controller.h"
#include "settings_discovery_state.h"
#include "sidebar_scrollbar_fade.h"
#include "single_instance_coordinator.h"
#include "tray_controller.h"
#include "global_search_hotkey.h"
#include "global_search_window.h"
#include "tab_controller.h"
#include "update_checker.h"
#include "update_installer.h"
#include "session.h"
#include "duplicate_scan.h"
#include "../index/index_client.h"
#include "app_change_tracking.h"
#include "unc_probe_scheduler.h"
#include "../index/network_agent_client.h"
#include "../index/content_search_client.h"
#include "../ops/ops_manager.h"
#include "app_core.h"
#include "app_messages.h"
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pulse {
struct AddressPathOpen;

constexpr UINT kTimerUi = 1;
// Scrolls the list while a marquee is dragged past its edge.
constexpr UINT_PTR kTimerMarqueeScroll = 0x4D51;
// Repaints when an owner-drawn caret (Settings > 快捷键 search) blinks.
constexpr UINT_PTR kTimerDrawnCaret = 0x4342;

enum class OmnibarMode { Path, Mixed, Command, Project };

struct TrayDeckEntry {
    int batch = -1;
    int sub = -1;
    const app::TrayItem* item = nullptr;
};

struct TagAdsDiscovery {
    std::wstring path;
    std::vector<app::TagAdsRecord> records;
    std::vector<std::wstring> legacy_names;
};

struct ShotRequest {
    bool active = false;
    std::wstring path;
    std::wstring output;
    bool force_dark = false;
    int width = 0;
    int height = 0;
    ui::ViewMode view_mode = ui::ViewMode::Details;
    std::wstring language;
    bool update_available = false;
    std::wstring update_state;
    std::chrono::steady_clock::time_point start;
};

struct Timing {
    double first_frame_ms = 0.0;
    double sort_done_ms = 0.0;
    double enum_ms = 0.0;
    double sort_ms = 0.0;
    // Frame breakdown used by the performance overlay.  Draw includes the
    // UI model build and D2D EndDraw; present includes swap-chain pacing.
    double draw_ms = 0.0;
    double present_ms = 0.0;
    bool first_frame_recorded = false;
};

// Byte-by-byte comparison of the two staged files, run on a worker thread.
struct TrayCompareJob {
    std::wstring a, b;
    std::atomic<int> state{1}; // 1 running, 2 identical, 3 different, 4 unreadable
};

// Text-or-binary probe (first 8 KB of both files) for the tray compare "view diff" link.
struct TrayTextProbe {
    std::wstring a, b;
    std::atomic<int> state{0}; // 0 running, 1 both text, 2 binary / unreadable
};

struct SidebarRefreshLoad;
struct SidebarKnownFolderOpen;
// The last window merged into this one (M6c), for the toast's undo: the
// merged tabs in their old order with their old groups, the active one, and
// the window's place and layout (`place` has no tab snapshots).
struct WindowMergeUndo {
    std::vector<const app::LayoutTab*> tabs;
    std::vector<int> groups;  // each tab's old group id (0: none)
    std::vector<app::TabGroup> tab_groups;
    size_t active = 0;  // index into `tabs`
    app::ClosedWindow place;
};

struct DeletePreflight;
struct FileClipboardPaste;
struct QueuedTransferNotice { uint64_t task = 0; ULONGLONG due = 0; };
struct AppState : AppCoreOwner {
    ClosedPane closedPane;
    std::shared_ptr<DeletePreflight> delete_preflight;
    std::shared_ptr<FileClipboardPaste> file_clipboard_paste;
    // Transfers started here, watched for a "queued" notice (app_ops_ui.cpp).
    std::vector<QueuedTransferNotice> queuedTransferNotices;
    ui::FileOperationWindow delete_preflight_window;
    // Stand-alone window state with its own AppCore (tests and selftest probes).
    AppState() : AppCoreOwner(std::make_unique<AppCore>()), core(*owned_core) {}
    // A window of the running process; `shared` must outlive this state.
    explicit AppState(AppCore& shared) : core(shared) {}
    AppState(const AppState&) = delete;
    AppState& operator=(const AppState&) = delete;

    // Process-wide services and data (app_core.h). The references below are
    // transitional aliases so existing `s.store` call sites keep compiling;
    // new code should write `s.core.store`.
    AppCore& core;
    using DirNotifyBatch = AppCore::DirNotifyBatch;
    using CoalescedSizePatch = AppCore::CoalescedSizePatch;
    using PendingIndexSearch = AppCore::PendingIndexSearch;
    decltype(AppCore::store)& store = core.store;
    decltype(AppCore::worker)& worker = core.worker;
    decltype(AppCore::watches)& watches = core.watches;
    decltype(AppCore::notify_mu)& notify_mu = core.notify_mu;
    decltype(AppCore::notify_queue)& notify_queue = core.notify_queue;
    decltype(AppCore::size_patches)& size_patches = core.size_patches;
    decltype(AppCore::last_unc_poll)& last_unc_poll = core.last_unc_poll;
    decltype(AppCore::sidebar)& sidebar = core.sidebar;
    decltype(AppCore::sidebarRefresh)& sidebarRefresh = core.sidebarRefresh;
    decltype(AppCore::networkLocations)& networkLocations = core.networkLocations;
    decltype(AppCore::networkPage)& networkPage = core.networkPage;
    decltype(AppCore::recycle_info)& recycle_info = core.recycle_info;
    decltype(AppCore::recycle_refresh_at)& recycle_refresh_at = core.recycle_refresh_at;
    decltype(AppCore::recycle_refresh_left)& recycle_refresh_left = core.recycle_refresh_left;
    decltype(AppCore::recycle_ignore_items)& recycle_ignore_items = core.recycle_ignore_items;
    decltype(AppCore::recycle_info_guard)& recycle_info_guard = core.recycle_info_guard;
    decltype(AppCore::tray)& tray = core.tray;
    decltype(AppCore::places)& places = core.places;
    decltype(AppCore::ctxMenuPrefs)& ctxMenuPrefs = core.ctxMenuPrefs;
    decltype(AppCore::context_menu)& context_menu = core.context_menu;
    decltype(AppCore::appPrefs)& appPrefs = core.appPrefs;
    decltype(AppCore::searchHistory)& searchHistory = core.searchHistory;
    decltype(AppCore::searchHistoryWriter)& searchHistoryWriter = core.searchHistoryWriter;
    decltype(AppCore::settings)& settings = core.settings;
    decltype(AppCore::update_checker)& update_checker = core.update_checker;
    decltype(AppCore::update_result)& update_result = core.update_result;
    decltype(AppCore::update_result_ready)& update_result_ready = core.update_result_ready;
    decltype(AppCore::update_installer)& update_installer = core.update_installer;
    decltype(AppCore::update_install_error)& update_install_error = core.update_install_error;
    decltype(AppCore::next_update_progress_paint)& next_update_progress_paint = core.next_update_progress_paint;
    decltype(AppCore::next_update_check)& next_update_check = core.next_update_check;
    decltype(AppCore::notified_update_version)& notified_update_version = core.notified_update_version;
    decltype(AppCore::whatsNewVersion)& whatsNewVersion = core.whatsNewVersion;
    decltype(AppCore::whatsNewAt)& whatsNewAt = core.whatsNewAt;
    decltype(AppCore::tray_controller)& tray_controller = core.tray_controller;
    decltype(AppCore::globalSearchHotkey)& globalSearchHotkey = core.globalSearchHotkey;
    decltype(AppCore::globalSearchWindow)& globalSearchWindow = core.globalSearchWindow;
    decltype(AppCore::single_instance)& single_instance = core.single_instance;
    decltype(AppCore::tagAdsResultRevision)& tagAdsResultRevision = core.tagAdsResultRevision;
    decltype(AppCore::tagAdsDiscoveryQueued)& tagAdsDiscoveryQueued = core.tagAdsDiscoveryQueued;
    decltype(AppCore::tagAdsDiscoveryChecked)& tagAdsDiscoveryChecked = core.tagAdsDiscoveryChecked;
    decltype(AppCore::index)& index = core.index;
    decltype(AppCore::folderSizes)& folderSizes = core.folderSizes;
    decltype(AppCore::changes)& changes = core.changes;
    decltype(AppCore::networkIndex)& networkIndex = core.networkIndex;
    decltype(AppCore::contentSearch)& contentSearch = core.contentSearch;
    decltype(AppCore::duplicateSearch)& duplicateSearch = core.duplicateSearch;
    decltype(AppCore::duplicateScan)& duplicateScan = core.duplicateScan;
    decltype(AppCore::dup_volume_cache)& dup_volume_cache = core.dup_volume_cache;
    decltype(AppCore::dup_volume_cache_tick)& dup_volume_cache_tick = core.dup_volume_cache_tick;
    decltype(AppCore::dup_volume_cache_pending)& dup_volume_cache_pending = core.dup_volume_cache_pending;
    decltype(AppCore::savedSearches)& savedSearches = core.savedSearches;
    decltype(AppCore::pendingIndexSearches)& pendingIndexSearches = core.pendingIndexSearches;
    decltype(AppCore::liveNetworkSearches)& liveNetworkSearches = core.liveNetworkSearches;
    decltype(AppCore::sessionSavedJson)& sessionSavedJson = core.sessionSavedJson;
    decltype(AppCore::updateSessionPrepared)& updateSessionPrepared = core.updateSessionPrepared;
    decltype(AppCore::restoreUpdateSession)& restoreUpdateSession = core.restoreUpdateSession;
    decltype(AppCore::prefsSavedJson)& prefsSavedJson = core.prefsSavedJson;
    decltype(AppCore::sessionAutosaveCheck)& sessionAutosaveCheck = core.sessionAutosaveCheck;
    decltype(AppCore::nextIndexReq)& nextIndexReq = core.nextIndexReq;
    decltype(AppCore::probe_scheduler)& probe_scheduler = core.probe_scheduler;
    decltype(AppCore::probeUnc)& probeUnc = core.probeUnc;
    decltype(AppCore::probeQueue)& probeQueue = core.probeQueue;
    decltype(AppCore::darkMode)& darkMode = core.darkMode;
    decltype(AppCore::themeOverride)& themeOverride = core.themeOverride;
    decltype(AppCore::safeMode)& safeMode = core.safeMode;
    decltype(AppCore::startupComplete)& startupComplete = core.startupComplete;
    decltype(AppCore::isolatedTest)& isolatedTest = core.isolatedTest;
    decltype(AppCore::isolatedTestPersist)& isolatedTestPersist = core.isolatedTestPersist;
    decltype(AppCore::contentIndexObserver)& contentIndexObserver = core.contentIndexObserver;
    decltype(AppCore::accentColor)& accentColor = core.accentColor;
    decltype(AppCore::session_path)& session_path = core.session_path;
    decltype(AppCore::gitRoots)& gitRoots = core.gitRoots;
    decltype(AppCore::resultMutex)& resultMutex = core.resultMutex;
    decltype(AppCore::results)& results = core.results;
    decltype(AppCore::ops)& ops = core.ops;
    decltype(AppCore::shell_windows)& shell_windows = core.shell_windows;
    decltype(AppCore::shell_windows_published)& shell_windows_published = core.shell_windows_published;
    decltype(AppCore::explorer_takeover)& explorer_takeover = core.explorer_takeover;
    decltype(AppCore::cutPaths)& cutPaths = core.cutPaths;
    decltype(AppCore::pendingCutClipboardSequence)& pendingCutClipboardSequence = core.pendingCutClipboardSequence;
    decltype(AppCore::trayClipboardSequence)& trayClipboardSequence = core.trayClipboardSequence;
    decltype(AppCore::trayClipboardBatchId)& trayClipboardBatchId = core.trayClipboardBatchId;
    decltype(AppCore::pendingCutClipboardPaths)& pendingCutClipboardPaths = core.pendingCutClipboardPaths;
    decltype(AppCore::completedCutClipboardPaths)& completedCutClipboardPaths = core.completedCutClipboardPaths;

    HWND hwnd = nullptr;
    ui::Compositor compositor;
    ui::NotificationToast notification_toast;
    std::wstring status_feedback;
    // Held through a pointer so this header needs only ui_view_model.h; sources
    // that call the renderer include ui_renderer.h.
    ui::MainRendererPtr renderer_owner = ui::MakeMainRenderer(core.render_caches);
    ui::MainRenderer& renderer = *renderer_owner;
    // Vsync-paced frames while highlight glides / list shifts run (frame_pump.h).
    app::FramePump framePump;
    std::shared_ptr<ui::QuickPreviewWindow> quickPreview = std::make_shared<ui::QuickPreviewWindow>();
    ui::QuickPreviewWindow detailsPreview;
    std::unique_ptr<ui::QuickPreviewWindow> hoverArchivePreview;
    bool detailsPreviewDark = false;
    // View row the quick preview was anchored to when Delete ran from inside
    // it; SyncQuickPreview re-anchors there once the listing drops the entry
    // so the preview steps to the neighbouring file instead of closing.
    int quickPreviewAnchorView = -1;
    app::PreviewSelectionFollow quickPreviewSelection;
    app::ListTypeAhead listTypeAhead;
    const app::Tab* listTypeAheadTab = nullptr;
    std::wstring listTypeAheadFolder;

    app::WindowTabs window_tabs;
    app::Pane* pane = nullptr;          // focused leaf of the current layout tab
    app::Pane* targetPane = nullptr;    // Ctrl+Alt+D marked destination

    uint32_t sidebarCollapsedMask = 0;
    ULONGLONG sidebarPeekArmAt = 0;     // rail hover start; 0 = not armed
    uint32_t sidebarHiddenMask = 0;  // Section menu: hidden groups are not drawn.
    // Section display order (logical SidebarSectionId values). Header drags
    // rewrite it; the masks above are indexed by id, so they survive a reorder.
    std::vector<int> sidebarOrder = app::DefaultSidebarOrder();
    // Built-in quick-access links switched off in the section menu.
    uint32_t sidebarQuickAccessHiddenMask = app::kDefaultQuickAccessHiddenMask;
    bool starredExpanded = true;
    float sidebarScroll = 0.0f;
    float sidebarFavoritesScroll = 0.0f;
    int settingsReleaseExpanded = 0;   // Settings > About release-note row that is open, -1 none
    app::TabController tabs;
    bool hidden_to_tray = false;       // the close button hid the window (tray_reveal.h)
    // A window opened by OpenPulseWindow (window_factory.h) starts with one tab
    // here ("" = This PC) instead of the saved session or launch path.
    bool has_window_start = false;
    std::wstring window_start_path;
    std::optional<app::ClosedWindow> window_restore;  // tabs a reopened window starts with (M4c)
    AppState* window_adopt_from = nullptr;  // Ctrl+Shift+M: the window whose tab moves in (M5c)
    size_t window_adopt_index = 0;
    // M6c; M7e: every window of one "merge all", undone together.
    std::vector<WindowMergeUndo> window_merge_undo;
    // Its name and color (M7c, window_identity_ui.h) and the taskbar dot
    // drawn from them.
    app::WindowIdentity identity;
    HICON identity_overlay = nullptr;
    // The Ctrl+` switcher while this window shows it (M7d, window_switcher_ui.h).
    app::WindowSwitcherState switcher;
    // Ctrl+Tab recent tabs: last-active order and the open panel (tab_mru.h).
    app::TabMruState tabMru;
    // The Ctrl+Shift+O overview while this window shows it (M7e, window_overview_ui.h).
    app::WindowOverviewState overview;
    int tabDropIndex = -1;  // a tab dragged from another window would land here (M6b)
    // A tab dragged over the content area (M6d): where it would go, client px.
    bool contentDrop = false;
    bool contentDropAsTab = false;  // a new tab; otherwise one or more panes
    std::vector<D2D1_RECT_F> contentDropRects;  // where each pane it brings goes (M7h)
    ui::DragGhostView dragGhost;    // the dragged tab, drawn here while its window hides (M7h)
    bool first_present_reported = false;  // test instances: first frame timed once (Render, M4f)
    // This window's kTimerUi period (M4f). One shared pacer handed a period
    // change to whichever window ticked first, so another could keep the fast
    // period while idle, or the active window poll at the idle period.
    app::UiTimerPacer uiTimerPacer;
    ui::BloomAccentPicker bloom_accent;
    std::shared_ptr<ContentSelectionAction> contentSelectionAction;
    uint64_t dup_view_epoch = 0;
    std::wstring dup_view_language;
    std::vector<ui::DuplicateGroupView> dup_view_cache;
    std::vector<index::Hit> paletteHits;
    size_t paletteTotal = 0;
    std::wstring paletteQuery;
    std::wstring paletteIssuedNeedle;
    std::wstring paletteIssuedPrefix;
    bool paletteIssuedFolders = false;
    uint32_t paletteSearchId = 0;
    // Live match count for the open advanced-search dialog.
    uint32_t advancedCountId = 0;
    HWND advancedCountHwnd = nullptr;
    bool paletteSearching = false;

    unsigned settingsExpanded = ui::kSettingsDefaultExpandedMask;
    bool settings_store_browse = true;
    bool settings_store_installed = false;
    uint64_t store_manage_view_generation = 0, store_manage_ui_token = 0;
    uint64_t store_view_generation = 0;
    uint64_t store_ui_token = 0;
    bool store_catalog_visible = false; // the store page was on screen at the last UI tick
    uint64_t store_retry_shown = 0;     // the catalog retry countdown last painted
    // Store browse filters and the 7-Zip detail page (ExtensionStoreView mirrors them).
    int store_category = 0;
    std::wstring store_search;
    bool store_detail = false;
    int store_detail_tab = 0;
    std::string store_detail_id;
    uint64_t store_saved_at = 0; // GetTickCount64 of the last edit, for "已保存"
    // 发现's 精选 banner (extension_store_featured.cpp): the catalog id shown (so a
    // catalog refresh keeps it), the one being left, and the ticks the slide
    // started / the move began.
    std::string store_featured_id;
    std::string store_featured_from_id;
    std::vector<std::string> store_featured_ids;  // the slides, as the last view was filled
    // The slide on screen as that view had it: its index in the view's items and its
    // quick-settings card (-1: a showcase), whose controls a pointer holds it on.
    int store_featured_item = -1;
    int store_featured_quick = -1;
    int store_featured_direction = 1;
    uint64_t store_featured_since = 0;
    uint64_t store_featured_move_at = 0;
    float scale = 1.0f;
    bool maximized = false;
    bool wasMinimized = false;
    bool backdropActive = true;
    bool uiDirty = true;
    bool interactiveDragDirty = false;
    bool interactiveDragMarqueeOnly = false;
    ULONGLONG lastPointerMoveTick = 0;
    ULONGLONG frameSlotDeferSince = 0;
    bool windowSizeMoving = false;
#ifdef PULSE_WINDOW_GLASS
    ui::WindowGlassThread glassThread;
    ui::WindowGlassScene lastGlassScene{};
    bool hasLastGlassScene = false;
    IDXGISwapChain1* boundGlassSwapChain = nullptr;
    uint64_t glassSceneHash = 0;
    uint64_t glassLumaGen = 0;
    bool glassScenePublished = false;
    bool glassLastSettings = false;
    bool glassLastDetails = false;
    bool glassLastNativeSettings = false;
#endif

    bool showFps = false;
    bool forceStatusPerformance = false; // --fps for this process only
    double lastFrameMs = 0.0;
    double lastFps = 0.0;
    std::chrono::steady_clock::time_point lastFrameTime;
    std::deque<std::chrono::steady_clock::time_point> fpsWindow; // recent Present times
    double processCpuPercent = 0.0;
    double workingSetMb = 0.0;
    ULONGLONG processSampleTick = 0;
    uint64_t lastProcessTime100ns = 0;

    int hoverRow = -1;
    int hoverPaneIndex = -1;
    bool toolbarHovered = false;
    ULONGLONG ctxHoverSince = 0;
    std::wstring ctxHoverPrefetched;
    // The hover preview card (app_hover_preview.cpp): the file it shows, and
    // what keeps it away after a click, key or wheel until the pointer moves.
    struct HoverPreviewCard {
        bool visible = false;
        int row = -1;                   // source index in the pane's active tab
        int pane = -1;                  // pane slot (hoverPaneIndex)
        std::wstring path, name, type_text;
        DWORD attrs = 0;
        uint64_t size = 0, modified = 0;
        POINT point{};                  // pointer when it opened, client px
        ULONGLONG hidden_at = 0;        // moving on from a shown card: show the next one sooner
        int quiet_row = -1, quiet_pane = -1; // clicked row: no card until the pointer leaves it
        bool wait_move = false;         // keys/wheel: no card until the pointer moves
        POINT quiet_point{};
        const app::Tab* archive_tab = nullptr;  // identity only; never dereferenced
        bool archive = false;           // embeds the interactive archive preview
        bool archive_metadata = false;   // placeholder/remote: no passive content read
        bool archive_open = false;      // independent of IsWindowVisible(owner)
        bool video = false;             // loops silently in the card (VideoPreview)
        bool slow = false;              // slow to decode: dwell line and loading sweep
        ULONGLONG shown_at = 0;
        // The dwell on a slow format, drawn as a line filling the row.
        int dwell_row = -1, dwell_pane = -1;
        ULONGLONG dwell_start = 0;
        UINT dwell_ms = 0;
        UINT frame_ms = 0;              // kTimerHoverPreviewFrame interval, 0 when off
        // A folder or This PC drive: its contents instead of a preview, read
        // on a worker (app_hover_preview.cpp); the card keeps the pointer and
        // its list scrolls under the wheel.
        bool folder = false;
        bool drive = false, drive_locked = false;
        uint64_t drive_total = 0, drive_free = 0;
        std::shared_ptr<struct HoverFolderJob> folder_job;
        float folder_scroll = 0.0f;     // px
        bool size_started = false;      // this card asked folderSizes to count
    } hoverPreview;
    int dropPaneIndex = -1;
    bool dropParent = false;
    std::wstring dragReturnPath;
    std::vector<std::wstring> dragReturnPaths;
    bool dropHeader = false;            // drop on pane title bar → open folder
    bool scrollbarDragging = false;
    bool scrollbarHorizontal = false;
    bool scrollbarSidebar = false;
    bool scrollbarFavorites = false;
    bool scrollbarSettings = false;   // dragging the settings page's scrollbar
    float scrollbarGrabOffset = 0.0f;   // pointer offset along the grabbed thumb
    // Sidebar scrollbar shows while scrolling or hovered, then fades (#44).
    bool sidebarScrollbarHot = false;
    float sidebarScrollSeen = 0.0f;
    app::ScrollbarFade sidebarScrollbarFade;
    // Settings and file-list scrollbars: always thin, expanded while hovered
    // or dragged (the same control and fade as the sidebar's).
    app::SettingsDiscoveryState settingsDiscovery;
    std::wstring settingsSearchQuery;
    int settingsSearchSelected = 0;
    int settingsSearchTarget = 0;
    ULONGLONG settingsSearchTargetUntil = 0;
    HWND hwndSettingsSearchEdit = nullptr;
    bool settingsScrollbarHot = false;
    app::ScrollbarFade settingsScrollbarFade;
    bool paneScrollbarHot = false;
    int paneScrollbarHotPane = -1;
    app::ScrollbarFade paneScrollbarFade;

    bool splitterDragging = false;
    int splitterDragIndex = -1;
    D2D1_RECT_F splitterParentBounds{};
    float splitterSnap = 0.0f;   // ratio the dragged divider is held at (1/3, 1/2, 2/3), 0 = free
    app::SplitOrientation splitterOrientation = app::SplitOrientation::Vertical;
    std::vector<app::SplitContainer*> splitterNodes;

    bool columnResizing = false;
    int columnResizeIndex = -1;
    int columnResizePane = -1;
    // Details header press/drag (column_header_drag.cpp).
    struct ColumnHeaderDrag {
        bool pending = false;      // pressed on a draggable header, not moved yet
        bool active = false;       // past the threshold: reordering
        int pane = -1;
        int from = -1;             // display column
        int slot = -1;             // insertion slot, -1 = no change
        bool sortable = false;     // a plain click sorts by `column`
        ui::SortColumn column = ui::SortColumn::Name;
        POINT start{};
        float grab_dx = 0.0f;
        float line_x = 0.0f;
        float cursor_x = 0.0f;
    } columnHeaderDrag;

    // Column view divider drag and click bookkeeping (app_column_view.cpp).
    bool stripResizing = false;
    int stripResizePane = -1;
    int stripResizeColumn = -1;
    int stripResizeStartX = 0;
    float stripResizeStartDip = 0.0f;
    ULONGLONG stripClickTick = 0;
    bool stripHScrolling = false;        // ancestor scrollbar thumb drag
    float stripHScrollStartDip = 0.0f;   // scroll_from_right_dip at press
    float stripHScrollRatio = 0.0f;      // strip px per thumb px
    float stripHScrollMaxDip = 0.0f;

    bool tabDragPending = false;
    bool tabDragging = false;
    int tabDragIndex = -1;               // window_tabs.items index of the dragged tab
    POINT tabDragStartPt{};
    // A press on the header of one of several panes (M6d): dragged far
    // enough, that pane leaves the split as a window (TryDetachDraggedPane).
    bool paneDragPending = false;
    app::Pane* paneDragPane = nullptr;
    POINT paneDragStartPt{};
    // Double-click close (pulse::HandleTabDoubleClick): the tab the last press
    // landed on (strip tab or vertical tab row, never a close button) and when.
    const void* tabPressTab = nullptr;
    LONG tabPressTime = 0;
    int tabDragLastX = 0;
    float tabDragPressLeft = 0.0f;       // rest-slot left at press (for grab-offset follow)
    float tabDragFloatLeft = 0.0f;       // dragged tab left (px, cursor-delta driven)
    float tabFlowLeft = 0.0f;            // tab strip rest range / slot geometry (px)
    float tabFlowRight = 0.0f;
    float tabSlotW = 0.0f;
    float tabPitch = 0.0f;
    std::vector<int> tabOrder;           // display position -> window_tabs.items index
    int tabDragRunPos = 0;               // run start within tabOrder (group drags)
    int tabDragRunLen = 1;               // >1: the whole group run moves as a block
    bool tabDragFromChip = false;        // drag started on the group chip
    int tabDragGroupId = 0;              // chip drag: app::TabGroup::id
    float tabDragSlots = 1.0f;           // visual width of the drag block in slots
    float tabDragBlockW = 0.0f;          // >0: collapsed chip drag block (chip+gap, px)
    struct TabTrack { float start = 0.0f; int durationMs = 150; std::chrono::steady_clock::time_point t0; };
    std::unordered_map<const app::LayoutTab*, TabTrack> tabTracks;
    std::unordered_map<const app::LayoutTab*, float> tabOffsets;
    // Chip slide channel (px, key = app::TabGroup::id) for collapsed-group
    // drags: chips are px-positioned, so slot-unit tab offsets can't move them.
    std::unordered_map<int, TabTrack> chipTracks;
    std::unordered_map<int, float> chipOffsets;

    // Ctrl+wheel view zoom: touchpad pinch arrives as small Ctrl+wheel deltas,
    // so whole WHEEL_DELTA notches are counted (reset on reversal or a pause).
    int zoomWheelRemainder = 0;
    ULONGLONG zoomWheelTick = 0;
    int tabWheelRemainder = 0;
    ULONGLONG tabWheelTick = 0;
    // Pane header size slider being dragged; folder prefs are saved on release.
    bool paneSizeDragging = false;
    int paneSizeDragPane = -1;
    bool paneSizeSavePending = false;

    // Smooth scroll animation.
    bool scrollAnimating = false;
    float scrollTargetY = 0.0f;
    float scrollTargetX = 0.0f;
    bool scrollHorizontal = false;
    std::chrono::steady_clock::time_point scrollLastUpdateTime;
    // Keep wheel input visually attached to the content. A longer response
    // reads as lag when a frame is already close to the 16.7 ms budget.
    static constexpr double kScrollResponseMs = 28.0;

    ShotRequest shot;
    std::wstring open_path;   // folder to open as a new tab after session restore
    Timing timing;
    std::vector<app::LayoutTabSnapshot> session_layout_tabs;
    std::vector<app::GroupSessionSnapshot> session_tab_groups;
    int session_active_layout_tab = 0;

    // 1B-2 GUI verification: render the context menu to a PNG, no interaction.
    bool menushot = false;
    std::wstring menushot_out;
    // Menushot variant: pretend the active tab is a search results view.
    bool menushot_search = false;
    // GUI verification for the color picker popup (QFluent replica).
    bool colorpickshot = false;
    bool colorpickshot_dark = true;
    bool colorpickshot_tags = false;   // --tagmanagershot: the 管理标签 panel instead
    std::wstring colorpickshot_out;
    // Smoke test: open the interactive color picker dialog on launch.
    bool colorpickdialog = false;
    // GUI verification for the tray card deck: stage a few files pre-shot.
    bool shot_tray = false;
    int shot_tray_count = 4;
    // GUI verification for tab colors: three tabs, red/yellow/blue strips.
    bool shot_tab_colors = false;
    // GUI verification for pinned-tab spacing and the adjacent new-tab button.
    bool shot_pinned_tab = false;
    // GUI verification for the in-place tag rename field frame.
    bool shot_tag_rename = false;
    // GUI verification for the tag drag-reorder: stage a mid-drag frame.
    bool shot_tag_drag = false;
    // GUI verification for a rail hover hint (staged after the message pump).
    bool shot_tooltip = false;
    // GUI verification for the details panel: open it with a pre-selection.
    bool shot_details = false;
    int shot_hover_preview = -1; // --shot-hover-preview N: hover card over the Nth file
    int shot_hover_dwell = -1;   // --shot-hover-dwell N: dwell line on the Nth file
    int shot_group = 0;   // --shot-group N: group the shot folder (1 name .. 6 location)
    bool shot_details_multi = false;
    float shot_scale_override = 0.0f;
    bool shot_high_contrast = false;

    HWND hwndAddressEdit = nullptr;
    std::shared_ptr<AddressPathOpen> addressPathOpen;
    bool addressEditing = false;
    bool addressSearching = false;
    // Opened by 连接服务器: bare host names count as servers (app_network_page.h).
    bool addressConnectMode = false;
    // 别名 suggestions under the path editor; Up/Down pick, Enter opens.
    std::vector<ui::AddressSuggestionView> addressSuggest;
    std::wstring addressSuggestHeader;
    int addressSuggestSel = -1;
    bool searchHistoryOpen = false;
    bool searchScopePending = false;
    bool sidebarResizing = false;
    bool addressSearchComposing = false;
    ULONGLONG addressLiveDue = 0;
    ULONGLONG addressHistoryDue = 0;
    std::wstring addressLiveContext;
    std::wstring addressHistoryPath;
    bool addressSearchCurrent = false;
    bool addressSearchContent = false;
    bool searchOptionsPending = false;
    ULONGLONG contentStatusTick = 0;
    std::wstring contentStatusText;
    bool pinyinReadyLast = false;
    std::wstring addressSearchRoot;
    // Query shown when the search box was opened; the first Esc returns to it.
    std::wstring addressSearchEntryText;
    // Middle-click tabs open after the opener, in click order (browser style).
    const void* backgroundTabOpener = nullptr;
    size_t backgroundTabRun = 0;
    // Attention pulse on a tab reused instead of opening a duplicate (key is
    // only compared, never dereferenced).
    const app::LayoutTab* tabFlashKey = nullptr;
    ULONGLONG tabFlashAt = 0;
    uint64_t tagGroupsRevision = 0;
    uint64_t mediaPropsRevision = 0;  // media::Revision this window has painted
    bool mediaResortWaiting = false;  // a media-column re-sort is waiting (ResortForMediaProps)
    uint64_t extensionColumnsRevision = 0;  // pulse.columns values / providers this window has painted
    bool extensionResortWaiting = false;    // an extension-column re-sort is waiting (ResortForExtensionColumns)
    uint64_t extensionDecoratorsRevision = 0; // pulse.decorators item/details values this window has painted
    uint64_t extensionSidebarRevision = 0;  // pulse.sidebar custom sections/items this window has painted
    uint64_t extensionDockRevision = 0;     // multi-plugin DockContainer tabs this window has painted
    uint64_t iconThemeRevision = 0;         // contributes.iconThemes async SVG loads this window has painted
    std::unordered_set<std::wstring> detailsExtensionCollapsed; // "<package>/<id>" keys collapsed in details panel
    uint64_t extensionVfsRevision = 0;      // pulse.vfs mounts this window has painted
    uint64_t extensionStatusRevision = 0;   // pulse.statusbar items this window has painted
    uint64_t cloudSyncRevision = 0;  // CloudSyncProbe answers this window has painted  // tag catalog revision last published for grouping
    float addressSearchAnimation = 0.0f;
    float addressScopeAnimation = 0.0f;
    ULONGLONG addressAnimationTick = 0;
    bool addressIgnoreKillFocus = false;
    HWND hwndFilterEdit = nullptr;
    bool filterEditing = false;
    bool filterIgnoreKillFocus = false;
    bool filterFocusPending = false;
    bool filterSelectMode = false;
    std::wstring filterSelectRestore;
    std::wstring filterCue;

    std::wstring pending_undo_json; // loaded from session, imported in WM_CREATE
    uint64_t opsCompleted = 0;
    // Cached UI-thread snapshot of OpsManager state keyed by lock-free UiRevision.
    // Avoids 6-7 mutex locks per BuildVm (including every WM_SETCURSOR mouse move).
    struct OpsUiSnapshotCache {
        uint64_t revision = 0;
        bool include_rows = false;
        bool valid = false;
        ops::OpsManager::UiStatusSnapshot snapshot;
    } opsUiCache;
    // Last status-bar pill signature painted by WM_OPS_NOTIFY; skips redundant
    // 20 Hz full-window invalidations on unchanged/sub-100ms progress ticks.
    struct OpsPillNotifyState {
        uint64_t task_id = 0;
        bool active = false;
        ops::OpPhase phase = ops::OpPhase::Completed;
        bool paused = false;
        int percent_int = -1;
        uint64_t failed_items = 0;
        std::wstring summary;
        std::wstring last_error;
        ULONGLONG last_paint_ms = 0;
    } opsPillNotify;
    // Rows on their way to the Recycle Bin slide out before the listing drops
    // them (motion 5b). Cleared when the delete fails, shortly after it ends.
    std::vector<std::wstring> leavingPaths;
    uint64_t leavingSince = 0;   // ui::motion::NowMs
    uint64_t leavingDoneAt = 0;  // ui::motion::NowMs, 0 while running
    uint64_t leavingTask = 0;
    // A recycle left these where they were: the Recycle Bin would not keep
    // them (FinishedTask::recycle_refused). WM_RECYCLE_REFUSED asks whether
    // to delete them for good.
    std::vector<std::wstring> recycleRefused;
    ops::receipt::Sources recycleRefusedVersions;
    ops::RecycleRefusal recycleRefusal = ops::RecycleRefusal::None;
    // A drag from Pulse dropped into a folder a pane shows: its cards land on
    // the new rows (drag_drop.h LandDragStack). Times are ui::motion::NowMs.
    struct DragLanding {
        std::wstring dir;
        const app::Pane* pane = nullptr;   // the pane that took the drop
        std::vector<std::wstring> names;
        uint64_t since = 0;
        uint64_t reveal_at = 0;   // 0 until the cards were sent
    } dragLanding;
    // Theme switch: the old theme's last frame (Compositor::HeldFrame) stays
    // outside a circle that grows from the button until it covers the window.
    struct ThemeReveal {
        uint64_t start = 0;   // ui::motion::NowMs, 0 when idle
        float x = 0.0f, y = 0.0f;   // client px
    } themeReveal;
    // Motion v2 "layout": a preset that adds or removes panes lets them glide
    // to their new rects (smooth spring); new panes grow in from their edge.
    struct PaneLayoutMotion {
        std::vector<std::pair<const void*, D2D1_RECT_F>> last, from, target;
        const void* owner = nullptr;
        D2D1_RECT_F content{};
        uint64_t start = 0;   // ui::motion::NowMs, 0 when idle
    } paneLayoutMotion;
    // Items a paste, drop, 压缩 or shell verb brings into the folder are
    // selected as they show up (arrival_select.h). Names are lower-cased;
    // times are GetTickCount64.
    struct ArrivalSelect {
        std::wstring dir;                          // fs::NormalizePath
        const app::Pane* pane = nullptr;
        const app::Tab* tab = nullptr;
        uint64_t view_generation = 0;
        std::unordered_set<std::wstring> baseline;  // listed when armed
        std::unordered_set<std::wstring> expected;  // reported by the operation
        std::vector<std::wstring> chosen;           // what it selected last
        std::vector<std::wstring> initial_selection;
        std::unordered_set<uint64_t> tasks;
        bool expected_only = false;                // explicit reveal: only actual task outputs
        uint64_t task_id = 0;
        uint64_t armed_at = 0;
        uint64_t until = 0;                         // 0 while the task runs
    } arrivalSelect;
    // 压缩 runs on a thread of its own per archive (zip_compress_ui.h).
    struct ZipJob {
        uint64_t id = 0;
        std::wstring zip_path;
        std::shared_ptr<std::atomic<bool>> cancel;
    };
    std::vector<ZipJob> zipJobs;
    std::unique_ptr<ui::FileOperationWindow> operationWindow;
    uint64_t operationUiTaskId = 0;
    // Another running task picked in the card's strip: the card shows it
    // until it ends (or something needs the person's answer). 0 = none.
    uint64_t operationSelectedTaskId = 0;
    bool undoHistoryOpen = false;
    int undoHistoryOffset = 0;
    uint64_t undoHistoryNotified = 0;
    uint64_t operationHistoryTaskId = 0;
    std::unordered_set<uint64_t> hiddenOperationHistory;
    uint64_t operationDismissedTaskId = 0;
    std::unordered_set<uint64_t> operationFailureNotified;
    uint64_t conflictUiToken = 0;
    std::shared_ptr<ui::PendingFileConflict> pendingFileConflict;
    uint64_t lockPromptTaskId = 0;   // failed op whose "file in use" prompt was shown
    std::wstring taskResultPath;     // the plugin task result snack's 打开文件夹 target
    bool operationAutoShown = false;
    bool operationPinnedByUser = false;
    std::chrono::steady_clock::time_point operationStartedAt{};
    std::chrono::steady_clock::time_point operationAutoShowFrom{};  // restarts while a modal prompt is open
    std::chrono::steady_clock::time_point operationFinishedAt{};
    HWND hwndRenameEdit = nullptr;
    int renameIndex = -1;
    // The edited item's full path when the field opened. Rows re-sort while it
    // is open (a move into a sibling updates its date); SyncRenameIndex follows it.
    std::wstring renameEntryPath;
    bool renameAlias = false;   // the rename field edits the 别名, not the name
    // Last key press, click or wheel turn in this window, any of its child
    // controls included (GetTickCount64; the message loop, NoteUserInput).
    // External opens avoid interrupting a window in use (M7a, plan §6).
    uint64_t last_input_tick = 0;
    // The input before the current burst of it (closed_windows.h): closing
    // the last window takes along the windows closed since then.
    uint64_t previous_use_tick = 0;
    bool renameIgnoreKillFocus = false;
    // Inline rename (P1f): the note under the field, the extension question
    // waiting for Enter / Esc, and the widest the icon-grid field has been.
    std::wstring renameHint;
    ULONGLONG renameHintUntil = 0;  // GetTickCount64; 0 = until answered
    ULONGLONG renameShakeAt = 0;    // GetTickCount64 of the last refused character (the field shakes)
    float renameScrollRoom = 0.0f;  // list made taller while a rename field hangs below its end
    // The single selected icon-grid item's whole name glides into view once,
    // right after the selection lands on it (RevealExpandedName).
    float selectScrollRoom = 0.0f;  // list made taller for it while it stays selected
    // 滚动到最后一项之后: panes a drag scrolled glide back to where it found them.
    bool dropScrollReturning = false;
    std::chrono::steady_clock::time_point dropScrollReturnLast{};
    const void* revealTab = nullptr;
    int revealIndex = -1;
    uint64_t revealSince = 0;
    bool revealDone = true;
    bool renameConfirmExt = false;
    float renameFieldW = 0.0f;
    // 解散文件夹: the recycle that ends each folder's chain, after which the
    // parent is listed afresh.
    struct DissolveStep {
        uint64_t task_id = 0;
        std::wstring parent;
    };
    std::vector<DissolveStep> dissolveSteps;
    // 合并到文件夹: renaming the new folder joins the action's undo step.
    std::wstring groupRenameFolder;
    uint64_t groupRenameUndo = 0;
    app::FileClickGesture fileClick;
    app::ButtonPress buttonPress;
    ULONGLONG activateClickTick = 0; // WM_MOUSEACTIVATE: that click only brings the window forward
    bool deferredFileActivation = false; // Background file press activates only if released without dragging.
    ULONGLONG hoverSelectFired = 0;  // ctxHoverSince of the hover that already selected
    // A click on a folder's size label that started a calculation; the
    // double-click it turns into opens the folder and stops that calculation.
    std::wstring folderSizeClickPath;
    LONG folderSizeClickTime = 0;
    HWND hwndWorkspaceRenameEdit = nullptr;
    std::wstring workspaceRenameRoot;
    bool workspaceRenameIgnoreKillFocus = false;
    HWND hwndTagRenameEdit = nullptr;
    app::TagId tagRenameId;
    bool tagRenameIgnoreKillFocus = false;
    HFONT editFont = nullptr;
    HBRUSH editBrush = nullptr;
    AiAssistantState aiAssistant;   // Pulse 助手 (ai_assistant.h)

    // Stage 1B-2: Fluent menus, OLE drag & drop, breadcrumb segments.
    std::unique_ptr<ui::FluentMenu> menu;
    ui::WindowDropTarget* dropTarget = nullptr; // ref held by RegisterDragDrop
    int breadcrumbHover = -1;
    int hoverRegion = 0;
    int hoverControlIndex = -1;
    int hoverSubIndex = -1;
    ULONGLONG hoverSince = 0;
    POINT hoverPoint{};
    std::wstring tooltipText;
    std::wstring hoverPath;
    // Name of the hovered sidebar row or section: the collapsed rail shows icons
    // only, so its tooltips read this.
    std::wstring hoverLabel;

    // Drag-over feedback state (rendered via WindowViewModel).
    int dropRow = -1;
    int dropBreadcrumb = -1;
    int dropSidebar = -1;
    bool dropTray = false;
    bool dropQuickAccess = false;  // folders over the Quick access header: pin
    int dropFavorite = -1;         // 收藏栏: files over this favorite folder (index into the bar)
    bool dropFavoriteAdd = false;  // 收藏栏's empty part: what is dropped gets starred
    std::wstring dropBadge;
    float dropBadgeX = 0.0f;
    float dropBadgeY = 0.0f;
    bool dropBadgeMove = false;
    bool trayDragOut = false;          // tray contents are being dragged out (not a tray target)
    bool trayCompare = false;          // two-file compare table replaces the card stack
    std::unique_ptr<app::TrayCompareMetadata> trayMetadata;
    std::shared_ptr<TrayCompareJob> trayCmpJob; // on-demand byte comparison
    std::shared_ptr<TrayTextProbe> trayTextProbe; // text/binary probe for "view diff"
    std::unique_ptr<ui::TextDiffWindow> textDiff; // stand-alone text compare window
    std::shared_ptr<void> gitFeatureUi; // Optional Git package owns the opaque UI session.
    std::unique_ptr<ui::LayoutPanel> layoutPanel;      // 界面 quick panel (app_commands.cpp)
    std::unique_ptr<ui::LayoutPanel> layoutSheet;      // 编辑布局 sheet (the same class, sheet mode)
    std::unique_ptr<ui::LayoutPanel> themePanel;       // 主题 flyout (the same class, theme mode; theme_panel_host.h)
    int themePanelTab = 0;                             // its tab: 0 主题包, 1 微调
    // One-time teaching bubbles (tips_seen bits in appPrefs).
    int teachTip = -1;                 // visible tip, -1 = none
    int teachCandidate = -1;           // trigger currently holding
    ULONGLONG teachCandidateSince = 0;
    ULONGLONG teachShownAt = 0;
    bool teachShownThisSession = false; // at most one tip per launch
    std::wstring dropDestDir;                 // resolved drop destination ("" = none/tray)
    std::wstring dropLaunchProgram;           // program row that opens the dropped items
    std::wstring dropLaunchShortcut;          // ...when that row is a shortcut: the .lnk
    // Toolbar drop mode (app_toolbar_apps.cpp): while files are dragged over
    // the window the toolbar holds the pinned apps only.
    bool toolbarDropMode = false;
    std::vector<std::wstring> toolbarDropSources;   // the dragged items (fit hints)
    std::wstring toolbarDropProgram;                // a single unpinned program among them
    int dropToolbarApp = -1;                        // app under the drag (index into toolbar_apps)
    bool dropToolbarForce = false;                  // Shift: also types the app does not list
    bool dropToolbarPin = false;                    // over the label: pin toolbarDropProgram

    // Spring-loaded folder enter during drag-over (ui.md §7.8).
    int springRow = -1;
    ULONGLONG springStart = 0;
    bool springEntered = false;
    // A file drag resting on another tab of the strip (M6e): after
    // app::kTabSpringMs that tab opens (tab_spring.h), in any window.
    int springTab = -1;
    ULONGLONG springTabStart = 0;

    // Tag drag-reorder gesture (sidebar 标签组), QFluentKit TabBar model:
    // the dragged tag follows cursor deltas 1:1, swaps with a sibling when its
    // edge crosses the sibling's center (sibling slides 150 ms InOutQuad), and
    // on release slides home with a distance-proportional duration.

    bool starDragPending = false;
    bool starDragActive = false;
    POINT starDragStartPt{};
    std::wstring starDragPath;
    size_t starDragTarget = 0;
    // 收藏夹分组: the group the dragged folder ends up in (the target row's;
    // SIZE_MAX starDragTarget: dropped on the group's own row).
    std::wstring starDragGroup;

    // Sidebar section header drag: reorders the sections. The dragged section
    // stays in place (drawn raised) while an insertion line shows the new slot.
    bool groupDragPending = false;
    bool groupDragActive = false;
    POINT groupDragStartPt{};
    int groupDragId = -1;                // SidebarSectionId being dragged
    int groupDragToIndex = -1;           // target slot in sidebarOrder
    float groupGapLineY = 0.0f;          // insertion indicator (px, 0 = hidden)
    bool groupGapVisible = false;
    // Set when the press came from a header-less section's own row (starred root,
    // OneDrive account): a plain click navigates there instead of folding.
    std::wstring groupDragPath;
    // The press came from a navigable header's title (#80): a plain click opens
    // groupDragPath even when it is empty (This PC).
    bool groupDragNavigate = false;

    // Quick-access pin drag: pinned folders reorder inside the section.
    bool pinDragPending = false;
    int workspacePaneDragParent = -1;
    int workspacePaneDragFrom = -1;
    bool pinDragActive = false;
    POINT pinDragStartPt{};
    std::wstring pinDragPath;
    std::wstring pinDragKey;             // quick-access layout key of the dragged row
    std::shared_ptr<SidebarKnownFolderOpen> sidebarKnownFolderOpen;
    int pinDragRun = -1;                 // slot.run of the dragged row (highlight)
    int pinDragToIndex = -1;             // target position among the pins
    float pinGapLineY = 0.0f;
    bool pinGapVisible = false;

    // Staging tray card stack: per-card animation state keyed by item path.
    // TickTrayDeck advances it on the 16 ms UI timer; the renderer receives
    // the current pose through WindowViewModel::tray_deck (TrayStackGeometry
    // maps it to pixels for both drawing and hit testing).
    enum class TrayMotion : uint8_t { None, ThrowOut, ThrowBack, Spring };
    enum class TrayExit : uint8_t { Fade, Tumble, Return };
    struct TrayCardAnim {
        std::wstring name;      // cached so exiting ghosts can still draw
        std::wstring folder;
        DWORD attrs = 0;
        bool is_dir = false;
        bool missing = false;
        bool cut = false;
        uint64_t size = 0;
        bool ghost = false;     // left the stack window, playing its exit
        TrayExit exit = TrayExit::Fade;
        ULONGLONG exit_started = 0;
        ULONGLONG exit_delay = 0;   // ms, staggered clear
        float exit_opacity = 1.0f;
        float depth = 0.0f;     // eases toward the window index (0 = top)
        float hover = 0.0f;     // 0..1 top-card lift + close badge
        float appear = 1.0f;    // 0 = dropping in, eases to 1
        float opacity = 1.0f;
        float fly = 0.0f;       // card widths
        float dx = 0.0f;        // DIPs
        float dy = 0.0f;
        float angle = 0.0f;     // degrees
        float shrink = 1.0f;
        TrayMotion motion = TrayMotion::None;
        ULONGLONG motion_started = 0;
        float from_fly = 0.0f, from_dx = 0.0f, from_dy = 0.0f, from_angle = 0.0f;
        float to_fly = 0.0f, to_dy = 0.0f, to_angle = 0.0f;
    };
    struct TrayPuff {
        ULONGLONG start = 0;
        float angle = 0.0f;
        float dist = 0.0f;
        float size = 1.0f;
    };
    struct TrayExitHint {
        TrayExit exit = TrayExit::Tumble;
        ULONGLONG delay = 0;
    };
    // Press-and-hold on the top card: follow the pointer, fling to the back.
    struct TrayDrag {
        bool pending = false;   // button down on the top card, not moved yet
        bool active = false;    // moved past the slop: card follows the pointer
        std::wstring path;
        int x0 = 0, y0 = 0;
        int last_x = 0;
        ULONGLONG last_t = 0;
        float vx = 0.0f;        // DIP/ms, smoothed
        float dx = 0.0f;        // DIPs
        float dy = 0.0f;
    };
    std::unordered_map<std::wstring, TrayCardAnim> trayCards;
    std::vector<TrayPuff> trayPuffs;
    std::unordered_map<std::wstring, TrayExitHint> trayExitHints; // consumed by the next tick
    TrayDrag trayDrag;
    std::wstring trayRaisePath; // stepping back: this card drops in on top
    float trayOpen = 0.0f;      // eased drag-over highlight
    float traySpread = 0.0f;    // eased stack fan-out while hovered
    // The tray's motion runs on ui::motion::NowMs (QueryPerformanceCounter):
    // GetTickCount64 moves in 15.6 ms steps, so display-rate frames got no
    // progress or a double step. Every tray timestamp below uses that clock.
    ULONGLONG trayLastTick = 0;
    // The tray is moving and the frame pump paints it once per display frame
    // (Render advances it); the UI timer only notices that motion starts.
    bool trayAnimating = false;
    int trayDeckOffset = 0;     // cyclic index of the top card (newest-first order)
    int trayWheelAccum = 0;     // sub-notch wheel delta accumulator
    size_t trayDeckLastTotal = 0; // collect detection (stack resets to newest)

    // Staging tray shelf: strip / drop / shelf
    // layers, sprung panel height, live copy-move mode. TickTrayShelf
    // advances it; BuildVm copies it into vm.tray_deck.
    struct TrayShelfAnim {
        int stage = 0;               // ui::TrayStage shown
        int prev_stage = -1;         // layer fading out
        ULONGLONG swap_at = 0;       // layer swap start
        float height = 40.0f;        // panel height, DIPs (spring)
        float velocity = 0.0f;       // DIPs / s
        float drop_from = 0.0f;      // height when the drop layer opened
        bool initialized = false;
        float mode_t = 0.0f;         // copy (0) -> move (1) colour blend
        bool last_move = false;
        ULONGLONG label_at = 0;      // main label rise-in after a mode flip
        float fan_spread = 0.0f;
        ULONGLONG bump_at = 0;       // count bump after a collect
        int last_total = -1;
        std::wstring flash_path;     // 送到 chip that just received items
        ULONGLONG flash_at = 0;
        // Same-name probe against the current folder (cached, re-probed
        // when the folder or the tray changes, at most every 1.5 s).
        std::wstring conflict_dir;
        uint64_t conflict_sig = 0;
        ULONGLONG conflict_at = 0;
        int conflicts = 0;
        std::vector<uint64_t> conflict_ids;  // items behind conflicts (open view subsets)
        // "已暂存" row pills: hashes of every staged path.
        uint64_t staged_sig = 0;
        std::shared_ptr<const std::unordered_set<uint64_t>> staged;
    } trayShelf;
    bool trayMoveMode = false;       // tray-wide release mode; staging as move sets it
    bool dragFilesOver = false;      // an OLE file drag is over this window (drop layer)
    bool dropTrayMove = false;       // drop layer: the 移动暂存 half is active
    int dropTrayShelf = 0;           // drop layer chip under the cursor: 0 none, 2 ＋ 新架, >=10 shelf index
    struct TrayReleaseNote {
        uint64_t copy_task = 0;
        uint64_t move_task = 0;
        size_t copied = 0;
        size_t moved = 0;
        uint64_t undo_group = 0;
        std::wstring dest;
    };
    std::vector<TrayReleaseNote> trayReleases;
    // Ctrl+C / Ctrl+X inside Pulse only write the system clipboard; the shelf
    // then offers to stage that copy (剪贴板 N 项 · 收入). The offer is gone
    // once anything else changes the clipboard.
    struct TrayClipOffer {
        std::vector<std::wstring> paths;
        bool move = false;
        DWORD seq = 0;               // GetClipboardSequenceNumber after the write
        ULONGLONG at = 0;            // pop-in start
    } trayClip;
    // Expanded tray (⌃ on the shelf): every item grouped by source folder, a
    // type filter, check boxes that narrow the release, a two-file compare.
    struct TrayOpenView {
        bool open = false;
        ULONGLONG opened_at = 0;     // row stagger (60 + 40·i ms)
        int filter = 0;              // 0 all, 1 images, 2 documents, 3 other
        std::vector<uint64_t> checked;  // item ids, check order
        float scroll = 0.0f;         // list offset, DIPs
        bool compare = false;        // compare card beside the sidebar
        ULONGLONG compare_at = 0;
        std::vector<uint64_t> removing;  // Del: rows sliding out (320 ms)
        ULONGLONG remove_at = 0;
    } trayView;
    std::wstring trayReleaseOpen;    // folder the release snack's 打开 opens
    uint64_t trayReleaseUndoGroup = 0;
    uint64_t trayClearedShelf = 0;
    std::vector<app::TrayBatch> trayClearedBatches;
    struct TrayZipJob {
        uint64_t id = 0;             // zipJobs id while the shelf ring spins
        std::shared_ptr<std::atomic<float>> progress;
    } trayZip;

    // Right details panel (view-menu toggle, session-persisted).
    bool showDetailsPanel = false;
    float detailsPanelWidth = 340.0f;
    bool detailsPanelResizing = false;
    float detailsScroll = 0.0f;
    bool detailsPreviewOnly = false;
    // Preview generation on/off: off skips the preview child process entirely,
    // so no decode work happens for the selection at all.
    bool detailsPreviewEnabled = true;
    float detailsPreviewExpansion = 0.0f;
    float detailsPreviewExpansionFrom = 0.0f;
    ULONGLONG detailsPreviewFoldStart = 0;
    // Collapsible sections: bit 0基本信息 1属性 2标签 3安全 4其他; 安全/其他 default collapsed.
    uint32_t detailsCollapsedMask = (1u << 1) | (1u << 3) | (1u << 4);
    // Per-selection probe cache (file times + star state), keyed by path.
    std::wstring detailsSelPath;
    bool detailsSelValid = false;
    FILETIME detailsCreated{}, detailsModified{}, detailsAccessed{};
    bool detailsStarred = false;
    std::wstring detailsTypeName; // shell type name (SHGFI_TYPENAME)
    // Async security/volume meta for the 安全/其他 sections (WM_DETAILS_META).
    std::wstring detailsMetaPath;
    std::wstring detailsOwner, detailsPermissions;
    std::wstring detailsDrive, detailsFileSystem, detailsFreeSpace;
    // Folder size walk (background; cancelled and restarted on selection change).
    std::mutex detailsSizeMutex;
    std::condition_variable detailsSizeCv;
    std::thread detailsSizeThread;
    std::atomic<uint64_t> detailsSizeGeneration{0};
    bool detailsSizeStop = false;
    std::wstring detailsSizeRequested; // path being walked ("" = idle)
    struct DetailsSizeResult {
        std::wstring path;
        uint64_t size = 0, files = 0, dirs = 0;
        bool done = false;
        bool partial = false;
    } detailsSize;

    // One owner and one mutually exclusive phase for list pointer selection.
    app::ListSelectionGesture listSelection;
    app::Pane* blankClickPane = nullptr;
    app::Tab* blankClickTab = nullptr;
    uint64_t blankClickGeneration = 0;
    app::Pane* blankDoublePane = nullptr;
    app::Tab* blankDoubleTab = nullptr;
    uint64_t blankDoubleGeneration = 0;
    DWORD blankDoubleTime = 0;
    POINT blankDoublePoint{};
    bool blankDoublePending = false;

    // After a "new folder/file" op lands, select it and start renaming.

};

// Where process-level notifications go (multi-window M2): the hidden host
// window, or the state's own window when there is no host (tests, probes).
inline HWND ServiceWindow(const AppState& s) {
    return s.core.host.Hwnd() ? s.core.host.Hwnd() : s.hwnd;
}

// WM_SHELL_VERBS heap payload (posted by the registry enumeration thread).
struct ShellVerbsResult {
    std::wstring ext;
    std::vector<app::StaticVerb> verbs;
    uint32_t generation = 0;  // ContextMenuController::cache_generation() at request time
};

// WM_SHELL_VERB_SEED heap payload: the machine-wide verb cache, parsed on the
// seeding thread. Stale generations are dropped (a registry change re-seeds).
struct ShellVerbSeed {
    uint32_t generation = 0;
    std::unordered_map<std::wstring, std::vector<app::StaticVerb>> machine;
};

// WM_CTX_LAYOUT_SEED heap payload: the persistent menu layout, read and
// fingerprint-checked on the seeding thread.
struct CtxLayoutSeed {
    uint32_t generation = 0;  // ContextMenuController::cache_generation() at read time
    app::CtxLayoutMap layout;
};

struct ShellCtxItemsPayload {
    std::vector<ops::ShellMenuItem> items;
    bool partial = false;
    ops::ShellMenuAnswer answer;
};


// WM_DETAILS_META heap payload (posted by the details-panel probe thread).
// File times + SHGFI_TYPENAME + security/volume must stay off the UI thread —
// BuildVm / DBLCLK hit-test used to block on SHGetFileInfo before OpenWith.
struct DetailsMetaResult {
    std::wstring path;
    bool attrs_valid = false;
    FILETIME created{};
    FILETIME modified{};
    FILETIME accessed{};
    std::wstring type_name;
    app::DetailsMeta meta;
};

inline AppState* GetAppState(HWND hwnd) {
    return reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

inline bool InteractivePointerDragActive(const AppState& s) noexcept {
    return s.listSelection.BandActive() ||
           s.scrollbarDragging ||
           s.columnResizing ||
           s.columnHeaderDrag.active ||
           s.stripResizing ||
           s.stripHScrolling ||
           s.splitterDragging ||
           s.sidebarResizing ||
           s.detailsPanelResizing ||
           s.tabDragging ||
           s.paneSizeDragging ||
           s.trayDrag.active ||
           s.starDragActive ||
           s.groupDragActive ||
           s.pinDragActive ||
           s.dragGhost.on ||
           s.settings.slider_drag() >= 0 ||
           s.settings.menu_drag_live() ||
           (s.hwnd && GetCapture() == s.hwnd && (GetKeyState(VK_LBUTTON) & 0x8000) != 0);
}

inline void RequestInteractiveDragFrame(AppState& s, bool marquee_only = false) noexcept {
    s.interactiveDragDirty = true;
    if (!marquee_only) {
        s.uiDirty = true;
        s.interactiveDragMarqueeOnly = false;
    } else if (!s.uiDirty) {
        s.interactiveDragMarqueeOnly = true;
    }
    if (s.framePump.Running()) {
        s.framePump.Arm();
    } else if (s.hwnd) {
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
}

inline std::wstring ClipboardPath(const std::wstring& p) {
    return path::StripExtendedPathPrefix(p);
}

// The text "复制路径" writes: the visible path with the separator the user
// picked (设置 › 界面布局 › 复制路径分隔符).
inline std::wstring CopiedPathText(const app::AppPrefs& prefs, const std::wstring& p) {
    return path::FormatTextPath(
        p, static_cast<path::TextPathSeparator>(std::clamp(prefs.copy_path_separator, 0, 2)));
}

} // namespace pulse
