// app_input_internal.h — shared between the app_input*.cpp files only.
#pragma once
#include "app_input.h"

namespace pulse {
// app_input.cpp: a sidebar location opens in a new tab (Ctrl, or the
// sidebar-new-tab setting) or in the current one.
void OpenSidebarPath(AppState& s, const std::wstring& path);
// app_input.cpp: flips settings switch `index` on the current page.
void ToggleSetting(AppState& s, int index);
// app_input.cpp: ends a sidebar pin drag (or its pending press).
void ResetSidebarPinDrag(AppState& s);

// app_input_drop.cpp: drags every staged item that still exists out of the
// tray; `only` limits it to those item ids.
void StartTrayDragOut(AppState& s, const std::vector<uint64_t>* only = nullptr);

// app_input_press.cpp: one area of the window each; true when the press
// was theirs (DispatchLButtonDown then returns 0).
bool PressSettingsPage(AppState* s, HWND hwnd, const ui::HitTestResult& hit);
bool PressTrayStrip(AppState* s, HWND hwnd, const ui::HitTestResult& hit);
bool PressDetailsPanel(AppState* s, HWND hwnd, const ui::HitTestResult& hit, const ui::WindowViewModel& vm, int mx, int my);
bool PressSidebar(AppState* s, HWND hwnd, const ui::HitTestResult& hit, const ui::WindowViewModel& vm, int mx, int my);
} // namespace pulse
