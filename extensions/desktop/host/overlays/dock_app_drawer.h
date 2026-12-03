// dock_app_drawer.h - Flagship Android-style Dock Applications Drawer:
// pure layout/hit-test engine, native Fluent context menu builders, inline category editor,
// A-Z quick-jump index rail + floating letter bubble, and offscreen 150%-DPI snapshot renderer.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "host/model/app_drawer_catalog.h"
#include "host/model/desktop_model.h"
#include "host/overlays/app_drawer_scanner.h"
#include "../../../../src/ui/fluent_menu.h"

#include <cstdint>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::overlays {

// ---------------------------------------------------------------------------
// Command IDs for the 3 in-drawer Fluent context menus & header dropdowns
// ---------------------------------------------------------------------------
enum AppDrawerMenuCmd : int {
    kAppCmdNone = 0,

    // App item right-click commands
    kAppCmdOpen = 1001,
    kAppCmdRunAdmin = 1002,
    kAppCmdOpenLocation = 1003,
    kAppCmdTogglePinDrawer = 1004,
    kAppCmdTogglePinDock = 1005,
    kAppCmdToggleHide = 1006,
    kAppCmdCopyPath = 1007,
    kAppCmdProperties = 1008,
    kAppCmdResetAutoCat = 1010,
    kAppCmdMoveToNewCat = 1011,

    // Category pill right-click commands
    kAppCmdRenameCat = 1101,
    kAppCmdDeleteCat = 1102,
    kAppCmdNewCat = 1103,

    // Sort mode radio commands (kAppCmdSortBase + int(AppDrawerSortMode))
    kAppCmdSortBase = 1200,
    kAppCmdSortSmart = 1200,
    kAppCmdSortNameAsc = 1201,
    kAppCmdSortNameDesc = 1202,
    kAppCmdSortRecentUsed = 1203,
    kAppCmdSortRecentInstalled = 1204,

    // View mode radio commands (kAppCmdViewBase + int(AppDrawerViewMode))
    kAppCmdViewBase = 1210,
    kAppCmdViewCategoryTabs = 1210,
    kAppCmdViewGroupedByCat = 1211,
    kAppCmdViewGroupedByAlpha = 1212,

    // Drawer management commands
    kAppCmdToggleShowHidden = 1220,
    kAppCmdRefresh = 1221,
    kAppCmdResetCategories = 1222,

    // Dynamic "Move to Category" submenu commands (kAppCmdMoveCatBase + index in out_move_cat_ids)
    kAppCmdMoveCatBase = 2000,
};

enum class AppDrawerInlineMode : uint8_t {
    None = 0,
    CreateCategory = 1,
    RenameCategory = 2,
};

// Pure testable Fluent menu builders (all 3 in-drawer menus + 2 header dropdowns).
std::vector<ui::FluentMenuItem> BuildAppDrawerItemMenu(
    const model::AppDrawerItem& item,
    const model::AppDrawerCatalog& catalog,
    bool is_pinned_to_dock,
    std::vector<std::string>& out_move_cat_ids);

std::vector<ui::FluentMenuItem> BuildAppDrawerCategoryMenu(std::string_view category_id);

std::vector<ui::FluentMenuItem> BuildAppDrawerEmptyMenu(
    const model::AppDrawerState& state,
    size_t hidden_count);

std::vector<ui::FluentMenuItem> BuildAppDrawerSortMenu(model::AppDrawerSortMode current_sort);

std::vector<ui::FluentMenuItem> BuildAppDrawerViewManageMenu(
    const model::AppDrawerState& state,
    size_t hidden_count);

// ---------------------------------------------------------------------------
// Deterministic Layout Engine (shared by renderer, hit-testing, & unit tests)
// ---------------------------------------------------------------------------
struct AppDrawerCategoryPillBox {
    std::string id;
    std::wstring label;
    wchar_t glyph = 0;
    size_t count = 0;
    bool active = false;
    bool custom = false;
    D2D1_RECT_F rect{}; // card-local DIP coordinates (already offset by -cat_scroll_x)
};

struct AppDrawerSectionBox {
    size_t section_idx = 0;
    std::string id;
    std::wstring title;
    wchar_t alpha_key = 0;
    wchar_t glyph = 0;
    size_t count = 0;
    float content_y = 0.0f;
    float height = 28.0f;
    bool visible_header = true;
};

struct AppDrawerItemBox {
    size_t item_idx = 0;    // index into query.items
    size_t section_idx = 0; // index into query.sections
    int row_in_section = 0;
    int col = 0;
    float content_x = 0.0f; // card-local X
    float content_y = 0.0f; // content-space Y (card Y = grid_viewport.top + content_y - scroll_y)
    float w = 102.0f;
    float h = 94.0f;
};

struct AppDrawerRailSlot {
    wchar_t key = 0;
    bool enabled = false;
    bool active = false;
    D2D1_RECT_F rect{}; // card-local DIP coordinates
};

struct AppDrawerLayout {
    int card_w = 700;
    int card_h = 560;

    // Header (0..56 DIP)
    D2D1_RECT_F search_rect{};
    D2D1_RECT_F search_edit_rect{};
    D2D1_RECT_F search_clear_rect{};
    D2D1_RECT_F sort_btn_rect{};
    D2D1_RECT_F view_btn_rect{};
    bool compact_header = false;

    // Category pill strip / summary bar (56..94 DIP)
    D2D1_RECT_F cat_bar_rect{};
    D2D1_RECT_F cat_pills_clip_rect{};
    D2D1_RECT_F cat_add_btn_rect{};
    D2D1_RECT_F cat_left_arrow_rect{};
    D2D1_RECT_F cat_right_arrow_rect{};
    bool cat_can_scroll_left = false;
    bool cat_can_scroll_right = false;
    float cat_content_w = 0.0f;
    float cat_max_scroll_x = 0.0f;
    std::vector<AppDrawerCategoryPillBox> category_pills;

    // Optional inline category editor bar (94..136 DIP when open)
    bool inline_editor_open = false;
    D2D1_RECT_F inline_bar_rect{};
    D2D1_RECT_F inline_edit_rect{};
    D2D1_RECT_F inline_ok_rect{};
    D2D1_RECT_F inline_cancel_rect{};

    // Grid & footer
    float divider_y = 94.0f;
    D2D1_RECT_F grid_viewport{};
    D2D1_RECT_F footer_rect{};
    D2D1_RECT_F footer_hidden_chip_rect{};
    D2D1_RECT_F empty_action_rect{};

    int grid_cols = 6;
    float cell_w = 102.0f;
    float cell_h = 94.0f;
    float content_h = 0.0f;
    float max_scroll_y = 0.0f;
    std::vector<AppDrawerSectionBox> sections;
    std::vector<AppDrawerItemBox> items;

    // Right-edge Android A-Z quick-jump index rail
    bool show_rail = false;
    D2D1_RECT_F rail_rect{};
    std::vector<AppDrawerRailSlot> rail_slots;

    // Floating accent letter bubble (44x44 DIP)
    bool show_bubble = false;
    wchar_t bubble_key = 0;
    D2D1_RECT_F bubble_rect{};

    // Hit-test helpers (card-local DIP coordinates)
    int HitTestItem(float card_x, float card_y, float scroll_y) const noexcept;
    int HitTestCategoryPill(float card_x, float card_y) const noexcept;
    wchar_t HitTestRailKey(float card_x, float card_y, bool clamp_y = false) const noexcept;
    // Computes target scroll_y for jumping to an A-Z / ★ bucket (exact or nearest active).
    bool ResolveRailJumpScrollY(wchar_t key, const model::AppDrawerQueryResult& query,
                                float& out_scroll_y, wchar_t& out_resolved_key) const noexcept;
    // Returns the active alpha bucket currently visible at the top of the grid viewport.
    wchar_t ActiveAlphaKeyAtScroll(float scroll_y, const model::AppDrawerQueryResult& query) const noexcept;
};

struct AppDrawerLayoutInput {
    int card_w = 700;
    int card_h = 560;
    std::string active_category = "all";
    std::wstring search_query;
    bool inline_editor_open = false;
    float cat_scroll_x = 0.0f;
    float scroll_y = 0.0f;
    wchar_t hovered_rail_key = 0;
    wchar_t active_bubble_key = 0;
    float bubble_anchor_y = -1.0f;
};

// Computes responsive drawer dimensions clamped safely inside work_area (DIP).
void ComputeAppDrawerDimensions(const RECT& work_area, int& out_w, int& out_h) noexcept;

// Anchors the drawer cleanly above/beside the Dock's special:apps icon.
void AnchorDockAppDrawer(const RECT& work_area, const RECT& anchor_screen_rc,
                         uint8_t dock_position, int w, int h,
                         int& out_x, int& out_y) noexcept;

// Computes full deterministic layout for rendering, hit-testing, and keyboard nav.
// Pass optional IDWriteFactory* for exact pill width measurement (falls back to accurate heuristic when null).
AppDrawerLayout ComputeAppDrawerLayout(const model::AppDrawerCatalog& catalog,
                                       const model::AppDrawerQueryResult& query,
                                       const AppDrawerLayoutInput& input,
                                       IDWriteFactory* dwrite = nullptr,
                                       IDWriteTextFormat* pill_fmt = nullptr);

// ---------------------------------------------------------------------------
// Snapshot Rendering Options (used by app_drawer_ui_test --dump-dir)
// ---------------------------------------------------------------------------
struct AppDrawerSnapshotOptions {
    int width = 700;
    int height = 560;
    float scale = 1.5f;
    bool dark = true;
    model::CardMaterial material = model::CardMaterial::Acrylic;
    uint32_t accent_argb = 0xFF4CC2FFu;
    std::string active_category = "all";
    std::wstring search_query;
    bool inline_editor_open = false;
    AppDrawerInlineMode inline_mode = AppDrawerInlineMode::CreateCategory;
    std::wstring inline_text;
    wchar_t active_rail_bubble_key = 0;
    int hovered_item_idx = -1;
    int selected_item_idx = -1;
    float scroll_y = 0.0f;
    bool scanning = false;
};

// ---------------------------------------------------------------------------
// Internal runtime state owned by DesktopOverlayController (kept self-contained)
// ---------------------------------------------------------------------------
struct AppDrawerRuntimeState {
    static constexpr size_t kMaxGpuIcons = 256;
    static constexpr size_t kMaxIconUploadsPerFrame = 12;

    AppDrawerScanner* scanner = nullptr; // non-owning pointer owned by HostMain
    model::AppDrawerCatalog catalog;
    model::AppDrawerQueryResult query;
    AppDrawerLayout layout;
    bool scanning = false;
    bool has_loaded_apps = false;

    std::string active_category = "all";
    std::wstring search_query;
    float cat_scroll_x = 0.0f;
    float scroll_y = 0.0f;
    int selected_item_idx = -1;
    int hovered_item_idx = -1;
    int hovered_cat_pill_idx = -1;
    std::string hovered_control_id; // "sort", "view", "clear", "add-cat", "cat-l", "cat-r", "inline-ok", "inline-cancel", "empty-clear", "footer-hidden"

    // Inline category editor
    AppDrawerInlineMode inline_mode = AppDrawerInlineMode::None;
    std::string inline_target_cat_id;
    std::wstring inline_pending_move_app_id;
    std::wstring inline_text;

    // A-Z rail scrubbing
    bool rail_dragging = false;
    wchar_t rail_hovered_key = 0;
    wchar_t rail_bubble_key = 0;
    float rail_bubble_y = -1.0f;

    // Transient footer feedback (e.g. "已复制路径")
    std::wstring status_notice;
    uint64_t status_notice_until_ms = 0;

    // Anti-reentry toggle timestamp when dismissed
    uint64_t last_dismiss_ms = 0;

    // Bounded GPU bitmap LRU cache (<= 256 bitmaps, cleared on Dismiss/ReleaseRenderDevices -> 0 MB idle!)
    ID2D1DeviceContext* gpu_icon_dc = nullptr;
    struct GpuIconEntry {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        bool failed = false;
        std::list<std::wstring>::iterator lru_it;
    };
    std::list<std::wstring> gpu_icon_lru;
    std::unordered_map<std::wstring, GpuIconEntry> gpu_icons;

    // Optional synthetic icon overrides for headless offscreen snapshot testing
    const std::unordered_map<std::wstring, DecodedAppIcon>* snapshot_icons = nullptr;

    // Dedicated DWrite formats for crisp App Drawer typography (released in ReleaseRenderDevices)
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_app_label;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_pill;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_pill_bold;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_rail;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_bubble;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_badge_initial;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_section;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_search_cue;

    void ClearGpuIcons() noexcept {
        gpu_icons.clear();
        gpu_icon_lru.clear();
        gpu_icon_dc = nullptr;
    }

    void ReleaseTextFormats() noexcept {
        fmt_app_label.Reset();
        fmt_pill.Reset();
        fmt_pill_bold.Reset();
        fmt_rail.Reset();
        fmt_bubble.Reset();
        fmt_badge_initial.Reset();
        fmt_section.Reset();
        fmt_search_cue.Reset();
    }
};

} // namespace pulse::desktop::overlays
