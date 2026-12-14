// fluent_menu.h — Fluent context menu / dropdown (ui.md §4 右键菜单/下拉, §6 动效).
//
// Rendering: an independent WS_EX_LAYERED popup with per-pixel alpha. The
// menu surface and items are drawn with ui::fluent::Painter (DrawMenuSurface
// / DrawMenuItem) into an offscreen D2D bitmap on the *main* compositor's
// device, plus a CLSID_D2D1Shadow drop shadow, then pushed to the window via
// UpdateLayeredWindow. Rounded 8px corners come from the alpha channel.
//
// Behavior: TrackPopup runs a nested modal loop (like TrackPopupMenu):
// hover tracking, keyboard nav (Up/Down/Enter/Esc), click-outside dismiss,
// open: the card grows from the anchor point (0.94 -> 1, Pop spring) while it
// fades in over 90ms and the rows follow with a 9ms stagger (capped); the
// hover plate glides between rows (Plate spring); flyouts fade/slide in on
// first reveal and snap to a sibling without shifting its hit target; close shrinks to
// 0.97 while fading from the alpha on screen. Everything is instant when
// Windows animation effects are off. Frames are paced by DwmFlush.
// The same component serves the right-click menu and the toolbar "新建▾"
// dropdown.
//
// FluentMenuModel is the windowless layout/hit-test half; the console
// self-test drives it directly with a standalone DWrite factory.
#pragma once
#include "store_icons.h"
#include "fluent_components.h"
#include "ui_motion.h"
#include "native_menu_surface.h"
#include "../common/menu_icon.h"

#include <dwrite_3.h>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pulse::ui {

// Three layouts for the context menu's edit-action strip, in settings order.
enum class SwatchButtonStyle : unsigned char { None = 0, Wide = 1, Narrow = 2, Segment = 3 };

struct FluentMenuSwatch {
    int command = 0;
    D2D1_COLOR_F color{};
    bool checked = false;
    bool mixed = false;
    // Non-empty => icon button (Segoe Fluent Icons codepoint) instead of a
    // tag color dot: wider hit target, hover pill, theme text color.
    std::wstring glyph;
    wchar_t mnemonic = 0;          // keyboard access key (case-insensitive), 0 = none
    std::wstring label;
    // Context menu's action strip: draw the glyph with `label` beneath it
    // (File Explorer command-bar style) at one of two widths; None is the
    // original compact icon-only strip.
    SwatchButtonStyle button_style = SwatchButtonStyle::None;
    fluent::MenuPictogram pictogram = fluent::MenuPictogram::None;
    bool custom_color = false;   // color-wheel dot that opens a custom picker
};

struct FluentMenuItem {
    int command = 0;              // app-defined verb id; 0 is never returned
    std::wstring text;
    // Optional second line under the label (caption, secondary colour): the
    // result a plugin command will produce. It ellipsizes; never widens the menu.
    std::wstring detail;
    std::wstring glyph;           // Segoe Fluent Icons codepoint string
    std::wstring shortcut;        // right-aligned caption, e.g. L"Ctrl+Shift+C"
    std::wstring badge_text;      // right-aligned Fluent badge (takes priority over shortcut)
    bool enabled = true;
    bool separator_after = false;
    bool has_swatch = false;
    bool checked = false;
    bool mixed = false;
    bool toggle = false;
    bool secondary = false;
    bool radio = false;            // selected single-choice item: filled dot, never a checkmark
    bool radio_group = false;      // reserve a leading selection-dot column (left of the icon)
    fluent::MenuPictogram pictogram = fluent::MenuPictogram::None;
    D2D1_COLOR_F swatch_color{};
    std::vector<FluentMenuSwatch> quick_swatches;
    // The swatches are the choice itself (标签页颜色), not a quiet extra on a
    // file menu: full colour at a size you can aim at.
    bool palette_choice = false;
    // Non-empty => the row is a one-level flyout header (software-owned
    // Explorer submenu). Hover/click/→ opens the flyout; the row itself never
    // returns a command. Children may not nest further.
    std::vector<FluentMenuItem> children;
    float glyph_scale = 1.0f;      // Per-item visual scale inside the fixed icon slot.
    bool accent_glyph = false;     // Glyph drawn in the accent colour (assistant hand-off).
    bool shortcut_inline = false; // Search paths follow a shared, compact filename column.
    int trailing_command = 0;     // Optional hover-revealed close action at the right edge.
    bool trailing_on_hover = false; // the × takes the shortcut's place on hover; no column otherwise (tab list)
    bool detail_inline = false;   // detail follows the label on its line, grey; single-height row (tab list .pp)
    // The widest inline detail this row may switch to while the menu is open
    // (the pin states, #ctx-pin-plus). The width is fixed at the open, so it
    // is reserved up front; such a menu may grow past the compact cap.
    std::wstring detail_reserve;
    bool current = false;         // the selected entry: selection fill and a 3 DIP accent bar (tab list .on)
    std::wstring tooltip;
    // Persistent context-menu placement identity, never a title or a live command token.
    std::wstring placement_key;
    // Keyboard access key like a native menu's "&X" (case-insensitive). 0 falls
    // back to a trailing "(X)" in text, which Explorer's CJK labels keep.
    wchar_t mnemonic = 0;
    // App icon of an Explorer row (handler bitmap / registry verb icon), drawn
    // in place of the glyph like Explorer does. Does not affect layout.
    common::MenuIconRef icon;
    // Command palette: a section caption (a short row, never selectable) and
    // the label characters the query matched, drawn semibold.
    bool heading = false;
    uint16_t match_start = 0;
    uint16_t match_length = 0;
    int drag_command = 0;         // optional toolbar drag identity; never dispatched as a command
    StoreIcon vector_icon = StoreIcon::None;
    uint32_t custom_icon = 0;
    // Opt-in extension group presentation; existing menus retain their metrics.
    bool group_tint = false, group_start = false, group_end = false;
    bool primary = false;
    StoreIcon trailing_vector_icon = StoreIcon::None; // always visible trailing action
    // Context menu 📌: a Segoe glyph drawn for trailing_command instead of the
    // hover ×; shown without hover when trailing_glyph_always, accent when lit.
    std::wstring trailing_glyph;
    bool trailing_glyph_always = false;
    bool trailing_lit = false;
    // Hover opens this row's flyout without the dwell (「更多」).
    bool instant_flyout = false;
    // Right-click on the row hands this id to the row-menu handler (0: none).
    int context_command = 0;
    // The leading glyph is a pin glyph (E718 / E840 / E841) drawn as the
    // context menu's 📌, not the two-tone command icon (its row popover).
    bool glyph_row_pin = false;

};

// Access key of a row: explicit mnemonic, else trailing "(X)" / "（X）" in text
// (ignoring a final "..." or "…"). Upper-cased; 0 when the row has none.
wchar_t MenuItemMnemonic(const FluentMenuItem& item);
// One access-key match: a row (swatch == -1) or one of its quick swatches.
struct MenuMnemonicTarget {
    int row = -1;
    int swatch = -1;
};
// Enabled rows / swatches whose access key equals key_a or key_b
// (case-insensitive), in visual order. Rows qualify when they carry a command
// or a flyout; command-less strips only through their swatches.
std::vector<MenuMnemonicTarget> FindMenuMnemonic(const std::vector<FluentMenuItem>& items,
                                                 wchar_t key_a, wchar_t key_b = 0);
// Several rows sharing a key: index of the first match after (row, swatch),
// wrapping to 0. Native menus cycle the highlight this way without invoking.
size_t NextMenuMnemonicTarget(const std::vector<MenuMnemonicTarget>& targets, int row,
                              int swatch);

// Windowless menu layout + hit-testing (theme.row_menu = 36 DIP rows by default).
class FluentMenuModel {
public:
    void SetItems(std::vector<FluentMenuItem> items);
    // Row height in DIPs (clamped to kMinRowDip..kMaxRowDip); applies on the next Layout.
    void SetRowHeightDip(float dip);
    static constexpr float kDefaultRowDip = 36.0f;
    static constexpr float kMinRowDip = 26.0f;
    // Label size; matches Painter::NavFormat() and the file list's names.
    static constexpr float kLabelDip = 13.0f;
    static constexpr float kMaxRowDip = 40.0f;
    // Measures text; dwrite may be nullptr (falls back to an estimate).
    void Layout(IDWriteFactory2* dwrite, float scale, float min_width_px = 0);

    int WidthPx() const { return width_; }
    int HeightPx() const { return height_; }
    float InlineLabelWidthPx() const { return inline_label_width_; }
    float RowHeightPx() const { return row_h_; }
    float RowHeightPx(int i) const;   // row i's height: heading rows are shorter
    int Count() const { return (int)items_.size(); }
    const std::vector<FluentMenuItem>& Items() const { return items_; }
    const FluentMenuItem* At(int i) const;
    // True when row i's label is wider than the menu and gets ellipsized.
    bool Truncated(int i) const;
    // Copy command ids from src when display text/structure matches. No layout.
    bool PatchCommands(const std::vector<FluentMenuItem>& src);
    // Takes src when it has as many rows with the same separators (labels,
    // states and flyouts may differ): the height stays, the width is kept and
    // a longer label ellipsizes. False, changing nothing, for any other shape.
    bool PatchInPlace(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite);
    // Takes src when it is the shown rows (same separators, except that the
    // last may gain one) with more rows after them: every shown row keeps its
    // place, the menu grows downwards and widens only for a longer new label.
    // False, changing nothing, for any other shape.
    bool PatchGrow(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite);
    // Takes src whatever its shape at the shown width (a longer label
    // ellipsizes): rows pinned from the context menu's 「更多」 join or leave
    // the first level. FluentMenu animates the move.
    bool Reflow(std::vector<FluentMenuItem> src, IDWriteFactory2* dwrite);
    // Content y (px) of row i's top edge.
    float RowTopPx(int i) const;
    int HitTestRow(float y_px) const;                 // -1 = not on a row
    int NextEnabled(int from, int dir) const;         // wraps; -1 if none
    int FirstEnabled() const { return NextEnabled(-1, 1); }

private:
    std::vector<FluentMenuItem> items_;
    float scale_ = 1.0f;
    float row_dip_ = kDefaultRowDip;
    float row_h_ = 32.0f;
    float pad_v_ = 4.0f;      // surface inner padding (DIP*scale)
    float sep_h_ = 5.0f;      // separator slot height (line + gaps)
    float heading_h_ = 26.0f; // a heading row (26 DIP)
    float detail_row_h_ = 48.0f; // a row with a detail line (row + 16 DIP)
    float inline_label_width_ = 0.0f;
    int width_ = 0;
    int locked_width_ = 0;    // PatchInPlace: Layout keeps this width
    std::vector<unsigned char> truncated_;
    int height_ = 0;
};

// The popup window. One instance per app, reused across invocations.
class FluentMenu {
    friend struct FluentMenuTestPeer;
    friend struct LiveFlyoutReadback;
#ifdef PULSE_WITH_SELFTEST
    friend struct P1MenuTestPeer;
#endif
public:
    FluentMenu() = default;
    ~FluentMenu();
    FluentMenu(const FluentMenu&) = delete;
    FluentMenu& operator=(const FluentMenu&) = delete;

    // owner: main window. compositor supplies the D2D device + DWrite factory
    // (drawing happens on the UI thread between its own BeginDraw/EndDraw).
    bool Create(HWND owner, Compositor* compositor, float scale);
    void SetScale(float scale);
    float Scale() const noexcept { return scale_; }
    void SetTheme(bool dark, D2D1_COLOR_F accent);
    void SetGlassSurface(bool enabled) { glass_surface_ = enabled; }
    void SetSolidBackdrop(bool solid) noexcept { solid_backdrop_ = solid; }
    void SetNativeAcrylic(bool enabled, NativeMenuSurface::BackdropFactory factory = {}) {
        native_acrylic_requested_ = enabled;
        native_backdrop_factory_ = std::move(factory);
    }
    using MaterialPainter = std::function<bool(ID2D1DeviceContext*, const D2D1_RECT_F&,
        POINT, float, bool)>;
    static constexpr size_t kPopupInkBands = 16;
    struct PopupBandInk {
        bool valid = false;
        bool light_ink = false;
        float veil_alpha = 0.0f;
    };
    using PopupInkProvider = std::function<bool(size_t slot, const RECT& card_screen_rect,
                                                bool dark, PopupBandInk out_bands[kPopupInkBands])>;
    // Draws only the supplied wallpaper material, in physical pixels at 96 DPI.
    void SetMaterialPainter(MaterialPainter painter) {
        material_painter_ = std::move(painter);
        ResetMaterialRefresh();
    }
    // Provides real-time per-vertical-band ink polarity for live/native glass popups
    // (works both inside owner window and overhanging onto the desktop / live video).
    void SetPopupInkProvider(PopupInkProvider provider) {
        popup_ink_provider_ = std::move(provider);
    }
    // A GPU-backed material can become ready after the first paint. Retry without
    // blocking input, and stop after a bounded number of attempts on device failure.
    void RequestMaterialRefresh();
    void NotifyMaterialFrame();
    void SetMaterialTracking(std::function<void(bool)> track) { material_tracking_ = std::move(track); }
    size_t MaterialLevel() const { return material_level_; }
    HWND MaterialWindow() const { return material_level_ && sub_ ? sub_->hwnd : hwnd_; }
    bool HasSampledMaterialInk() const { return IsOpen() && (material_light_ink_ >= 0 || material_bands_valid_); }
    void SetMaterialInk(bool light) {
        material_light_ink_ = light ? 1 : 0;
        for (auto& b : material_bands_) b = {true, light, 0.0f};
        material_bands_valid_ = true;
    }
    void SetMaterialInkBands(const PopupBandInk bands[kPopupInkBands]) {
        if (!bands) return;
        int light_cnt = 0;
        bool any = false;
        for (size_t i = 0; i < kPopupInkBands; ++i) {
            material_bands_[i] = bands[i];
            if (bands[i].valid) {
                any = true;
                if (bands[i].light_ink) ++light_cnt;
            }
        }
        material_bands_valid_ = any;
        if (any) material_light_ink_ = (light_cnt * 2 >= static_cast<int>(kPopupInkBands)) ? 1 : 0;
    }
    // Corner radius in DIPs (0: the theme's flyout radius) and the hover highlight's radius and side inset.
    void SetCornerRadiusDip(float dip) { corner_radius_dip_ = dip; }
    void SetHoverPlate(float radius_dip, float inset_dip) { plate_radius_dip_ = radius_dip; plate_inset_dip_ = inset_dip; }
    // Row height of this menu and its submenus, in DIPs (follows list density, #27).
    void SetRowHeightDip(float dip);

    // Modal; returns the invoked command id, or 0 when dismissed.
    // If filter is set, typing rebuilds the item list (Ctrl+K command palette).
    using FilterFn = std::function<std::vector<FluentMenuItem>(const std::wstring& query)>;
    int TrackPopup(POINT screen_pt, std::vector<FluentMenuItem> items,
                   FilterFn filter = nullptr, bool top_center = false);
    int TrackDropdown(RECT control_rect, std::vector<FluentMenuItem> items);

    // Renders the menu to a PNG without showing it (GUI verification helper).
    bool SaveDebugSnapshot(const wchar_t* png_path, std::vector<FluentMenuItem> items,
                           int hover_row = -1);

    int DraggedCommand() const { return dragged_command_; }
    POINT DragPoint() const { return drag_point_; }
    bool IsOpen() const { return open_; }
    void Dismiss();
    // Stop this modal loop before a queued replacement opens. TrackPopup still owns cleanup.
    void DismissImmediately() {
        if (!open_) return;
        result_ = 0;
        open_ = false;
    }
    // Safe from the owner window while TrackPopup's modal loop is running
    // (e.g. async index hits arrived). No-op if the menu is closed.
    void RequestFilterRefresh();
    // Patches the open menu in place: same rows and separators, while labels,
    // states and flyouts may change (the context menu maps late rows onto the
    // shown ones first, ReconcileCtxDisplay), or the shown rows plus rows
    // appended below them (PatchGrow). Returns false for an incompatible shape
    // or when an open flyout cannot be kept intact. Automatic insertions can
    // use an immediate reflow; explicit pin/unpin keeps the row animation: the
    // shown rows slide, a new one grows in with an accent glow, the card
    // follows and a changed flyout count bumps; the open flyout stays put.
    bool ReplaceItems(std::vector<FluentMenuItem> items, bool animate_reflow = true);
    bool CanPlaceLateRows() const noexcept;
    // A clicked command the handler accepts runs with the menu kept open (the
    // context menu's 📌); the handler may call ReplaceItems. One popup only.
    // When installed, dragging a row stays within this popup. The callback
    // receives the source and destination drag identities on release.
    using ReorderFn = std::function<void(int, int)>;
    void SetReorderHandler(ReorderFn fn) { reorder_fn_ = std::move(fn); }
    using KeepOpenFn = std::function<bool(int command)>;
    void SetKeepOpenHandler(KeepOpenFn fn) { keep_open_fn_ = std::move(fn); }
    // Right-click on a row with context_command: returns a command that ends
    // the menu, 0 keeps it open. One popup only.
    using RowMenuFn = std::function<int(int context_command, POINT screen_pt)>;
    void SetRowMenuHandler(RowMenuFn fn) { row_menu_fn_ = std::move(fn); }
    void SetFilterPlaceholder(std::wstring text) { filter_placeholder_ = std::move(text); }
    const std::wstring& LastFilterQuery() const { return filter_query_; }
    // True when the last TrackPopup closed because Enter was pressed with no
    // highlighted command (omnibar: commit the typed query).
    bool LastFilterCommitted() const { return filter_committed_; }
    // Prefill the filter edit on the next TrackPopup (used as a rename field).
    void SetInitialFilterText(std::wstring text) { initial_filter_text_ = std::move(text); }
    // The next TrackPopup draws `lead` (">") at the start of the filter in the
    // accent colour and `hint` after it while nothing else is typed.
    void SetFilterLead(std::wstring lead, std::wstring hint) {
        filter_lead_ = std::move(lead);
        filter_lead_hint_ = std::move(hint);
    }
    void SetSelectAllOnOpen(bool select_all) { select_all_on_open_ = select_all; }
    void SetHoverFirstOnOpen(bool hover_first) { hover_first_on_open_ = hover_first; }
    // Align the next TrackPopup to this screen rect (address bar). The filter
    // field covers the rect; results hang below. Cleared after the popup.
    void SetAnchorRect(RECT screen_rc) { anchor_rect_ = screen_rc; anchor_to_rect_ = true; }
    // Motion v2 "newmenu": the next popup grows out of this button (screen
    // px) - the container morphs from the button's pill, then rows fade in.
    void SetMorphFrom(RECT screen_rc) { morph_button_ = screen_rc; morph_next_ = true; }
    // Align below its control, or centered above an icon; flip at screen edges.
    // Cleared after use.
    // align_right lines the menu's right edge up with the control's.
    void SetDropdownRect(RECT screen_rc, bool prefer_above = false, bool align_right = false) {
        dropdown_rect_ = screen_rc; dropdown_ = true; dropdown_above_ = prefer_above;
        dropdown_right_ = align_right;
    }
    // Position the visible card at a screen point, excluding its transparent shadow.
    static POINT CardOrigin(POINT point) { return {point.x - kShadowMargin, point.y - kShadowMargin}; }
    // Override the filter-mode minimum width (dips) for the next TrackPopup;
    // <= 0 restores the palette default. Reset after each popup.
    void SetFilterMinWidth(float dips) { filter_min_width_ = dips; }
    // Keys that, typed into the still-empty filter, invoke their command at
    // once instead of filtering (the tag panel's 1-9). Reset after each popup.
    void SetEmptyFilterKeys(std::vector<std::pair<wchar_t, int>> keys) { empty_filter_keys_ = std::move(keys); }
    // Limit the next popup's body to this many rows; wheel/keys reveal the rest.
    // Non-positive values preserve the ordinary unconstrained menu behavior.
    void SetMaxVisibleRows(int rows) { max_visible_rows_ = rows > 0 ? rows : 0; }

    // Borrow the search editor; show only results below its screen rect.
    void SetExternalFilterEdit(HWND edit) { external_edit_ = edit; }
    // Owner hosts a topmost overlay (system preview handler) over the area the
    // menu opens into: place the popup in the topmost band so it stays visible,
    // and dismiss on clicks that land in windows of other threads, which the
    // modal loop cannot otherwise observe. Sticky until changed.
    void SetTopmost(bool topmost) { topmost_ = topmost; }
    // Notification-area menus have a hidden owner: activate the popup itself
    // and cancel when another process/window takes foreground ownership.
    void SetActivateOnOpen(bool activate) { activate_on_open_ = activate; }

    // Acrylic menus (process wide, Settings > menu acrylic). Turning it on also
    // makes every Compositor keep a GPU copy of its last frame: menus blur what
    // the owner window shows under them, baked once per open. High contrast,
    // Windows "Transparency effects" off and battery saver keep the solid plate.
    static void SetAcrylicEnabled(bool enabled) noexcept;
    static bool AcrylicEnabled() noexcept;

    static constexpr int kShadowMargin = 20; // px of transparent border around the card

private:
    // ULW staging buffer (GDI DIB); the main menu and the flyout each own one.
    int ShadowMargin() const noexcept { return native_acrylic_active_ ? 0 : kShadowMargin; }
    struct Surface {
        NativeMenuSurface native;
        HDC mem_dc = nullptr;
        HBITMAP dib = nullptr;
        void* bits = nullptr;
        int w = 0;
        int h = 0;
        // Acrylic plate for the card, keyed by its screen rect and theme.
        ComPtr<ID2D1Bitmap1> plate;
        RECT plate_key{};
        bool plate_dark = false;
        bool glass_plate_painted = false;
        D2D1_RECT_F card{};
        float radius = 0;
        bool Contains(POINT client) const noexcept;
        struct Press {
            int row = -1;
            int swatch = -1;
            bool trailing = false;
        } press;
        bool Stage(ID2D1DeviceContext* dc, ID2D1Bitmap1* image);
        // Render targets reused across frames (hover glides and the open
        // transition redraw every frame; allocating per frame churned VRAM).
        const void* dc_key = nullptr;
        int tw = 0;
        int th = 0;
        ComPtr<ID2D1Bitmap1> target;
        ComPtr<ID2D1Bitmap1> scaled;
        ComPtr<ID2D1Bitmap1> readback;
    };

    bool EnsurePresentationWindow(bool native);
    bool EnsureWindow();
    std::wstring FilterPlaceholder() const;
    bool EnsureFilterEdit();
    void ApplyFilterLead();   // SetFilterLead's props on edit_ (none: removed)
    void PlaceFilterEdit(int y_offset_px);
    RECT FilterEditBoundsPx(float card_drop) const;
    void PlacePaintedFilterEdit(const RECT& bounds);
    void HideFilterEdit();
    void HideRootWindow();
    void SyncFilterFromEdit();
    bool IsPaletteHwnd(HWND hwnd) const;
    bool RenderSurface(const FluentMenuModel& model, int hover_row, int hover_swatch,
                       float header_px, bool draw_filter_field, Surface& s);
    // Device bitmap for a row's app icon, created on first use and kept in
    // a bounded cache across popups, invalidated with its device/theme/DPI.
    ID2D1Bitmap* IconBitmapFor(const common::MenuIconRef& pixels, ID2D1DeviceContext* dc);
    bool Render();                 // model_ -> dib_ (pixels), current hover state
    void ResetMaterialRefresh();
    // Bakes s.plate for `card` (bitmap px) of a window at screen `origin` from
    // the owner compositor's frame copy; false keeps the solid plate.
    bool EnsurePlate(Surface& s, const D2D1_RECT_F& card, POINT origin, ID2D1Image* target);
    void AbortNativePresentation();
    void Present(BYTE alpha, int y_offset_px);
    // Cascading flyouts share one modal loop and preserve each parent card.
    bool EnsureSubWindow();
    void OpenSubmenu(int row, size_t depth = 0);
    void OpenPendingSubmenu(size_t depth, std::chrono::steady_clock::time_point now);
    void CloseSubmenu();
    void OnSubMouse(POINT client_pt, bool button_up);
    HWND SubmenuWheelTarget(POINT screen_pt) const;
    float SubMaxScrollPx() const;
    bool ScrollSubTo(float offset, bool keep_hover = false);
    bool ScrollSubRows(int rows);
    void SetSubKeyboardHover(int row, int swatch = -1);
    fluent::ScrollbarSpec SubBarSpec() const;
    bool SubBarPress(float x, float y);
    bool SubBarDrag(float y);
    bool RenderSub();
    void PresentSub(BYTE alpha);
    bool TickSubMotion();            // flyout fade/slide or glide; true while running
    void HideSubWindow();
    HMONITOR TargetMonitor(POINT screen_pt) const noexcept;
    void ApplyScale(float scale, UINT dpi);
    void SyncScaleForMonitor(HMONITOR monitor);
    void LayoutWindow(POINT screen_pt);
    void RefreshFilter();
    int RunModalLoop();
    void OnMouse(POINT client_pt, bool button_up);
    void UpdateHover(int row, int swatch = -1);
    float BodyHeightPx() const;
    // Overflow scrolling (#67): a menu taller than the work area keeps its
    // card on screen and scrolls its rows under the shared scrollbar.
    bool Scrollable() const { return max_visible_rows_ > 0 || overflow_; }
    float ViewportPx() const;       // body height left for rows
    float MaxScrollPx() const;
    void ApplyHeightLimit(float available_px);
    bool ScrollTo(float y);         // clamps; true when the rows moved
    bool ScrollRows(int rows);      // whole rows, top row aligned like native menus
    // The shared scrollbar (fluent::ScrollbarSpec) over the rows' right edge.
    fluent::ScrollbarSpec BarSpec() const;
    bool BarPress(float x, float y);   // true when the press grabbed the bar
    bool BarDrag(float y);             // true when the rows moved
    void BarRelease();
    bool TickBar();                    // modal-loop tick; true while it animates
    void UpdateTooltip(int row, const FluentMenuModel* source = nullptr);
    bool RenderTip(const std::wstring& text);   // tooltip text -> tip_surf_
    int HitTestSwatch(int row, float client_x) const;
    int HitTestSwatch(const FluentMenuModel& model, int row, float client_x) const;
    int InvokeRow(int row);        // returns command or 0
    // Letter/digit keys in an ordinary (non-filter) menu: access-key dispatch.
    // Returns true when the key belongs to the menu (always for printable keys,
    // so typing never leaks into the window behind the popup).
    bool HandleMnemonicKey(const MSG& msg);
    int InvokeAt(int row, float client_x) const;
    int InvokeAt(const FluentMenuModel& model, int row, float client_x) const;
    float FilterHeaderPx() const;
    bool AppendFilterChar(wchar_t ch);
    bool TakeEmptyFilterKey(const std::wstring& typed);
    bool HandleFilterKey(UINT msg, WPARAM wParam);
    void PasteFilterText();

    static LRESULT CALLBACK MenuWndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK ExternalFilterEditProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    static LRESULT CALLBACK FilterEditProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    Compositor* compositor_ = nullptr;
    fluent::Painter painter_;
    float scale_ = 1.0f;
    UINT scale_dpi_ = 0; // owner/target monitor DPI when scale_ was last applied
    bool dark_ = false;
    D2D1_COLOR_F accent_{};

    int drag_row_ = -1, dragged_command_ = 0;
    POINT drag_start_{}, drag_point_{};
    FluentMenuModel model_;
    FilterFn filter_fn_;
    std::wstring filter_query_;
    std::wstring filter_placeholder_;
    std::wstring initial_filter_text_;   // prefilled into the edit on open
    std::wstring filter_lead_;           // SetFilterLead; one popup only
    std::wstring filter_lead_hint_;
    float filter_min_width_ = 0.0f;      // dips; <= 0 = palette default (440)
    std::vector<std::pair<wchar_t, int>> empty_filter_keys_;
    bool select_all_on_open_ = true;
    bool hover_first_on_open_ = true;
    bool filter_committed_ = false;
    bool filter_composing_ = false;
    bool filter_parent_painted_ = false;
    D2D1_COLOR_F filter_painted_ink_{};
    bool forward_tab_key_ = false;
    RECT anchor_rect_{};
    bool anchor_to_rect_ = false;
    RECT dropdown_rect_{};
    bool dropdown_ = false;
    bool dropdown_above_ = false;
    bool dropdown_right_ = false;
    POINT popup_pt_{};
    bool top_center_ = false;
    bool topmost_ = false;
    bool activate_on_open_ = false;
    bool activation_confirmed_ = false;
    std::function<void(bool)> material_tracking_;
    size_t material_level_ = 0;
    MaterialPainter material_painter_;
    PopupInkProvider popup_ink_provider_;
    unsigned material_retries_left_ = 16;
    bool material_retry_pending_ = false;
    float corner_radius_dip_ = 18.0f;   // 画廊式大圆角菜单
    float plate_radius_dip_ = 14.0f;
    float plate_inset_dip_ = 6.0f;
    bool solid_backdrop_ = false;
    NativeMenuSurface::BackdropFactory native_backdrop_factory_;
    bool native_acrylic_requested_ = false;
    bool native_acrylic_active_ = false;
    int material_light_ink_ = -1;
    std::array<PopupBandInk, kPopupInkBands> material_bands_{};
    bool material_bands_valid_ = false;
    bool glass_surface_ = false;
    bool acrylic_active_ = false;  // decided when a popup opens
    HWND external_edit_ = nullptr; // borrowed; never moved, hidden or destroyed
    HWND edit_ = nullptr;
    HFONT edit_font_ = nullptr;
    std::uint64_t edit_font_generation_ = 0;   // typography::Generation() of edit_font_
    float edit_font_scale_ = 0.0f;
    HBRUSH edit_brush_ = nullptr;
    int present_offset_ = 0;
    BYTE present_alpha_ = 0;       // alpha of the last Present (repaints keep it)
    int slide_sign_ = -1;          // -1 slides down into place, +1 slides up
    int hover_row_ = -1;
    int hover_swatch_ = -1;
    int max_visible_rows_ = 0;
    float scroll_y_ = 0.0f;
    float body_limit_px_ = 0.0f;
    bool overflow_ = false;
    fluent::ScrollbarFade bar_fade_;
    bool bar_hot_ = false;         // pointer on the scrollbar
    bool bar_drag_ = false;
    float bar_grab_ = 0.0f;        // pointer offset along the thumb
    HWND tooltip_ = nullptr;
    std::wstring tooltip_text_;
    bool open_ = false;
    bool animating_out_ = false;
    int result_ = 0;
    int base_x_ = 0;               // window position before slide animation
    int base_y_ = 0;
    std::chrono::steady_clock::time_point anim_start_;

    Surface surf_;                 // main menu staging
    struct IconBitmap {
        common::MenuIconRef pixels;
        ComPtr<ID2D1Bitmap> bitmap;
        ComPtr<ID2D1DeviceContext> context; // Strong key: a recreated context cannot reuse its address.
        uint64_t last_used = 0;
    };
    std::vector<IconBitmap> icon_bitmaps_;  // bounded LRU retained across popup invocations

    struct SubmenuState {
        ~SubmenuState();
        HWND hwnd = nullptr;
        Surface surf;
        FluentMenuModel model;
        int parent_row = -1;
        int hover = -1;
        int hover_swatch = -1;
        int x = 0, y = 0;
        float viewport_px = 0.0f, scroll_y = 0.0f, bar_grab = 0.0f;
        bool bar_hot = false, bar_drag = false;
        ::pulse::ui::motion::SpringRectMotion plate;
        uint64_t plate_frame = 0;
        bool animating = false, fade = false;
        std::chrono::steady_clock::time_point anim_start;
        int dx = 0, dy = 0, from_dx = 0, from_dy = 0;
        BYTE alpha = 255;
        int pending_row = -1;
        std::chrono::steady_clock::time_point pending_since;
        double pending_delay_ms = 90.0;
        // The open child flyout closes close_delay_ms after the pointer
        // settles on another row (300 while it travels towards the child).
        bool close_pending = false;
        double close_delay_ms = 160.0;
        std::chrono::steady_clock::time_point close_since;
        POINT last_pt{};            // screen px of the previous move on this level
        bool has_last_pt = false;
    };
    SubmenuState first_sub_;
    std::vector<std::unique_ptr<SubmenuState>> deeper_subs_;
    SubmenuState* sub_ = &first_sub_;
    Surface tip_surf_;
    int sub_pending_row_ = -1;
    std::chrono::steady_clock::time_point sub_pending_since_;
    // Hover timing: the pending flyout opens after sub_pending_delay_ms_
    // (「更多」 0, flyouts 90, 300 while aiming); a plain row closes the open
    // flyout after sub_close_delay_ms_ (160, 300 while aiming).
    double sub_pending_delay_ms_ = 90.0;
    bool sub_close_pending_ = false;
    double sub_close_delay_ms_ = 160.0;
    std::chrono::steady_clock::time_point sub_close_since_;
    POINT last_pointer_{};          // screen px of the previous main-card move
    bool has_last_pointer_ = false;
    bool keyboard_targeted_ = false;
    bool AimingAtFlyout(POINT screen_pt) const;
    bool AimingAtWindow(HWND flyout, POINT from, POINT screen_pt) const;
    bool refreshing_sub_ = false;   // OpenSubmenu re-lays the open flyout in place
    void RefreshFirstSubmenu();
    KeepOpenFn keep_open_fn_;
    ReorderFn reorder_fn_;
    bool reordering_ = false;
    RowMenuFn row_menu_fn_;
    bool KeepOpen(int command) { return keep_open_fn_ && keep_open_fn_(command); }
    size_t SubmenuDepth() const;
    SubmenuState* SubmenuAt(size_t depth);
    void CloseSubmenusFrom(size_t depth);
    void SelectDeepestSubmenu();

    // Motion (see the header comment). motion_ samples SystemAnimationsEnabled
    // once per TrackPopup.
    bool motion_ = true;
    bool hover_motion_ = true; // DComp keeps the lens still; the row may still glide.
    float open_t_ms_ = -1.0f;      // elapsed of the open transition; <0 = settled
    float close_k_ = 0.0f;         // 0..1 progress of the dismiss
    D2D1_POINT_2F open_origin_{};  // grow/shrink origin in surface px
    RECT morph_button_{};          // SetMorphFrom, screen px
    bool morph_next_ = false;      // armed for the next TrackPopup
    bool morph_ = false;           // this open morphs from morph_from_
    D2D1_RECT_F morph_from_{};     // the button pill in surface px
    ::pulse::ui::motion::SpringRectMotion plate_;
    uint64_t plate_frame_ = 0;
    uint64_t plate_context_ = 0;   // bumped per TrackPopup

    // ReplaceItems' reflow (see there). Positions are final at once for
    // hit-testing; only drawing interpolates, from what was on screen.
    struct ReflowMotion {
        bool active = false;
        std::chrono::steady_clock::time_point start;
        std::vector<float> from_dy;          // per row: on-screen top - new top (px)
        std::vector<unsigned char> born;     // per row: just inserted
        float from_body = 0.0f;              // body height on screen at the start
        float lift = 0.0f;                   // the window rose this much (px) to stay on screen
        int bump_row = -1;                   // row whose shortcut (count) changed
        std::chrono::steady_clock::time_point bump_start;
    };
    ReflowMotion reflow_;
    bool TryReflow(std::vector<FluentMenuItem>& items, bool animate);  // true: taken
    float ReflowMs() const;
    float BumpMs() const;
    float ReflowSlide() const;          // 0..1, Smooth spring
    float ReflowShiftPx(int row) const;
    float ReflowBodyPx() const;
    bool TickReflow();                  // true while it runs, plus one settled frame
};

} // namespace pulse::ui
