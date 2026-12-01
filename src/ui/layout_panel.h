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
// 0 off, 1 shown. SidebarFull (侧边栏通顶): 0 off, 1 on. Those three are
// rows of the 编辑布局 sheet only.
// The panel lists them in its own order (layout_panel.cpp kRowOrder, kSheetRows).
enum class LayoutPanelSegment : int { Sidebar, Commands, Address, Density, DetailsDock, Panes, ExtDock, Favorites, SidebarFull, Count };
inline constexpr int kLayoutPanelSegmentCount = static_cast<int>(LayoutPanelSegment::Count);
inline constexpr int kLayoutPanelMaxOptions = 4;  // options in the widest row

// 编辑布局 › 命令按钮: a command that is not on the command row.
struct LayoutPanelTool {
    int id = -1;          // app::kToolbarToolIds index
    std::wstring glyph;
    std::wstring label;
};

struct LayoutPanelState {
    int mode = 2;                // starting point: 0 专注, 1 标准, 2 工作台
    int changed = 0;             // options that differ from the mode's preset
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
    std::function<void(int mode)> on_preset;          // a card, 恢复, Alt+Shift+1..3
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
};

// A starting point's miniature window (installer MiniPreview); its height is
// 10/16 of box's width. Also drawn by 设置 › 界面布局.
void DrawLayoutMiniPreview(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& box,
                           int mode, const Theme& theme, bool dark, float scale);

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

private:
    enum class HitKind : uint8_t { None, Restore, Preset, Toggle, Segment, MoreSettings, Edit, Done, Size, Part, Tool, AllTools, Title, Section, Status, ExportPack };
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
    void DrawMiniPreview(ID2D1DeviceContext* dc, const D2D1_RECT_F& box, int mode, const Theme& theme);
    Hit HitTest(float x, float y) const;
    void OnClick(const Hit& hit);
    float Measure(std::wstring_view text, IDWriteTextFormat* format) const;
    float PanelHeightDip() const;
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
    int drag_size_ = -1;
    int drag_value_ = 0;

    Hit hover_{};
    Hit pressed_{};
    bool tracking_leave_ = false;
    int margin_ = 0;
    // Preset-card hover, 0..1 (eased in Render), stepped on a timer.
    std::array<float, 3> hover_t_{};
    ULONGLONG hover_step_tick_ = 0;
    bool closing_ = false;
    ULONGLONG hide_tick_ = 0;
};

}  // namespace pulse::ui