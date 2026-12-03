#pragma once
// theme_panel_host.h - The theme flyout (concept v6 #themeFly) opened by the
// title bar's 主题 button: theme cards (Pulse's colors and installed theme
// packs) and 微调 (accent, 深浅, 材质, 字号). Drawing is ui::LayoutPanel's
// theme mode (ui/theme_panel.cpp); this side builds its state and acts on clicks.
#include <windows.h>

namespace pulse {
struct AppState;
namespace ui { struct ThemePanelState; }

// `anchor` (screen px): the flyout's top-right corner; null puts it under the title bar.
void ToggleThemePanel(AppState& s, const POINT* anchor = nullptr);
ui::ThemePanelState ThemePanelStateFor(const AppState& s);
// The open flyout shows the current settings (after any change).
void RefreshThemePanel(AppState& s);

}  // namespace pulse
