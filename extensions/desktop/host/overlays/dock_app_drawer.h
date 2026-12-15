// dock_app_drawer.h - Flagship Dock Applications Drawer: pure layout/hit-test engine (search header,
// category sidebar, frequent row, best-match card, continuous grid, slim footer), native Fluent context
// menu builders, inline category editor, and offscreen 150%-DPI snapshot renderer.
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
// Command IDs for the in-drawer Fluent context menus & the header "more" menu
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

    // Category right-click commands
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

// Pure testable Fluent menu builders.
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
// All rects are card-local DIP unless a field says "content-space" (Y relative to the
// scrolling content viewport; card Y = grid_viewport.top + content_y - scroll_y).
// ---------------------------------------------------------------------------
struct AppDrawerSideRow {
    std::string id;       // category id ("all", builtin:*, custom:*); empty for the add row
    std::wstring label;
    wchar_t glyph = 0;
    bool active = false;
    bool custom = false;
    bool is_add = false;
    D2D1_RECT_F rect{};   // already offset by -side_scroll_y
};

struct AppDrawerSectionBox {
    std::string id;           // "frequent", "all", "others", "cat:<id>", "pinned", "alpha:X", ...
    std::wstring title;
    std::wstring count_text;  // muted text right after the title, e.g. L"107 个"
    std::wstring hint;        // muted right-aligned text
    wchar_t glyph = 0;
    float content_y = 0.0f;
    float height = 28.0f;
};

enum class AppDrawerBoxKind : uint8_t {
    Grid = 0,
    Frequent = 1,
    Best = 2,
};

struct AppDrawerItemBox {
    size_t item_idx = 0;    // index into query.items
    size_t section_idx = 0; // index into AppDrawerLayout::sections (header), or npos when headerless
    AppDrawerBoxKind kind = AppDrawerBoxKind::Grid;
    int row_in_section = 0;
    int col = 0;
    float content_x = 0.0f; // card-local X
    float content_y = 0.0f; // content-space Y
    float w = 86.0f;
    float h = 106.0f;
    float icon_size = 52.0f;
    float icon_top = 10.0f; // offset from content_y
    float label_top = 68.0f; // offset from content_y
    float label_h = 29.0f;   // room for two lines
};

struct AppDrawerBestCard {
    bool present = false;
    D2D1_RECT_F rect{};        // card-local X, content-space Y
    D2D1_RECT_F icon_rect{};
    D2D1_RECT_F name_rect{};
    D2D1_RECT_F sub_rect{};
    D2D1_RECT_F admin_btn{};
    D2D1_RECT_F location_btn{};
    D2D1_RECT_F open_btn{};
    bool show_enter_hint = true;
    int highlight_begin = 0;   // matched part of the display name (accent coloured)
    int highlight_len = 0;
};

inline constexpr size_t kAppDrawerNoSection = static_cast<size_t>(-1);

struct AppDrawerLayout {
    int card_w = 700;
    int card_h = 560;
    bool compact = false; // narrow card: smaller sidebar, fewer columns

    // Header: search field + "more" button
    float header_h = 68.0f;
    D2D1_RECT_F search_rect{};
    D2D1_RECT_F search_edit_rect{};
    D2D1_RECT_F search_clear_rect{};
    D2D1_RECT_F search_esc_rect{};
    D2D1_RECT_F more_btn_rect{};

    // Optional inline category editor bar (below the header when open)
    bool inline_editor_open = false;
    D2D1_RECT_F inline_bar_rect{};
    D2D1_RECT_F inline_edit_rect{};
    D2D1_RECT_F inline_ok_rect{};
    D2D1_RECT_F inline_cancel_rect{};

    // Body
    float body_top = 68.0f;

    // Left category sidebar
    float side_w = 156.0f;
    D2D1_RECT_F side_rect{};
    float side_separator_y = 0.0f; // card-local Y of the hairline above "+ 新建分类"
    float side_content_h = 0.0f;
    float side_max_scroll_y = 0.0f;
    std::vector<AppDrawerSideRow> side_rows;

    // Scrolling content (right of the sidebar) & slim footer
    D2D1_RECT_F grid_viewport{};
    D2D1_RECT_F footer_rect{};
    D2D1_RECT_F footer_hidden_chip_rect{}; // "隐藏的应用 (N)" link, empty when nothing is hidden
    D2D1_RECT_F empty_action_rect{};
    bool empty_search = false;             // searching with zero hits

    int grid_cols = 6;
    float content_left = 0.0f;  // card-local X span the grid is laid out in
    float content_right = 0.0f;
    float cell_w = 86.0f;
    float cell_h = 106.0f;
    float content_h = 0.0f;
    float max_scroll_y = 0.0f;
    std::vector<AppDrawerSectionBox> sections;
    std::vector<AppDrawerItemBox> items; // navigation order: best match / frequent row first, then the grid
    AppDrawerBestCard best;

    // Hit-test helpers (card-local DIP coordinates). HitTestItem returns an index into `items`.
    int HitTestItem(float card_x, float card_y, float scroll_y) const noexcept;
    int HitTestSideRow(float card_x, float card_y) const noexcept;
    // 1 = run as administrator, 2 = open file location, 3 = open; 0 = none.
    int HitTestBestButton(float card_x, float card_y, float scroll_y) const noexcept;
    // Content-space Y of the section header with this id, or -1.
    float SectionContentY(std::string_view section_id) const noexcept;
};

struct AppDrawerLayoutInput {
    int card_w = 700;
    int card_h = 560;
    std::string active_category = "all";
    std::wstring search_query;
    bool inline_editor_open = false;
    float scroll_y = 0.0f;
    float side_scroll_y = 0.0f;
};

// Computes responsive drawer dimensions clamped safely inside work_area (DIP).
void ComputeAppDrawerDimensions(const RECT& work_area, int& out_w, int& out_h) noexcept;

// Anchors the drawer cleanly above/beside the Dock's special:apps icon.
void AnchorDockAppDrawer(const RECT& work_area, const RECT& anchor_screen_rc,
                         uint8_t dock_position, int w, int h,
                         int& out_x, int& out_y) noexcept;

// Computes the full deterministic layout for rendering, hit-testing, and keyboard nav.
// Pass an optional IDWriteFactory*/format for exact text measurement (accurate heuristic when null).
AppDrawerLayout ComputeAppDrawerLayout(const model::AppDrawerCatalog& catalog,
                                       const model::AppDrawerQueryResult& query,
                                       const AppDrawerLayoutInput& input,
                                       IDWriteFactory* dwrite = nullptr,
                                       IDWriteTextFormat* small_fmt = nullptr);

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
    int hovered_box = -1;  // index into AppDrawerLayout::items
    int selected_box = -1; // index into AppDrawerLayout::items
    float scroll_y = 0.0f;
    bool scanning = false;
    bool best_running = false; // draw the best match as running ("正在运行")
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
    float scroll_y = 0.0f;
    float side_scroll_y = 0.0f;
    int selected_box = -1; // index into layout.items
    int hovered_box = -1;
    int hovered_side_idx = -1;
    std::string hovered_control_id; // "more", "clear", "inline-ok", "inline-cancel", "empty-clear",
                                    // "footer-hidden", "best-admin", "best-location", "best-open"
    bool best_running = false;      // cached per draw (host callback or snapshot option)

    // Inline category editor
    AppDrawerInlineMode inline_mode = AppDrawerInlineMode::None;
    std::string inline_target_cat_id;
    std::wstring inline_pending_move_app_id;
    std::wstring inline_text;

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
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_side;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_side_bold;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_hint;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_hint_right;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_best_name;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_btn;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_kbd;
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
        fmt_side.Reset();
        fmt_side_bold.Reset();
        fmt_hint.Reset();
        fmt_hint_right.Reset();
        fmt_best_name.Reset();
        fmt_btn.Reset();
        fmt_kbd.Reset();
        fmt_badge_initial.Reset();
        fmt_section.Reset();
        fmt_search_cue.Reset();
    }
};

} // namespace pulse::desktop::overlays
