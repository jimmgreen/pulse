// liquid_dock_bar.h - Reference-faithful macOS 26 Tahoe Liquid Glass Dock bar
// ported from reference demo/liquid_dock.cpp:
// - Bottom-center floating auto-width Liquid Glass capsule (dynamically expands with hover wave)
// - Pinned apps (non-destructive references; never hides/deletes desktop icons)
// - Live unpinned running taskbar applications (stable insertion order across Z-order shifts)
// - Translucent vertical glass divider + Downloads + Desktop Widgets toggle + live Recycle Bin
// - Raised-cosine fisheye magnification, dynamic contact shadows, glowing active/running dots
// - Damped 3-hop parabolic launch bounce & floating dark frosted HUD tooltip pill
// - High-res SHIL_JUMBO icon extraction with tight non-transparent bounding-box auto-crop
//   + custom Apple-style Direct2D vector squircles (Widgets, Settings, Terminal, Calculator)
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "host/live/dock_system_provider.h"
#include "host/render/dock_icon_tile.h"
#include "../../../../src/ui/pulse_glass_style.h"
#include "host/model/desktop_model.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::render {

enum class DockSysSlotKind : uint8_t {
    None = 0,
    PinnedTrayApp = 1, // pinned tray icon inside .dk-sys
    TrayOverflow = 2,  // ⌃ tray overflow button
    Ime = 3,           // 中 / 英 IME toggle & layout picker
    Wifi = 4,          // Wi-Fi signal icon & panel
    Volume = 5,        // Volume icon (wheel ±2% + OSD; click panel)
    Bluetooth = 6,     // Bluetooth icon & panel
    Battery = 7,       // Battery icon & power mode (hidden on desktop PCs!)
    Clock = 8,         // HH:MM + M/D clock & calendar/notifications panel
    Focus = 9,         // 专注模式: attention is kept but shown quietly until the user ends it
    Power = 10,        // ⏻ lock / sleep / sign out / restart / shut down panel
};

struct DockSysSlotRect {
    DockSysSlotKind kind = DockSysSlotKind::None;
    int tray_index = -1; // index into sys_snap.tray_apps when kind == PinnedTrayApp
    D2D1_RECT_F rect{};  // desktop client DIP coordinates
    std::wstring tooltip;
    std::wstring order_key; // stable key in settings.dock_sys_order ("tray:<key>", "volume", "clock", ...)
    bool lifted = false;    // being dragged: follows the pointer, drawn above its neighbours
};

// Drag-to-reorder inside .dk-sys. The lifted slot follows the pointer along the Dock axis and the
// others slide apart to open its landing place; release stores the order in settings.dock_sys_order.
struct DockSysDragState {
    bool active = false;
    std::wstring order_key;
    float cursor_axis = 0.0f; // pointer along the Dock axis (x for a bottom Dock, y for a side Dock)
    float grab_offset = 0.0f; // pointer minus the slot's leading edge when it was picked up
};

enum class DockBarItemKind : uint8_t {
    App = 0,
    Folder = 1,
    WidgetsToggle = 2,
    Trash = 3,
    Divider = 4,
};

struct DockBarItem {
    DockBarItemKind kind = DockBarItemKind::App;
    std::wstring key;         // Normalized lowercase key (exe/path, "aumid:*", "ms-settings:", or "special:*")
    std::wstring launch_path; // Path or URI to launch (e.g. .exe, ms-settings:, shell:AppsFolder\<AUMID>)
    std::wstring aumid;       // Optional AppUserModelID for Store/MSIX/UWP matching and crisp icon loading
    std::wstring title;       // Friendly label shown in floating frosted tooltip
    bool pinned = false;
    bool running = false;
    bool active = false;
    int badge_count = 0;      // Parsed unread count from "(N)" window titles (WacOS dock.cpp)
    std::vector<HWND> windows;

    // Computed layout & physics state in desktop client DIP space
    float rest_cx = 0.0f;
    float rest_cy = 0.0f;
    float draw_cx = 0.0f;
    float draw_cy = 0.0f;
    float draw_size = 48.0f;
    float scale = 1.0f;
    float slot_factor = 1.0f; // 0..1 smooth slot expand/collapse transition (WacOS AppFactor)
    bool is_ghost = false;    // Transient shrinking ghost while slot closes after removal/exit
    double bounce_start_ms = -10000.0;
};

// A Dock icon or .dk-sys tray icon whose app asked for attention.
struct DockAttentionMark {
    std::wstring key;
    double since_ms = 0.0; // animation clock when the mark appeared; drives the short pulse
    bool quiet = false;    // tray icon of an app the Dock also shows: dot only, the Dock icon glows
    bool muted = false;    // 免打扰 on that app: a still grey dot, no ring, no glow, no bounce
    bool operator==(const DockAttentionMark&) const noexcept = default;
};

inline constexpr double kDockAttentionPulsePeriodMs = 1400.0;
inline constexpr int kDockAttentionPulseCount = 4;

// 0..1 breathing glow of an attention mark for its first kDockAttentionPulseCount periods; 0 after.
float DockAttentionPulse(double since_ms, double now_ms) noexcept;

// What the system media session plays, shown on its player's Dock icon: the cover art, a
// progress ring and a still equaliser mark under the icon.
struct DockNowPlaying {
    std::wstring item_key;   // DockBarItem::key of the player; empty when no Dock icon matched
    bool playing = false;
    double position_s = 0.0; // at sampled_ms on the animation clock
    double duration_s = 0.0; // 0: the player gives no timeline, so there is no progress ring
    double sampled_ms = 0.0;
    uint64_t cover_hash = 0; // 0: no cover art; the app icon stays
    std::shared_ptr<const std::vector<uint8_t>> cover; // encoded PNG / JPEG from the player
    // 0..1 through the track at `now_ms`; -1 without a timeline.
    float Progress(double now_ms) const noexcept;
};

// Browser downloads arriving in the Downloads folder, shown on the Dock's 下载 icon.
struct DockDownloads {
    int active = 0;             // files still being written (.crdownload / .part ...)
    uint64_t bytes = 0;         // written so far, all of them together
    uint64_t total_bytes = 0;   // 0: some size is unknown, so the bar shows motion, not a fraction
    double bytes_per_sec = 0.0;
    int unseen_finished = 0;    // finished since the 下载 stack was last opened
    uint32_t pulse_step = 0;    // advances per update; moves the indeterminate bar's segment
    // 0..1 when every size is known; -1 otherwise.
    float Fraction() const noexcept;
};

// "下载 · 2 个进行中 · 1.2 MB/s · 45%"; plain "下载" when nothing is going on.
std::wstring DockDownloadsLabel(const DockDownloads& d);

// True when a media session's SourceAppUserModelId belongs to this Dock app: the same package AUMID,
// or the same executable ("Spotify.exe", "cloudmusic.exe", a browser's "MSEdge" / "Chrome").
bool MediaSourceMatchesDockItem(std::wstring_view source_aumid, const DockBarItem& item) noexcept;

// A Bluetooth device that reports a level at or under the low-battery threshold.
bool DockDeviceBatteryLow(const live::DockBluetoothDevice& d, uint8_t low_pct) noexcept;

struct DockBarLeavingGhost {
    DockBarItem item{};
    size_t slot_pos = 0;
    double start_ms = -10000.0;
};

// Interactive drag-to-reorder / drag-out-to-unpin state (inspired by renzyxx/WacOS dock.cpp).
struct DockBarDragState {
    bool active = false;
    int source_index = -1;
    std::wstring source_key;
    float cursor_x = 0.0f;
    float cursor_y = 0.0f;
    bool drag_out = false;          // Pulled above the Dock -> release removes pin (non-destructive)
    int target_pinned_slot = -1;    // Live target slot index inside settings.dock_pinned_paths
};

// macOS-style multi-puff smoke burst when unpinning an icon by dragging out of the Dock.
struct DockBarPoof {
    float x = 0.0f;
    float y = 0.0f;
    double start_ms = -10000.0;
};

// An app's red count badge held and pulled off its icon: let go far enough and it goes up in a poof (the count
// stays hidden until it rises), let go near and it springs back.
struct DockBadgeDrag {
    bool active = false;            // held
    bool torn = false;              // pulled past the stretch: free of the icon, release dismisses
    std::wstring key;               // the item's key
    int count = 0;
    float d = 18.0f;                // pill height at press
    float origin_x = 0.0f, origin_y = 0.0f;   // pill centre on the icon
    float x = 0.0f, y = 0.0f;                 // pill centre now
    double release_ms = -10000.0;   // spring-back start
    float release_x = 0.0f, release_y = 0.0f;
};

// Complete live state & computed geometry of the bottom-center macOS Liquid Glass Dock bar.
struct LiquidDockBarState {
    std::vector<DockBarItem> items;
    std::vector<std::wstring> unpinned_order; // Preserves stable slot order across focus Z-order changes
    std::wstring downloads_path;
    bool apps_stack_enabled = true; // 应用程序 stack item (settings.dock_apps_stack)
    bool trash_not_empty = false;
    DockBarPoof poof{};
    DockBadgeDrag badge_drag{};
    // Smooth icon enter/exit slot expand & collapse state (WacOS dock.cpp:98-119).
    bool built_once = false;
    std::vector<DockBarItem> prev_snapshot;
    std::unordered_map<std::wstring, double> item_appear_ms;
    std::vector<DockBarLeavingGhost> leaving_ghosts;

    // Live computed capsule geometry (desktop client DIP coordinates)
    D2D1_RECT_F pill_rect{};
    float pill_radius = 22.0f;
    float rest_pill_w = 0.0f;
    float rest_pill_h = 0.0f;
    float effective_base_icon = 48.0f;
    // Page the visible slots only. Pin order, hotkeys, running-window associations and drag
    // indices always use the complete items vector.
    int app_page = 0;
    int app_page_count = 1;
    D2D1_RECT_F app_prev_rect{}, app_next_rect{};
    bool HasAppOverflow() const noexcept { return app_page_count > 1; }
    int HitTestAppScroll(float x_dip, float y_dip) const noexcept;
    bool ScrollApps(int pages) noexcept;
    float reveal_progress = 1.0f; // 0=collapsed off edge, 1=fully expanded
    bool reveal_rising = false;    // coming up (流转栏 springs in, a little past its rest) rather than going
    uint8_t dock_position = 0;    // 0=Bottom, 1=Left, 2=Right

    // Unified right/bottom-end .dk-sys system status & tray area (desktop_widgets_redesign.html)
    live::DockSystemSnapshot sys_snap{};
    bool sys_area_enabled = false;
    D2D1_RECT_F sys_divider_rect{};
    D2D1_RECT_F sys_capsule_rect{};
    std::vector<DockSysSlotRect> sys_slots;
    DockSysDragState sys_drag{};
    // Animated slot offsets from the capsule's first slot, so reordered slots glide into place.
    std::unordered_map<std::wstring, float> sys_slot_offsets;
    double sys_anim_ms = 0.0;
    bool sys_slots_moving = false;
    // Apps asking for attention (Windows' HSHELL_FLASH, e.g. QQ / 微信 on a new message). A Dock icon
    // gets a ring in its own colour and one bounce; a .dk-sys tray icon a red dot. Both breathe for a
    // few cycles after the flash starts, then hold still (no endless repaint while nobody answers).
    std::vector<DockAttentionMark> item_attention; // DockBarItem::key
    std::vector<DockAttentionMark> sys_attention;  // DockTrayApp::key
    DockNowPlaying now_playing;
    // 专注模式: attention marks, unread badges and tray dots turn into still grey dots, nothing glows
    // or bounces; the host collects who asked and tells the user when it ends.
    bool focus_mode = false;
    // Per-app holds from the Dock icon's menu (the host times them out): 免打扰 keeps the app's marks
    // as grey dots; 稍后提醒 hides its current request until the snooze ends.
    std::vector<std::wstring> muted_item_keys;   // DockBarItem::key
    std::vector<std::wstring> snoozed_item_keys; // DockBarItem::key
    DockDownloads downloads;
    // Apps using the microphone (orange dot) or the camera (green dot), as Windows' privacy indicator.
    std::vector<std::wstring> mic_item_keys; // DockBarItem::key
    std::vector<std::wstring> cam_item_keys;

    // 流转栏 (settings.dock_style == 1, bottom only; flow-bar.html): one glass bar across the work area,
    // items from the left, the .dk-sys capsule held at the right end, a slight proximity lift (<= 1.12)
    // instead of the fisheye, and a liquid indicator that rests on the active app and glides, stretching
    // with its speed, to the hovered one. A press sends a ripple through the item's cell.
    bool flow_style = false;
    struct FlowBlob {
        float x = 0.0f, w = 0.0f, vx = 0.0f, vw = 0.0f; // spring state, DIP
        float h = 0.0f, vh = 0.0f;                      // its height (a capsule is lower than an icon cell)
        float alpha = 0.0f;                             // 0..1 shown
        float hot = 0.0f;                               // 0 = resting on the active app, 1 = following the pointer
        bool placed = false;
        double ms = 0.0;                                // animation clock of the last step
    };
    FlowBlob flow_blob{};
    struct FlowRipple {
        int index = -1;
        float x = 0.0f, y = 0.0f;
        double start_ms = -10000.0;
    };
    FlowRipple flow_ripple{};
    static constexpr double kFlowRippleMs = 460.0;
    // 流转栏 window capsules: hovering an app with two or more windows opens them inline right of its icon, pushing
    // the apps after it aside; each pops in kFlowPillStaggerMs after the one before (flow-bar.html). Hovering a
    // capsule previews that window big; clicking it brings the window forward.
    struct FlowPill {
        HWND hwnd = nullptr;
        std::wstring title;
        float width = 0.0f;   // at full size, DIP
        D2D1_RECT_F rect{};   // laid out (full size; the pop-in animates around it)
        bool focused = false; // the window in front
        size_t overflow = 0;  // the last capsule opens the entire list
    };
    std::wstring flow_open_key;      // the app whose capsules are out (kept while they fold away)
    bool flow_open_target = false;   // unfolding (true) or folding away
    double flow_open_ms = 0.0;       // animation clock when they began to unfold
    float flow_open_amt = 0.0f;      // 0..1 (springs a little past 1) how far the row is unfolded
    float flow_open_vel = 0.0f;
    double flow_open_step_ms = 0.0;
    std::vector<FlowPill> flow_pills;
    D2D1_RECT_F flow_pills_clip{};   // the unfolded part of the row
    bool flow_pills_above = false;   // the capsules need a second row to stay inside the monitor
    int flow_hot_pill = -1;          // capsule under the pointer
    bool flow_pill_pressed = false;  // ... held down
    static constexpr size_t kFlowMaxPills = 6;
    static constexpr double kFlowPillStaggerMs = 22.0;
    static constexpr double kFlowPillInMs = 440.0;
    struct PillReveal {
        float alpha;
        float scale;
        float text_alpha;
    };
    PillReveal GlassPillReveal(const FlowPill& pill) const noexcept;
    static float FlowPillWidth(const std::wstring& title) noexcept;
    void OpenFlowPills(const std::wstring& key, std::vector<FlowPill> pills, double now_ms) noexcept;
    void CloseFlowPills() noexcept { flow_open_target = false; flow_hot_pill = -1; }
    int HitTestFlowPill(float x, float y) const noexcept;
    int FlowOpenItemIndex() const noexcept;
    bool HasActiveFlowMotion(double now_ms) const noexcept;
    void UpdateFlowBlob(float cursor_x, float presence, float base, float bar_thick, double now_ms) noexcept;
    void StartFlowRipple(int index, float x, float y, double now_ms) noexcept {
        flow_ripple = FlowRipple{index, x, y, now_ms};
    }

    bool IsVertical() const noexcept { return dock_position == 1 || dock_position == 2; }
    bool HasItems() const noexcept { return !items.empty(); }
    bool HasActiveBounce(double now_ms) const noexcept;
    bool HasActivePoof(double now_ms) const noexcept;
    bool HasActiveSlotMotion(double now_ms) const noexcept;
    void TriggerPoof(float x_dip, float y_dip, double now_ms) noexcept;
    // The count badge drawn on item `idx` (red pill, not the focus / muted dot): its rect and height. False if none.
    bool BadgePillRect(int idx, D2D1_RECT_F* out_rect, float* out_d) const noexcept;
    // Held, or springing back after a short pull: the item's own pill is not drawn meanwhile.
    bool HasActiveBadgeDrag(double now_ms) const noexcept;
    bool BadgeDragHides(const std::wstring& key, double now_ms) const noexcept;
    // Where the dragged pill is drawn now (spring-back eased in).
    D2D1_POINT_2F BadgeDragPos(double now_ms) const noexcept;
    static constexpr double kBadgeSpringMs = 280.0;
    int FindItemIndexByKey(const std::wstring& key) const noexcept;
    int FindItemIndexForHwnd(HWND target) const noexcept;
    model::RectI RestingObstacleRect() const noexcept;
    model::RectI DamageRect(const model::RectI& work_area) const noexcept;

    // Live visibility check before bringing a running window to foreground (filters cloaked UWP hosts).
    static bool IsWindowLiveForActivation(HWND hwnd) noexcept;

    // Which Dock app a top-level window belongs to, by the same rules the Dock groups its icons with
    // (AppUserModelID, UWP frame hosts, folder windows of Explorer). `ok` is false for windows the Dock
    // leaves out. Shared with 台前调度, which groups the stage and its cards the same way.
    struct DockWindowApp {
        bool ok = false;
        std::wstring key;          // the Dock item key
        std::wstring launch_path;
        std::wstring exe;
        std::wstring aumid;
        std::wstring family;
        std::wstring title;        // the window title
        DWORD pid = 0;
        bool is_afh = false;       // an ApplicationFrameHost (UWP) frame
    };
    static DockWindowApp ResolveWindowApp(HWND hwnd, DWORD own_pid);

    // Discovers default Windows apps matching liquid_dock.cpp (Explorer, Chrome/Edge, Terminal, Notepad, Calc, Settings).
    static std::vector<std::wstring> DiscoverDefaultPinnedApps();

    // Resolves a dropped shortcut (.lnk) or file path for non-destructive pinning to the Dock.
    static std::wstring NormalizePathForPin(const std::wstring& raw_path);
    // The name shown for an app path. Shell display names cost about a millisecond each and the Dock
    // asks for every running app on every refresh, so they are remembered per path and file version
    // (an updated or replaced executable is asked again).
    static std::wstring FriendlyAppName(const std::wstring& path);
    // The same answer without the memo (what the memo stores).
    static std::wstring FriendlyAppNameUncached(const std::wstring& path);

    // Rebuilds pinned + [divider] + live running taskbar apps + divider + Downloads + Widgets + Trash.
    // Returns true if visible item set or running/active/trash/badge state changed.
    // Pass `trash_override` (>= 0) when Recycle Bin state is refreshed asynchronously off the UI thread.
    bool RefreshSystemItems(std::vector<std::wstring>& pinned_paths,
                            DWORD own_pid,
                            int trash_override = -1,
                            double now_ms = 0.0);

    // Populates deterministic preview Dock items for headless visual snapshots.
    void BuildDemoItems(bool trash_full = true);
    void BuildDemoSystemSnapshot(bool has_battery = true, bool wired_ethernet = false);

    // Computes bottom-center resting & raised-cosine fisheye magnified geometry + dynamic pill width.
    // `reveal` in [0, 1] drives the macOS/WacOS vertical collapse/expand slide animation.
    // When `drag` is active, neighboring icons smoothly shift apart to open the live insertion slot.
    void ComputeGeometry(const model::RectI& work_area,
                         const model::BeautifySettings& settings,
                         float smooth_cursor_x,
                         float hover_presence,
                         double now_ms,
                         DockBarDragState* drag = nullptr,
                         float dt_sec = 0.016f,
                         float reveal = 1.0f) noexcept;

    // Hit-tests the Dock envelope, vertical resize dividers, individual icons, and .dk-sys slots.
    bool HitTestBar(float x_dip, float y_dip, bool currently_hovering) const noexcept;
    int HitTestDivider(float x_dip, float y_dip) const noexcept;
    int HitTestItem(float x_dip, float y_dip) const noexcept;
    const DockSysSlotRect* HitTestSysSlot(float x_dip, float y_dip) const noexcept;
    const DockSysSlotRect* FindSysSlot(DockSysSlotKind kind, int tray_index = -1) const noexcept;
    bool IsPointInSysArea(float x_dip, float y_dip) const noexcept;
    const DockSysSlotRect* FindSysSlotByKey(const std::wstring& order_key) const noexcept;
    bool HasActiveSysMotion() const noexcept { return sys_drag.active || sys_slots_moving; }
    bool TrayAppNeedsAttention(const std::wstring& tray_key) const noexcept;
    const DockAttentionMark* TrayAttention(const std::wstring& tray_key) const noexcept;
    const DockAttentionMark* ItemAttention(const std::wstring& item_key) const noexcept;
    // The Dock app that owns a media session (running apps first); -1 when none.
    int FindMediaSourceItem(std::wstring_view source_aumid) const noexcept;
    bool IsNowPlayingItem(const DockBarItem& item) const noexcept {
        return !now_playing.item_key.empty() && !item.is_ghost && item.key == now_playing.item_key;
    }
    // An attention mark is still breathing, so the Dock needs animation frames.
    bool HasActiveAttentionPulse(double now_ms) const noexcept;
    // The .dk-sys keys in on-screen order (while dragging: the order a release would keep).
    std::vector<std::wstring> SysSlotOrder() const;
    // Folds the visible order into the stored one; hidden keys (an unplugged battery, an unpinned
    // tray icon) stay right after the key they followed, so they come back where the user left them.
    static std::vector<std::wstring> MergeSysSlotOrder(const std::vector<std::wstring>& stored,
                                                       const std::vector<std::wstring>& visible);
};

// Dedicated high-res SHIL_JUMBO + WIC auto-cropped icon cache for Liquid Glass Dock items.
inline constexpr UINT kDockIconsReady = WM_APP + 66;
class DockIconJobs;
struct DockIconPixels;

class DockBarIconCache {
public:
    DockBarIconCache() = default;
    ~DockBarIconCache() { Clear(); }
    void SetOwner(HWND owner) noexcept;
    bool ConsumeReady() noexcept;
    DockIconTile& IconTile(ID2D1DeviceContext* dc) noexcept {
        if (bound_dc_ != dc) {
            Clear();
            bound_dc_ = dc;
        }
        return tile_;
    }
    // Keep the paint resources with the Dock's existing per-context cache.
    ui::PulseGlassStyle& BeginGlass(ID2D1DeviceContext* dc, bool light_ink) noexcept;
    DockBarIconCache(const DockBarIconCache&) = delete;
    DockBarIconCache& operator=(const DockBarIconCache&) = delete;

    void Clear() noexcept;
    ID2D1Bitmap* GetOrLoad(ID2D1DeviceContext* dc, const DockBarItem& item, bool trash_not_empty) noexcept;
    ID2D1Bitmap* GetOrLoadExeIcon(ID2D1DeviceContext* dc, const std::wstring& exe_path,
                                  HWND fallback_hwnd = nullptr) noexcept;
    // The icon's own colour (vivid pixels averaged when it was loaded); 0 when unknown or grey.
    uint32_t ItemAccent(const DockBarItem& item) const noexcept;
    uint32_t ExeAccent(const std::wstring& exe_path, HWND fallback_hwnd = nullptr) const noexcept;
    // The now-playing cover, decoded once per track (older covers are dropped).
    ID2D1Bitmap* GetOrLoadCover(ID2D1DeviceContext* dc, const DockNowPlaying& np) noexcept;

private:
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
    ID2D1DeviceContext* bound_dc_ = nullptr;
    struct Entry {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        uint32_t accent = 0;
        uint64_t touched = 0, pending = 0, retry_after = 0;
        size_t source = 0;
    };
    friend struct DockCacheTestAccess;
    void Upload(Entry& entry, const DockIconPixels& decoded) noexcept;
    ID2D1Bitmap* FindOrRequest(ID2D1DeviceContext* dc, const std::wstring& key, const DockBarItem& item);
    std::unordered_map<std::wstring, Entry> cache_;
    DockIconTile tile_;
    ui::PulseGlassStyle glass_;
    std::shared_ptr<DockIconJobs> jobs_;
    HWND owner_ = nullptr;
    uint64_t serial_ = 0;
    uint64_t cover_hash_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> cover_;
};

// Text callback routed through Pulse's LumaText engine (zero D2D DrawText fallback).
using DockBarTextFn = std::function<void(const std::wstring& text, const D2D1_RECT_F& rect,
                                         float font_size_dip, bool bold, uint32_t argb, float opacity)>;
using DockBarMeasureFn = std::function<float(const std::wstring& text, float font_size_dip)>;

// Draws the inner Dock scene (top specular sheen, glass divider, shadows, icons, running dots,
// unified .dk-sys system status capsule, drop highlight, and floating dark frosted tooltip pill).
// The caller draws the real Liquid Glass / material pill behind it at `dock.pill_rect` (`dock.pill_radius`).
void DrawLiquidDockBarContents(ID2D1Factory* factory,
                               ID2D1DeviceContext* dc,
                               DockBarIconCache& icon_cache,
                               const LiquidDockBarState& dock,
                               int pressed_index,
                               int tooltip_index,
                               float tooltip_alpha,
                               int drop_target_mode, // 0=none, 1=pin-to-dock, 2=trash
                               bool dark_ink,
                               float canvas_w_dip,
                               const DockBarMeasureFn& measure_text,
                               const DockBarTextFn& draw_text,
                               const DockBarDragState* drag = nullptr,
                               double now_ms = 0.0,
                               float canvas_h_dip = 1080.0f,
                               DockSysSlotKind hovered_sys_kind = DockSysSlotKind::None,
                               int hovered_sys_tray_idx = -1,
                               DockSysSlotKind open_sys_kind = DockSysSlotKind::None,
                               int open_sys_tray_idx = -1,
                               uint8_t battery_low_pct = 20,
                               bool paint_name_tip = true) noexcept;

// Draws custom Apple-style squircle icons (reused by Widget Gallery preview as well).
void DrawDockWidgetsVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
void DrawDockSettingsVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
void DrawDockTerminalVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
void DrawDockCalculatorVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
// 日历: today's weekday and day of the month (the Windows Calendar app's Dock icon).
void DrawDockCalendarVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, const SYSTEMTIME& today,
                                float alpha, const DockBarTextFn& draw_text) noexcept;
bool IsDockCalendarApp(const DockBarItem& it) noexcept;
// Fallback icons (used when the shell cannot supply a bitmap) and the Apps stack tile.
void DrawDockAppsVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
void DrawDockTrashVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, bool full) noexcept;
void DrawDockFolderVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, bool downloads_glyph) noexcept;
void DrawDockExplorerVectorIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) noexcept;
void DrawDockGenericAppVectorIcon(ID2D1DeviceContext* dc,
                                  const D2D1_RECT_F& r,
                                  const std::wstring& title,
                                  const DockBarTextFn& draw_text) noexcept;

} // namespace pulse::desktop::render
