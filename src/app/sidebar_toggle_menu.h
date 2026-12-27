#pragma once
// 左上角收起图标的右键菜单。它只改偏好，不另开窗口，是「显示产品图标」的
// 唯一开关（设置页不再单列一项）。
#include <windows.h>

namespace pulse {
struct AppState;
void ShowSidebarToggleMenu(AppState& s, POINT screen);
} // namespace pulse
