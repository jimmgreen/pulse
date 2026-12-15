#pragma once
// theme_pack_apply.h - 应用主题包 (concept v6): the dialog a theme pack card opens
// (what the pack brings, how the layout changes, 试用 15 秒) and the trial's end.
#include <windows.h>

#include <functional>
#include <string>

namespace pulse {
struct AppState;

std::wstring BuildFactoryThemeLayoutProfile();
void ApplyFactoryThemeLayout(AppState& s);

// Asks which parts of the pack to take (颜色 / 命令图标 / 文件图标 / 界面布局),
// listing the layout's changes, then applies them or tries them for 15 seconds.
// `on_open` (verification shots) gets the dialog once it shows.
void AskApplyThemePack(AppState& s, const std::wstring& key, std::function<void(HWND)> on_open = {});
// WM_THEME_TRIAL: 保留 keeps the pack being tried (revert false); 恢复, or the
// time running out, puts back what was there before (revert true).
void EndThemeTrial(AppState& s, bool revert);

}  // namespace pulse
