#pragma once
#include "../common/localization.h"
#include "../ui/glass_menu.h"
#include "window_arrange.h"
namespace pulse {
struct AppState;
l10n::StringId WindowArrangeLabel(app::WindowArrangeLayout layout);
ui::glass::MenuPictogram WindowArrangePictogram(app::WindowArrangeLayout layout);
std::vector<ui::GlassMenuItem> WindowArrangementMenuItems();
std::vector<ui::GlassMenuItem> TrayMenuItems(AppState &s);
int TrackTrayMenu(AppState &s, POINT screen, HWND owner);
int PickWindowArrangement(AppState &s, POINT screen);
void ShowWindowManagementMenu(AppState &s, POINT screen);
} // namespace pulse
