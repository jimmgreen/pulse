#pragma once
// 左上角收起图标的右键菜单：侧边栏 固定 / 浮起 / 隐藏，以及 显示产品图标。
// Kept in its own file: the menu only changes preferences, it never opens a
// window of its own, and it is the one place the product icon is switched.
#include <windows.h>

namespace pulse {
struct AppState;
void ShowSidebarToggleMenu(AppState& s, POINT screen);
} // namespace pulse
