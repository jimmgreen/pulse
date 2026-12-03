#pragma once
// layout_sources.h - What a layout is based on besides the three starting
// points (concept v6 界面 panel, 来自主题包的布局): a theme pack's layout
// (manifest contributes.layouts) or one the user saved with 存当前. The
// panel's "改了 n 项" and 恢复 measure from it (AppPrefs::ui_layout_source).
#include <d2d1.h>
#include <string>
#include <vector>

namespace pulse {
struct AppState;

struct LayoutSource {
    std::wstring key;      // "pack:<package>/<layout>" or "saved:<n>"
    std::wstring label;    // the chip: the theme naming the layout, else the layout's name
    std::wstring profile;  // the 界面方案 JSON
    bool saved = false;
    bool has_dot = false;  // pack layouts: their theme's accent as a dot
    D2D1_COLOR_F dot{};
};

// Installed (enabled) pack layouts in package order, then saved layouts.
std::vector<LayoutSource> AvailableLayoutSources(const AppState& s);
// The header's base: 「工作台」, 「石墨」主题包 or 「我的布局 1」. `preset`
// is false when the base is a pack or saved layout.
std::wstring LayoutBaseLabel(const AppState& s, bool* preset = nullptr);
// Options that differ from the base (the starting point's preset, or the
// starting point the layout names with the layout laid over it).
int LayoutBaseChanges(const AppState& s);
// The layout applied over its starting point, every window updated; it becomes the base.
void ApplyLayoutSource(AppState& s, const std::wstring& key);
// 恢复: the base again (a pack or saved layout, or the preset).
void RestoreLayoutBase(AppState& s);
// 存当前: the window's layout as 我的布局 n (at most 8; the oldest goes), now the base.
void SaveCurrentLayout(AppState& s);
// 密度 (v6): 0 紧凑, 1 标准, 2 宽松 — toolbar row, list row and gap together;
// -1 when the three do not match one of them.
int LayoutDensity(const AppState& s);
void SetLayoutDensity(AppState& s, int density);

}  // namespace pulse
