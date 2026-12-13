#pragma once
// 界面 quick panel (ui_modes_mockup flyout()): the three starting points with
// mini previews, display toggles and the sidebar / commands / address /
// panes / details-pane / density segments. Borderless popup hosted like GitBranchPopup (Compositor +
// fluent::Painter). It only draws a LayoutPanelState and reports clicks; the
// host changes the preferences and calls Update() with the new state.
#include "fluent_components.h"
#include "panel_metrics.h"
#include "ui_compositor.h"

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pulse::ui {

enum class LayoutPanelToggle : int {
    Tabs, SidebarLite, Details, StatusBar, Tray, Zebra, SelectionFloat, Extensions, Count
};
inline constexpr int kLayoutPanelToggleCount = static_cast<int>(LayoutPanelToggle::Count);

// Sidebar: 0 left, 1 right (both docked), 2 floating, 3 hidden.
// DetailsDock: 0 off, 1 right, 2 under the file list.
// Panes (the window's split): 0 single, 1 side by side, 2 stacked; -1 for
// another layout (three, four, a custom split), which selects no option.
// ExtDock (扩展面板): 0 right of the panes, 1 under them. Favorites (收藏栏):
// 0 off, 1 shown. SidebarFull (侧边栏通顶), PanelCards (面板做成卡片) and
// AddressTitle (标题式地址栏): 0 off, 1 on. Those are rows of the 编辑布局 sheet only.
// The panel lists them in its own order (layout_panel.cpp kRowOrder, kSheetRows).
enum class LayoutPanelSegment : int { Sidebar, Commands, Address, Density, DetailsDock, Panes, ExtDock, Favorites, SidebarFull,
                                      PanelCards, AddressTitle, Count };
inline constexpr int kLayoutPanelSegmentCount = static_cast<int>(LayoutPanelSegment::Count);
inline constexpr int kLayoutPanelMaxOptions = 4;  // options in the widest row

// 编辑布局 › 命令按钮: a command that is not on the command row.
struct LayoutPanelTool {
    int id = -1;          // app::kToolbarToolIds index
    std::wstring glyph;
    std::wstring label;
};

// 来自主题包的布局 (concept v6): a theme pack's layout or one saved with 存当前.
struct LayoutPanelChip {
    std::wstring label;
    bool saved = false;          // a saved layout (the layout glyph) rather than a pack's (its dot)
    bool has_dot = false;
    D2D1_COLOR_F dot{};
    bool selected = false;       // the base, unchanged
};

struct LayoutPanelState {
    int mode = 2;                // starting point: 0 专注, 1 标准, 2 工作台
    int changed = 0;             // options that differ from the base (preset, pack or saved layout)
    // The base as the header names it: 「工作台」, 「石墨」主题包, 「我的布局 1」;
    // base_preset false when it is a pack or saved layout (no card is selected).
    std::wstring base_label;
    bool base_preset = true;
    std::vector<LayoutPanelChip> chips;
    std::array<bool, kLayoutPanelToggleCount> toggles{};
    std::array<int, kLayoutPanelSegmentCount> segments{};  // selected option per row
    std::array<uint8_t, kLayoutPanelSegmentCount> disabled{};  // bit k: option k greyed out and inert
    // 编辑布局 sheet: 侧边栏宽度, 列表行高, 搜索框宽度 (DIP; the last 0 = 自动).
    std::array<int, kUiMetricCount> sizes{224, 34, 0, 0, kUiSpacingDefault, kUiBarHeightDefault};
    // 编辑布局 › 命令按钮: the first commands not on the command row (actions
    // before switches) and how many more 自定义… holds.
    std::vector<LayoutPanelTool> spare_tools;
    int spare_more = 0;
    // 编辑布局 › 标题栏按钮: the hidden title bar buttons (id = app::kTitleButtonIds index).
    std::vector<LayoutPanelTool> spare_titles;
    // 编辑布局 › 侧边栏分组: the hidden sidebar groups in display order (id = app::SidebarSectionId).
    std::vector<LayoutPanelTool> spare_sections;
    // 编辑布局 › 状态栏: the built-in status bar items switched off (id = app::kStatusItemIds index).
    std::vector<LayoutPanelTool> spare_status;
};

// 编辑布局 › 隐藏的区块: the window parts that are switched off, each put back
// with one click (the host restores it where it was).
enum class LayoutPart : int { Sidebar, Tabs, Commands, Details, StatusBar, Count };
inline constexpr int kLayoutPartCount = static_cast<int>(LayoutPart::Count);
inline int LayoutHiddenParts(const LayoutPanelState& st, std::array<LayoutPart, kLayoutPartCount>& out) {
    int n = 0;
    if (st.segments[static_cast<size_t>(LayoutPanelSegment::Sidebar)] == 3) out[static_cast<size_t>(n++)] = LayoutPart::Sidebar;
    if (!st.toggles[static_cast<size_t>(LayoutPanelToggle::Tabs)]) out[static_cast<size_t>(n++)] = LayoutPart::Tabs;
    if (st.segments[static_cast<size_t>(LayoutPanelSegment::Commands)] == 3) out[static_cast<size_t>(n++)] = LayoutPart::Commands;
    if (st.segments[static_cast<size_t>(LayoutPanelSegment::DetailsDock)] == 0) out[static_cast<size_t>(n++)] = LayoutPart::Details;
    if (!st.toggles[static_cast<size_t>(LayoutPanelToggle::StatusBar)]) out[static_cast<size_t>(n++)] = LayoutPart::StatusBar;
    return n;
}

struct LayoutPanelCallbacks {
    std::function<void(int mode)> on_preset;          // a card, Alt+Shift+1..3
    std::function<void()> on_restore_base;            // 恢复 (the base: preset, pack or saved layout)
    std::function<void(int chip)> on_chip;            // a 来自主题包的布局 chip (LayoutPanelState::chips index)
    std::function<void()> on_save_layout;             // 存当前
    std::function<void(LayoutPanelToggle)> on_toggle;
    std::function<void(LayoutPanelSegment, int value)> on_segment;
    std::function<void()> on_more_settings;           // 更多界面设置 (the panel is closed first)
    std::function<void()> on_closed;
    std::function<void()> on_edit;                    // 编辑布局… (the panel is closed first)
    // Sheet only: a 尺寸 slider moved (done on release, when the host saves),
    // and a hidden part put back.
    std::function<void(int metric, int value, bool done)> on_size;
    std::function<void(LayoutPart)> on_restore;
    // Sheet only: 命令按钮 — a command put at the end of the command row, and
    // 自定义… (the toolbar's customize window).
    std::function<void(int tool)> on_pin_tool;
    std::function<void()> on_all_tools;
    // Sheet only: 标题栏按钮 — a hidden title bar button shown again, in its place.
    std::function<void(int kind)> on_show_title;
    // Sheet only: 侧边栏分组 — a hidden sidebar group shown again, in its place.
    std::function<void(int section)> on_show_section;
    // Sheet only: 状态栏 — a switched-off status bar item shown again.
    std::function<void(int item)> on_show_status;
    // Sheet only: 导出为主题包 — the current layout as a declarative pack.
    std::function<void()> on_export_pack;
    // Theme flyout (concept v6 #themeFly): the tab, a theme card,
    // a 微调 row (ThemeTuneRow; value its option), the 图标 line width
    // (hundredths of a DIP, `done` on release), a 组合 chip (row 0 颜色,
    // 1 图标, 2 布局; chip its index), 安装 .pulse-ext….
    std::function<void(int tab)> on_theme_tab;
    std::function<void(int card)> on_theme_card;
    std::function<void(int row, int value)> on_tune;
    std::function<void(int hundredths, bool done)> on_icon_stroke;
    std::function<void(int row, int chip)> on_mix;
    std::function<void()> on_install;
};

// A starting point's miniature window (installer MiniPreview); its height is
// 10/16 of box's width. Also drawn by 设置 › 界面布局.
void DrawLayoutMiniPreview(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& box,
                           int mode, const Theme& theme, bool dark, float scale, float corner_dip = 4.0f);

// Theme flyout cards: Pulse's colors and each installed theme, drawn from
// the colors they resolve to in the current look.
struct ThemePanelCard {
    std::wstring name;
    std::wstring by;          // the package (or 内置)
    std::wstring note;        // the layout it brings, if any
    bool selected = false;
    D2D1_COLOR_F accent{}, title{}, sheet{}, card{}, text{}, secondary{};
    // The miniature window's details, opaque (composited over what they sit on).
    D2D1_COLOR_F tab{}, folder{}, file{}, selection{}, divider{};
};
// 微调 rows, in the concept's order.
enum ThemeTuneRow : int { kTuneMode, kTuneMaterial, kTuneContrast, kTuneSelection, kTuneTabs, kTuneFont, kTuneIcons };
inline constexpr int kThemeTuneRows = 7;
inline constexpr int kThemeMixRows = 4;     // 颜色, 命令图标, 文件图标, 布局
// A 组合 chip: one source a part of the look can come from.
struct ThemeMixChip {
    std::wstring name;
    bool has_dot = false;
    D2D1_COLOR_F dot{};
    bool selected = false;
};
struct ThemePanelState {
    int tab = 0;                       // 0 主题包, 1 微调, 2 组合
    std::vector<ThemePanelCard> cards;
    int tuned = 0;                     // 微调 · n: settings that differ from the theme's own
    std::array<int, kThemeTuneRows> tune{};      // selected option per row, -1 none
    std::array<uint8_t, kThemeTuneRows> tune_disabled{};
    std::wstring mode_note;            // 深浅 locked by the theme: 「X」固定为深色
    int icon_stroke = 175;             // 图标 line width, hundredths of a DIP (125..225)
    std::array<std::vector<ThemeMixChip>, kThemeMixRows> mix;
};

class LayoutPanel {
public:
    LayoutPanel() = default;
    ~LayoutPanel();
    LayoutPanel(const LayoutPanel&) = delete;
    LayoutPanel& operator=(const LayoutPanel&) = delete;

    // `anchor` (screen px): the panel's top-right corner, kept on the monitor.
    void Show(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent,
              const LayoutPanelState& state, LayoutPanelCallbacks callbacks);
    void Update(const LayoutPanelState& state, bool dark, D2D1_COLOR_F accent);
    // Theme flyout (concept v6 #themeFly, 452 wide): tabs 主题包 / 微调 and
    // the footer; `anchor` as Show.
    void ShowTheme(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent,
                   const ThemePanelState& state, LayoutPanelCallbacks callbacks);
    void UpdateTheme(const ThemePanelState& state, bool dark, D2D1_COLOR_F accent);
    bool IsTheme() const noexcept { return theme_; }
    // 编辑布局 (concept v5 esheet): the same rows as a tall sheet that stays
    // open over one side of the window without taking the focus, with the
    // 尺寸 sliders and the hidden parts. `bounds` is the card in screen px;
    // the host moves it with the window (MoveSheet).
    void ShowSheet(HWND owner, const RECT& bounds, bool dark, D2D1_COLOR_F accent,
                   const LayoutPanelState& state, LayoutPanelCallbacks callbacks);
    void MoveSheet(const RECT& bounds);
    bool IsSheet() const noexcept { return sheet_; }
    void Hide();
    bool IsOpen() const noexcept;
    // When the panel last closed: a click on the 界面 button that closed it
    // by taking the activation must not open it again.
    ULONGLONG LastHideTick() const noexcept { return hide_tick_; }
    // Draws the open panel and writes it to a PNG (--shot verification hook).
    bool SaveSnapshot(const wchar_t* path);
    // Verification hook: the window and the client-pixel centre of the open
    // flyout's 隐藏的区块 chip for `part`, or nullopt when it offers none.
    HWND Window() const noexcept { return hwnd_; }
    std::optional<POINT> HiddenPartPoint(LayoutPart part);

private:
    enum class HitKind : uint8_t { None, Restore, Preset, Toggle, Segment, MoreSettings, Edit, Done, Size, Part, Tool, AllTools, Title, Section, Status, ExportPack, Chip, SaveLayout, ThemeTab, ThemeCard, Tune, Install, Mix };
    struct Hit {
        HitKind kind = HitKind::None;
        int index = -1;
        int value = -1;
        bool operator==(const Hit&) const = default;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT HandleMessage(UINT message, WPARAM wparam, LPARAM lparam);
    bool EnsureWindow(HWND owner);
    void PositionPanel();
    void SyncScale();
    void LayoutSheet();
    void RenderSheet(ID2D1DeviceContext* dc, const Theme& theme, const std::function<void(std::wstring_view, const D2D1_RECT_F&,
                     IDWriteTextFormat*, const D2D1_COLOR_F&, DWRITE_TEXT_ALIGNMENT)>& text_at);
    Hit HitTestSheet(float x, float y) const;
    int SizeValueAt(int metric, float x) const;
    void EndSizeDrag();
    void ApplyTheme();
    Theme CurrentTheme() const;
    void RecreateFormats();
    void Layout();
    void Render();
    void PrepareShow();
    void TryShowPrepared();
    void DrawMiniPreview(ID2D1DeviceContext* dc, const D2D1_RECT_F& box, int mode, const Theme& theme);
    Hit HitTest(float x, float y) const;
    void OnClick(const Hit& hit);
    float Measure(std::wstring_view text, IDWriteTextFormat* format) const;
    float PanelHeightDip() const;
    float FlowChips(float left, float right, float top, std::vector<D2D1_RECT_F>* out, D2D1_RECT_F* save) const;
    // The flyout's 隐藏的区块: + chips for the parts its 位置 rows cannot bring back
    // (标签页, 状态栏), under a head. Returns the height, 0 when none is hidden.
    float FlowFlyoutParts(float left, float right, float top, std::array<D2D1_RECT_F, kLayoutPartCount>* out,
                          std::array<LayoutPart, kLayoutPartCount>* parts, int* count) const;
    float PanelWidthDip() const noexcept { return theme_ ? 452.0f : 388.0f; }
    void ShowFlyout(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent, LayoutPanelCallbacks callbacks);
    // Theme flyout (theme_panel.cpp).
    float ThemeHeightDip() const;
    float MixChipWidth(const ThemeMixChip& chip) const;
    int MixLines(int row) const;
    int StrokeValueAt(float x) const;           // 图标's line width under x (hundredths)
    void SizeChanged(int metric, int value, bool done);  // a slider moved: 尺寸, or 图标's line width
    void LayoutTheme();
    void RenderTheme(ID2D1DeviceContext* dc, const Theme& theme, const std::function<void(std::wstring_view, const D2D1_RECT_F&,
                     IDWriteTextFormat*, const D2D1_COLOR_F&, DWRITE_TEXT_ALIGNMENT)>& text_at);
    Hit HitTestTheme(float x, float y) const;
    // Transparent border around the card for the drop shadow (FluentMenu's
    // kShadowMargin); 0 when the swap chain is opaque.
    float Margin() const noexcept { return static_cast<float>(margin_); }
    D2D1_RECT_F CardRect() const;
    void StepHover(bool restart);

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Compositor compositor_;
    fluent::Painter painter_;
    float scale_ = 1.0f;
    bool dark_ = false;
    D2D1_COLOR_F accent_{0.0f, 0.47f, 0.83f, 1.0f};
    POINT anchor_{};
    LayoutPanelState state_{};
    LayoutPanelCallbacks callbacks_;

    ComPtr<IDWriteTextFormat> title_;
    ComPtr<IDWriteTextFormat> body_;
    ComPtr<IDWriteTextFormat> caption_;
    ComPtr<IDWriteTextFormat> caption_bold_;
    ComPtr<IDWriteTextFormat> small_;
    ComPtr<IDWriteTextFormat> kbd_;
    // Concept v6 type ramp for the flyout and sheet controls: segments 12
    // (12 semibold chosen), the 当前 line and buttons 12.5, section heads 12
    // semibold, the 新 badge 10 bold.
    ComPtr<IDWriteTextFormat> body_bold_;  // .preset .pi: 13 semibold
    ComPtr<IDWriteTextFormat> seg_;
    ComPtr<IDWriteTextFormat> seg_bold_;
    ComPtr<IDWriteTextFormat> lead_;
    ComPtr<IDWriteTextFormat> lead_bold_;
    ComPtr<IDWriteTextFormat> badge_;
    ComPtr<ID2D1SolidColorBrush> brush_;

    // Layout (px, client coordinates).
    D2D1_RECT_F restore_rc_{};
    std::array<D2D1_RECT_F, 3> preset_rc_{};
    std::array<D2D1_RECT_F, kLayoutPanelToggleCount> toggle_rc_{};
    std::array<std::array<D2D1_RECT_F, kLayoutPanelMaxOptions>, kLayoutPanelSegmentCount> segment_rc_{};
    std::array<float, kLayoutPanelSegmentCount> segment_y_{};
    float section_y_ = 0.0f;
    float footer_y_ = 0.0f;
    D2D1_RECT_F more_rc_{};
    D2D1_RECT_F edit_rc_{};
    D2D1_RECT_F export_rc_{};   // sheet footer: 导出为主题包
    // v6 flyout: 来自主题包的布局 heading, its chips (state_.chips order) and 存当前.
    float chips_head_y_ = 0.0f;
    float position_head_y_ = 0.0f;
    float hidden_head_y_ = -1.0f;  // the flyout's 隐藏的区块 head; -1 when nothing is hidden
    std::vector<D2D1_RECT_F> chip_rc_;
    D2D1_RECT_F save_rc_{};
    // Theme flyout.
    bool theme_ = false;
    ThemePanelState theme_state_{};
    std::array<D2D1_RECT_F, 3> theme_tab_rc_{};
    D2D1_RECT_F stroke_rc_{};          // 图标's line width slider (the track)
    D2D1_RECT_F stroke_label_rc_{};    // its 线宽 caption
    std::array<std::vector<D2D1_RECT_F>, kThemeMixRows> mix_rc_{};
    std::array<float, kThemeMixRows> mix_y_{};
    std::vector<D2D1_RECT_F> theme_card_rc_;
    std::array<std::array<D2D1_RECT_F, 3>, kThemeTuneRows> tune_rc_{};
    float mix_head_y_ = 0.0f;           // 组合's 当前组合 head
    std::array<float, kThemeTuneRows> tune_y_{};
    D2D1_RECT_F install_rc_{};

    // 编辑布局 sheet.
    bool sheet_ = false;
    RECT sheet_bounds_{};
    float scroll_ = 0.0f;
    float content_h_ = 0.0f;
    D2D1_RECT_F body_rc_{}, done_rc_{};
    std::array<float, 8> sheet_section_y_{};  // 位置, 尺寸, 显示, 隐藏的区块, 命令按钮, 标题栏按钮, 状态栏, 侧边栏分组
    float sheet_hint_y_ = 0.0f;
    std::array<D2D1_RECT_F, kUiMetricCount> size_rc_{};  // slider tracks (the hit zone is taller)
    std::array<D2D1_RECT_F, kLayoutPartCount> part_rc_{};
    std::array<LayoutPart, kLayoutPartCount> parts_{};
    int part_count_ = 0;
    std::vector<D2D1_RECT_F> tool_rc_;  // state_.spare_tools order
    D2D1_RECT_F all_tools_rc_{};
    std::vector<D2D1_RECT_F> title_rc_;  // state_.spare_titles order
    std::vector<D2D1_RECT_F> section_rc_;  // state_.spare_sections order
    std::vector<D2D1_RECT_F> status_rc_;   // state_.spare_status order
    static constexpr int kNoDrag = -1000;  // the theme flyout's line width slider is -1
    int drag_size_ = kNoDrag;
    int drag_value_ = 0;

    Hit hover_{};
    Hit pressed_{};
    bool tracking_leave_ = false;
    int margin_ = 0;
    // Preset-card hover, 0..1 (eased in Render), stepped on a timer.
    std::array<float, 3> hover_t_{};
    ULONGLONG hover_step_tick_ = 0;
    bool closing_ = false;
    ULONGLONG glass_open_deadline_ = 0;
    bool glass_open_ready_ = false;
    bool glass_open_fallback_ = false;
    bool frame_optical_ = false;
    bool frame_ink_dark_ = false;
    bool rendering_ = false;
    ULONGLONG hide_tick_ = 0;
};

}  // namespace pulse::ui