#include <cmath>
#include <future>
#include <map>
// ui_renderer.h — Full-window Fluent renderer (title bar, toolbar, sidebar, pane, tray).
#pragma once
#include <span>
#include "ui_view_model.h"
#include "address_search_layout.h"
#include "ui_compositor.h"
#include "caret_blink.h"
#include "embedded_surface.h"
#include "shell_icons.h"
#include "open_with_icons.h"
#include "panel_metrics.h"
#include "favorites_bar_layout.h"
#include "folder_thumbnail_cache.h"
#include "render_caches.h"
#include "thumbnail_scroll.h"
#include "name_highlight.h"
#include "drive_capacity.h"
#include "video_preview.h"
#include "hover_animation.h"
#include "ui_motion.h"
#include "motion_probe.h"
#include "item_check_motion.h"
#include "item_artwork_hit.h"
#include "link_pill.h"
#include "ui_view_morph.h"
#include "group_wheel.h"
#include "ai_panel_view.h"
#include "window_overview_view.h"
#include "window_switcher_view.h"
#include "tab_mru_view.h"
#include "window_glass_backdrop.h"

namespace pulse::ui::command_icons { enum class Icon; }

namespace pulse::ui {

class WindowGlassPlate;
class InFrameFlyoutGlass;
class MainLiveGlass;
class WindowUnderlaySource;
class WindowRefractedUnderlay;
class WindowGlassPreviewThumbs;
#ifdef PULSE_WINDOW_GLASS
struct WindowGlassScene;
#endif

class MainRenderer {
    friend struct TitleLayoutTestAccess;
    friend struct FilenameRenderTest;
    friend struct PaneHeaderIconTest;
    friend struct FolderSizesUiTest;
    friend struct ColumnResizeUiTest;
    friend struct UiModuleAuditTest;
    friend struct QuickPreviewAuditTest;
    friend struct RenameOverlayTest;
    friend struct ItemGripTest;
public:
    void SetHostedEditPainter(void (*draw)(void*, bool), void* owner) {
        hosted_edit_draw_ = draw;
        hosted_edit_owner_ = owner;
    }
    D2D1_COLOR_F HostedEditInk(D2D1_RECT_F bounds, bool dark, D2D1_COLOR_F fallback, bool address = false);
    D2D1_RECT_F SettingsStoreField(int field) const;
    void SetSettingsStoreEdit(HWND edit) { store_search_edit_ = edit; }
    void SettingsStoreEditColors(D2D1_COLOR_F& back, D2D1_COLOR_F& fore) const {
        back = store_edit_back_;
        fore = store_edit_fore_;
    }
    D2D1_RECT_F SettingsStoreQuickControlRect(int action) const;
    D2D1_RECT_F SettingsStoreClip() const;
    std::vector<int> HiddenTitleTabs(const WindowViewModel& vm, float width) const;
    // The title bar's tab-list button (⧉ N, or the strip's overflow button); empty when not shown.
    D2D1_RECT_F TitleTabListRect(const WindowViewModel& vm, float width) const;
    void SetResourceModule(HINSTANCE module) { resource_module_ = module; }
    ID2D1Bitmap* PulseLogoBitmap() { return LogoBitmap(); }
    HINSTANCE ResourceModule() const { return resource_module_ ? resource_module_ : GetModuleHandleW(nullptr); }
    std::vector<std::shared_future<void>> SuspendVolume(const std::wstring& root);
    void ResumeVolume(const std::wstring& root);

    MainRenderer();
    ~MainRenderer();
    void PruneWallViews(const std::vector<PaneSlotView>& panes) const;
    void ReleaseWallViews();
    // Draws from caches shared with other windows (AppCore::render_caches).
    explicit MainRenderer(RenderCaches& caches);
    MainRenderer(const MainRenderer&) = delete;
    MainRenderer& operator=(const MainRenderer&) = delete;
    RenderCaches& Caches() noexcept { return caches_; }

    void SetScale(float scale);
    void SetCompositor(Compositor* comp);
    void InvalidateTypography();
    void SetIconNotifyWindow(HWND hwnd);
    // The hover preview card, over everything Render drew (ui_hover_preview.cpp).
    // Also stops the card's video when the view is no longer visible.
    void DrawHoverPreview(const HoverPreviewView& view, const D2D1_RECT_F& client,
                          const Theme& theme, bool high_contrast);
    // The hover tooltip box. Render draws it as its last overlay; a host that
    // paints its own chrome over Render calls this after that chrome.
    void DrawTooltip(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // A file's shell icon through the list's asynchronous icon cache: the generic
    // file mark until the real icon arrives (the notify window repaints then).
    void DrawPathIcon(const std::wstring& path, DWORD attributes, float x, float y, float size, const Theme& theme);
    // Motion v2 "star": a star arcs from (x, y) client px into the sidebar's
    // 已加星标 row; DrawStarFlight paints it over everything (ui_sidebar.cpp).
    void LaunchStarFlight(float x, float y);
    void DrawStarFlight(const Theme& theme);
    void DrawWorkspacePreview(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // Repaint interval the last drawn card asked for: 0 none, short while
    // something animates (dwell line, loading sweep), longer for a playing
    // video's progress line.
    unsigned HoverPreviewFrameMs() const noexcept { return hover_frame_ms_; }
    // The card drawn last, client px (empty when none): the pointer on a
    // folder card keeps it (app_hover.cpp). Its list and how far that scrolls.
    D2D1_RECT_F HoverCardRect() const noexcept { return hover_card_rect_; }
    // Inset, pixel-aligned bounds for the archive child; empty for any other card.
    RECT HoverEmbeddedArchiveRect() const noexcept { return hover_embedded_archive_rect_; }
    D2D1_RECT_F HoverFolderListRect() const noexcept { return hover_list_rect_; }
    float HoverFolderScrollMax() const noexcept { return hover_scroll_max_; }
    float HoverFolderRowHeight() const noexcept { return 26.0f * scale_; }
    VideoPreview::State HoverVideoState() const;
    // --bench-hover (app_hover_preview.cpp): one card's content asked for
    // exactly as the card asks (facts, then the preview at pixel_size),
    // timed until it can be drawn. The card itself stays down meanwhile.
    struct HoverBenchSample {
        int result = -1;               // PreviewDrawResult; -1 timed out
        double content_ms = 0.0;       // request to drawable content
        double properties_ms = -1.0;   // to the facts strip; -1 not by then
        double upload_ms = 0.0;        // the Draw that uploaded the bitmap
        double first_ms = -1.0;        // HEIF: its embedded thumbnail on screen; -1 none
        uint32_t width = 0, height = 0;
    };
    HoverBenchSample BenchHoverPreview(const std::wstring& path, DWORD attrs, uint64_t size,
                                       uint64_t modified, uint32_t pixel_size, uint32_t timeout_ms,
                                       bool properties_first);
    // The silent loop: Open to the first picture in ms (-1 never); ready_ms
    // gets Open to the player being ready.
    double BenchHoverVideo(HWND owner, const std::wstring& path, uint32_t timeout_ms, double* ready_ms);
    void SetHoverBench(bool on) noexcept { hover_bench_ = on; }
    // The pointer settled on a file (app_hover_preview.cpp): its card preview
    // is asked for now, so the dwell covers the decode. Outside a frame.
    // photo_first false: a HEIF photo is asked for at full size straight
    // away, without its thumbnail (the bench's decoy request).
    int PrefetchHoverPreview(const std::wstring& path, DWORD attrs, uint64_t size, uint64_t modified,
                             bool photo_first = true);

    // Layout metrics (DIPs).
    void UpdateTabLayout(const WindowViewModel& vm, float width);
    float TitleBarHeight() const { return title_bar_height_; }
    float TitleControlsHeight() const { return (!TitleAddress() && !embedded_ ? kTabRowHeight : kTitleBarHeight) * scale_; }
    float ToolbarHeight() const { return toolbar_height_; }
    // Where the panes start: the sidebar plus the docked Pulse 助手 column.
    float EffectiveSidebarWidth(float window_width) const;
    // The sidebar alone (title bar brand, tab strip, the sidebar itself).
    float SidebarOwnWidth(float window_width) const;
    float TitleSidebarWidth(float window_width) const;
    float TitleBrandWidth(const WindowViewModel& vm, float window_width) const;
    // Pulse 助手 (ai_panel_view.h). Docked it is a column right of the
    // sidebar, which folds to its rail while it is open (not persisted).
    AiPanelView& AiPanel() { return ai_panel_; }
    const AiPanelView& AiPanel() const { return ai_panel_; }
    void SetAiPanel(bool open, AiPanelMode mode, bool animate);
    float AiDockWidth(float window_width) const;
    D2D1_RECT_F AiColumnRect(float w, float h) const;
    D2D1_RECT_F AiFloatingArea(float w, float h) const;
    void SetSidebarWidthDip(float width) {
        sidebar_width_dip_ = std::clamp(width, kSidebarMinWidthDip, kPanelWidthMaxDip);
        sidebar_width_ = sidebar_width_dip_ * scale_;
    }
    // Vertical tabs: the address row lives in the title bar, so the toolbar
    // keeps only its command row.
    void SetVerticalTabs(bool on) {
        vertical_tabs_ = on && !embedded_;
        toolbar_height_ = ToolbarHeightDip() * scale_;
    }
    // 界面布局 (app_prefs ui_*): which chrome rows the window keeps. Settings
    // and embedded hosts pass the defaults (everything shown).
    struct UiChromeFlags {
        bool show_tabs = true;          // title-bar tab strip
        bool address_in_title = false;  // nav / address / search in the title bar
        bool command_row = true;        // the toolbar's command row
        bool inline_commands = false;   // no command row: New / Sort / More end the address row
        int command_dock = 0;           // 命令栏位置: 0 under the address row, 1 above the status bar
        bool toolbar_labels = true;     // New / Sort / Filter / Group keep their text
        bool status_bar = true;
        int sidebar_mode = 0;
        int sidebar_side = 0;           // 侧边栏位置: 0 left, 1 right
        bool sidebar_full = false;      // 侧边栏通顶: a docked sidebar runs up to the title bar
        bool panel_cards = false;       // 面板做成卡片 (over a wallpaper)
        bool address_title = false;     // 标题式地址栏 (with the address in the title bar)
        int details_dock = 0;           // 详情窗格位置: 0 right, 1 bottom
        int extension_dock = 0;         // 扩展面板位置: 0 right, 1 bottom
        bool selection_float = false;   // no command row: the selection chip floats over the list
        // The title button group, left to right (app::kTitleButtonIds order:
        // 0 win, 1 layout, 2 settings, 3 theme, 4 ai; -1 a divider).
        // 5 the tray button (ui_modes_mockup pillHTML): first, only without a docked sidebar.
        std::vector<int> title_buttons{0, 2, -1, 3};
        int tray_badge = 0;             // staged items on the tray button
        bool tray_open = false;         // the shelf is showing           // 0 docked, 1 浮起 (edge hover / toggle), 2 隐藏 (toggle only)
        bool operator==(const UiChromeFlags&) const = default;
    };
    void SetUiChrome(const UiChromeFlags& flags) {
        const UiChromeFlags f = embedded_ ? UiChromeFlags{} : flags;
        if (f == ui_chrome_) return;
        ui_chrome_ = f;
        toolbar_height_ = ToolbarHeightDip() * scale_;
        status_height_ = StatusHeightDip() * scale_;
    }
    const UiChromeFlags& UiChrome() const { return ui_chrome_; }
    // The address row sits in the title bar: vertical tabs, or 地址栏并入标题栏
    // while the tab strip is off (with tabs on it keeps its own row for now).
    bool TitleAddress() const {
        return vertical_tabs_ || (!embedded_ && ui_chrome_.address_in_title && !ui_chrome_.show_tabs);
    }
    // The horizontal tab strip is drawn / hit-tested in the title bar.
    bool TabStripShown() const { return !TitleAddress() && (ui_chrome_.show_tabs || embedded_); }
    bool CommandRowShown() const { return !embedded_ && ui_chrome_.command_row; }
    // 命令栏位置 底部: the command row is a full-width band above the status bar;
    // the sidebar, panes, details and docks end above it (BottomChromeHeight).
    bool CommandRowAtBottom() const { return CommandRowShown() && ui_chrome_.command_dock == 1; }
    // What the window keeps under the sidebar and panes: the status bar, and a
    // bottom command row. Settings pages draw no toolbar and use status_height_.
    float BottomChromeHeight() const { return status_height_ + (CommandRowAtBottom() ? bar_dip_ * scale_ : 0.0f); }
    bool SelectionChipFloats() const { return !embedded_ && !CommandRowShown() && ui_chrome_.selection_float; }
    // The floating selection chip (empty unless SelectionChipFloats and something is selected).
    ToolbarSelectionChip FloatingSelectionChip(float w, float h, int selected, int action_count) const;
    // Its plate: 40 DIP tall around the chip's 32 DIP buttons.
    D2D1_RECT_F FloatingSelectionCard(const D2D1_RECT_F& chip) const {
        return D2D1::RectF(chip.left - 6.0f * scale_, chip.top - 4.0f * scale_, chip.right + 2.0f * scale_, chip.bottom + 4.0f * scale_);
    }
    // 并入地址栏: only while the address row has its own row.
    bool InlineCommands() const { return !embedded_ && !ui_chrome_.command_row && ui_chrome_.inline_commands && !TitleAddress(); }
    // v7 Git column: in the two bands a repository's 状态 column carries the Git
    // state (dot + short form) and the name loses its Git pill.
    bool GitColumn(const PaneViewModel& vm) const { return vm.git_column && InlineCommands(); }
    bool StatusColumnFor(const PaneViewModel& vm) const { return vm.cloud_status_column || GitColumn(vm); }
    // Two bands: with the commands in the address row and a single pane the
    // pane header has no row of its own (title and Git count are in the tab,
    // address and status bar; its view controls move into the address row).
    void SetPaneHeaderFolded(bool on) {
        if (embedded_) on = false;
        if (pane_header_folded_ == on) return;
        pane_header_folded_ = on;
        pane_header_height_ = (on ? 0.0f : 40.0f) * scale_;
    }
    bool PaneHeaderFolded() const { return pane_header_folded_; }
    // 侧边栏 浮起 / 隐藏: no docked column; the full sidebar only as the peek overlay.
    bool SidebarUndocked() const { return !embedded_ && ui_chrome_.sidebar_mode != 0; }
    // 侧边栏位置 右侧: the sidebar column (and the docked assistant beside it)
    // sits at the window's right edge; panes, extension dock and details move
    // left of it. Every sidebar rect is derived from SidebarRect, so callers
    // test both edges instead of assuming left = 0.
    bool SidebarOnRight() const { return !embedded_ && ui_chrome_.sidebar_side == 1; }
    // What the sidebar column takes from the left / right edge of the window.
    float SidebarLeadingInset(float window_width) const {
        return SidebarOnRight() ? 0.0f : EffectiveSidebarWidth(window_width);
    }
    float SidebarTrailingInset(float window_width) const {
        return SidebarOnRight() ? EffectiveSidebarWidth(window_width) : 0.0f;
    }
    // 详情窗格位置 底部: the details card spans the pane column under the list
    // (preview well on its left, metadata on its right) instead of standing at
    // the right edge. Embedded hosts (the picker) keep their right-hand preview.
    bool DetailsAtBottom() const { return !embedded_ && ui_chrome_.details_dock == 1; }
    // 扩展面板位置 底部: the extension dock is a band under the pane column
    // (under a bottom details card too) instead of a column right of it.
    // dock_override: -1 follow ui_chrome_.extension_dock, 0 right, 1 bottom.
    bool ExtensionDockAtBottomFor(int dock_override) const {
        if (embedded_) return false;
        const int effective = (dock_override == 0 || dock_override == 1)
            ? dock_override : ui_chrome_.extension_dock;
        return effective == 1;
    }
    bool ExtensionDockAtBottom() const { return ExtensionDockAtBottomFor(extension_dock_override_); }
    // The title brand lines up with a docked sidebar (vertical tabs, or 侧边栏通顶,
    // whose column then runs from the window top); a sidebar on the right
    // leaves the brand at its own width.
    bool BrandAligned() const {
        return (vertical_tabs_ || SidebarFullHeight()) && !SidebarUndocked() && !SidebarOnRight();
    }
    bool StatusBarShown() const { return embedded_ || ui_chrome_.status_bar; }
    float StatusHeightDip() const { return embedded_ ? embedded_bottom_dip_ : ui_chrome_.status_bar ? 28.0f : 0.0f; }
    // 收藏栏: one more row under the command row (never in embedded hosts).
    void SetFavoritesBar(bool on) {
        favorites_bar_ = on && !embedded_;
        toolbar_height_ = ToolbarHeightDip() * scale_;
    }
    bool FavoritesBarShown() const { return favorites_bar_; }
    // The bar hidden, the address bar ends in ★⌄ (the favorites dropdown).
    bool FavoritesButtonShown() const { return !favorites_bar_ && !embedded_; }
    D2D1_RECT_F AddressFavoritesRect(float window_width) const {
        const D2D1_RECT_F a = ToolbarLayoutAt(window_width, 0).address_text;
        return D2D1::RectF(a.right - 32 * scale_, a.top + 4 * scale_, a.right - 4 * scale_, a.bottom - 4 * scale_);
    }
    FavoritesBarLayout FavoritesBarLayoutAt(const WindowViewModel& vm, float window_width) const;
    float NavigationHeightDip() const { return EmbeddedPickerLayout() ? 46.0f : embedded_ ? 44.0f : bar_dip_; }
    // 工具栏行高 (ui_bar_height): the address and command rows, 36..52 DIP.
    void SetBarHeightDip(float dip) {
        dip = std::clamp(dip, 36.0f, 52.0f);
        if (bar_dip_ == dip) return;
        bar_dip_ = dip;
        SetScale(scale_);
    }
    float BarHeightDip() const { return embedded_ ? 44.0f : bar_dip_; }
    bool EmbeddedPickerLayout() const { return embedded_ && embedded_picker_layout_; }
    // 侧边栏通顶: a docked sidebar (and the assistant docked beside it) runs
    // from the title bar down; the address, command and favorites rows, and a
    // bottom command row, stand over the panes only (concept v5 sidebar_full).
    bool SidebarFullHeight() const { return !embedded_ && ui_chrome_.sidebar_full && ui_chrome_.sidebar_mode == 0; }
    // 面板做成卡片 (ui_panel_cards); it takes effect over a wallpaper (DrawPanelCards).
    bool PanelCardsShown() const { return !embedded_ && ui_chrome_.panel_cards; }
    // This frame draws the sidebar card up through the title bar (DrawPanelCards):
    // the brand and the sidebar toggle keep a gap from its edges.
    bool panel_cards_through_ = false;
    // 标题式地址栏: the address in the title bar (tabs off) reads as the folder's
    // title over small crumbs; vertical tabs keep the field.
    bool AddressTitleStyle() const { return ui_chrome_.address_title && TitleAddress() && !vertical_tabs_; }
    // The main window's chrome rows run the full width, the sidebar below
    // them (ui_modes_mockup); the picker does the same; other embedded hosts,
    // and 侧边栏通顶, keep the rows beside the sidebar.
    bool FullWidthRows() const { return (!embedded_ && !SidebarFullHeight()) || EmbeddedPickerLayout(); }
    float ToolbarLeft(float width) const { return FullWidthRows() ? 0.0f : SidebarLeadingInset(width); }
    float ToolbarRight(float width) const { return FullWidthRows() ? width : width - SidebarTrailingInset(width); }
    float ToolbarSpan(float width) const { return ToolbarRight(width) - ToolbarLeft(width); }
    // What a full-height sidebar keeps under it: only the status bar.
    float SidebarBottomChromeHeight() const { return SidebarFullHeight() ? status_height_ : BottomChromeHeight(); }
    // New / Sort / Filter fold to icons (narrow toolbar, or 按钮文字 off).
    bool ToolbarCompact(float width) const { return !ui_chrome_.toolbar_labels || ToolbarSpan(width) < 600.0f * scale_; }
    float ToolbarHeightDip() const {
        // Address row (工具栏行高, unless it moved into the title bar) + command row.
        return (embedded_ ? NavigationHeightDip()
                          : (TitleAddress() ? 0.0f : bar_dip_) + (ui_chrome_.command_row && ui_chrome_.command_dock != 1 ? bar_dip_ : 0.0f)) +
               (favorites_bar_ ? kFavoritesBarHeightDip : 0.0f) +
               (embedded_ ? embedded_band_dip_ : 0.0f);
    }
    // Embedded only: an empty band under the address row that the host draws
    // (the picker's jump strip). The panes start below it.
    void SetEmbeddedBand(float dip) { if (embedded_band_dip_ != dip) { embedded_band_dip_ = dip; SetScale(scale_); } }
    float EmbeddedBandDip() const { return embedded_ ? embedded_band_dip_ : 0.0f; }
    void SetEmbeddedPickerRecent(float dip) { embedded_picker_recent_dip_ = std::max(0.0f, dip); }
    float EmbeddedPickerRecentHeight() const { return EmbeddedPickerLayout() ? embedded_picker_recent_dip_ * scale_ : 0.0f; }
    D2D1_RECT_F EmbeddedPickerRecentRect(const D2D1_RECT_F& pane) const {
        const float top = pane.top + pane_header_height_;
        return D2D1::RectF(pane.left, top, pane.right, top + EmbeddedPickerRecentHeight());
    }
    // Picker hierarchy only: full-width navigation/strip, sidebar starts at body.
      // Recent cards reserve space below the pane header, independently of the strip.
    void SetEmbeddedPickerLayout(bool on, float strip_dip = 36.0f) {
        embedded_picker_layout_ = on;
        embedded_picker_strip_dip_ = strip_dip;
        SetScale(scale_);
    }
    // Hosted inside another window (the file picker): no title bar, tabs,
    // command row, status bar or details panel; only the address row, the
    // sidebar and the pane. `top_dip` is the host's own strip above the
    // address row and `bottom_dip` its footer below the panes.
    void SetEmbedded(float top_dip, float bottom_dip);
    bool Embedded() const { return embedded_; }
    bool VerticalTabs() const { return vertical_tabs_; }
    // Collapse/expand; `animate` eases the width (skipped when the system
    // turns animations off). Re-setting the current state is a no-op.
    void SetSidebarCollapsed(bool on, bool animate = false);
    bool SidebarCollapsed() const { return sidebar_collapsed_; }
    bool SidebarAutoCollapsed(float window_width) const {
        return window_width / scale_ < kSidebarRailWindowDip;
    }
    bool SidebarRailVisible(float window_width) const {
        return SidebarAutoCollapsed(window_width) || sidebar_collapsed_ || SidebarUndocked();
    }
    bool SidebarAnimating() const { return collapse_anim_; }
    // Hover peek: the collapsed rail shows the full sidebar as an overlay
    // above the panes without relayout.
    void SetSidebarPeek(bool on, bool pinned = false) {
        sidebar_peek_ = on;
        sidebar_peek_pinned_ = on && pinned;
    }
    // 浮起: the pointer rests in the left-edge strip that opens the overlay.
    // Returns whether the edge hint changed (the caller repaints).
    bool SetSidebarEdgeHot(bool hot) {
        if (sidebar_edge_hot_ == hot) return false;
        sidebar_edge_hot_ = hot;
        return true;
    }
    bool SidebarPeek() const { return sidebar_peek_; }
    bool SidebarPeekPinned() const { return sidebar_peek_pinned_; }
    bool SidebarPeekVisible(float window_width) const {
        return sidebar_peek_ && SidebarRailVisible(window_width) &&
               (SidebarAutoCollapsed(window_width) || !collapse_anim_);
    }
    // Expanded width, ignoring the collapse state.
    float SidebarFullWidth(float window_width) const;
    // Toolbar geometry honoring the vertical-tabs split (row 1 in the title bar).
    ToolbarLayout ToolbarLayoutAt(float w, float create_width, float filter_expand = 0.0f) const;
    // Selection chip of the toolbar (empty while nothing is selected).
    ToolbarSelectionChip SelectionChipAt(const ToolbarLayout& layout, float width, int selected,
                                         int action_count) const;
    // 0 = default width; otherwise the minimum search field width in DIP.
    void SetSearchBarMinWidth(float dip) { search_min_dip_ = dip; }
    // 尺寸 › 搜索框宽度: 0 = automatic (a share of the row), else DIP.
    void SetSearchBarWidth(float dip) { search_pref_dip_ = (std::max)(0.0f, dip); }
    float SearchBarWidth() const { return search_pref_dip_; }
    void SetNavigationForward(bool enabled) { navigation_can_forward_ = enabled; }
    // Search master switch off: no search field in the toolbar.
    void SetSearchHidden(bool hidden) { search_hidden_ = hidden; }
    bool SearchHidden() const { return search_hidden_; }
    // The picker's 搜索或跳转 box while active: the search field spans the address
    // row (breadcrumb and refresh give way), as the HTML .srch.wide.
    void SetSearchSpansAddress(bool on) { search_spans_address_ = on; }
    // The active search field's parts; the picker's box has no mode or options
    // chips, only its scope, the input and a trailing Esc keycap / clear button.
    AddressSearchLayout AddressSearchLayoutFor(D2D1_RECT_F field) const;
    // Toolbar "Group" button: -1 hidden, 0 not grouped, 1..4 app::GroupBy value.
    void SetToolbarGroup(int group_by) { toolbar_group_ = group_by; }
    // 自定义工具栏 → 排序与筛选: which of 排序 / 筛选 / 分组 the toolbar shows
    // (the caller already forces an active filter or grouping on).
    void SetToolbarView(bool sort, bool filter, bool group, std::array<int, 3> order = {0, 1, 2}) {
        toolbar_show_sort_ = sort;
        toolbar_show_filter_ = filter;
        toolbar_show_group_ = group;
        toolbar_view_order_ = order;
    }
    // 自定义工具栏: the New button's main action (0 folder, 1 the type made
    // last, 2 menu only), whether that last type was a text document, and how
    // many commands are pinned.
    void SetToolbarPrefs(int new_primary, bool last_text, int pin_count) {
        new_primary_ = new_primary;
        new_last_text_ = last_text;
        pin_count_ = pin_count;
    }
    // The two bands' 新建 ▾ always opens the menu (v7); the command row keeps the choice.
    int NewPrimary() const { return InlineCommands() ? 2 : new_primary_; }
    // Pinned apps: where they start among the pins, and drop mode with its label.
    void SetToolbarApps(int app_from, bool drop_mode, std::wstring drop_label) {
        pin_app_from_ = app_from;
        pin_drop_mode_ = drop_mode;
        pin_drop_label_ = std::move(drop_label);
    }
    // The user's separators between pinned tools (bit i: before pin i).
    void SetToolbarViewSlots(std::array<int,3> slots) { pin_view_slots_ = slots; }
    void SetToolbarRightFrom(int slot) { pin_right_from_ = slot; }
    void SetToolbarSeparators(uint64_t mask) { pin_separators_ = mask; }
    void SetToolbarHiddenPins(uint64_t mask) { pin_hidden_ = mask; }
    // The pinned actions' names (empty for toggles), for labelled pins in a bottom command row.
    void SetToolbarPinNames(std::vector<std::wstring> names) { pin_names_ = std::move(names); }
    float ToolbarPinLabelWidth() const;
    // Selection chip input for the toolbar layout (the row reserves its room).
    // `names`: the actions' bare names, for the two bands' labelled floating chip.
    void SetToolbarSelection(int selected, int action_count, std::vector<std::wstring> names = {}) {
        selection_count_ = selected;
        selection_actions_ = action_count;
        selection_names_ = std::move(names);
    }
    float SelectionChipLabelWidth(float width, int selected) const;
    std::wstring NewButtonLabel() const;
    const wchar_t* NewButtonGlyph() const;
    int ToolbarGroup() const { return toolbar_group_; }
    // Drum "Group by" picker drawn over everything (app/group_wheel_ui.cpp).
    GroupWheel& GroupWheelPicker() { return group_wheel_; }
    // Ctrl+` window switcher drawn over everything (app/window_switcher_ui.cpp, M7d).
    WindowSwitcherView& WindowSwitcher() { return window_switcher_; }
    // Ctrl+Tab recent tabs panel (app/window_switcher_ui.cpp, ui modes step 7).
    TabMruView& TabMru() { return tab_mru_; }
    // 圆角 (ui_radius, 4 in 专注): controls, rows, flyouts and the window
    // corners this many DIP rounder, as the mockup's --r-ctl 8 + radius.
    void SetCornerRadiusDip(float dip) noexcept { corner_extra_dip_ = std::clamp(dip, 0.0f, 12.0f); }
    // 间距 (ui_spacing): the gap around and between the panes, sidebar,
    // details and extension panel (4 DIP by default; the mockup's --sp).
    void SetPaneGapDip(float dip) noexcept {
        gap_dip_ = std::clamp(dip, 0.0f, 8.0f);
        gap_ = gap_dip_ * scale_;
    }
    // Ctrl+Shift+O window overview, under the switcher (app/window_overview_ui.cpp, M7e).
    WindowOverviewView& WindowOverview() { return window_overview_; }
    float ToolbarGroupWidth(float w) const;
    std::wstring ToolbarGroupLabel() const;   // "Group: Date" text of the active chip
    float SearchBarMinWidth() const { return search_min_dip_; }
    D2D1_RECT_F SidebarToggleRect(float w) const;
    // The window's dot and name in the title bar (M7c). Without room for the
    // name (the icon rail) only a dot on the corner of the mark or of the
    // sidebar toggle shows; `hit` is then the mark, or the dot itself.
    struct WindowIdentityGeometry {
        D2D1_RECT_F hit{};  // empty: not shown
        D2D1_POINT_2F dot{};
        float dot_radius = 0.0f;
        bool compact = false;
    };
    WindowIdentityGeometry WindowIdentityLayout(const WindowViewModel& vm, float w) const;
    D2D1_RECT_F WindowIdentityRect(const WindowViewModel& vm, float w) const { return WindowIdentityLayout(vm, w).hit; }
    float PaneHeaderHeight() const { return pane_header_height_; }
    // Height the focused pane's banner strip took in the last frame (one or
    // two lines plus its gap); 0 before any frame or without a banner.
    float FocusedPaneBannerHeight() const { return focused_banner_height_; }
    float ColumnHeaderHeight() const { return column_header_height_; }
    float RowHeight() const { return row_height_; }
    void ReconcileWallAnchor(PaneViewModel& vm, const D2D1_RECT_F& bounds) const;
    float ListRowHeightDip(const PaneViewModel& vm) const;
    // Same, but aware of the two-line (name + path) narrow search layout; icon
    // grids get their name block and icon size (the pane's ViewLayout inputs).
    ViewLayoutParams ListRowHeightDip(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // File-list row height preference (DIPs); survives SetScale recompute.
    void SetRowHeightDip(float dip) {
        row_height_dip_ = std::clamp(dip, 24.0f, 48.0f);
        row_height_ = row_height_dip_ * scale_;
    }
    // Staging-tray deck icon edge preference (DIPs); single-item decks add 8.
    void SetTrayIconDip(float dip) { tray_icon_dip_ = std::clamp(dip, 32.0f, 64.0f); }
    float TrayIconDip() const { return tray_icon_dip_; }
    // The gap around the panes (间距), as the layout and the splitters use it.
    float Margin() const { return gap_; }

    // Right details panel: toggled from the view menu; ContentRect shrinks.
    // animate: the panel's width rides the smooth spring (motion v2 "layout").
    void SetDetailsPanelVisible(bool visible, bool animate = false) {
        if (visible != details_visible_ && animate && motion::SystemAnimationsEnabled()) {
            details_from_ = details_value_;
            details_anim_start_ = motion::NowMs();
            details_anim_ = true;
        } else if (!details_anim_) {
            details_value_ = visible ? 1.0f : 0.0f;
        }
        details_visible_ = visible;
        if (!visible) details_preview_bounds_ = {};
    }
    bool DetailsPanelActive() const noexcept { return details_visible_ || details_anim_; }
    void SetEmbeddedPickerPreviewForced(bool forced) { embedded_picker_preview_forced_ = forced; }
    void SetEmbeddedPickerPreviewMinDip(float min_dip) { embedded_picker_preview_min_dip_ = min_dip; }
    // Preferred width, capped by the window so the file list keeps a usable width.
    float DetailsPanelWidth(float window_w) const;
    // What the bottom dock takes from the pane column (card + gap); 0 while the
    // panel is off, docked right, or the column is too short for it.
    float DetailsPanelHeight(float window_w, float window_h) const;
    void SetDetailsPanelHeight(float height_dip) {
        details_height_ = std::clamp(height_dip, kDetailsMinHeightDip, kPanelWidthMaxDip);
    }
    float DetailsMaxHeightDip(float window_w, float window_h) const;
    void SetDetailsPanelWidth(float width_dip) {
        details_width_ = std::clamp(width_dip, EmbeddedPickerLayout() ? 236.0f : kDetailsMinWidthDip, kPanelWidthMaxDip);
    }
    // Splitter drag limits in DIPs for the current window size.
    float SidebarMaxWidthDip(float window_w) const;
    float DetailsMaxWidthDip(float window_w) const;
    float SidebarWidthDip() const { return sidebar_width_dip_; }
    // Unclipped content height (DIPs) of the details panel, for wheel clamping.
    float DetailsContentHeightDip(const WindowViewModel& vm, float w, float h);
    bool CachedPreviewProperties(const std::wstring& path, uint64_t modified, uint64_t size,
                                 std::vector<PreviewProperty>& properties) {
        return details_cache_.CachedProperties(path, modified, size, properties);
    }
    D2D1_RECT_F DetailsPanelRect(float w, float h) const;
    // Inside the details card: the metadata column, which lays out as the
    // right-hand panel does with the well off, and (docked at the bottom with a
    // preview) the well on its left. Docked right the whole card is the column.
    struct DetailsSplit { D2D1_RECT_F info{}; D2D1_RECT_F well{}; };
    DetailsSplit DetailsSplitOf(const D2D1_RECT_F& card, const DetailsPanelView& d) const;
    // The panes' column before the bottom details dock takes its share.
    D2D1_RECT_F PaneColumnRect(float w, float h) const;

    D2D1_RECT_F ContentRect(float w, float h) const;
    // dock_override: -1 follow user preference (ui_chrome_.extension_dock), 0 right, 1 bottom.
    void SetExtensionDockVisible(bool visible, int dock_override = -1) {
        extension_dock_visible_ = visible;
        extension_dock_override_ = visible && (dock_override == 0 || dock_override == 1) ? dock_override : -1;
    }
    // Where an extension panel docks (empty when the window cannot fit it
    // beside or under a list of minimum size; the panel then floats).
    D2D1_RECT_F ExtensionDockRectFor(float w, float h, int dock_override = -1) const;
    D2D1_RECT_F ExtensionDockRect(float w, float h) const;
    D2D1_RECT_F PaneListRect(const D2D1_RECT_F& pane_bounds, float extra_top = 0.0f,
                             ViewMode mode = ViewMode::Details) const;
    D2D1_RECT_F PaneListRect(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    D2D1_RECT_F FilterBoxRect(const D2D1_RECT_F& pane_bounds,
                              float expand = 1.0f) const;
    // wall: the segment also holds the photo wall button (PaneWallRect), so
    // details and icons sit one step further left.
    D2D1_RECT_F PaneMediumIconsRect(const D2D1_RECT_F& pane_bounds,
                                    float filter_expand = 1.0f, bool wall = false) const;
    D2D1_RECT_F PaneZoomChipRect(const PaneViewModel& pane, const D2D1_RECT_F& bounds) const;
    D2D1_RECT_F PaneExpandRect(const D2D1_RECT_F& bounds) const;
    D2D1_RECT_F PaneCloseRect(const D2D1_RECT_F& bounds) const;
    D2D1_RECT_F PaneViewButtonRect(const D2D1_RECT_F& pane_bounds,
                                   float filter_expand = 1.0f) const;
    D2D1_RECT_F PaneDetailsRect(const D2D1_RECT_F& pane_bounds,
                                     float filter_expand = 1.0f, bool wall = false) const;
    // The segment's photo wall button, left of the view menu; empty outside
    // main window panes (vm.size_control).
    D2D1_RECT_F PaneWallRect(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // The photo wall suggestion card under the pane header and its switch /
    // never-again parts; all empty while it is not shown.
    // Photo wall suggestion card under the pane header (P2 maybeSuggest).
    // alpha 0 = not shown; animating = it is fading in or out.
    struct WallHintRects { D2D1_RECT_F card{}, button{}, close{}, text{}, automatic{}; float alpha = 0.0f; bool animating = false; };
    WallHintRects PaneWallHintRects(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // Icon views: the header's size slider (empty when hidden). Panes under
    // 440 DIP show PaneSizeButtonRect instead, which opens it over the title.
    D2D1_RECT_F PaneSizeSliderRect(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    D2D1_RECT_F PaneSizeButtonRect(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // Icon size (DIP) under x on that slider; presets catch it nearby. 0 = no slider.
    float PaneSizeSliderValueAt(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds, float x) const;
    // Right end of the header title, left of the view controls.
    D2D1_COLOR_F GlassPaneTitleInk(D2D1_RECT_F area, bool dark, D2D1_COLOR_F fallback);
    float PaneHeaderTitleRight(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // Column view geometry for a pane. When active, PaneBodyBounds replaces
    // the pane bounds for the regular list (header stays full width).
    ColumnStripLayout ColumnStripGeometry(const PaneViewModel& vm,
                                          const D2D1_RECT_F& pane_bounds) const;
    D2D1_RECT_F PaneBodyBounds(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    float ColumnStripScrollPx(const ColumnStripColumnView& column, float view_h) const;
    float ColumnStripMaxScrollPx(const ColumnStripColumnView& column, float view_h) const;
    // Height of the scrolling row area inside a column rect (below its caption).
    float ColumnStripViewHeight(const D2D1_RECT_F& column_rect) const;
    // Horizontal scrollbar of the ancestor strip; false when it does not overflow.
    bool ColumnStripHScrollRects(const ColumnStripLayout& layout, D2D1_RECT_F& track,
                                 D2D1_RECT_F& thumb) const;
    D2D1_RECT_F FilterEditRect(const D2D1_RECT_F& pane_bounds,
                               float expand = 1.0f, bool has_text = false) const;
    D2D1_RECT_F FilterClearRect(const D2D1_RECT_F& pane_bounds, float expand) const;

    D2D1_RECT_F DetailsPreviewBounds() const { return details_preview_bounds_; }
    // The operation pill as last drawn (client px; empty when not shown), and
    // its pop when the operation card lands in it.
    D2D1_RECT_F TaskPillRect() const { return task_pill_rect_; }
    POINT TaskPillCenter() const {
        const auto& r = task_pill_rect_;
        return POINT{std::lround((r.left + r.right) * 0.5f),
                     std::lround((r.top + r.bottom) * 0.5f)};
    }
    // Eased display value for the pill's 0..100 progress. The engine keeps its
    // 80 ms notification cadence; this only smooths what is painted.
    bool TaskPillProgressMoving() const { return task_pill_progress_moving_; }
    bool TaskPillProgressOnly() const { return task_pill_progress_moving_ && !task_pill_pop_at_; }
    // The pill owns a local repaint while either its eased progress or its
    // completion pop is changing. Both are confined to the pill card.
    bool TaskPillAnimating() const {
        return task_pill_rect_.right > task_pill_rect_.left &&
               (task_pill_progress_moving_ || task_pill_pop_at_ != 0);
    }
    LONG TaskPillDamagePad() const {
        return static_cast<LONG>(std::ceil((task_pill_pop_at_ ? 32.0f : 4.0f) * scale_));
    }
    bool TaskPillDamageOnly(const RECT& damage_px) const;
    void RenderTaskPillOnly(const WindowViewModel& vm, const D2D1_RECT_F& full, const Theme& theme);
    void PopTaskPill() {
        if (motion::SystemAnimationsEnabled()) {
            task_pill_landing_ = true;
            task_pill_pop_at_ = motion::NowMs();
        }
    }
    // Highlight glides and copy confirmations (ui_motion.h). True while another
    // frame is needed; false once everything has settled, so idle stays idle.
    // Owner-drawn text fields (Settings > 快捷键 search): milliseconds until
    // the caret should toggle, 0 when no drawn caret is showing.
    UINT CaretBlinkDueMs() const { return caret_due_ms_; }
    CaretBlink& Blink() { return blink_; }
    uint64_t SceneSerial() const { return motion_frame_; }
    bool CanCacheCaret() const { return !frame_partial_ && !last_marquee_active_; }
    bool CanBlinkInPlace() const {
        return blink_.frame == motion_frame_ && !frame_partial_ && !last_marquee_active_ &&
               !NonHoverMotionActive() && !hover_frame_ms_ && hover_card_rect_.right <= hover_card_rect_.left &&
               !sidebar_peek_ && !window_overview_.IsOpen() && !window_switcher_.IsOpen() &&
               !tab_mru_.IsOpen() && !ai_panel_.FloatingVisible();
    }
    void UseLocalCaretTimer() { caret_due_ms_ = 0; }
    void PaintShortcutCaret() {
        painter_.FillRoundedRect(blink_.shortcut.ink, 0, blink_.shortcut.color);
    }
    uint64_t ThumbnailRetryDeadline() { return thumbnail_cache_.WindowRetryDeadline(notify_hwnd_); }
    // Input owns the final geometry; do not let a visual transition delay it.
    bool FinishContentMotion() {
        bool active = false;
        for (auto& morph : view_morph_) active = morph.Finish() || active;
        return active;
    }
    UINT TaskPillWakeDueMs(ULONGLONG now) const {
        if (!task_pill_done_at_ || now - task_pill_done_at_ >= task_pill_hold_ms_) return 0;
        return static_cast<UINT>(task_pill_hold_ms_ - (now - task_pill_done_at_));
    }
    bool TickMotion(ULONGLONG now) {
        // Glides run on the NowMs clock; `now` (GetTickCount64) serves the
        // task pill and copy feedback below.
        const uint64_t motion_now = motion::NowMs();
        bool active = sidebar_pill_.Active(motion_now) || settings_nav_pill_.Active(motion_now) ||
                      settings_nav_hover_.Active(motion_now) || collapse_anim_ || details_anim_ ||
                      ai_panel_.Animating();
        for (const auto& entry : settings_segment_motion_) active = active || entry.second.Active(motion_now);
        for (const auto& m : list_hover_motion_) active = active || m.Active(motion_now);
        for (const auto& m : list_shift_) active = active || m.Active(motion_now);
        for (const auto& m : view_morph_) active = active || m.Active(motion_now);
        for (const auto& m : link_pill_motion_) active = active || m.Active(motion_now);
        // The completed summary stays readable for 12 seconds, but that is
        // a deadline, not 12 seconds of animation. Only the pop needs frames.
        if (TaskPillAnimating() && (task_pill_progress_moving_ ||
            motion_now - task_pill_pop_at_ < TaskPillPopMs() + 40)) active = true;
        bool ticked = false;
        if (copy_feedback_.Tick(now)) ticked = true;
        if (group_wheel_.Tick(motion_now)) ticked = true;
        if (folder_thumbnail_cache_.Tick(now)) ticked = true;
        ticks_active_ = ticked;
        active = active || ticked;
        if (motion_now < tab_motion_until_) active = true;
        if (motion_now < row_leave_until_) active = true;
        if (motion_now < mtime_flash_until_) active = true;
        if (motion_now < splitter_motion_until_) active = true;
        if (motion_now < spring_ring_until_) active = true;
        if (motion_now < asst_think_.until) active = true;
        // Sidebar pill/plate, toolbar plates, column cascade, details sweep:
        // their last frame asked for another (RequestMotionFrame).
        if (motion_frame_wanted_) active = true;
        // Decoration only: loading placeholders shimmer (and must appear on
        // time) while a pane enumerates, the folder size skeleton and the
        // scanning label breathe, the pill's indeterminate ring spins. These
        // are fine at 30 fps (DecorativeMotionOnly), so they do not repaint
        // the whole window at the display rate for up to ten seconds.
        const bool decor = list_loading_active_ || folder_size_anim_active_ || task_pill_spinning_ ||
                           ai_panel_.WantsDecorFrame();
        decorative_only_ = decor && !active;
        return active || decor;
    }
    // The last TickMotion found nothing but decorative motion running.
    bool DecorativeMotionOnly() const { return decorative_only_; }
    D2D1_RECT_F HoverMotionPositionForTest() const { return list_hover_motion_[0].Current(); }

    // Partial redraw (plans/Pulse_局部重绘方案.md). Only a quiet window
    // redraws part of itself: nothing moves but the list hover plates and no
    // overlay is up, now or in the frame before. Anything else is a full frame.
    bool PartialRedrawSafe(const WindowViewModel& vm) const;
    struct FramePerf {
        uint64_t render_us = 0;
        uint64_t pane_us = 0;
        uint64_t list_us = 0;
        // Row phases are disjoint; name_* is nested within row_text_us.
        uint64_t row_prepare_us = 0, row_icons_us = 0, row_text_us = 0, row_columns_us = 0;
        uint64_t name_fit_us = 0, name_draw_us = 0;
        uint64_t row_prepare_fallbacks = 0, row_icons_fallbacks = 0;
        uint64_t row_text_fallbacks = 0, row_columns_fallbacks = 0;
        uint32_t list_rows = 0;
        uint32_t name_draws = 0;
    };
    const FramePerf& LastFramePerf() const { return frame_perf_; }
    void ResetFramePerf() { frame_perf_ = {}; }
    // Where a row hover change in a details list repaints: both rows as drawn
    // in the last full frame and the plate's path. False: redraw everything.
    bool HoverRowDamage(int pane_index, int old_source, int new_source, D2D1_RECT_F* out) const;
    // A frame while only hover plates glide: their paths. False otherwise.
    bool HoverMotionDamage(D2D1_RECT_F* out) const;
    // Steady marquee box drag (unchanged selection, scroll, list viewport, and glass luma):
    // tight union of previous & current marquee rects clipped to the active pane list.
    bool MarqueePartialDamage(const WindowViewModel& vm, D2D1_RECT_F* out) const;
    // The frame about to render redraws only `damage` (client px; null: all).
    void SetFrameDamage(const D2D1_RECT_F* damage) {
        frame_partial_ = damage != nullptr;
        if (damage) frame_damage_ = *damage;
    }
    // Where the rows in PaneViewModel::landing_names were drawn in the last
    // frame (window px: icon left, row top/right/bottom).
    const std::vector<D2D1_RECT_F>& LandingRects() const { return landing_rects_; }
    void RefreshFolderThumbnails() { folder_thumbnail_cache_.Refresh(); }
    // A preview pack was installed, removed or switched: files that had no
    // thumbnail may have one now, so cached results are dropped.
    void RenameImageThumbnail(const std::wstring& from, const std::wstring& to, uint64_t modified, uint64_t size) {
        thumbnail_cache_.RenameImage(from, to, modified, size);
        hover_cache_.RenameImage(from, to, modified, size);
    }
    void EvictThumbnails() { thumbnail_cache_.Evict(); hover_cache_.Evict(); }
    auto FolderThumbnailDebugStats() { return folder_thumbnail_cache_.ReadDebugStats(); }
    void SetFolderThumbnailsEnabled(bool enabled) { folder_thumbnails_enabled_ = enabled; }
    // region = HitTestResult region of the button that copied, index its index.
    void NotifyCopied(int region, int index) {
        copy_feedback_.Trigger(region, index, GetTickCount64());
    }
    // The columns of the pane in this slot were just auto-fitted: they glide
    // there from the widths drawn last.
    void NoteColumnAutoFit(int pane_index) {
        if (pane_index < 0 || pane_index >= static_cast<int>(col_fit_.size()) || !motion::SystemAnimationsEnabled())
            return;
        auto& f = col_fit_[static_cast<size_t>(pane_index)];
        if (f.last_count <= 0) return;
        f.from = f.last;
        f.count = f.last_count;
        f.start = motion::NowMs();
    }

    // Date = modified. Values double as details_column_set.h bits: append only.
    // Status: cloud-file state (仅在云端 / 已在本地 / 始终保留), only drawn in
    // folders under a Cloud Files sync root (PaneViewModel::cloud_status_column).
    // Total: This PC's 总大小 (MainRenderer::ThisPcColumns), never a global column.
    // Media*: 媒体文件夹专用列 (MainRenderer::MediaColumns), never global
    // columns either; each sorts by the SortColumn of the same name.
    // Extension0..3: columns of extensions (pulse.columns, PaneViewModel::
    // extension_columns), appended after the others, display-only and never
    // in details_column_order.
    enum class ColumnKind : uint8_t { Name, Path, Date, Type, Size, Created, Accessed, Status, Total,
                                      MediaTaken, MediaDims, MediaCamera, MediaTitle, MediaArtist,
                                      MediaAlbum, MediaDuration, MediaFps,
                                      MediaTrack, MediaGenre, MediaYear, MediaBitrate, MediaSampleRate,
                                      MediaChannels, MediaCodec, MediaVertices, MediaFaces, MediaIso, MediaLens,
                                      Extension0, Extension1, Extension2, Extension3 };
    static constexpr bool IsMediaColumn(ColumnKind kind) noexcept {
        return kind >= ColumnKind::MediaTaken && kind <= ColumnKind::MediaLens;
    }
    static constexpr size_t kMaxExtensionColumns = 4;
    float Scale() const noexcept { return scale_; }
    static constexpr bool IsExtensionColumn(ColumnKind kind) noexcept {
        return kind >= ColumnKind::Extension0 && kind <= ColumnKind::Extension3;
    }
    static constexpr bool IsExtensionColumnValue(int kind) noexcept {
        return kind >= static_cast<int>(ColumnKind::Extension0) && kind <= static_cast<int>(ColumnKind::Extension3);
    }
    static constexpr size_t ExtensionColumnIndex(ColumnKind kind) noexcept {
        return static_cast<size_t>(kind) - static_cast<size_t>(ColumnKind::Extension0);
    }
    static SortColumn MediaSortColumn(ColumnKind kind) noexcept;
    struct MediaField { ColumnKind kind; float dip; int priority; };
    static std::span<const MediaField> MediaFields(int profile) noexcept;
    static std::wstring MediaColumnLabel(ColumnKind kind, uint8_t media_columns);
    DetailsColumnWidths ResizeMediaDetailsColumnDivider(const D2D1_RECT_F& bounds,
        const PaneViewModel& view, int divider, float cursor_x) const;
    static constexpr size_t kMaxDetailsColumns = 1 + 6 + kMediaSlots + kMaxExtensionColumns;
    static_assert(kDetailsColumnModified == 1u << static_cast<uint32_t>(ColumnKind::Date) &&
                  kDetailsColumnType == 1u << static_cast<uint32_t>(ColumnKind::Type) &&
                  kDetailsColumnSize == 1u << static_cast<uint32_t>(ColumnKind::Size) &&
                  kDetailsColumnCreated == 1u << static_cast<uint32_t>(ColumnKind::Created) &&
                  kDetailsColumnAccessed == 1u << static_cast<uint32_t>(ColumnKind::Accessed) &&
                  kDetailsColumnStatus == 1u << static_cast<uint32_t>(ColumnKind::Status));
    // Details columns in display order. Name is always first; Path only in
    // wide search views; then the shown metadata columns (modified, created,
    // accessed, type, size). Accessed, created, type, then modified are
    // dropped first when space is short.
    struct DetailsColumnLayout {
        float left = 0.0f;
        float right = 0.0f;
        std::array<float, kMaxDetailsColumns> widths{};
        std::array<ColumnKind, kMaxDetailsColumns> kinds{ColumnKind::Name, ColumnKind::Date,
                                        ColumnKind::Type, ColumnKind::Size, ColumnKind::Size,
                                        ColumnKind::Size, ColumnKind::Size, ColumnKind::Size};
        int count = 4;
        // Narrow search view: the folder path is drawn under the name.
        bool two_line = false;
        // Folder and search views: the optional columns after FirstOrderable()
        // follow details_column_order and can be dragged in the header.
        bool reorderable = false;
        int FirstOrderable() const { return Has(ColumnKind::Path) ? 2 : 1; }
        // Extension columns at the end: neither dragged nor drop targets.
        int extension_count = 0;
        int OrderableEnd() const { return count - extension_count; }

        float DividerX(int index) const {
            float x = left;
            for (int i = 0; i <= index && i < count - 1; ++i)
                x += widths[static_cast<size_t>(i)];
            return x;
        }
        int IndexOf(ColumnKind kind) const {
            for (int i = 0; i < count; ++i)
                if (kinds[static_cast<size_t>(i)] == kind) return i;
            return -1;
        }
        bool Has(ColumnKind kind) const { return IndexOf(kind) >= 0; }
        float Left(ColumnKind kind) const {
            const int i = IndexOf(kind);
            return i <= 0 ? left : DividerX(i - 1);
        }
        float Width(ColumnKind kind) const {
            const int i = IndexOf(kind);
            return i < 0 ? 0.0f : widths[static_cast<size_t>(i)];
        }
    };
    // Content-fitted metadata widths (DIP) measured from the current font,
    // language, DPI and date format; independent of row data so layout,
    // hit testing and painting always agree.
    struct ColumnAutoWidths {
        float date = 130.0f, type = 128.0f, size = 90.0f, created = 130.0f, accessed = 130.0f;
        float status = 112.0f;
    };
    ColumnAutoWidths AutoColumnWidths() const;
    float TypeChipWidthDip(const std::wstring& chip) const;
    // Cached max(LumaText, DWrite) advance for list cells (small=true: SmallFormat).
    float CellTextWidth(const std::wstring& text, bool small_text = false) const;
    void SetListStyle(bool smart_date, bool zebra, bool size_bar, bool tag_names,
                      bool selection_outline) {
        list_smart_date_ = smart_date; list_zebra_ = zebra; list_size_bar_ = size_bar;
        list_tag_names_ = tag_names; list_selection_outline_ = selection_outline;
        auto_widths_scale_ = -1.0f;
    }
    // 分屏时淡化非活动窗格 (Settings > 标签页): off draws every pane like the focused one.
    void SetDimInactivePanes(bool on) { dim_inactive_panes_ = on; }
    bool ListSmartDate() const { return list_smart_date_; }
    // 滚动时固定上级 (Settings > 列表): details tree folders pinned over the list.
    void SetTreeSticky(bool on) { tree_sticky_ = on; }
    // 滚动到最后一项之后 (Settings > 列表): lists that overflow scroll on past their end.
    void SetScrollPastEnd(bool on) { scroll_past_end_ = on; }
    // 修改时间提示 (mtime_hint.h).
    // 鼠标与选择: single click opens (names show a band), item check boxes.
    void SetItemClick(bool single_click, int name_band, bool check_boxes) {
        if (single_click == click_single_ && name_band == click_band_ && check_boxes == item_checks_) return;
        click_single_ = single_click;
        click_band_ = name_band;
        item_checks_ = check_boxes;
        auto_widths_scale_ = -1.0f;
    }
    bool SingleClickOpen() const { return click_single_; }
    // Details rows keep a gutter for the check box left of the tree chevron.
    float CheckGutterDip(const PaneViewModel& vm) const;
    // Tree indent plus the check gutter: how far a Details row's icon and name move right.
    float DetailsLeadDip(const PaneViewModel& vm, int view_index) const;
    // The check box of a row (Details: in the gutter at details_base_x; icon grids: the cell's corner).
    D2D1_RECT_F ItemCheckRect(const PaneViewModel& vm, const D2D1_RECT_F& cell, float details_base_x) const;
    D2D1_RECT_F HeaderCheckRect(float columns_left, float header_top) const;
    void SetMtimeHint(const MtimeHint& hint) {
        if (hint == mtime_hint_) return;
        mtime_hint_ = hint;
        auto_widths_scale_ = -1.0f;
        mtime_next_boundary_ = 0;
    }
    // A drawn mark's bucket changed (5 minutes passed, midnight, ...): repaint.
    bool MtimeBoundaryDue() {
        if (mtime_next_boundary_ == UINT64_MAX) return false;
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        const uint64_t now = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        if (now < mtime_next_boundary_) return false;
        mtime_next_boundary_ = UINT64_MAX;
        return true;
    }
    // Grid thumbnails: default-program badge and video playing time.
    void SetThumbnailBadges(bool on) { thumbnail_badges_ = on; }
    // Icon grids draw folders as cards (cover picture or tint); off = shell folder icons.
    void SetFolderCardStyle(bool on) { folder_card_style_ = on; }
    // Shots: lets the icon theme's pending SVG loads land before the frame is taken.
    bool WaitIconThemeIdle(uint32_t timeout_ms) { return icon_theme_cache_.WaitIdle(timeout_ms); }
    // 卡片封面 (0 mix, 1..7 a texture) and the card options under it.
    void SetFolderCardLook(int preset, bool photos, bool tags, bool fan, int glass) {
        folder_card_preset_ = preset; folder_card_photos_ = photos; folder_card_tags_ = tags; folder_card_fan_ = fan;
        folder_card_glass_ = glass;
    }
    // Default programs changed (SHCNE_ASSOCCHANGED).
    void InvalidateOpenWithIcons() {
        open_with_icons_.InvalidateAssociations();
        icon_cache_.InvalidateAssociations();
    }
    // List-row hover buttons the user keeps: bit 0 star, bit 1 new tab, bit 2 more.
    // Bits 0-2 visible buttons, bits 3-8 their order (app::RowActionMask).
    void SetRowActions(unsigned mask) { row_actions_ = mask & 0x1FFu; }
    // Optional details columns (details_column_set.h bits).
    void SetDetailsColumns(uint32_t mask) { details_columns_ = NormalizeDetailsColumns(mask); }
    uint32_t DetailsColumnsMask() const { return details_columns_; }
    // Their display order (details_column_set.h), dragged in the header.
    void SetDetailsColumnOrder(const DetailsColumnOrder& order) {
        details_order_ = NormalizeDetailsColumnOrder(order);
    }
    const DetailsColumnOrder& DetailsColumnOrderValue() const { return details_order_; }
    // Which stored slot holds a column's manual width (-1: flexible / none).
    // Folder views: DetailsColumnWidths order. Search views: 0 name, 1 modified,
    // 2 type, 3 size.
    static int ManualColumnSlot(ColumnKind kind, bool search_view) noexcept;
    // Header drag: the insertion slot (column index the dragged column would
    // go before; count = after the last) nearest to x for column `from`, or
    // -1 when the drop would not change the order. *line_x gets the
    // insertion line's x.
    static int ColumnDropSlot(const DetailsColumnLayout& layout, int from, float x,
                              float* line_x = nullptr) noexcept;
    // The order after dropping column `from` at `slot` (ColumnDropSlot).
    static DetailsColumnOrder ReorderedColumns(const DetailsColumnLayout& layout,
                                               const DetailsColumnOrder& order, int from, int slot) noexcept;
    // Columns shown by the last painted Details header of a pane: bit
    // (1 << ColumnKind), plus bit 8 for the two-line search layout. 0 = unknown.
    uint32_t PaintedColumnMask(int pane_index) const {
        return pane_index >= 0 && pane_index < static_cast<int>(painted_columns_.size())
            ? painted_columns_[static_cast<size_t>(pane_index)] : 0u;
    }
    // Whether the hovered row's name was drawn shortened in the pane's last
    // painted frame. Unknown (that row not painted as hovered yet) counts as
    // shortened, so the full-name tooltip is never lost.
    bool HoveredNameTruncated(int pane_index, int source_index) const {
        if (pane_index < 0 || pane_index >= static_cast<int>(hover_names_.size())) return true;
        const HoverNamePaint& painted = hover_names_[static_cast<size_t>(pane_index)];
        return painted.source != source_index || painted.truncated;
    }
    // Double-click on a divider: drop the manual widths on both sides so the
    // columns return to their fitted widths.
    void AutoFitColumnDivider(const D2D1_RECT_F& pane_bounds,
                              DetailsColumnWidths& dividers, bool search_view,
                              std::array<float, 4>& search_dividers, int divider_index,
                              bool status_column = false) const;
    DetailsColumnLayout DetailsColumns(
        const D2D1_RECT_F& pane_bounds,
        const DetailsColumnWidths& dividers = {},
        bool search_view = false,
        const std::array<float, 4>& search_dividers = {},
        bool status_column = false, uint32_t mask_override = kDefaultMediaSelection) const;
    DetailsColumnLayout DetailsColumns(const D2D1_RECT_F& pane_bounds,
                                       const PaneViewModel& vm) const;
    DetailsColumnLayout BaseDetailsColumns(const D2D1_RECT_F& pane_bounds,
                                           const PaneViewModel& vm) const;
    // Extension columns (vm.extension_columns) take their room from the
    // name column, the last ones dropped first when the pane is narrow.
    void AppendExtensionColumns(DetailsColumnLayout& layout, const PaneViewModel& vm) const;
    // Total width (px) of the extension columns in a layout: the columns to
    // their left sit that much further left than without them.
    static float ExtensionColumnsWidth(const DetailsColumnLayout& layout) noexcept {
        float w = 0.0f;
        for (int i = layout.OrderableEnd(); i < layout.count; ++i) w += layout.widths[static_cast<size_t>(i)];
        return w;
    }
    // This PC in details view: 名称 · 使用情况 (Date) · 可用 (Size) · 总大小
    // (Total) · 类型, fitted to the drives; not resizable.
    DetailsColumnLayout ThisPcColumns(const D2D1_RECT_F& pane_bounds,
                                      const PaneViewModel& vm) const;
    // A media folder in details view (PaneViewModel::media_columns): 名称 then
    // 拍摄日期 · 尺寸 · 相机 · 大小 / 标题 · 艺术家 · 专辑 · 时长 /
    // 时长 · 分辨率 · 帧率 · 大小; user widths are stored per media type.
    DetailsColumnLayout MediaColumns(const D2D1_RECT_F& pane_bounds,
                                     const PaneViewModel& vm) const;
    static int MediaColumnSlot(ColumnKind kind, int media) noexcept;
    MediaWidths ResizeMediaColumnDivider(const D2D1_RECT_F& bounds,
        const PaneViewModel& view, int divider, float cursor_x) const;
    DetailsColumnWidths ResizeDetailsColumnDivider(
        const D2D1_RECT_F& pane_bounds,
        const DetailsColumnWidths& dividers,
        int divider_index, float cursor_x, bool status_column = false) const;
    std::array<float, 4> ResizeSearchColumnDivider(
        const D2D1_RECT_F& pane_bounds,
        const std::array<float, 4>& dividers,
        int divider_index, float cursor_x) const;

    D2D1_RECT_F NameCellRect(const D2D1_RECT_F& pane_bounds, int view_row, float scroll_y,
                             float extra_top = 0.0f, ViewMode mode = ViewMode::Details,
                             float scroll_x = 0.0f, size_t item_count = 0,
                             const DetailsColumnWidths& column_dividers = {},
                             bool search_view = false,
                             const std::array<float, 4>& search_dividers = {},
                             float row_height_px = 0.0f) const;
    // How far the focused pane's expanded name (the single selected icon-grid
    // item's whole name) ran past the bottom of the list in the last frame,
    // and whose it was; 0 and -1 when it fit or none was shown.
    float ExpandedNameOverflow(int* source_index) const noexcept {
        if (source_index) *source_index = expanded_overflow_index_;
        return expanded_overflow_px_;
    }
    bool PointInItemName(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                         int source_index, float x, float y) const;
    // Rendered text and icons/thumbnails start dragging. Selection does not
    // enlarge this target; unused cell space starts a marquee.
    bool PointInItemGrip(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                         int source_index, float x, float y, bool selected = false) const;
    // Details tree: view row whose chevron is under (x, y), else -1.
    // The folders pinned over the top of a details tree list (see
    // PinnedTreeRows); top is the list top, so pin k spans top + y .. + row_h.
    struct StickyTree {
        std::vector<TreePin> pins;
        float top = 0.0f;
        float row_h = 0.0f;
        float Bottom() const { return pins.empty() ? top : top + pins.back().y + row_h; }
    };
    StickyTree StickyTreeRows(const PaneViewModel& vm, const D2D1_RECT_F& list) const;
    int TreeChevronAt(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                      float x, float y) const;
    // Details tree "more" row at view_row: 0 show more, 1 show all,
    // 2 open in a new tab, -1 elsewhere on the row.
    int TreeMoreActionAt(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                         int view_row, float x, float y) const;
    // Exact geometry of the Fluent frame drawn for the rename row; the hosted
    // EDIT control is placed inside this rect (must stay in sync with DrawList).
    D2D1_RECT_F RenameFieldRect(const PaneViewModel& vm, const D2D1_RECT_F& list,
                                int source_index);
    D2D1_RECT_F SidebarRect(float w, float h) const;
    D2D1_RECT_F StagingTrayRect(const WindowViewModel& vm, float w, float h) const;
    D2D1_RECT_F TitleBarRect(float w) const;
    D2D1_RECT_F ToolbarRect(float w) const;
    D2D1_RECT_F CommandToolbarRect(float w) const;
    D2D1_RECT_F AddressBarRect(float w) const;
    D2D1_RECT_F AddressTextRect(float w) const { return ToolbarLayoutAt(w, 0).address_text; }
    // The 别名 suggestion list under the path editor, and the row at (x, y) or -1.
    D2D1_RECT_F AddressSuggestionsRect(float w, size_t count) const;
    int AddressSuggestionAt(float w, size_t count, float x, float y) const;
    // The # completion card near the filter box: a row, -2 its padding, -1 outside.
    int FilterTagSuggestionAt(const D2D1_RECT_F& anchor, float w, float h, size_t count,
                              int selected, float x, float y) const;
    D2D1_RECT_F SearchBarRect(float w) const;
    D2D1_RECT_F NewCommandRect(float w) const;
    // Chevron segment of the split New button (opens the New menu); the rest creates a folder.
    D2D1_RECT_F NewArrowRect(float w) const;
    D2D1_RECT_F SplitCommandRect(float w) const;
    D2D1_RECT_F AddressSearchButtonRect(float w) const;
    void DrawAddressSearchChrome(const WindowViewModel& vm, float w, const Theme& theme);
    float NewButtonWidthPx(bool compact) const;
    D2D1_RECT_F NewArrowSegment(const D2D1_RECT_F& create, bool compact) const;
    static constexpr const wchar_t* kNewFolderGlyph = L"\xE8F4";

    // One placed breadcrumb segment. A path too long for the bar is one strip
    // that scrolls under the wheel: segments outside `BreadcrumbStrip::view`
    // are still placed (clipped when drawn, skipped by hit testing).
    struct BreadcrumbPlaced {
        D2D1_RECT_F rc{};
        std::wstring text;
        std::wstring path;
        bool alias = false;
        bool ghost = false;  // past the current folder, to a selected tree row's folder
        bool current = false;  // the folder shown (semibold in the address bar)
    };
    // Shared by DrawToolbar, HitTest and the drop-target logic so the three
    // can never disagree about segment positions.
    struct BreadcrumbStrip {
        D2D1_RECT_F view{};     // the part of the address bar the strip shows through
        float overflow = 0.0f;  // strip width past the view (0: the path fits)
        float offset = 0.0f;    // shown scroll: 0 = the end in view, overflow = the root
        float width = 0.0f;     // whole strip
    };
    void BreadcrumbLayout(const PaneViewModel& vm, float w,
                          std::vector<BreadcrumbPlaced>& out, BreadcrumbStrip* strip = nullptr) const;
    // Address bar out of edit mode, path longer than the bar: the wheel
    // (`steps` = notches, positive = toward the root) scrolls it. False when
    // the path fits, the bar is being edited or the point is outside it.
    bool ScrollBreadcrumb(const WindowViewModel& vm, float window_w, float x, float y, float steps);
    // Files dragged to either end of a scrolled path: page that way (paced).
    bool DragScrollBreadcrumb(const WindowViewModel& vm, float window_w, float x);
    // The pointer left the address bar 1.5 s ago: scroll back to the end.
    // Called from the UI timer; true when it started moving back.
    bool SettleBreadcrumbScroll(uint64_t now_ms);

    void Render(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void PauseWindowUnderlay(HWND hwnd);
    bool WindowUnderlayChanged(HWND hwnd);
    void TrimGlassCaches() noexcept;
    void OnMinimize(HWND hwnd);
    void FinishFlyoutMaterials();
    bool DrawInFrameFlyout(const D2D1_RECT_F& card, float radius, Theme& theme, float opacity = 1.0f);
    bool HasFlyoutBackdropPixels() const noexcept { return flyout_backdrop_pixels_; }
    void SetExternalGlassBackdrop(bool active) noexcept;
    bool ExternalGlassBackdrop() const noexcept { return external_glass_backdrop_; }
    void SetWindowDragging(bool dragging) noexcept { window_dragging_ = dragging; }
    ExternalLumaResult ApplyExternalGlassLuma(const uint32_t* pbgra, bool dark,
                                              const WindowGlassSettings& settings,
                                              bool dragging = false) noexcept;
    bool SampleScreenRectBands(const RECT& win_client_screen, const RECT& popup_screen,
                               bool dark, const WindowGlassSettings& settings,
                               GlassBackdropZoneMetrics out_bands[16]) const noexcept;
    bool ApplyExternalEmbeddedBackdrop(HANDLE shared_handle, const RECT& area, uint64_t gen) noexcept;
    static bool GlassPopupsUseLiveBackdrop(const WindowGlassSettings& settings) noexcept;
#ifdef PULSE_WINDOW_GLASS
    void BuildWindowGlassScene(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                               WindowGlassScene& out) const;
#endif
    void InvalidateWallpaper() { material_.Invalidate(); glass_wallpaper_.reset(); }

    HitTestResult HitTest(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                          float x, float y) const;
    // Settings slider value under x (0 transparency, 1 blur), clamped to the
    // track so a drag may leave the control.
    // Pulse menu preview drag: where row `item` starts along the drag axis
    // (NaN when it is not in the preview), and the order a drop at (x, y)
    // gives (empty when the pointer is too far outside the preview).
    float SettingsMenuRowStart(const WindowViewModel& vm, const D2D1_RECT_F& rect, int item);
    // 系统右键菜单 live preview: resting top of an item, and where a drag released at (x, y) lands.
    float SysCtxPreviewItemTop(const WindowViewModel& vm, const D2D1_RECT_F& rect, int item);
    int SysCtxDropZone(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x, float y);
    app::BuiltinMenuOrder SettingsMenuDropOrder(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x, float y);
    // 界面布局 › 标题栏按钮 drag (the same settings menu drag): a row's resting
    // top (NaN when absent), and the row index the held row lands on (-1: none).
    float SettingsTitleRowTop(const WindowViewModel& vm, const D2D1_RECT_F& rect, int row);
    int SettingsTitleDropSlot(const WindowViewModel& vm, const D2D1_RECT_F& rect);
    int SettingsSliderValueAt(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                              int which, float x) const;
    // Settings > AI 助手 › 思考强度: the slider position (in stops) at x, -1 when not shown.
    float AssistantThinkPositionAt(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x) const;

    bool PaneScrollbarGeometry(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                               D2D1_RECT_F& track, D2D1_RECT_F& thumb, float& max_scroll) const;
    float MaxScrollForPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    // The room past the last item the list may scroll into (滚动到最后一项之后);
    // 0 when it is off, the list fits, or it flows sideways (List view).
    float ScrollPastEndForPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    float MaxScrollXForPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    D2D1_RECT_F ItemRectInPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                               int view_index) const;
    int MoveViewIndex(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                      int current, int dx, int dy) const;
    int PageDelta(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds) const;
    std::pair<int, int> VisibleRangeInPane(const PaneViewModel& vm,
                                           const D2D1_RECT_F& pane_bounds) const;
    // Source indices of items meeting rect (pane pixels), on or off screen.
    void ItemsInRectInPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                           const D2D1_RECT_F& rect, std::vector<int>& sources) const;
    int RowFromYInPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds, float y) const;
    int ItemFromPointInPane(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                            float x, float y) const;
    // Current layout rect of a tag sidebar slot (for drag-reorder geometry).
    bool TagItemRect(const WindowViewModel& vm, float w, float h, int group, int item,
                     D2D1_RECT_F* out) const;
    // Current layout rect of a row, addressed by logical section id + row index
    // (for the quick-access pin drag).
    bool SidebarRowRect(const WindowViewModel& vm, float w, float h, int section_id, int item,
                        D2D1_RECT_F* out) const;
    // Vertical span of every laid-out sidebar section, in display order (for the
    // section header drag).
    void SidebarGroupBands(const WindowViewModel& vm, float window_w, float window_h,
                           std::vector<SidebarGroupBand>& out) const;
    // Rest-slot rect of a title-bar tab (display index, no drag float).
    bool TabItemRect(const WindowViewModel& vm, float window_w, int index, D2D1_RECT_F* out) const;
    // Group chip rect (title-bar space); false when the group has no chip.
    bool TabGroupChipRect(const WindowViewModel& vm, float window_w, int group_index,
                          D2D1_RECT_F* out) const;
    // Drag slot: the active tab's width plus the gap (tabs fit their titles,
    // and pressing a tab activates it, so a sibling a drag passes moves by
    // exactly this); excludes group-chip offsets.
    float TabPitchPx(const WindowViewModel& vm, float window_w) const;
    // Overflowing tab strip: wheel over the strip (`steps` = wheel notches,
    // positive = toward the first tab) and arrow pages. False when the strip
    // fits or the point is outside it.
    bool PointInTabStrip(const WindowViewModel& vm, float window_w, float x, float y) const;
    bool ScrollTabStrip(const WindowViewModel& vm, float window_w, float x, float y, float steps);
    void ScrollTabStripPage(const WindowViewModel& vm, float window_w, int direction);
    // Closing tabs keeps the current widths until the pointer leaves the strip,
    // so repeated clicks land on the next close button (as in Chrome).
    void FreezeTabWidths(const WindowViewModel& vm, float window_w);
    bool ReleaseTabWidths();
    // Settings > 快捷键: how far to scroll so the open popover is in view (0: it is).
    float SettingsShortcutsRevealDelta(const WindowViewModel& vm, float window_w, float window_h) const;
    D2D1_RECT_F NativeSettingsRect(float window_w, float window_h, const WindowViewModel& vm) const;
    float NativeSettingsHeaderScrollMax(float window_w, float window_h, const WindowViewModel& vm) const;
    // The layers this window paints over its backdrop below the title bar, as one straight-alpha colour.
    // DWM leaves a docked child window's area out of this window's composition, so an embedded child
    // paints the same wash itself to sit on the page instead of on bare Mica.
    // What a plugin page docked in the settings sits on (ExtensionPanel::SetEmbeddedSurface).
    EmbeddedSurface EmbeddedPageSurface() const {
        return {embedded_wash_, embedded_theme_, embedded_theme_ ? embedded_backdrop_ : nullptr};
    }
    // After EndDraw, before Present: returns false only when a fresh embedded GPU backdrop
    // requires one full frame (a partial frame cannot capture outside its damage rect).
    // The GPU copy itself runs inside Render() right after the glass backdrop and before
    // DrawSettings() draws the page header, locked to the stationary settings content rect.
    bool CaptureEmbeddedBackdrop(bool full_frame);
    // True when the current frame updated the embedded GPU backdrop (or cleared it), so the
    // host can push the fresh EmbeddedPageSurface() to the active visible panel immediately.
    bool EmbeddedBackdropUpdatedThisFrame() const noexcept { return embedded_backdrop_updated_this_frame_; }
    float SettingsMaxScroll(const WindowViewModel& vm, float window_w, float window_h) const;
    // The settings page's scrollbar as drawn (false: the page fits, no bar).
    bool SettingsScrollbarGeometry(const WindowViewModel& vm, float window_w, float window_h,
                                   D2D1_RECT_F& track, D2D1_RECT_F& thumb, float& max_scroll) const;
    D2D1_RECT_F SettingsDropdownBounds(const WindowViewModel& vm, int index, float window_w, float window_h) const;
    // Settings > AI 助手 as last drawn: where a hosted EDIT goes (its text
    // area) and the part of the page that shows (clip); false when the field
    // was not drawn in the last frame. Colours: the field's plate and text.
    bool SettingsAssistantField(AsstField which, D2D1_RECT_F& field, D2D1_RECT_F& clip) const;
    void SettingsAssistantEditColors(D2D1_COLOR_F& back, D2D1_COLOR_F& fore, D2D1_COLOR_F& hint) const;
    float SettingsDestinationOffset(const WindowViewModel& vm, int setting_id, float window_w, float window_h) const;
    float SidebarMaxScroll(const WindowViewModel& vm, float window_w, float window_h) const;
    bool SidebarScrollbarGeometry(const WindowViewModel& vm, float window_w, float window_h,
                                  D2D1_RECT_F& track, D2D1_RECT_F& thumb, float& max_scroll) const;
    bool SidebarFavoritesScrollbarGeometry(const WindowViewModel& vm, float window_w, float window_h,
                                            D2D1_RECT_F& track, D2D1_RECT_F& thumb,
                                            float& max_scroll, D2D1_RECT_F* visible = nullptr) const;
    // How many deck cards the tray panel fits at the current sidebar width
    // without breaking the max-50%-overlap rule (>= 1).
    int TrayDeckCapacity(float window_w) const;

private:
    HINSTANCE resource_module_ = nullptr;
    std::vector<std::wstring> suspended_volumes_;

    UINT caret_due_ms_ = 0;
    CaretBlink blink_;
    DWORD shortcut_caret_epoch_ = 0;
    bool shortcut_caret_focus_ = false;
    std::wstring shortcut_caret_query_;
    struct TabStripMetrics {
        float x0 = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        float pitch = 0.0f;
        float end_x = 0.0f;
        std::vector<float> extra; // per tab: left minus x0 + i * pitch
        std::vector<float> widths; // per tab when they fit their titles; 0 = use w
        struct Chip {
            float top = 0.0f;
            float left = 0.0f;
            float width = 0.0f;
            int group = -1; // index into WindowViewModel::tab_groups
        };
        std::vector<Chip> chips;  // one chip at the start of each same-group run
        // Too many tabs for the strip: they stop at the minimum width with
        // their titles, the active one a little wider (`active_w`) for its
        // close button, and the strip scrolls between two arrows (`overflow`).
        int active = -1;          // visible, unpinned active tab, or -1
        float active_w = 0.0f;
        float pinned_w = 0.0f;
        float cap = 0.0f;         // widest a fitted tab may be right now
        bool capped = false;      // some titles are cut short by the cap
        bool overflow = false;
        float view_left = 0.0f, view_right = 0.0f; // tab clip span when overflowing
        float arrow_w = 0.0f;
        float scroll = 0.0f, max_scroll = 0.0f;
        int rows = 1, total_rows = 1;
        float new_y = 0.0f;
        float new_x = 0.0f;       // "+" button left edge
        std::vector<D2D1_RECT_F> item_rects;
        std::vector<int> hidden_indices;
        std::vector<bool> icon_only;
        D2D1_RECT_F overflow_button{};
        float Width(const WindowViewModel& vm, size_t i) const {
            if (i < item_rects.size()) return item_rects[i].right - item_rects[i].left;
            if (vm.tabs[i].pinned) return pinned_w;
            if (i < widths.size() && widths[i] > 0.0f) return widths[i];
            return static_cast<int>(i) == active ? active_w : w;
        }
        // While every title fits, every tab shows its close button (效果图 v3
        // .tab .x); squeezed, they go back to showing it on hover.
        bool AtFitWidth(size_t i) const {
            return !capped && i < widths.size() && widths[i] > 0.0f;
        }
        D2D1_RECT_F ItemRect(const WindowViewModel& vm, size_t i) const {
            if (i < item_rects.size()) return item_rects[i];
            const float left = x0 + static_cast<float>(i) * pitch
                + (i < extra.size() ? extra[i] : 0.0f);
            return D2D1::RectF(left, y, left + Width(vm, i), y + h);
        }
    };
    TabStripMetrics ComputeTabStrip(const WindowViewModel& vm, float window_w) const;
    // The width a tab's title needs (icon, title, close), kTabMinW to kTabMaxW.
    float TabFitWidth(const TabView& tab) const;
    mutable std::unordered_map<std::wstring, float> tab_fit_widths_;  // title -> measured width
    mutable float tab_fit_scale_ = 0.0f;
    mutable const IDWriteTextFormat* tab_fit_format_ = nullptr;
    void DrawTitleBar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawToolbar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // Toolbar icon colours from the theme: the resting ink, and each tone's
    // accent colour into icon_tone_colors_.
    D2D1_COLOR_F PrepareIconTones(const Theme& theme, bool dark);
    void DrawFavoritesBar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawToolbarApps(const WindowViewModel& vm, const ToolbarLayout& layout, const Theme& theme);
    void DrawSidebar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // 主题包 sidebar: one command-set line icon in `ink` (two-tone parts in the accent).
    void DrawThemedSidebarIcon(command_icons::Icon icon, const D2D1_RECT_F& rc, const D2D1_COLOR_F& ink, const Theme& theme);
    // One sidebar paint. While the sidebar folds, `glide` (0..1) moves each wide
    // row onto its rail cell and `rail_pass` paints the rail itself; `opacity`
    // crossfades the two so the icons land instead of jumping when it settles.
    void DrawSidebarPass(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme,
                         bool rail_pass, float glide, float opacity);
    void DrawPane(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSpringRing(ID2D1DeviceContext* dc, const D2D1_RECT_F& icon, float progress, const Theme& theme);
    void DrawSplitterKnob(int index, const SplitterView& sp, bool hovered, bool pressed, bool dark,
                          const Theme& theme);
    void DrawDetailsPanel(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawExtensionDockTabStrip(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSinglePane(const WindowViewModel& vm, const PaneViewModel& pane,
                        const D2D1_RECT_F& bounds, int pane_index, bool focused, bool target,
                        const Theme& theme);
    void DrawPaneEmptyState(const WindowViewModel& vm, const PaneViewModel& pane,
                            const D2D1_RECT_F& bounds, int pane_index, const Theme& theme);
    void DrawColumnStrip(const WindowViewModel& vm, const PaneViewModel& pane,
                         const D2D1_RECT_F& bounds, int pane_index, const Theme& theme);
    void DrawColumnStripColumn(const WindowViewModel& vm, const PaneViewModel& pane,
                               const ColumnStripColumnView& column, int column_id,
                               const D2D1_RECT_F& rc, int pane_index, const Theme& theme);
    void DrawPaneHeaderIcon(const D2D1_RECT_F& rc, PaneHeaderIcon icon, const D2D1_COLOR_F& color);
    // label_at: its left edge is where the size label ends, its middle the label's.
    void DrawPaneSizeSlider(const PaneViewModel& pane, int pane_index, const D2D1_RECT_F& slider,
                            const D2D1_RECT_F& label_at, bool hovered, const Theme& theme);
    // The rename field's note card, under the field (above it near the bottom).
    void DrawRenameHint(const PaneViewModel& vm, const D2D1_RECT_F& field, const D2D1_RECT_F& view,
                        const Theme& theme);
    bool HitTestColumnStrip(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                            float x, float y, HitTestResult& out) const;
    void BeginPaneZoomMotion(const WindowViewModel& vm);
    void DrawPaneZoomMotion(const WindowViewModel& vm, const D2D1_RECT_F& full);
    struct PaneZoomMotion {
        ComPtr<ID2D1Bitmap1> snapshot;
        std::vector<D2D1_RECT_F> before, last;
        std::vector<int> indices;
        std::vector<std::wstring> paths;
        int previous = -1, excluded = -1, preset = 0;
        uint64_t start = 0;
        bool restoring = false;
        D2D1_SIZE_U size{};
    } pane_zoom_motion_;
    void DrawStatusBar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawAddressSuggestions(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawFilterTagSuggestions(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawTeachBubble(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // File-operation capsule in the status bar: ring progress while running,
    // accent check on success, then settles back to plain summary text.
    void DrawTaskPill(const WindowViewModel& vm, const D2D1_RECT_F& area, const Theme& theme, bool floating = false);
    // Status bar off: the task pill floats over the content's bottom-left corner.
    void DrawFloatingTaskPill(const WindowViewModel& vm, const D2D1_RECT_F& full, const Theme& theme);
    void DrawSelectionChip(const WindowViewModel& vm, const ToolbarSelectionChip& sel, const Theme& theme, bool floating);
    void DrawSettings(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsContext(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsPulseMenu(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsSegmentPlate(int key, int selected, D2D1_RECT_F bounds, bool enabled = true);
    void DrawSettingsCore(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    bool DrawWindowEffectThumb(const D2D1_RECT_F& preview, int effect_index, bool dark_wall,
                               bool enabled, float radius_dip, D2D1_COLOR_F accent,
                               const WindowGlassSettings& glass_settings);
    bool DrawLiquidGlassStyleThumb(const D2D1_RECT_F& preview, int preset_index, bool dark_wall,
                                   float radius_dip);
    void DrawStoreSearchFrame(D2D1_RECT_F bounds, const Theme& theme);
    void (*hosted_edit_draw_)(void*, bool) = nullptr;
    void* hosted_edit_owner_ = nullptr;
    HWND store_search_edit_ = nullptr;
    D2D1_COLOR_F store_edit_back_{}, store_edit_fore_{};
    D2D1_RECT_F settings_store_fields_[7]{};
    mutable std::map<int, D2D1_RECT_F> settings_store_quick_controls_;
    D2D1_RECT_F settings_store_clip_{};
    void DrawSettingsStore(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawNativeSettingsHeader(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawExtensionDetail(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsPacks(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsSysCtx(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsShortcuts(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsAi(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawSettingsAssistant(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawProviderMark(std::string_view id, std::wstring_view name, const D2D1_RECT_F& r, const Theme& theme);
    // 右键菜单 layer cards, the same on pages 2 and 6: Pulse 右键菜单 | 系统右键菜单.
    // system_pending: Windows-menu changes not applied yet (a badge on that card).
    void DrawCtxLayerCards(const D2D1_RECT_F& pulse, const D2D1_RECT_F& system, bool system_current,
                           bool other_hovered, int system_pending, const Theme& theme);
    IDWriteTextFormat* SysCtxTitleFormat();  // 13 dip semibold (creates the 系统右键菜单 formats)

    void DrawList(const PaneViewModel& vm, float x, float y, float w, float h, const Theme& theme,
                  int hover_region = 0, int hover_control_index = -1, bool pane_focused = true,
                  int pane_index = 0, bool split_mode = false);
    // Grid views: queue the thumbnails of the screen below the visible one.
    void PrefetchNextScreen(const PaneViewModel& vm, int first, int last, uint32_t pixels, int pane_index);
    // Placeholder rows with a soft shimmer for slow (network) folders.
    void DrawListSkeleton(const D2D1_RECT_F& viewport, const Theme& theme, int pane_index);
    void DrawScrollbar(const PaneViewModel& vm, float x, float y, float w, float h, const Theme& theme);
    // "Group by" headers over a grouped details/content list (sticky top one).
    void DrawGroupHeaders(const PaneViewModel& vm, const ViewLayout& layout,
                          const D2D1_RECT_F& viewport, const Theme& theme,
                          int hover_region, int hover_control_index, int pane_index,
                          bool pane_focused = true, bool split_mode = false);
    static std::wstring GroupLabel(const PaneViewModel& vm, const ListGroup& g);
    int group_hover_pane_ = -1;   // pane under the mouse for header hover
    // Scatter deck of staged files inside the tray panel (draw + hit-test
    // share the geometry helpers in ui_renderer.cpp).
    IDWriteTextFormat* ShelfFormat(int role) const;
    float ShelfMeasure(const std::wstring& text, bool compact_text) const;
    void DrawTrayShelf(const WindowViewModel& vm, const D2D1_RECT_F& panel_rc,
                       const Theme& theme);
    void DrawTrayShelfLayer(const WindowViewModel& vm, int stage, const D2D1_RECT_F& panel_rc,
                            const Theme& theme);
    // 剪贴板 N 项 · 收入: the strip button (row false) or the shelf row.
    void DrawShelfClip(const WindowViewModel& vm, const D2D1_RECT_F& rc, bool row, const Theme& theme);
    void DrawTrayOpen(const WindowViewModel& vm, const D2D1_RECT_F& panel_rc, const Theme& theme);
    // Two checked files side by side, right of the sidebar (after the panes).
    void DrawTrayCompareCard(const WindowViewModel& vm, const Theme& theme);
    void DrawTrayDeck(const WindowViewModel& vm, const D2D1_RECT_F& panel_rc,
                      const Theme& theme);

    void UpdateBrushes(const Theme& theme);
    void ApplyZoneSurface(const Theme& theme, bool glass_active, float veil_alpha = 0.0f);
    // 面板做成卡片: the sidebar, address row and details cards under their content.
    void DrawPanelCards(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    void DrawButton(const D2D1_RECT_F& rc, const Theme& theme, const D2D1_COLOR_F& bg,
                    const std::wstring& glyph, const std::wstring& fallback,
                    const D2D1_COLOR_F& fg, bool round_right = false, bool round_left = false,
                    float size_factor = 1.0f);
    // 设置 › 界面布局: a ui_layout_icons.h code ("\x1" glyph strings) in `color`, its tone part in `accent`.
    void DrawUilIcon(wchar_t code, D2D1_RECT_F box, D2D1_COLOR_F color, D2D1_COLOR_F accent);
    void DrawIconText(float x, float y, float w, float h, const std::wstring& glyph,
                      const std::wstring& fallback, const D2D1_COLOR_F& color, float size_factor = 1.0f);
    void DrawTextRect(ID2D1DeviceContext* dc, IDWriteTextFormat* format,
                      ID2D1SolidColorBrush* brush, std::wstring_view text,
                      float x, float y, float width, float height,
                      D2D1_DRAW_TEXT_OPTIONS options = D2D1_DRAW_TEXT_OPTIONS_CLIP);
    void DrawGlassTextEndEllipsis(IDWriteTextFormat* format,
                                  ID2D1SolidColorBrush* brush,
                                  const std::wstring& text,
                                  float x, float y, float width, float height);
    // The extension inside a type chip, centered in its box in every text
    // rendering mode (Auto draws with LumaText, Sharp / Smooth with DirectWrite).
    // This PC tiles: "75.2 GB 可用 · 共 476.6 GB" under the capacity bar, the
    // free size semibold (and the whole "仅剩 X" in red once the drive is).
    void DrawDriveSpaceLine(ID2D1DeviceContext* dc, const ListEntryView& entry, CapacityLevel level,
                            const Theme& theme, float x, float y, float width, float height, bool cut);
    // This PC: how far its capacity bars have grown in (0..1), once per visit.
    float CapacityReveal(const PaneViewModel& vm, int pane_index);
    // The 存储总览 card (DriveOverviewView) in `card`.
    void DrawDriveOverview(const PaneViewModel& pane, const D2D1_RECT_F& card, float reveal,
                           const Theme& theme);
    void DrawTypeChipLabel(ID2D1DeviceContext* dc, const std::wstring& chip, const D2D1_RECT_F& box,
                           const D2D1_COLOR_F& ink, const D2D1_COLOR_F& background);
    void DrawFolderIcon(float x, float y, float size, const Theme& theme,
                        float opacity = 1.0f, float saturation = 1.0f);
    // Two-tone header folder icon (#e9a823/#ffc54d active, desaturated grayscale inactive).
    void DrawSplitHeaderFolderIcon(const D2D1_RECT_F& rc, float focus_t, const Theme& theme);
    ID2D1Effect* IconDesaturateEffect(float saturation, float opacity);
    // Slate-gray folder for a folder with nothing to show (same silhouette as
    // the shell folder, no paper). Fills [x, x+size] like DrawFolderIcon.
    void DrawEmptyFolderIcon(float x, float y, float size, const Theme& theme,
                             float opacity = 1.0f);
    // Folder card style: a glass card (the Fold look) in a 256-unit tile box.
    // `cover` is a texture index (0..7) or kFolderCardTint | RGB; `photo`, when
    // given, is the host's packed cover (folder_thumbnail.cpp RenderCard).
    void DrawFolderCard(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest, int cover, uint32_t seed,
                        ID2D1Bitmap* photo, float opacity, bool empty, bool align_bottom, D2D1_RECT_F* artwork);
    void DrawFolderCardTile(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, int preset);
    // The cover of a folder: its own look, empty, tag or Settings (want_photo:
    // try its first picture first).
    int FolderCardCoverFor(const ListEntryView& entry, bool empty, uint32_t seed, bool* want_photo) const;
    struct FolderCardSkin { ComPtr<ID2D1Bitmap> cover[3], mini; float lum = 0.5f; bool tried = false; };
    static bool BuildFolderCardSkin(ID2D1DeviceContext* dc, std::vector<uint32_t> pixels, UINT w, UINT h,
                                    FolderCardSkin& skin);
    const FolderCardSkin* FolderCardSkinFor(ID2D1DeviceContext* dc, int cover);
    bool EnsureFolderCardResources(ID2D1DeviceContext* dc);
    bool BuildFolderCardVeils(ID2D1DeviceContext* dc);  // the flap's glass, as 玻璃 sets it
    // Hover spring of a folder card: only the hovered card and the one it
    // left move, no work while nothing is hovered. 0 at rest, 1 lifted.
    float FolderCardLift(const std::wstring& path, bool hovered);
    PreviewDrawResult DrawEntryThumbnail(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest,
        const ListEntryView& entry, ViewMode mode, uint64_t generation, uint32_t pixels,
        float opacity, bool align_bottom, D2D1_RECT_F* artwork, uint32_t* duration = nullptr);
    void DrawSidebarPeek(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme);
    // 浮起 with the overlay closed: the accent bar on the left edge that says a sidebar waits there.
    void DrawSidebarEdgeHint(const D2D1_RECT_F& rect, const Theme& theme);
    void DrawFileIcon(float x, float y, float size, const Theme& theme,
                      float opacity = 1.0f, float saturation = 1.0f);
    void DrawEntryIcon(const ListEntryView& entry, float x, float y, float size,
                       const Theme& theme, float opacity = 1.0f, float saturation = 1.0f,
                       bool is_open = false);
    void DrawLinkOverlay(float x, float y, float size, const Theme& theme, float opacity = 1.0f,
                         const std::wstring& label = {}, float expansion = 0.0f,
                         float right_limit = 0.0f, const D2D1_RECT_F* artwork = nullptr);
    // Grid thumbnail corners: the default program's icon bottom-right, and a
    // playing-time chip (videos) or "GIF" chip bottom-left. `artwork` is the
    // drawn image, `icon_size` the item's icon square, both in pixels.
    void DrawThumbnailBadges(const ListEntryView& entry, const D2D1_RECT_F& artwork, float icon_size,
                             uint32_t duration_ms, const Theme& theme);
    // Cloud-file state on a grid item in a cloud folder: a round plate on the
    // artwork's bottom-left (shell icons) or inside its top-left (pictures).
    void DrawCloudBadge(const ListEntryView& entry, const D2D1_RECT_F& artwork, bool picture,
                        const Theme& theme, float opacity);
    // Extension badge (pulse.columns): a round plate with the extension's
    // icon on the artwork's top-right corner.
    void DrawExtensionBadge(const D2D1_RECT_F& artwork, uint32_t icon, uint32_t tone, const Theme& theme,
                            float opacity);
    void DrawExtensionBadges(const D2D1_RECT_F& artwork, const ExtensionItemDecorationView& deco,
                             const IconCornerOccupancy& occupied, const Theme& theme, float opacity);
    // Ink of an extension cell / badge tone (PULSE_COLUMN_TONE_*).
    D2D1_COLOR_F ExtensionToneInk(uint32_t tone, const Theme& theme, D2D1_COLOR_F normal) const;
    D2D1_COLOR_F ExtensionDecoratorInk(uint32_t tone, uint32_t rgb, const Theme& theme, D2D1_COLOR_F normal) const;
    // Photo wall picture tile over its thumbnail: a hairline edge, the dark
    // fade its name sits on while hovered or selected, the selection ring.
    void DrawWallTileChrome(const D2D1_RECT_F& tile, bool hover, bool selected, const Theme& theme);
    // The photo wall suggestion card (PaneWallHintRects) over the list.
    void DrawPaneWallHint(const PaneViewModel& vm, const D2D1_RECT_F& pane_bounds,
                          int hover_region, int hover_index, const Theme& theme);
    // One item's icon mid view-switch (ui_view_morph.h): thumbnail and shell
    // icon cross-fade while the rect travels. dx/dy: the row transform.
    void DrawMorphIcon(const ListEntryView& entry, const PaneViewModel& vm,
                       const motion::ViewMorphMotion::Sample& sample, float dx, float dy,
                       const D2D1_RECT_F& target_icon, ViewMode from_mode,
                       const Theme& theme);
    // The previous view's labels, and items that have no place in the new
    // view, fading out where they were at the start of a view switch.
    void DrawMorphFrom(const PaneViewModel& vm, const motion::ViewMorphMotion& morph,
                       const D2D1_RECT_F& viewport, const Theme& theme);
    bool DrawEmptyStateSvg(const D2D1_RECT_F& bounds, float opacity = 1.0f);
    bool EnsureEmptyStateSvg();
    bool DrawNoSelectionSvg(const D2D1_RECT_F& bounds, float opacity = 1.0f);
    bool EnsureNoSelectionSvg();
    bool DrawCuratedEmptyStateSvg(bool starred, const D2D1_RECT_F& bounds,
                                  float opacity = 1.0f);
    bool EnsureCuratedEmptyStateSvg(bool starred);
    bool DrawExcludeEmptySvg(const D2D1_RECT_F& bounds, float opacity = 1.0f);
    bool EnsureExcludeEmptySvg();
    bool EnsureFluentSvg(int resource_id, bool colorful = false);
    // A vendor mark (assets/providers) with currentColor in the theme's text
    // colour; false when Direct2D cannot draw it.
    bool DrawProviderLogo(int resource_id, bool dark, const D2D1_RECT_F& bounds);
    bool DrawFluentSvg(int resource_id, const D2D1_RECT_F& bounds, float opacity = 1.0f,
                       const D2D1_COLOR_F* foreground = nullptr, bool colorful = false);
    // Returns true when the name had to be shortened with an ellipsis.
    bool DrawTruncatedName(const std::wstring& name, float x, float y, float w, float h,
                           const Theme& theme, bool selected, const std::vector<NameMatchRange>& matches, bool dim_extension = false);
    // Icon-grid name: up to `max_lines` centered lines; a longer name keeps
    // its end ("a…z.ext"). Returns (and sets `truncated`) when it was elided.
    bool DrawCenteredIconName(const std::wstring& name, const D2D1_RECT_F& bounds,
                              const D2D1_COLOR_F& color, const Theme& theme,
                              const std::vector<NameMatchRange>& matches, bool* truncated = nullptr,
                              int max_lines = kIconGridNameLines, float* text_height = nullptr,
                              bool dim_extension = false);
    void DimNameExtension(IDWriteTextLayout* layout, const std::wstring& name,
                          const std::wstring& shown, const D2D1_COLOR_F& color);
    // The selected item's whole name (up to 6 lines) on an opaque plate that
    // covers the row below.
    float DrawExpandedIconName(const std::wstring& name, const D2D1_RECT_F& bounds,
                              const D2D1_COLOR_F& color, const Theme& theme,
                              const std::vector<NameMatchRange>& matches, bool pane_focused,
                              const D2D1_RECT_F& view, const std::wstring& note = {},
                              const D2D1_COLOR_F& note_color = {}, bool dim_extension = false);
    // Title-bar product mark from the app icon resource (nullptr until loaded).
    ID2D1Bitmap* LogoBitmap();

    std::shared_ptr<InFrameFlyoutGlass> in_frame_flyout_;
    WindowGlassSettings flyout_settings_{};
    WindowMaterial material_;
    std::shared_ptr<WindowGlassPlate> window_glass_;
    std::shared_ptr<MainLiveGlass> live_glass_;
    std::shared_ptr<WindowUnderlaySource> underlay_source_;
    std::shared_ptr<WindowRefractedUnderlay> underlay_pass_;
    std::shared_ptr<WindowGlassPreviewThumbs> glass_preview_thumbs_;
    std::optional<std::wstring> glass_wallpaper_;
    WindowGlassLumaGrid glass_luma_grid_;
    GlassBrushCache glass_brushes_;
    bool glass_backdrop_active_ = false;
    bool external_glass_backdrop_ = false;
    bool window_dragging_ = false;
    bool sharp_underlay_active_ = false;
    bool flyout_backdrop_pixels_ = false;
    bool flyout_native_backdrop_ = false;
    bool last_settings_open_ = false;
    bool external_embedded_active_ = false;
    HANDLE external_embedded_handle_ = nullptr;
    uint64_t external_embedded_gen_ = 0;
#ifdef PULSE_WINDOW_GLASS
    size_t CollectGlassPanels(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                              std::array<GlassPanelSpec, 8>& out,
                              D2D1_RECT_F* settings_content_rect = nullptr,
                              float* settings_content_radius = nullptr) const;
#endif
    struct GlassZoneCacheContext {
        uint64_t luma_gen = 0;
        uint64_t tint_key = 0;
        uint64_t sig = 0;
        bool settled = false;
    };
    GlassZoneCacheContext glass_zone_cache_ctx_{};
    struct PaneGlassColumns {
        static constexpr int kMax = 6;
        static constexpr int kRowBands = 8;
        GlassZoneId host_zone = GlassZoneId::FilePane;
        bool list_ink_valid = false;
        bool clear_list_ink = false;
        float dim_alpha = 0.f;
        bool list_light_ink = false;
        bool metadata_light_ink = false;
        bool active = false;
        bool split_polarity = false;
        int count = 0;
        float rows_top = 0.0f;
        float rows_bottom = 0.0f;
        bool cache_valid = false;
        uint64_t cache_luma_gen = 0;
        uint64_t cache_tint_key = 0;
        uint64_t cache_key = 0;
        std::array<Theme, kMax> themes{};
        std::array<float, kMax> veils{};
        std::array<std::array<Theme, kMax>, kRowBands> row_themes{};
        std::array<std::array<float, kMax>, kRowBands> row_veils{};
        int BandForY(float cy) const noexcept {
            const float span = rows_bottom - rows_top;
            if (span <= 1.0f) return 0;
            const float t = std::clamp((cy - rows_top) / span, 0.0f, 0.9999f);
            return std::clamp(static_cast<int>(t * static_cast<float>(kRowBands)), 0, kRowBands - 1);
        }
        const Theme& RowTheme(int band, int col) const noexcept {
            const int b = std::clamp(band, 0, kRowBands - 1);
            const int c = std::clamp(col, 0, (std::max)(0, count - 1));
            return row_themes[static_cast<size_t>(b)][static_cast<size_t>(c)];
        }
        float RowVeil(int band, int col) const noexcept {
            const int b = std::clamp(band, 0, kRowBands - 1);
            const int c = std::clamp(col, 0, (std::max)(0, count - 1));
            return row_veils[static_cast<size_t>(b)][static_cast<size_t>(c)];
        }
    };
    struct SidebarGlassBandsCache {
        static constexpr int kBands = 12;
        struct Band {
            Theme theme{};
            float veil = 0.0f;
            bool dark = false;
            D2D1_COLOR_F accent{};
        };
        bool valid = false;
        uint64_t luma_gen = 0;
        uint64_t tint_key = 0;
        uint64_t key = 0;
        std::array<Band, kBands> bands{};
    };
    struct ToolbarGlassZonesCache {
        bool valid = false;
        D2D1_COLOR_F address_edit_ink{};
        uint64_t luma_gen = 0;
        uint64_t tint_key = 0;
        uint64_t key = 0;
        float split_x = 0.0f;
        float cmd_split_x = 0.0f;
        Theme nav_theme{};
        Theme left_theme{};
        Theme right_theme{};
        Theme addr_r_theme{};
        Theme refresh_theme{};
        Theme cmd_left_theme{};
        Theme cmd_right_theme{};
        GlassBackdropZoneMetrics nav_m{};
        GlassBackdropZoneMetrics left_m{};
        GlassBackdropZoneMetrics right_m{};
        GlassBackdropZoneMetrics addr_r_m{};
        GlassBackdropZoneMetrics refresh_m{};
        GlassBackdropZoneMetrics cmd_left_m{};
        GlassBackdropZoneMetrics cmd_right_m{};
    };
    std::array<std::unique_ptr<PaneGlassColumns>, 8> pane_glass_cols_cache_{};
    const PaneGlassColumns* active_pane_glass_cols_ = nullptr;
    std::unique_ptr<SidebarGlassBandsCache> sidebar_glass_bands_cache_;
    std::unique_ptr<ToolbarGlassZonesCache> toolbar_glass_zones_cache_;
    void InvalidateGlassZoneCaches() noexcept {
        for (auto& p : pane_glass_cols_cache_) {
            if (p) p->cache_valid = false;
        }
        if (sidebar_glass_bands_cache_) sidebar_glass_bands_cache_->valid = false;
        if (toolbar_glass_zones_cache_) toolbar_glass_zones_cache_->valid = false;
    }
    static uint64_t GlassCacheHashMix(uint64_t h, uint64_t v) noexcept {
        return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
    }
    static uint64_t GlassCacheHashFloat(uint64_t h, float f) noexcept {
        uint32_t u = 0;
        std::memcpy(&u, &f, sizeof(u));
        return GlassCacheHashMix(h, u);
    }
    static uint64_t GlassCacheHashRect(uint64_t h, const D2D1_RECT_F& r) noexcept {
        h = GlassCacheHashFloat(h, r.left);
        h = GlassCacheHashFloat(h, r.top);
        h = GlassCacheHashFloat(h, r.right);
        return GlassCacheHashFloat(h, r.bottom);
    }
    static uint64_t GlassCacheHashColor(uint64_t h, const D2D1_COLOR_F& c) noexcept {
        h = GlassCacheHashFloat(h, c.r);
        h = GlassCacheHashFloat(h, c.g);
        h = GlassCacheHashFloat(h, c.b);
        return GlassCacheHashFloat(h, c.a);
    }
    static bool RectIntersects(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept {
        return a.right > a.left && a.bottom > a.top &&
               b.right > b.left && b.bottom > b.top &&
               a.left < b.right && a.right > b.left &&
               a.top < b.bottom && a.bottom > b.top;
    }
    Theme glass_base_theme_{};
    D2D1_RECT_F frame_rect_{};
    Compositor* compositor_ = nullptr;
    float expanded_overflow_px_ = 0.0f;
    int expanded_overflow_index_ = -1;
    fluent::Painter painter_;
    // Icon and thumbnail caches (render_caches.h): shared through AppCore, or
    // owned when the renderer stands alone. The member names alias into them.
    std::unique_ptr<RenderCaches> owned_caches_;
    RenderCaches& caches_;
    ShellIconCache& icon_cache_ = caches_.icons;
    IconThemeCache& icon_theme_cache_ = caches_.icon_themes;
    ItemArtworkHitCache item_artwork_hits_;
    ItemArtworkHitCache row_star_hits_;
    ItemArtworkHitCache folder_size_hits_;  // icon grids: where each folder size line was drawn
    OpenWithIconCache& open_with_icons_ = caches_.open_with_icons;
    std::unordered_map<ID2D1Bitmap*, ComPtr<ID2D1Effect>> tray_shadows_;
    ThumbnailCache& thumbnail_cache_ = caches_.thumbnails;
    FolderThumbnailCache& folder_thumbnail_cache_ = caches_.folder_thumbnails;
    bool folder_thumbnails_enabled_ = true;
    ThumbnailCache& details_cache_ = caches_.details;
    ThumbnailCache& hover_cache_ = caches_.hover;
    HWND notify_hwnd_ = nullptr;
    bool embedded_ = false;
    bool embedded_picker_layout_ = false;
    bool embedded_picker_preview_forced_ = false;
    float embedded_picker_preview_min_dip_ = -1.0f;
    float embedded_picker_strip_dip_ = 36.0f;
    float embedded_picker_recent_dip_ = 0.0f;
    bool favorites_bar_ = false;
    float embedded_top_dip_ = 0.0f;
    float embedded_bottom_dip_ = 0.0f;
    float embedded_band_dip_ = 0.0f;
    float scale_ = 1.0f;
    float title_bar_height_ = kTitleBarHeight;
    float toolbar_height_ = 88.0f;
    float status_height_ = 28.0f;
    // The window height of the last Render / HitTest: a bottom command row is
    // placed from it (ToolbarLayoutAt and CommandToolbarRect take only a width).
    mutable float frame_height_ = 0.0f;
    float sidebar_width_ = 224.0f;
    float sidebar_width_dip_ = 224.0f;
    bool vertical_tabs_ = false;
    UiChromeFlags ui_chrome_{};
    float search_min_dip_ = 0.0f;
    bool search_spans_address_ = false;
    float search_pref_dip_ = 0.0f;
    float bar_dip_ = 44.0f;  // 工具栏行高
    bool navigation_can_forward_ = false;
    mutable float title_brand_width_ = 0.0f;
    mutable bool title_brand_name_ = true;
    bool search_hidden_ = false;
    int toolbar_group_ = -1;
    bool toolbar_show_sort_ = true;
    std::array<int, 3> toolbar_view_order_{0, 1, 2};
    bool toolbar_show_filter_ = true;
    bool toolbar_show_group_ = true;
    int new_primary_ = 0;
    bool new_last_text_ = false;
    int pin_count_ = 0;
    int pin_app_from_ = -1;
    std::array<int,3> pin_view_slots_{-1,-1,-1};
    int pin_right_from_ = -1;
    uint64_t pin_separators_ = 0;
    uint64_t pin_hidden_ = 0;
    std::vector<std::wstring> pin_names_;
    ComPtr<IDWriteTextFormat> address_title_format_;  // 标题式地址栏's title, made at address_title_scale_
    float address_title_scale_ = 0.0f;
    // The address bar's face in semibold, for the current folder's crumb (made from AddressFormat).
    mutable ComPtr<IDWriteTextFormat> address_current_format_;
    mutable const IDWriteTextFormat* address_current_base_ = nullptr;
    IDWriteTextFormat* AddressCurrentFormat() const;
    // FileNameFormat in semibold: the column view's path rows.
    mutable ComPtr<IDWriteTextFormat> file_name_semibold_;
    mutable const IDWriteTextFormat* file_name_semibold_base_ = nullptr;
    IDWriteTextFormat* FileNameSemiboldFormat() const;
    IDWriteTextFormat* AddressTitleFormat();
    mutable std::vector<std::pair<std::wstring, float>> pin_name_widths_;  // measured at pin_name_scale_
    mutable float pin_name_scale_ = 0.0f;
    bool pin_drop_mode_ = false;
    std::wstring pin_drop_label_;
    // Device bitmaps of the pinned apps' icons, keyed by their pixel buffers.
    struct AppIconEntry {
        common::MenuIconRef pixels;
        ComPtr<ID2D1Bitmap> bitmap;
    };
    std::vector<AppIconEntry> app_icon_bitmaps_;
    ID2D1DeviceContext* app_icon_dc_ = nullptr;
    ID2D1Bitmap* AppIconBitmap(const common::MenuIconRef& pixels);
    int selection_count_ = 0;
    int selection_actions_ = 0;
    std::vector<std::wstring> selection_names_;
    bool sidebar_collapsed_ = false;   // effective: the user's choice or the docked assistant
    bool user_sidebar_collapsed_ = false;
    bool ai_rail_ = false;             // docked Pulse 助手 holds the sidebar on its rail
    AiPanelView ai_panel_;
    void ApplySidebarCollapse(bool animate);
    bool sidebar_peek_ = false;
    bool sidebar_peek_pinned_ = false;
    bool sidebar_edge_hot_ = false;
    bool collapse_anim_ = false;
    GroupWheel group_wheel_;
    WindowOverviewView window_overview_;
    WindowSwitcherView window_switcher_;
    TabMruView tab_mru_;
    float corner_extra_dip_ = 0.0f;
    float collapse_value_ = 0.0f;  // 0 expanded .. 1 rail (frame-stable)
    float collapse_from_ = 0.0f;
    uint64_t collapse_start_ = 0;  // motion::NowMs()
    static constexpr float kSidebarCollapseMs = 200.0f;
    mutable bool pane_close_visible_ = false;
    mutable bool pane_expand_visible_ = false;
    float pane_header_height_ = 40.0f;
    bool pane_header_folded_ = false;
    float focused_banner_height_ = 0.0f;
    float column_header_height_ = 32.0f;
    float row_height_ = 34.0f;
    float row_height_dip_ = 34.0f;
    bool list_smart_date_ = true, list_zebra_ = true, list_size_bar_ = false;
    bool list_tag_names_ = false;
    bool list_selection_outline_ = false;
    bool dim_inactive_panes_ = true;
    bool tree_sticky_ = true;
    bool scroll_past_end_ = true;
    bool thumbnail_badges_ = true;
    bool folder_card_style_ = false;
    bool folder_card_dark_ = false;  // ink of the pane being drawn (DrawFolderCard)
    int folder_card_preset_ = 0;
    bool folder_card_photos_ = true, folder_card_tags_ = true, folder_card_fan_ = true;
    int folder_card_glass_ = 55, folder_card_glass_built_ = -1;
    uint32_t folder_card_tag_rgb_ = 0;  // the row being drawn: its first tag, kFolderCardTint | RGB (0 none)
    float folder_card_lift_ = 0.0f;  // hover lift of the card being drawn, 0..1 (FolderCardLift)
    struct FolderCardHover { std::wstring path; float t = 0.0f, v = 0.0f; uint64_t at = 0; bool cover = false; };
    FolderCardHover folder_card_hover_[2];  // the hovered card, and the one settling back
    unsigned row_actions_ = 7u;
    uint32_t details_columns_ = kDetailsColumnsDefault;
    DetailsColumnOrder details_order_ = kDetailsColumnOrderDefault;
    // Motion state: highlight plates glide between items (ui_motion.h).
    uintptr_t content_tab_identity_ = 0;
    uint64_t motion_frame_ = 0;
    uint64_t motion_now_ = 0;  // motion::NowMs() sampled once per Render
    motion::RectMotion sidebar_pill_;
    motion::RectMotion settings_nav_pill_;
    std::unordered_map<int, motion::RectMotion> settings_segment_motion_;
    motion::RectMotion settings_nav_hover_;
    std::array<motion::ListHoverMotion, 8> list_hover_motion_{};
    std::array<LinkPillMotion, 8> link_pill_motion_{};
    std::array<motion::ListShiftMotion, 8> list_shift_{};
    std::array<motion::ViewMorphMotion, 8> view_morph_{};
    // Motion v2 "nav": after a pane opens another folder its rows come in
    // from 16 px on the side it was entered from (back/up: the left), a
    // short stagger apart. start 0 = idle; pending until the listing lands.
    struct NavEnter {
        std::wstring path;
        uint64_t start = 0;
        int dir = 0;   // +1 deeper, -1 to an ancestor, 0 elsewhere (rises 6 px)
        bool pending = false;
        // This PC tiles: the capacity bars grow in once per visit, after the
        // listing lands (start 0 = idle). Its own path, so the first paint counts.
        std::wstring capacity_path;
        uint64_t capacity_start = 0;
        bool capacity_pending = false;
    };
    std::array<NavEnter, 8> nav_enter_{};
    // Motion v2 "colresize": double-clicking a divider springs the columns
    // to their fitted widths (from = what was drawn), and dragging one shows
    // a guide line plus a badge with the width and its change.
    struct ColumnFit {
        uint64_t start = 0;
        int count = 0, last_count = 0;
        std::array<float, kMaxDetailsColumns> from{}, last{};
    };
    std::array<ColumnFit, 8> col_fit_{};
    // Motion v2 "newfolder": the inline rename field pops in (frame 96% ->
    // 100% on Pop, an accent ripple leaving it).
    struct RenamePop {
        int index = -1;
        uint64_t since = 0;
    };
    std::array<RenamePop, 8> rename_pop_{};
    // Motion v2 "nav": breadcrumb segments that were not shown before slide
    // in 10 dip from the right, 30 ms apart (smooth spring). Value: start.
    std::vector<std::wstring> crumb_keys_;
    std::unordered_map<std::wstring, uint64_t> crumb_born_;
    DetailsColumnLayout AnimateColumns(DetailsColumnLayout target, int pane_index);
    struct ColumnBadge {
        bool on = false;
        int pane = -1, divider = -1;
        float w0 = 0.0f, w = 0.0f, guide_x = 0.0f, guide_top = 0.0f, guide_bottom = 0.0f;
        uint64_t since = 0, released = 0;
        std::wstring name;
    } col_badge_;
    void DrawColumnBadge(int pane_index, const Theme& theme);
    std::array<uint64_t, 8> list_loading_since_{};
    std::array<uint64_t, 8> prefetch_signature_{};  // per pane: what was last prefetched
    std::array<ThumbnailScroll, 8> pane_scroll_velocity_{};
    bool list_loading_animate_ = true;
    bool list_loading_active_ = false;
    // Tab strip overflow state: ComputeTabStrip clamps the scroll and reveals
    // a newly active tab, so hit testing and drawing always agree.
    mutable int tab_first_row_ = 0;
    mutable float tab_scroll_ = 0.0f;
    mutable int tab_scroll_active_ = -1;
    mutable float tab_rows_width_ = 0;
    mutable int tab_rows_mode_ = -1, tab_rows_limit_ = 0;
    // Address bar scroll (see ScrollBreadcrumb): target and shown offsets,
    // eased per frame; a new path starts at its end again.
    mutable float crumb_scroll_ = 0.0f;
    mutable float crumb_scroll_shown_ = 0.0f;
    mutable std::wstring crumb_scroll_key_;
    uint64_t crumb_scroll_tick_ = 0;     // last eased frame (motion clock)
    uint64_t crumb_hover_left_ = 0;      // GetTickCount64 when the pointer left (0: over it)
    uint64_t crumb_drag_tick_ = 0;       // drag paging pace
    float tab_freeze_w_ = 0.0f;  // frozen width cap after a close
    size_t tab_freeze_count_ = 0;
    std::array<uint64_t, 8> folder_size_pending_since_{};
    bool folder_size_anim_active_ = false;
    bool decorative_only_ = false;   // TickMotion: only the shimmer/skeleton/spinner run
    motion::CopyFeedback copy_feedback_;
    // Tab strip motion: slots spring when tabs
    // open or close, the active plate glides, new tabs pop in, closed ones
    // fade out, a lifted tab grows. Visual only: hit-testing keeps the slots.
    struct TabSlotMotion {
        motion::SpringRectMotion rect;
        uint64_t born = 0;     // motion::NowMs when it appeared; 0 = no pop
        uint64_t seen = 0;     // motion_frame_ it was last drawn
        D2D1_RECT_F last{};    // where it was last drawn
        std::wstring title;
    };
    struct TabGhost {
        std::wstring title;
        D2D1_RECT_F rc{};
        uint64_t start = 0;
    };
    std::unordered_map<uintptr_t, TabSlotMotion> tab_slots_;
    std::vector<TabGhost> tab_ghosts_;
    std::vector<uintptr_t> tab_ids_prev_;   // sorted visible tab ids of the last frame
    uint64_t tab_gen_ = 0;                  // bumps whenever that set changes
    motion::SpringRectMotion tab_plate_;
    uint64_t tab_lift_start_ = 0;
    uint64_t tab_motion_until_ = 0;         // NowMs: keep frames coming until then
    bool tab_anim_on_ = true;
    uint64_t row_leave_until_ = 0;          // NowMs: a deleted row is still fading out
    bool click_single_ = false;
    int click_band_ = 0;
    bool item_checks_ = false;
    std::array<ItemCheckMotion, 8> item_check_motion_;

    MtimeHint mtime_hint_ = MtimeHint{0};  // off until the app applies its prefs (pickers stay plain)
    uint64_t mtime_next_boundary_ = UINT64_MAX;  // FILETIME the next drawn mark changes bucket
    uint64_t mtime_flash_until_ = 0;              // NowMs: a changed row is still glowing
    // Path -> (the modified time that glowed, NowMs it started).
    std::unordered_map<std::wstring, std::pair<uint64_t, uint64_t>> mtime_flash_started_;
    bool name_semibold_ = false;                  // DrawTruncatedName: 今天修改的名称加粗
    ComPtr<IDWriteTextFormat> name_semibold_format_;
    std::array<ComPtr<IDWriteTextFormat>, 2> name_nowrap_formats_;
    // Retain cache keys: a released COM format can be recreated at the same address.
    std::array<ComPtr<IDWriteTextFormat>, 2> name_nowrap_bases_;
    ComPtr<IDWriteTextFormat> name_semibold_base_;
    float name_semibold_size_ = 0.0f;
    // FileNameFormat at semibold (same family, size and fallback).
    IDWriteTextFormat* NameSemiboldFormat();
    // Extra date-column width: the dots' lead and room for a semibold date.
    float MtimeDateExtraDip() const {
        if (mtime_hint_.style == 0) return 0.0f;
        return (mtime_hint_.style == 1 ? kMtimeDotLeadDip : 0.0f) + (mtime_hint_.bold ? 6.0f : 0.0f);
    }
    // Pane dividers (motion 4b): an accent knob springs in on hover and
    // stretches while dragged; snaps flash a guide line.
    struct SplitterKnobMotion {
        float show_from = 0.0f, show_to = 0.0f;
        float grab_from = 0.0f, grab_to = 0.0f;
        uint64_t show_start = 0, grab_start = 0, snap_at = 0;
        bool snapped = false;
    };
    std::array<SplitterKnobMotion, 8> splitter_knobs_{};
    // Pane header view controls (P1e): the selected block of the view
    // segment, the size slider sliding in and out, and the size label shown
    // for a moment after the size changes.
    struct HeaderSizeMotion {
        motion::SpringRectMotion segment;
        motion::SpringRectMotion slider;
        D2D1_RECT_F slider_rc{};  // last shown slider, drawn clipped while it folds away
        float dip = 0.0f;
        uint64_t label_until = 0;
        std::wstring path;
    };
    std::array<HeaderSizeMotion, 8> header_size_motion_{};
    struct SplitPaneChromeMotion {
        bool primed = false;
        float focus_t = 0.0f;
        float hover_t = 0.0f;
        uint64_t last_ms = 0;
    };
    std::array<SplitPaneChromeMotion, 8> split_pane_motion_{};
    bool split_target_primed_ = false;
    float split_target_t_ = 0.0f;
    uint64_t split_target_last_ms_ = 0;
    ComPtr<ID2D1Effect> icon_color_matrix_;
    ID2D1DeviceContext* icon_color_matrix_dc_ = nullptr;
    uint64_t splitter_motion_until_ = 0;
    uint64_t spring_ring_until_ = 0;        // NowMs: a spring-load ring is filling
    // Settings > AI 助手 › 思考强度: the step slider's knob (ui_settings_assistant.cpp).
    struct AsstThinkMotion {
        float position = 0.0f, from = 0.0f;
        int target = -1, stops = 0;
        bool dragging = false;
        uint64_t at = 0, until = 0, drawn = 0;   // NowMs
    };
    AsstThinkMotion asst_think_;
    float AssistantThinkPosition(int stops, int chosen, float drag);
    // Set while drawing by motion whose state lives outside this class (the
    // sidebar, toolbar, column strip and details panel files); cleared at the
    // start of every frame. Rides the same frame pump as everything else.
    mutable bool motion_frame_wanted_ = false;
    // Partial redraw state (PartialRedrawSafe and friends).
    bool ticks_active_ = false;          // copy feedback, group wheel, thumbnails
    bool frame_partial_ = false;
    D2D1_RECT_F frame_damage_{};
    FramePerf frame_perf_{};
    bool last_frame_overlay_ = true;     // the last frame drew a floating overlay
    bool last_marquee_active_ = false;
    D2D1_RECT_F last_marquee_rect_{};
    D2D1_RECT_F last_marquee_list_rect_{};
    float last_marquee_scroll_x_ = 0.0f;
    float last_marquee_scroll_y_ = 0.0f;
    ViewMode last_marquee_view_mode_ = ViewMode::Details;
    uint64_t last_marquee_luma_gen_ = 0;
    const PaneViewModel* ActiveMarqueePane(const WindowViewModel& vm) const noexcept {
        if (!vm.pane_slots.empty()) {
            for (const auto& slot : vm.pane_slots) {
                if (slot.focused) return &slot.pane;
            }
        }
        return &vm.pane;
    }
    struct PaintedSelection {
        const void* owner = nullptr;
        const void* snapshot = nullptr;
        uint64_t revision = 0;
        int focus = -1;
        int count = 0;
        bool all = false;
        bool operator==(const PaintedSelection&) const = default;
    };
    std::vector<PaintedSelection> painted_selections_;
    static std::vector<PaintedSelection> FrameSelections(const WindowViewModel& vm);
    // Settings > AI 助手's EDIT fields as last drawn (SettingsAssistantField).
    bool asst_drawn_ = false;
    D2D1_RECT_F asst_fields_[kAsstFields]{};
    D2D1_RECT_F asst_clip_{};
    D2D1_COLOR_F asst_edit_back_{}, asst_edit_fore_{}, asst_edit_hint_{};
    std::array<std::vector<std::pair<int, D2D1_RECT_F>>, 8> drawn_rows_{};  // source, cell
    // Panes whose last frame drew tree guides: a hover moves the highlighted
    // line, which spans rows outside the two that changed.
    std::array<bool, 8> tree_guides_drawn_{};
    bool OverlayUp(const WindowViewModel& vm) const;
    bool NonHoverMotionActive() const;
    mutable std::vector<D2D1_RECT_F> landing_rects_;   // this frame's landing rows (window px)
    void RequestMotionFrame(const std::source_location& location = std::source_location::current()) const {
        motion_probe::Record(location);
        motion_frame_wanted_ = true;
    }
    static constexpr ULONGLONG kTaskPillDoneMs = 1600;
    static constexpr ULONGLONG kTaskPillFadeMs = 300;
    uint64_t task_pill_id_ = 0;
    uint64_t undo_chip_identity_ = 0, undo_chip_bump_at_ = 0;
    bool task_pill_was_active_ = false;
    bool task_pill_spinning_ = false;
    bool task_pill_animate_ = true;
    ULONGLONG task_pill_done_at_ = 0;
    uint64_t task_pill_pop_at_ = 0;     // finish pop, motion::NowMs
    bool task_pill_landing_ = false;
    ULONGLONG TaskPillPopMs() const { return task_pill_landing_ ? 200 : 400; }
    // Completed operations collapse to a persistent icon after 12 seconds.
    static constexpr ULONGLONG kTaskPillActionsMs = 12000;
    ULONGLONG task_pill_hold_ms_ = kTaskPillDoneMs;
    D2D1_RECT_F task_pill_rect_{};
    D2D1_RECT_F task_pill_area_{};      // layout area last used, centered on resolved cy
    D2D1_RECT_F task_pill_full_{};      // frame rect last used for layout
    Theme task_pill_theme_{};           // resolved zone/glass theme last used
    bool task_pill_floating_ = false;
    bool task_pill_glass_active_ = false;
    float task_pill_veil_ = 0.0f;
    bool task_pill_cache_valid_ = false;
    D2D1_RECT_F task_action_rects_[3]{};   // as last drawn; empty = not offered
    uint64_t task_pill_progress_task_ = 0;
    float pill_stage_ = 0.0f;
    float task_pill_display_progress_ = -1.0f;
    float task_pill_target_progress_ = -1.0f;
    uint64_t task_pill_progress_tick_ = 0;  // motion::NowMs, not GetTickCount64
    bool task_pill_progress_moving_ = false;
    mutable ColumnAutoWidths auto_widths_{};
    mutable float auto_widths_scale_ = -1.0f;
    mutable std::wstring auto_widths_language_;
    mutable std::unordered_map<std::wstring, float> cell_text_widths_;
    mutable float cell_text_widths_scale_ = 0.0f;
    std::array<uint32_t, 8> painted_columns_{};
    struct HoverNamePaint { int source = -1; bool truncated = true; };
    std::array<HoverNamePaint, 8> hover_names_{};   // per pane, see HoveredNameTruncated
    float tray_icon_dip_ = 48.0f;
    // Staging tray card text: 13 px semibold name, 11 px folder line.
    mutable ComPtr<IDWriteTextFormat> tray_name_format_;
    // Staging tray shelf text formats (ui_tray_shelf.cpp ShelfFormat roles).
    static constexpr int kShelfFormatCount = 11;
    mutable D2D1_RECT_F tray_panel_rc_{};  // last painted tray panel (compare card anchor)
    mutable ComPtr<IDWriteTextFormat> shelf_formats_[kShelfFormatCount];
    mutable float shelf_formats_scale_ = 0.0f;
    mutable ComPtr<IDWriteTextFormat> tray_folder_format_;
    mutable float tray_formats_scale_ = 0.0f;
    // 系统右键菜单 card titles: 13 px semibold (Painter keeps its own private).
    mutable ComPtr<IDWriteTextFormat> sysctx_title_format_;
    mutable ComPtr<IDWriteTextFormat> sysctx_stat_format_;  // 概览 stat numbers: 22 px semibold
    mutable float sysctx_title_scale_ = 0.0f;
    float margin_ = 4.0f;
    float gap_dip_ = 4.0f;  // 间距
    float gap_ = 4.0f;
    float control_gap_ = 4.0f;
    D2D1_COLOR_F text_background_{};
    // Per-frame layer opacity (see ComputeLayerAlphas); 1 when opaque.
    float sheet_alpha_ = 1.0f;
    D2D1_COLOR_F embedded_wash_{0, 0, 0, 0};
    std::optional<Theme> embedded_theme_;  // the settings page's glass theme while on glass
    RECT embedded_backdrop_area_{};        // a docked plugin page's place on glass, this frame
    bool embedded_backdrop_dark_ = false;
    bool embedded_backdrop_glass_ = false;  // the window is on glass this frame
    // What the glass under a docked plugin page depends on: its place, the window's, the look,
    // the glass settings and the wallpaper. A live backdrop changes without any of them.
    struct EmbeddedBackdropKey {
        RECT area{}; POINT origin{}; int width = 0, height = 0; bool dark = false;
        WindowGlassSettings glass{}; std::wstring image;
        ID2D1Device* d2d_device = nullptr;
    };
    WindowGlassSettings embedded_backdrop_settings_{};
    std::wstring embedded_backdrop_image_;
    bool embedded_backdrop_live_ = false;
    bool embedded_backdrop_recheck_ = false;  // one more GPU copy once the glass veil settles
    bool embedded_backdrop_needs_full_frame_ = false;
    bool embedded_backdrop_updated_this_frame_ = false;
    EmbeddedBackdropKey embedded_backdrop_key_{};
    ULONGLONG embedded_backdrop_at_ = 0;
    uint64_t embedded_backdrop_generation_ = 0;
    uint64_t embedded_backdrop_source_gen_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> embedded_backdrop_gpu_;
    ID2D1Device* embedded_backdrop_gpu_device_ = nullptr;
    std::shared_ptr<const EmbeddedBackdrop> embedded_backdrop_;
    void ResetEmbeddedBackdrop() noexcept;
    void UpdateEmbeddedBackdropInRender(const WindowViewModel& vm, const D2D1_RECT_F& content_rect,
                                        float content_radius, bool has_pixels,
                                        uint64_t source_gen);
    float card_alpha_ = 1.0f;
    // Pane cards over DWM material: copy-blended with pane_color_ (alpha
    // pane_alpha_); pane_alpha_ < 0 when they blend with card_alpha_.
    float pane_alpha_ = -1.0f;
    D2D1_COLOR_F pane_color_{1.0f, 1.0f, 1.0f, 1.0f};
    bool details_visible_ = false;
    bool details_anim_ = false;
    float details_value_ = 0.0f;   // 0 closed .. 1 open (frame-stable while animating)
    float details_from_ = 0.0f;
    uint64_t details_anim_start_ = 0;
    float details_width_ = 340.0f;
    float details_height_ = kDetailsDefaultHeightDip;  // bottom dock (DIP)
    bool extension_dock_visible_ = false;
    int extension_dock_override_ = -1;  // -1 follow ui_chrome_.extension_dock, 0 right, 1 bottom
    D2D1_RECT_F details_preview_bounds_{};

    mutable ComPtr<ID2D1SolidColorBrush> brBg_;
    mutable ComPtr<ID2D1SolidColorBrush> brText_;
    mutable ComPtr<ID2D1SolidColorBrush> brGlassTextShadow_;
    mutable ComPtr<ID2D1SolidColorBrush> brTextSecondary_;
    mutable ComPtr<ID2D1SolidColorBrush> brTextDisabled_;
    mutable ComPtr<ID2D1SolidColorBrush> brFillHover_;
    mutable ComPtr<ID2D1SolidColorBrush> brFillPressed_;
    mutable ComPtr<ID2D1SolidColorBrush> brFillSelected_;
    mutable ComPtr<ID2D1SolidColorBrush> brFillInput_;
    mutable ComPtr<ID2D1SolidColorBrush> brNameExt_;   // icon-grid name extensions
    mutable ComPtr<ID2D1SolidColorBrush> brStrokeCard_;
    mutable ComPtr<ID2D1SolidColorBrush> brStrokeDivider_;
    mutable ComPtr<ID2D1SolidColorBrush> brAccent_;
    mutable ComPtr<ID2D1SolidColorBrush> brAccentHover_;
    mutable ComPtr<ID2D1SolidColorBrush> brAccentText_;
    mutable ComPtr<ID2D1SolidColorBrush> brTagDot_;
    mutable ComPtr<ID2D1SolidColorBrush> brDanger_;
    mutable ComPtr<ID2D1SolidColorBrush> brDangerHover_;
    mutable ComPtr<ID2D1SolidColorBrush> brCapacityInk_;     // This PC tiles: percent, "仅剩 X"
    mutable ComPtr<ID2D1SolidColorBrush> brCapacityStrong_;  // This PC tiles: the free size
    mutable ComPtr<ID2D1SolidColorBrush> brScrollbar_;
    mutable ComPtr<ID2D1SolidColorBrush> brIconFolder_;
    mutable ComPtr<ID2D1SolidColorBrush> brIconFile_;
    mutable ComPtr<ID2D1StrokeStyle> dashStroke_;
    ComPtr<ID2D1StrokeStyle> roundCapStroke_;  // spring-load ring arc
    ComPtr<ID2D1StrokeStyle> paneHeaderStroke_;
    ComPtr<ID2D1SolidColorBrush> brThemedIcon_, brThemedIconAccent_;
    // Toolbar icons (DrawToolbar / DrawFavoritesBar): one stroke in pixels
    // whatever the icon's size, bounds on whole pixels, and the box DrawIconText
    // scales from (20 DIP elsewhere). icon_stroke_px_ 0 = off.
    float icon_stroke_px_ = 0.0f;
    float icon_box_dip_ = 20.0f;
    // Two-tone command icons (toolbar buttons at rest): while icon_tones_ is
    // set, DrawIconText draws an icon's accent part in its category colour
    // (command_icons::ToneOf), indexed by command_icons::Tone and
    // filled by PrepareIconTones.
    bool icon_tones_ = false;
    D2D1_COLOR_F icon_tone_colors_[8]{};   // command_icons::Tone::Count (checked in ui_renderer.cpp)
    ComPtr<ID2D1SolidColorBrush> brIconTone_;
    ComPtr<ID2D1PathGeometry> link_arrow_geometry_;
    ComPtr<ID2D1PathGeometry> play_triangle_geometry_;
    // Empty-folder icon: back/front in a 24-unit box, and a 96-unit large form.
    ComPtr<ID2D1PathGeometry> empty_folder_geometry_[4];
    // Folder card resources, owned by folder_card_dc_ (card units 240 x 192).
    ComPtr<ID2D1PathGeometry> folder_card_back_, folder_card_front_;
    ComPtr<ID2D1SolidColorBrush> brFolderCard_;
    ComPtr<ID2D1LinearGradientBrush> folder_card_veil_[2], folder_card_rim_[2], folder_card_sheen_;
    ComPtr<ID2D1RadialGradientBrush> folder_card_spec_[2], folder_card_shadow_[2];
    FolderCardSkin folder_card_skins_[8];
    std::unordered_map<uint32_t, FolderCardSkin> folder_card_tints_;  // tag / chosen colours
    std::vector<uint32_t> folder_card_silver_;  // CPU copy of the silver silk, recoloured for tints
    UINT folder_card_silver_w_ = 0, folder_card_silver_h_ = 0;
    bool folder_card_silver_tried_ = false;
    ID2D1DeviceContext* folder_card_dc_ = nullptr;
    mutable ComPtr<ID2D1SolidColorBrush> brEmptyFolder_;
    ID2D1DeviceContext* empty_folder_dc_ = nullptr; // owner of the two above
    mutable ComPtr<ID2D1SolidColorBrush> brFpsBg_;
    mutable ComPtr<ID2D1SolidColorBrush> brFpsText_;

    ComPtr<ID2D1Bitmap> logo_bitmap_;
    ComPtr<IDWriteTextFormat> preview_mono_format_;
    ComPtr<IDWriteTextFormat> details_mono_format_;
    // The hover card's silent video (ui_hover_preview.cpp).
    // shared_ptr: created in ui_hover_preview.cpp, so targets that build the
    // renderer without the card never need the player.
    std::shared_ptr<VideoPreview> hover_video_;
    std::wstring hover_video_path_;
    ComPtr<ID2D1Bitmap> hover_frame_bitmap_;   // FFmpeg frames, reused while the size stays
    ComPtr<ID2D1Device> hover_frame_device_;
    ComPtr<ID2D1Device> wall_gradient_device_;
    ComPtr<ID2D1LinearGradientBrush> wall_gradient_;
    struct IconFinalLayout {
        std::wstring text;
        ComPtr<IDWriteTextFormat> format;
        float width = 0, height = 0;
        float measured_height = 0;
        ComPtr<IDWriteTextLayout> layout;
    };
    std::vector<IconFinalLayout> icon_final_layouts_;
    size_t icon_final_text_bytes_ = 0;
    uint64_t icon_final_generation_ = 0;
    uint64_t icon_final_creations_ = 0, icon_final_hits_ = 0;
    struct ThisPcNaturalWidths {
        std::wstring key;
        float free = 0, total = 0, type = 0, usage = 0;
    };
    mutable std::vector<ThisPcNaturalWidths> this_pc_widths_;
    uint64_t hover_frame_serial_ = ~0ull;
    unsigned hover_frame_ms_ = 0;
    HoverAnimation hover_image_animation_;
    bool hover_video_failed_ = false;          // this path cannot play: keep the poster
    // The card's shape (ui_hover_preview.cpp): what earlier frames learned of
    // this path's preview, and the size easing toward it (px, 0 = closed).
    std::wstring hover_shape_path_;
    int hover_shape_kind_ = 0;
    float hover_shape_aspect_ = 0.0f;
    float hover_card_w_ = 0.0f, hover_well_h_ = 0.0f;
    unsigned long long hover_ease_ms_ = 0;
    bool hover_bench_ = false;                 // --bench-hover owns the cache and player
    // A folder's card (ui_hover_preview.cpp), and where the last card went.
    void DrawHoverFolderCard(const HoverPreviewView& view, const D2D1_RECT_F& client,
                             const Theme& theme, bool high_contrast);
    D2D1_RECT_F hover_card_rect_{}, hover_list_rect_{};
    RECT hover_embedded_archive_rect_{};
    float hover_scroll_max_ = 0.0f;
    std::unordered_map<int, ComPtr<IDWriteTextFormat>> sized_icon_formats_;
    ComPtr<ID2D1DeviceContext5> empty_state_svg_dc_;
    ComPtr<ID2D1SvgDocument> empty_state_svg_;
    ComPtr<ID2D1SvgDocument> no_selection_svg_;
    ComPtr<ID2D1SvgDocument> recent_empty_svg_;
    ComPtr<ID2D1SvgDocument> starred_empty_svg_;
    ComPtr<ID2D1SvgDocument> exclude_empty_svg_;
    std::unordered_map<int, ComPtr<ID2D1SvgDocument>> fluent_svgs_;
    std::unordered_set<int> fluent_svg_failed_;
    // Colour icons rasterized once per size and quarter-pixel offset:
    // DrawSvgDocument re-tessellates the artwork on every call.
    ComPtr<ID2D1DeviceContext5> fluent_raster_dc_;
    ID2D1DeviceContext5* FluentRasterContext();
    void PrepareFluentSvgBitmaps(const std::vector<std::pair<int, D2D1_RECT_F>>& requests);
    std::unordered_map<uint64_t, ComPtr<ID2D1Bitmap1>> fluent_bitmaps_;
    // The folder artwork is tinted from the theme accent (see SetFolderAccent).
    void SetFolderAccent(const D2D1_COLOR_F& accent);
    D2D1_COLOR_F folder_accent_{};
    uint32_t folder_accent_rgb_ = 0;
    bool folder_accent_set_ = false;
    ID2D1Bitmap1* FluentSvgBitmap(int resource_id, ID2D1SvgDocument* svg, int size_q, int fx, int fy);
    ID2D1DeviceContext* logo_dc_ = nullptr;
    float logo_scale_ = 0.0f;

};

// The file list's scrollbars (the shared fluent control); the app's drag
// geometry and the renderer draw from the same spec.
fluent::ScrollbarSpec PaneScrollbarSpec(const PaneViewModel& vm, const D2D1_RECT_F& list,
                                        float content_h, float scale);
fluent::ScrollbarSpec PaneHScrollbarSpec(const PaneViewModel& vm, const D2D1_RECT_F& list,
                                         float max_scroll_x, float scale);

} // namespace pulse::ui
