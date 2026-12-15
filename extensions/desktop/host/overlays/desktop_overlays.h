// desktop_overlays.h - On-demand premultiplied-alpha DirectComposition WS_POPUP overlay controller
// (0 MB idle swapchain!) hosting 1:1 4-state context menus + cascading #dsub submenu, Type-to-Search,
// Space Quick Look, Health/Beautify drawers, Tray/Rule/StickyNote popovers, F2 EDIT rename, & toasts.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dcomp.h>
#include <wrl/client.h>

#include "host/ai/desktop_ai_organizer.h"
#include "host/live/attention_log.h"
#include "host/live/dock_system_provider.h"
#include "host/live/system_power.h"
#include "host/model/cn_calendar.h"
#include "host/model/desktop_model.h"
#include "host/overlays/desktop_menu_policy.h"
#include "host/overlays/dock_app_drawer.h"
#include "host/overlays/ole_drag_drop.h"
#include "host/render/desktop_renderer.h"
#include "host/video/video_wallpaper_types.h"
#include "ipc/desktop_ipc.h"
#include "../../../../src/ui/fluent_menu.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::overlays {

enum class OverlayKind : uint8_t {
    None = 0,
    ContextMenu = 1,
    SearchPopup = 2,
    HealthDrawer = 4,
    BeautifyDrawer = 5,
    StagingTrayPopover = 6,
    GroupRulePopover = 7,
    ToastCapsule = 8,
    StickyNotePopover = 9,
    AiOrganizeDrawer = 10,
    WidgetGalleryDrawer = 11,
    InlineRename = 12,
    WidgetDetail = 13,    // the card a 天气 / 日历 / 系统 tile opens (widget_detail.cpp)
    DockSystemPanel = 14, // frosted glass panel for Dock .dk-sys (dock_system_panel.cpp)
    DockVolumeOsd = 15,   // 1.2s auto-dismiss floating Volume OSD pill on Dock wheel scroll
    DockAppDrawer = 16,   // Android-style categorized Applications Drawer (dock_app_drawer.cpp)
};

enum class DockPanelKind : uint8_t {
    None = 0,
    TrayOverflow = 1, // 4-col tray icon grid + pin dots + taskbar settings
    TrayAppMenu = 2,  // pinned tray icon right-click popover (open / unpin)
    Ime = 3,          // input method switcher + 中/英 toggle + language settings
    Wifi = 4,         // Wi-Fi toggle + SSID list + network settings
    Volume = 5,       // interactive draggable volume pill + mute + audio outputs + mixer
    Bluetooth = 6,    // BT radio + devices with battery % + add device
    Battery = 7,      // battery % + remaining time + 节能/平衡/性能 + power settings
    Clock = 8,        // lunar date + 7-col month calendar + notification center
    Power = 9,        // 锁定 / 睡眠 / 注销 / 重启 / 关机; the last three ask first with a countdown
};

// What a widget detail card shows: a snapshot the host refreshes while it is open.
struct WidgetDetailData {
    model::TileKind kind = model::TileKind::Weather;
    render::LiveTileRuntimeData::WeatherView weather;
    render::LiveTileRuntimeData::SystemView system;
    live::BatteryPowerSnapshot battery;
    std::wstring countdown_title;
    std::wstring countdown_date;
    std::vector<model::TodoItem> todos;
    std::wstring weather_city;
    std::vector<mount::DriveSpaceStats> drives;   // 磁盘
    bool analog_clock = true;                     // 时钟: the tile's face (the card's switch names the other)
};

enum class AiDrawerPhase : uint8_t {
    UnconfiguredGuide = 0,
    Loading = 1,
    PlanReady = 2,
    Completed = 3,
};

struct AiDrawerViewState {
    AiDrawerPhase phase = AiDrawerPhase::UnconfiguredGuide;
    ai::AiConnectionInfo connection{};
    ai::AiOrganizeStrategy strategy = ai::AiOrganizeStrategy::ArchiveClutter;
    std::wstring custom_instruction;
    std::string scope_group_id;
    std::wstring scope_group_title;
    std::wstring error_banner;
    ai::AiOrganizePlan plan{};
    bool pin_created_folders = true;
    size_t completed_moved_count = 0;
    size_t completed_folder_count = 0;
};

enum class ContextMenuTargetKind : uint8_t {
    BlankDesktop = 0,
    FileIcon = 1,
    GroupHeader = 2,
    LiveTile = 3,
    AppTileShortcut = 4,
    DockBar = 5,
};

struct ColorTagOption {
    std::wstring id;
    std::wstring name;
    uint32_t argb = 0;
};

struct ShellVerbEntry {
    uint32_t item_id = 0;
    bool enabled = true;
    bool separator_after = false;
    bool has_children = false;   // submenu header (not invokable)
    uint32_t depth = 0;          // preorder tree depth; 0 = top level
    std::wstring handler;        // registry handler name ("New" = Explorer's 新建)
    std::wstring verb;
    std::wstring label;
};

struct SearchHitEntry {
    std::wstring path;
    std::wstring name;
    uint64_t size_bytes = 0;
    bool is_folder = false;
    bool from_local_desktop = false;
    std::wstring location_badge; // e.g. L"进行中", L"桌面", or parent folder path
};

struct GroupMenuBrief {
    std::string id;
    std::wstring title;
    wchar_t icon_glyph = L'\xE8B7';
};

struct ContextMenuSpec {
    ContextMenuTargetKind target_kind = ContextMenuTargetKind::BlankDesktop;
    bool ai_organize_enabled = true;
    POINT screen_anchor{0, 0};
    std::wstring target_path;
    std::wstring target_name;
    bool target_is_folder = false;
    size_t selected_count = 1;
    bool item_in_tray = false;
    std::string current_group_id;

    std::string target_group_id;
    bool group_collapsed = false;
    bool group_tabbed = false;
    model::GroupViewMode group_view_mode = model::GroupViewMode::Icons;
    bool group_focus_visible = false;
    bool group_locked = false;
    bool group_filtered = false;               // 筛选 is active: offer 清除筛选
    int group_cols = 4;
    model::CardMaterial group_material = model::CardMaterial::FollowHost;
    model::GroupSortBy group_sort = model::GroupSortBy::ModifiedTime;
    std::wstring group_mapped_folder_path;
    std::wstring group_single_subfolder_path;
    std::wstring group_single_subfolder_name;
    bool current_group_can_map_folder = false;
    bool target_folder_already_mapped = false;

    std::string target_tile_id;
    model::TileKind tile_kind = model::TileKind::PinnedFolder;
    model::TileSize tile_size{2, 2};
    bool tile_live_content = true;
    bool tile_analog_clock = true;
    model::CardMaterial tile_material = model::CardMaterial::FollowHost;
    model::TileLook tile_look;
    std::vector<std::wstring> tile_stack_names;   // a stack's widgets, in order (empty: not a stack)
    int tile_stack_index = 0;
    bool tile_smart_rotate = true;
    int tile_photo_interval_s = 10;               // 照片 tile: its slideshow interval (0 = manual)
    bool tile_photo_shuffle = false;
    bool tile_photo_custom_folder = false;        // a folder of its own rather than the Pictures library
    int tile_note_color = 0;                      // 便笺 tile: its paper colour
    bool tile_edit_mode = false;                  // 编辑磁贴区 is on
    bool tile_has_photos = false;                 // a 照片 tile exists to borrow pictures from
    bool item_in_apps_tile = false;               // FileIcon: the shortcut sits in the 应用 tile
    std::vector<std::pair<model::TileKind, bool>> widget_catalog;  // BlankDesktop: kind, already on the board

    std::wstring current_tag_id;
    std::vector<ColorTagOption> tag_palette;
    std::vector<GroupMenuBrief> groups_list;
    std::wstring undo_label;
    size_t health_issue_count = 0;
    std::wstring current_weather_city;
    bool recycle_bin_empty = true;
    std::string initial_open_submenu_id;

    // DockBar context menu metadata (matching WacOS dock.cpp & liquid_dock.cpp).
    int dock_item_index = -1;
    std::wstring dock_item_key;
    std::wstring dock_item_aumid;
    uint8_t dock_item_kind = 0; // render::DockBarItemKind
    bool dock_item_pinned = false;
    bool dock_item_running = false;
    bool dock_item_minimized = false;
    bool dock_item_has_visible_window = false;
    uint64_t dock_active_hwnd = 0;
    std::vector<std::pair<uint64_t, std::wstring>> dock_item_windows;
    std::vector<std::pair<std::wstring, std::wstring>> dock_recent_downloads;
    // DockBar, App: the app's jump list as the taskbar shows it (已固定, 最近使用, the app's own categories, 任务),
    // each row carrying what the host starts for it.
    struct DockJumpRow {
        std::wstring label;
        std::wstring program;   // empty: open `target`
        std::wstring args;
        std::wstring work_dir;
        std::wstring target;
        wchar_t glyph = 0;
        bool folder = false;
    };
    struct DockJumpSection {
        std::wstring title;
        std::vector<DockJumpRow> rows;
    };
    std::vector<DockJumpSection> dock_jump_sections;
    bool dock_item_can_run_as = false;      // 以管理员身份运行: a local program or shortcut outside WindowsApps
    bool dock_item_has_properties = false;  // 属性: a local launch path
    int dock_item_window_count = 0;         // its open windows: 关闭窗口 / 关闭所有窗口（N）
    bool dock_item_can_force_quit = false;  // 强制退出: a running app that is not a shared Windows host
    int dock_item_force_helpers = 0;        // the background helpers from its folder that end with it
    // 稍后提醒 / 免打扰 on a Dock app: it is asking for attention now; muted until this time ("16:30").
    bool dock_item_attention = false;
    std::wstring dock_item_muted_until;

    // BlankDesktop 布局快照: snapshot file name and its menu label, newest first.
    std::vector<std::pair<std::wstring, std::wstring>> layout_snapshots;
    bool quick_access_hotkey = false;
    bool quick_hotkey_conflict = false;
    std::vector<std::wstring> project_names;
    std::vector<std::wstring> layout_names;
    std::wstring active_profile;
    bool remember_layout = false;
};

struct OverlayCallbacks {
    std::function<void(const std::string& command_id, const ContextMenuSpec& spec)> on_menu_command;
    std::function<void(uint64_t shell_session_id, uint32_t item_id, const std::wstring& verb)> on_invoke_shell_verb;
    std::function<void(uint64_t shell_session_id)> on_close_shell_session;
    std::function<void(POINT anchor_screen_px)> on_prepare_menu_underlay;

    std::function<void(const std::wstring& query)> on_search_query_changed;
    std::function<void(const std::wstring& path)> on_open_path;
    std::function<void(const std::wstring& query)> on_open_search_in_pulse;


    std::function<void(bool archive_instead_of_recycle, const std::vector<std::wstring>& paths)> on_execute_health_action;
    std::function<void()> on_undo_requested;
    std::function<void(const model::BeautifySettings& updated)> on_beautify_changed;
    std::function<void(const model::BeautifySettings& updated, bool dragging)> on_beautify_live_changed;
    std::function<void(model::TileKind widget_kind)> on_toggle_widget_tile;
    std::function<void(model::TileKind kind, model::TileSize size, std::optional<model::PointI> preferred_cell)> on_add_widget_tile;
    std::function<void(std::optional<model::TileKind> initial_kind)> on_request_open_widget_gallery;

    std::function<void(uint64_t tray_item_id)> on_tray_remove_item;
    std::function<void()> on_tray_clear;
    std::function<void()> on_tray_release_to_desktop;
    std::function<void()> on_tray_open_in_pulse;

    std::function<void(const std::string& group_id, const model::GroupRule& updated_rule)> on_group_rule_changed;
    std::function<void(const std::string& tile_id, const std::wstring& updated_note)> on_sticky_note_changed;

    // AI Smart Organize Drawer callbacks
    std::function<void()> on_ai_open_assistant_settings;
    std::function<void(ai::AiOrganizeStrategy strategy,
                       const std::wstring& custom_instruction,
                       bool force_local_fallback)> on_ai_request_plan;
    std::function<void()> on_ai_cancel;
    std::function<void(const ai::AiOrganizePlan& plan, bool pin_created_folders)> on_ai_execute_archive;
    std::function<void(const ai::AiOrganizePlan& plan)> on_ai_apply_virtual_groups;
    std::function<void()> on_ai_open_desktop_in_pulse;

    // Dock .dk-sys glass panel action callbacks (dock_system_panel.cpp)
    std::function<void(const std::string& action_id)> on_dock_panel_action;
    std::function<void(int new_volume_pct, bool dragging)> on_dock_volume_changed;

    // Dock Applications Drawer callbacks (dock_app_drawer.cpp)
    std::function<void(const model::AppDrawerRawItem& app, bool run_as_admin)> on_app_drawer_launch;
    std::function<void(const model::AppDrawerRawItem& app)> on_app_drawer_open_location;
    std::function<void(const model::AppDrawerRawItem& app)> on_app_drawer_properties;
    std::function<bool(const model::AppDrawerRawItem& app)> on_app_drawer_is_pinned_to_dock;
    // Optional: true while the app has a running window (best-match card shows "正在运行").
    std::function<bool(const model::AppDrawerRawItem& app)> on_app_drawer_is_running;
    std::function<void(const model::AppDrawerRawItem& app, bool pin)> on_app_drawer_toggle_dock_pin;
    std::function<void(const model::AppDrawerState& state)> on_app_drawer_state_changed;
    std::function<void()> on_app_drawer_request_refresh;

    // Video live wallpaper actions from the redesigned tabbed BeautifyDrawer
    std::function<void(const std::wstring& video_path)> on_set_video_wallpaper;
    std::function<void()> on_pick_video_wallpaper;
    std::function<void()> on_toggle_video_pause;
    std::function<void(video::VideoFillMode mode)> on_set_video_fill_mode;
    std::function<void()> on_cancel_video_optimize;
    std::function<void()> on_confirm_heavy_video_optimize;
    std::function<void(const std::wstring& store_uri)> on_open_codec_store;
    std::function<void()> on_enable_icon_takeover;

    std::function<void()> on_overlay_dismissed;
    // 添加小组件: the selected widget drawn by the desktop renderer itself (premultiplied BGRA, DIP-sized).
    std::function<bool(model::TileKind kind, model::TileSize size, std::vector<uint8_t>& bgra, uint32_t& w,
                       uint32_t& h)> on_render_widget_preview;
};

class DesktopOverlayController {
public:
    static constexpr int kShadowMargin = 14;

    DesktopOverlayController();
    ~DesktopOverlayController();
    DesktopOverlayController(const DesktopOverlayController&) = delete;
    DesktopOverlayController& operator=(const DesktopOverlayController&) = delete;

    bool Initialize(OverlayCallbacks callbacks);
    void Shutdown() noexcept;

    void SetHostMaterial(model::CardMaterial material) noexcept { host_material_ = material; }

    void SetAppearance(bool dark_mode, uint32_t accent_argb) noexcept {
        dark_mode_ = dark_mode;
        accent_argb_ = accent_argb;
    }

    void SetBeautifySettings(const model::BeautifySettings& settings) noexcept {
        beautify_settings_ = settings;
    }

    void SetDockPanelLightInk(bool light_ink) noexcept {
        dock_panel_light_ink_ = light_ink;
    }

    void SetTagPalette(std::vector<ColorTagOption> palette) {
        rule_tag_palette_ = std::move(palette);
    }

    // Overlays are laid out in DIPs (screen DIPs for positions); windows, swap chains and input use pixels.
    void SetDipScale(float scale) noexcept { scale_ = scale > 0.0f ? scale : 1.0f; }
    void SetBackdropSource(const render::WallpaperBackdrop* backdrop,
                           ID2D1DeviceContext* owner_dc) noexcept {
        backdrop_ = backdrop;
        backdrop_owner_dc_ = owner_dc;
    }
    // Zero-copy shared GPU live video wallpaper source (same shared UI-thread ID2D1Device).
    // Drives both Liquid Glass overlay refraction AND BeautifyDrawer's 16:9 live preview!
    void SetLiveWallpaperSource(const render::LiveWallpaperSource* live,
                                ID2D1Device* owner_d2d_device) noexcept {
        live_wallpaper_ = live;
        live_wallpaper_owner_dev_ = owner_d2d_device;
    }
    bool NeedsLiveVideoFrame() const noexcept;
    void OnLiveVideoFrameArrived(bool force = false);

    // Dismisses popups and releases overlay surfaces. The shared menu device is
    // retained with a 1x1 target for bounded warm reuse; menu bitmaps are released.
    void Dismiss() noexcept;
    void TrimIdleResources() noexcept;
    bool HasCachedMenuDevice() const noexcept { return shared_menu_compositor_ != nullptr; }

    OverlayKind ActiveKind() const noexcept { return active_kind_; }
    bool IsOpen() const noexcept { return active_kind_ != OverlayKind::None; }
    bool IsAiOrganizeUiOpen() const noexcept {
        return active_kind_ == OverlayKind::AiOrganizeDrawer ||
               (active_kind_ == OverlayKind::ContextMenu && menu_spec_.ai_organize_enabled &&
                (menu_spec_.target_kind == ContextMenuTargetKind::BlankDesktop ||
                 menu_spec_.target_kind == ContextMenuTargetKind::GroupHeader));
    }
    bool IsSideDrawerOpen() const noexcept {
        return active_kind_ == OverlayKind::HealthDrawer ||
               active_kind_ == OverlayKind::BeautifyDrawer ||
               active_kind_ == OverlayKind::AiOrganizeDrawer;
    }
    bool HasActiveSwapChain() const noexcept { return swap_chain_ != nullptr || sub_swap_chain_ != nullptr; }
    bool IsUsingDirectComposition() const noexcept { return using_dcomp_; }
    bool IsDraggingBeautifySlider() const noexcept { return !dragging_beautify_slider_.empty(); }
    HWND OverlayHwnd() const noexcept { return hwnd_; }

    // Composites the active overlay (and any open cascading #dsub submenu) onto an external D2D target
    // for 1:1 --render-snapshots PNG export.
    void CompositeOnto(ID2D1DeviceContext* dc, int origin_x = 0, int origin_y = 0);

    // 1. 4-State Context Menu + cascading #dsub submenu + async system Shell verbs.
    bool OpenContextMenu(const ContextMenuSpec& spec, const model::BeautifySettings& settings);
    bool SaveContextMenuSnapshot(const wchar_t* path, const ContextMenuSpec& spec,
                                 const model::BeautifySettings& settings, bool dark);
    void SetAsyncShellVerbs(uint64_t session_id, std::vector<ShellVerbEntry> verbs);
    // Cache-only reply (start-up prewarm): remembered for the next menu of this kind, session closed.
    void CacheShellVerbs(const std::string& kind_key, std::vector<ShellVerbEntry> verbs);
    static std::string ShellCacheKey(const ContextMenuSpec& spec);

    // 2. Type-to-Search Popup.
    bool OpenSearchPopup(const RECT& work_area, const std::wstring& initial_query,
                         std::vector<SearchHitEntry> local_hits);
    void AppendSearchChar(wchar_t ch);
    void UpdateLocalSearchHits(std::vector<SearchHitEntry> local_hits);
    void UpdateRemoteSearchHits(std::vector<SearchHitEntry> remote_hits);
    const std::wstring& CurrentSearchQuery() const noexcept { return search_query_; }

    // 4. Side Drawers (Health Check, Beautify Desktop, & AI Smart Organize).
    bool OpenHealthDrawer(const RECT& work_area, const model::HealthReport& report,
                          size_t total_desktop_items = 0);
    bool OpenBeautifyDrawer(const RECT& work_area, const model::BeautifySettings& settings,
                            const std::unordered_set<uint8_t>& active_widget_kinds = {});
    enum class BeautifyTab : uint8_t { Wall = 0, Fx = 1, Desk = 2, Dock = 3 };
    void SetBeautifyVideoState(const video::VideoWallpaperUiState& state, bool rerender = true);
    void UpdateBeautifyVideoLiveFrame(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride);
    void SetBeautifyTab(BeautifyTab tab, bool rerender = true);
    void SetDeactivateSuppressed(bool suppressed) noexcept { beautify_suppress_deactivate_ = suppressed; }
    void SetBeautifyDropHover(bool hover, const std::wstring& filename = {});
    bool OpenWidgetGalleryDrawer(const RECT& work_area,
                                 int tile_board_screen_left,
                                 int tile_board_screen_top,
                                 std::span<const model::DesktopTile> current_tiles,
                                 std::optional<model::TileKind> initial_kind = std::nullopt,
                                 std::optional<model::PointI> target_cell = std::nullopt);
    void UpdateWidgetGalleryTiles(std::span<const model::DesktopTile> current_tiles);
    // The detail card beside a widget tile; Update refreshes it in place while it shows that kind.
    // UI-thread only. No swap chain, visible window, activation or sampling.
    bool PrepareWidgetResources();
    bool OpenWidgetDetail(const RECT& anchor_screen_rc, const std::string& tile_id, WidgetDetailData data);
    void UpdateWidgetDetail(WidgetDetailData data);
    bool WidgetDetailShows(model::TileKind kind) const noexcept {
        return active_kind_ == OverlayKind::WidgetDetail && detail_.kind == kind;
    }
    // As clicking a size in the drawer's 大小 control (snapshots use it).
    void SelectGallerySize(model::TileSize size) { gallery_selected_size_ = size; Render(); }
    bool OpenAiOrganizeDrawer(const RECT& work_area, const AiDrawerViewState& state);
    void UpdateAiOrganizeDrawer(const AiDrawerViewState& state);
    const AiDrawerViewState& CurrentAiDrawerState() const noexcept { return ai_state_; }

    // 5. Popovers, On-Demand F2 Inline Rename EDIT, and Bottom Capsule Toast.
    bool OpenStagingTrayPopover(const RECT& anchor_screen_rc,
                                std::vector<render::TrayViewEntry> entries,
                                uint64_t total_bytes);
    bool OpenGroupRulePopover(const RECT& anchor_screen_rc, const model::DesktopGroup& group);
    bool OpenStickyNotePopover(const RECT& anchor_screen_rc, const std::string& tile_id,
                               const std::wstring& note_body);

    bool BeginInlineRename(HWND parent_hwnd, const model::RectI& target_rect,
                           const std::wstring& initial_text, bool multiline,
                           std::function<void(const std::wstring& committed_text)> on_commit,
                           int select_end_char = -1,
                           bool allow_empty = false,
                           const std::wstring& cue = {});
    // For the inline edit just begun: every change as it is typed, and Esc (or any end without Enter).
    void SetInlineEditLiveHandlers(std::function<void(const std::wstring& text)> on_change,
                                   std::function<void()> on_cancel);
    void CancelInlineRename(bool commit) noexcept;
    bool IsInlineRenaming() const noexcept {
        return active_kind_ == OverlayKind::InlineRename ||
               (active_kind_ == OverlayKind::AiOrganizeDrawer && popup_edit_hwnd_ != nullptr);
    }

    bool ShowToast(const RECT& work_area, const std::wstring& message,
                   const std::wstring& action_label = {},
                   std::function<void()> on_action = {},
                   uint32_t duration_ms = 5000);

    // 6. Dock .dk-sys Frosted Glass System Panels & Volume Wheel OSD (dock_system_panel.cpp)
    bool OpenDockSystemPanel(const RECT& work_area,
                             const RECT& anchor_screen_rc,
                             uint8_t dock_position,
                             DockPanelKind kind,
                             const live::DockSystemSnapshot& snap,
                             int tray_app_index = -1,
                             uint8_t week_start = 1,
                             uint8_t battery_low_pct = 20,
                             const std::vector<model::TodoItem>& todos = {});
    void UpdateDockSystemPanel(const live::DockSystemSnapshot& snap);
    // The 日历 panel's 通知 (who asked for attention) and whether 专注模式 is on; redraws an open 日历 panel.
    void SetDockNotices(std::vector<live::DockNotice> notices, bool focus_mode);
    void SetDockNoticeAccess(bool need_access);  // 通知: how to let Pulse read what the notifications say
    // Snapshots: pin "now" for the rows' times (0 = the real clock).
    void SetDockPanelClockForTest(int64_t unix_ms) noexcept { dock_panel_now_unix_ms_ = unix_ms; }
    // Tray apps asking for attention (DockTrayApp::key): the ⌃ panel lists them first with a red dot.
    void SetDockPanelAttention(std::vector<std::wstring> tray_keys);
    bool ShowDockVolumeOsd(const RECT& work_area,
                           const RECT& anchor_screen_rc,
                           uint8_t dock_position,
                           int volume_pct,
                           bool muted,
                           uint32_t duration_ms = 1200);
    bool SaveDockPanelSnapshot(const wchar_t* path,
                               DockPanelKind kind,
                               const live::DockSystemSnapshot& snap,
                               bool dark,
                               uint8_t week_start = 1,
                               uint8_t battery_low_pct = 20,
                               std::optional<live::SystemPowerAction> power_confirm = std::nullopt,
                               int cal_month_offset = 0,
                               model::CivilDate cal_selected = {});
    DockPanelKind ActiveDockPanelKind() const noexcept {
        return active_kind_ == OverlayKind::DockSystemPanel ? dock_panel_kind_ : DockPanelKind::None;
    }
    int ActiveDockPanelTrayIndex() const noexcept {
        return active_kind_ == OverlayKind::DockSystemPanel ? dock_panel_tray_index_ : -1;
    }

    // 7. Dock Applications Drawer (dock_app_drawer.cpp)
    void SetAppDrawerScanner(AppDrawerScanner* scanner) noexcept;
    void SetAppDrawerState(const model::AppDrawerState& state);
    const model::AppDrawerState& CurrentAppDrawerState() const noexcept;
    void SetAppDrawerApps(std::vector<model::AppDrawerRawItem> apps, bool scanning = false);
    bool OpenDockAppDrawer(const RECT& work_area,
                           const RECT& anchor_screen_rc,
                           uint8_t dock_position);
    bool WasAppDrawerRecentlyDismissed(uint64_t within_ms = 350) const noexcept;
    bool SaveAppDrawerSnapshot(const wchar_t* path,
                               const AppDrawerSnapshotOptions& opts,
                               const std::vector<model::AppDrawerRawItem>& apps,
                               const model::AppDrawerState& state,
                               const std::unordered_map<std::wstring, DecodedAppIcon>* synthetic_icons = nullptr);
    int TrackOverlayFluentMenu(POINT screen_pt, std::vector<ui::FluentMenuItem> items);

private:
    friend struct DesktopMenuPolicyTestPeer;
    friend struct DesktopBeautifyTestPeer;
    friend struct DesktopWidgetTextTestPeer;
    friend struct DesktopGroupMenuTestPeer;
    friend struct DesktopAppDrawerUiTestPeer;
    friend struct DesktopDockPowerTestPeer;
    struct MenuRow {
        std::string command_id;
        wchar_t icon_glyph = 0;
        std::wstring label;
        std::wstring right_badge;
        bool separator_after = false;
        bool enabled = true;
        bool checked = false;
        bool is_icon_bar = false;
        bool is_tag_row = false;
        bool is_header = false;  // a section title (a jump list's 最近使用 / 任务): small, grey, never clicked
        bool is_shell_verb = false;
        bool is_danger = false;
        bool is_accent_primary = false;
        uint32_t shell_item_id = 0;
        std::wstring shell_verb;
        uint32_t shell_depth = 0;
        std::vector<MenuRow> submenu_rows;
        struct ColorSwatch { std::string command_id; uint32_t argb = 0; bool checked = false; };
        std::vector<ColorSwatch> color_swatches;   // a row of colour dots (自定义磁贴 › 纯色)
        RECT bounds{}; // relative to card origin (0, 0)
    };

    struct ClickRegion {
        std::string action_id;
        RECT bounds{}; // relative to card origin (0, 0)
    };

    bool EnsureWindowCreated();
    bool EnsureRenderDevices();
    void ReleaseRenderDevices() noexcept;
    bool EnsureSwapChain(uint32_t win_w, uint32_t win_h);
    bool EnsureSubSwapChain(uint32_t win_w, uint32_t win_h);
    void DestroySubmenu() noexcept;
    void DestroySwapChain() noexcept;
    void RepositionAndShow(int card_screen_x, int card_screen_y, int card_w, int card_h, bool take_focus);
    void OpenSubmenuForRow(int row_idx);
    void Render();
    bool PresentOverlayFrame();
    void RenderSubmenu();

    std::vector<ui::FluentMenuItem> BuildSharedMenuItems();
    void TrackSharedMenu();
    bool EnsureSharedMenu();
    std::unique_ptr<ui::Compositor> shared_menu_compositor_;
    // Pulse's UI device: the shared menu's compositor lives on this hidden window, never on hwnd_, so the overlay
    // keeps hwnd_'s one DComp binding to itself; its device context also paints Pulse controls into the overlay.
    HWND ui_device_hwnd_ = nullptr;
    float ui_compositor_scale_ = 0.0f;
    ui::fluent::Painter ui_painter_;
    bool EnsureUiCompositor();
    // The drawer's 大小 control, drawn with Pulse's own segmented control after the frame (PaintPulseControls).
    struct PulseSegment { D2D1_RECT_F rect{}; std::wstring text; bool selected = false; bool hovered = false; };
    // Every overlay button is Pulse's own (fluent::Painter::DrawButton), painted after the frame like the
    // segmented control. PulseButton records one and its click region; offline snapshots get a fluent look-alike.
    struct PulseButtonRecord { D2D1_RECT_F rect{}; std::wstring text; bool primary = false; bool hovered = false; bool enabled = true; };
    std::vector<PulseButtonRecord> pulse_buttons_;
    void PulseButton(ID2D1DeviceContext* dc, float ox, float oy, const D2D1_RECT_F& card_rect, const std::wstring& text,
                     const std::string& action, bool primary, bool enabled = true);
    int detail_sel_year_ = 0, detail_sel_month_ = 0, detail_sel_day_ = 0;   // the calendar card's chosen day
    std::vector<PulseSegment> gallery_segments_;
    D2D1_RECT_F gallery_segment_track_{};
    void PaintPulseControls();
    bool AttachHostedPopupEdit(const D2D1_RECT_F& card_dip_rect, const std::wstring& initial_text,
                               const std::wstring& cue_text, bool multiline, bool use_13px,
                               int select_start = -1, int select_end = -1, uint32_t max_chars = 1024);
    void PlaceHostedPopupEdit();
    void DestroyHostedPopupEdit() noexcept;
    std::wstring ReadHostedPopupEditText() const;
    D2D1_COLOR_F HostedPopupEditForeground() const noexcept;
    IDWriteTextFormat* HostedPopupEditFormat() const noexcept;
    void SyncHostedPopupEditChanged();
    void ShowPopupEditContextMenu(HWND edit_hwnd, POINT screen_pt);
    static LRESULT CALLBACK PopupEditSubclassProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
                                                  UINT_PTR subclass_id, DWORD_PTR ref_data) noexcept;
    std::unique_ptr<ui::FluentMenu> shared_menu_;
    uint64_t shared_menu_material_key_ = 0;
    const render::WallpaperBackdrop* shared_menu_source_ = nullptr;
    ID2D1DeviceContext* shared_menu_source_dc_ = nullptr;
    std::vector<MenuRow> shared_menu_commands_;
    bool shared_menu_tracking_ = false;
    uint32_t menu_generation_ = 0;

    void BuildMenuRows(const model::BeautifySettings& settings);
    model::CardMaterial EffectivePopupMaterial() const noexcept {
        return beautify_settings_.default_material == model::CardMaterial::FollowHost
            ? host_material_ : beautify_settings_.default_material;
    }
    void DrawPopupCardBackground(ID2D1DeviceContext* dc, const D2D1_RECT_F& card_rc,
                                 float radius, bool with_shadow, bool sticky_tint = false);
    void DrawPopupCardBorder(ID2D1DeviceContext* dc, const D2D1_RECT_F& card_rc,
                             float radius, bool sticky_tint = false);
    void DrawMainContent(ID2D1DeviceContext* dc, float ox, float oy, bool with_shadow);
    void DrawSubmenuContent(ID2D1DeviceContext* dc, float ox, float oy, bool with_shadow);

    void DrawMenuRowList(ID2D1DeviceContext* dc, float ox, float oy, float card_w,
                         const std::vector<MenuRow>& rows, int hot_row, int hot_icon_idx, int hot_tag_idx);
    void DrawSearchPopup(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawHealthDrawer(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawBeautifyDrawer(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawWidgetGalleryDrawer(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawAiOrganizeDrawer(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawTrayPopover(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawRulePopover(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawStickyNotePopover(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawToastCapsule(ID2D1DeviceContext* dc, float ox, float oy);

    void HandleLeftClick(int card_x, int card_y);
    void HandleSubmenuClick(int sub_card_x, int sub_card_y);
    void HandleMouseMove(int card_x, int card_y);
    void HandleSubmenuMouseMove(int sub_card_x, int sub_card_y);
    void HandleKeyDown(WPARAM vk);
    void HandleChar(wchar_t ch);

    ID2D1SolidColorBrush* Brush(ID2D1DeviceContext* dc, uint32_t argb, float opacity = 1.0f);
    float MeasureTextW(const std::wstring& text, IDWriteTextFormat* fmt, float max_w = 500.0f) const;

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;
    static LRESULT CALLBACK StaticSubWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT HandleWndProc(UINT msg, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT HandleSubWndProc(UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

    int ToPx(int dip) const noexcept { return static_cast<int>(dip * scale_ + (dip >= 0 ? 0.5f : -0.5f)); }
    int ToDip(int px) const noexcept { return static_cast<int>(px / scale_ + (px >= 0 ? 0.5f : -0.5f)); }

    float scale_ = 1.0f;
    OverlayCallbacks callbacks_;
    HWND hwnd_ = nullptr;
    HWND sub_hwnd_ = nullptr;
    OverlayKind active_kind_ = OverlayKind::None;
    bool using_dcomp_ = false;
    bool sub_using_dcomp_ = false;

    int card_screen_x_ = 0;
    int card_screen_y_ = 0;
    int card_w_ = 0;
    int card_h_ = 0;
    uint32_t win_w_ = 0;
    uint32_t win_h_ = 0;

    bool submenu_open_ = false;
    int open_submenu_parent_row_ = -1;
    int sub_screen_x_ = 0;
    int sub_screen_y_ = 0;
    int sub_card_w_ = 0;
    int sub_card_h_ = 0;
    uint32_t sub_win_w_ = 0;
    uint32_t sub_win_h_ = 0;

    bool dark_mode_ = true;
    uint32_t accent_argb_ = 0xFF4CC2FFu;
    const render::WallpaperBackdrop* backdrop_ = nullptr;
    ID2D1DeviceContext* backdrop_owner_dc_ = nullptr;
    const render::LiveWallpaperSource* live_wallpaper_ = nullptr;
    ID2D1Device* live_wallpaper_owner_dev_ = nullptr;
    uint64_t last_live_overlay_render_ms_ = 0;

    // Shared lightweight D3D11/D2D/DWrite factories; swapchains & DComp visuals are destroyed on Dismiss()!
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_device_;
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2d_factory_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2d_device_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2d_dc_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target_bitmap_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_device_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcomp_target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcomp_visual_;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> sub_swap_chain_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> sub_target_bitmap_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> sub_dcomp_target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> sub_dcomp_visual_;

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> popup_shadow_bitmap_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;

    render::DesktopTextRenderer detail_text_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_body_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_body_semi_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_title_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_stat_num_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_small_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_small_center_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_small_right_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_cal_num_;    // the 日历 panel's day numbers
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_cal_tiny_;   // its lunar line and 休 / 班 badges
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_mono_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_fluent_12_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_fluent_15_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_fluent_20_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_gallery_big_;

    // Context menu state
    ContextMenuSpec menu_spec_{};
    uint64_t shell_session_id_ = 0;
    std::vector<ShellVerbEntry> shell_verbs_;
    bool shell_verbs_cached_ = false;  // rows shown from the cache; their ids are not live yet
    std::string shell_cache_key_;
    std::unordered_map<std::string, std::vector<ShellVerbEntry>> shell_verb_cache_;
    // A cached system row clicked before the live reply: run the live row with the same place in the tree.
    std::wstring pending_shell_label_;
    uint32_t pending_shell_depth_ = 0;
    std::vector<MenuRow> menu_rows_;
    DesktopMenuPolicyCache menu_policy_;
    std::vector<MenuRow> submenu_rows_;
    int hovered_row_ = -1;
    int hovered_sub_row_ = -1;
    int hovered_icon_bar_idx_ = -1;
    int hovered_tag_idx_ = -1;

    // Search state
    RECT work_area_{0, 0, 1920, 1040};
    WidgetDetailData detail_;
    std::string detail_tile_id_;
    int detail_month_offset_ = 0;   // the calendar card's month, relative to this one
    bool HandleWidgetDetailAction(const std::string& act);
    void DrawWidgetDetail(ID2D1DeviceContext* dc, float ox, float oy);
    std::wstring search_query_;
    std::vector<SearchHitEntry> local_hits_;
    std::vector<SearchHitEntry> remote_hits_;
    int search_selected_idx_ = 0;

    // Quick Look state

    // Drawers & popovers state
    model::HealthReport health_report_{};
    size_t health_total_desktop_items_ = 0;
    bool health_completed_ = false;
    size_t health_cleaned_count_ = 0;
    uint64_t health_cleaned_bytes_ = 0;

    model::BeautifySettings beautify_settings_{};
    model::CardMaterial host_material_ = model::CardMaterial::MicaAlt;
    std::unordered_set<uint8_t> active_widget_kinds_;
    BeautifyTab beautify_tab_ = BeautifyTab::Wall;
    video::VideoWallpaperUiState beautify_video_{};
    bool beautify_drop_hover_ = false;
    std::wstring beautify_drop_filename_;
    bool beautify_suppress_deactivate_ = false;
    ID2D1DeviceContext* beautify_bmp_dc_ = nullptr;
    Microsoft::WRL::ComPtr<IWICImagingFactory> beautify_wic_;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> beautify_img_cache_;
    std::vector<uint8_t> beautify_live_bgra_;
    uint32_t beautify_live_w_ = 0;
    uint32_t beautify_live_h_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> beautify_live_bmp_;
    bool beautify_drop_registered_ = false;
    Microsoft::WRL::ComPtr<IDropTarget> beautify_drop_target_;
    ID2D1Bitmap* GetBeautifyCachedImage(ID2D1DeviceContext* dc, const std::wstring& path) noexcept;
    ID2D1Bitmap* GetBeautifySystemWallpaper(ID2D1DeviceContext* dc) noexcept;
    void AttachBeautifyDropTarget() noexcept;
    void DetachBeautifyDropTarget() noexcept;
    struct BeautifySliderTrack {
        std::string id;
        RECT bounds{};
    };
    float beautify_scroll_y_ = 0.0f;
    float beautify_max_scroll_y_ = 0.0f;
    std::vector<BeautifySliderTrack> beautify_sliders_;
    std::string dragging_beautify_slider_;
    bool ApplyBeautifySliderAtX(const std::string& id, int card_x) noexcept;
    void NotifyBeautifyChanged(bool dragging);

    AiDrawerViewState ai_state_{};
    float ai_scroll_y_ = 0.0f;
    float ai_max_scroll_y_ = 0.0f;

    std::vector<model::DesktopTile> gallery_tiles_;
    model::TileKind gallery_selected_kind_ = model::TileKind::Calendar;
    model::TileSize gallery_selected_size_{1, 1};
    // The last real preview (see on_render_widget_preview), refreshed when the pick changes or every second.
    std::vector<uint8_t> gallery_preview_px_;
    uint32_t gallery_preview_w_ = 0, gallery_preview_h_ = 0;
    uint64_t gallery_preview_key_ = 0, gallery_preview_ms_ = 0;
    std::optional<model::PointI> gallery_target_cell_;
    int gallery_board_left_ = 0;
    int gallery_board_top_ = 0;

    std::vector<render::TrayViewEntry> tray_entries_;
    uint64_t tray_total_bytes_ = 0;
    model::DesktopGroup rule_group_{};
    std::vector<ColorTagOption> rule_tag_palette_;
    std::string sticky_tile_id_;
    std::wstring sticky_note_text_;

    std::vector<ClickRegion> click_regions_;
    std::string hovered_action_id_;

    // Toast state
    std::wstring toast_message_;
    std::wstring toast_action_label_;
    std::function<void()> toast_on_action_;

    // Dock .dk-sys glass panel & Volume OSD state (dock_system_panel.cpp)
    DockPanelKind dock_panel_kind_ = DockPanelKind::None;
    live::DockSystemSnapshot dock_panel_snap_{};
    int dock_panel_tray_index_ = -1;
    uint8_t dock_panel_week_start_ = 1;
    uint8_t dock_panel_battery_low_pct_ = 20;
    std::vector<std::wstring> dock_panel_attention_keys_;
    std::vector<model::TodoItem> dock_panel_todos_;
    int dock_panel_month_offset_ = 0;
    // 日历 panel: the day picked in the grid ({} = today), the 通知 rows, 专注模式, and the clock the rows'
    // times are measured from (0 = now; snapshots pin it).
    model::CivilDate dock_cal_selected_{};
    std::vector<live::DockNotice> dock_panel_notices_;
    bool dock_panel_focus_ = false;
    bool dock_panel_notice_access_ = false;  // the toasts' text is off in 设置 › 隐私和安全性 › 通知
    int64_t dock_panel_now_unix_ms_ = 0;
    int ClockPanelHeight() const;
    bool dock_panel_light_ink_ = true;
    bool dock_panel_drew_live_glass_ = false;
    RECT dock_vol_track_{};
    bool dock_vol_dragging_ = false;
    // Volume panel 应用 rows: each slider's track (left..right, the row's height), and the one held.
    struct DockAppTrack {
        std::wstring key;
        RECT track{};
    };
    std::vector<DockAppTrack> dock_app_tracks_;
    std::wstring dock_app_drag_key_;
    RECT dock_app_drag_track_{};
    int dock_app_drag_sent_pct_ = -1;
    RECT dock_panel_anchor_{};       // where the open panel hangs from, to re-anchor it when it changes size
    uint8_t dock_panel_dock_pos_ = 0;
    bool ApplyDockAppTrackAtX(int card_x, bool dragging) noexcept;
    bool BeginDockAppTrackDrag(int card_x, int card_y) noexcept;
    bool EndDockAppTrackDrag() noexcept;
    int dock_osd_volume_pct_ = 50;
    bool dock_osd_muted_ = false;
    // ⏻ panel: the action waiting on its confirmation, when its countdown ends, and the rows shown.
    std::optional<live::SystemPowerAction> dock_power_confirm_;
    uint64_t dock_power_deadline_ms_ = 0;
    int dock_power_drawn_left_ = -1;  // the seconds last drawn; the 250 ms tick redraws only when they change
    bool dock_power_sleep_ = true;
    std::wstring dock_power_user_;
    void RunDockPowerAction(live::SystemPowerAction action);
    int DockPowerSecondsLeft() const noexcept;
    Microsoft::WRL::ComPtr<IWICImagingFactory> dock_tray_wic_;
    ID2D1DeviceContext* dock_tray_icon_dc_ = nullptr;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> dock_tray_icon_cache_;
    ID2D1Bitmap* GetOrLoadDockTrayIcon(ID2D1DeviceContext* dc, const std::wstring& exe_path, HWND hwnd) noexcept;
    bool ApplyDockVolumeTrackAtX(int card_x, bool dragging) noexcept;
    bool HandleDockPanelAction(const std::string& act);
    void DrawDockSystemPanel(ID2D1DeviceContext* dc, float ox, float oy);
    void DrawDockVolumeOsd(ID2D1DeviceContext* dc, float ox, float oy);

    // Dock Applications Drawer state & helpers (dock_app_drawer.cpp)
    AppDrawerRuntimeState app_drawer_{};
    void EnsureAppDrawerTextFormats();
    void RefreshAppDrawerQuery(bool reset_scroll = false, bool keep_selection = false);
    void RecomputeAppDrawerLayout();
    void AttachAppDrawerEditToSearch();
    void BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode mode,
                                          const std::string& target_cat_id = {},
                                          const std::wstring& pending_move_app_id = {});
    void CommitAppDrawerInlineCategoryEdit();
    void CancelAppDrawerInlineCategoryEdit();
    void DrawDockAppDrawer(ID2D1DeviceContext* dc, float ox, float oy);
    void HandleAppDrawerMouseMove(int card_x, int card_y);
    void HandleAppDrawerLeftDown(int card_x, int card_y);
    void HandleAppDrawerRightClick(int card_x, int card_y);
    void HandleAppDrawerContextMenuKey();
    void HandleAppDrawerMouseWheel(int delta, bool horizontal, int card_x, int card_y);
    bool HandleAppDrawerKeyDown(WPARAM vk, bool from_edit);
    void HandleAppDrawerChar(wchar_t ch);
    void SyncAppDrawerEditChanged(const std::wstring& current);
    void DrainAppDrawerReadyIcons();
    void QueueVisibleAppDrawerIcons();
    ID2D1Bitmap* GetOrUploadAppDrawerIcon(ID2D1DeviceContext* dc, const std::wstring& app_id);
    void ExecuteAppDrawerMenuCommand(int cmd, const model::AppDrawerItem* item,
                                     const std::vector<std::string>& move_cat_ids,
                                     const std::string& cat_id);
    void LaunchAppDrawerItem(const model::AppDrawerItem& item, bool run_as_admin);
    void EnsureAppDrawerSelectedVisible();
    void EnsureAppDrawerCategoryVisible(std::string_view cat_id);
    void NotifyAppDrawerStateChanged();
    void CopyTextToClipboard(const std::wstring& text);
    void SetAppDrawerStatusNotice(const std::wstring& text, uint64_t duration_ms = 2200);

    // Pulse hosted child EDIT (EditHost + LumaTextRenderer + FluentMenu context menu)
    HWND popup_edit_hwnd_ = nullptr;
    HFONT popup_edit_font_14_ = nullptr;
    HFONT popup_edit_font_13_ = nullptr;
    D2D1_RECT_F popup_edit_card_dip_{};
    std::wstring popup_edit_cue_;
    bool popup_edit_multiline_ = false;
    bool popup_edit_use_13px_ = false;
    bool popup_edit_composing_ = false;
    bool popup_edit_ignore_killfocus_ = false;
    bool edit_multiline_ = false;
    bool edit_allow_empty_ = false;
    int rename_stem_len_ = -1;
    std::function<void(const std::wstring&)> edit_on_commit_;
    std::function<void(const std::wstring&)> edit_on_change_;
    std::function<void()> edit_on_cancel_;
};

} // namespace pulse::desktop::overlays
