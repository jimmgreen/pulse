#pragma once
#include <windows.h>

namespace pulse::ui {
// A hosted EDIT can lend plain Up/Down to its visible completion list.
// Modified arrows and edits without a list keep the renderer’s caret navigation.
inline constexpr wchar_t kEditChoiceNavigation[] = L"Pulse.EditChoiceNavigation";
inline void SetEditChoiceNavigation(HWND edit, bool enabled) {
    if (!edit) return;
    if (enabled) SetPropW(edit, kEditChoiceNavigation, reinterpret_cast<HANDLE>(1));
    else RemovePropW(edit, kEditChoiceNavigation);
}
inline bool EditChoicesHandleArrow(HWND edit) {
    return GetPropW(edit, kEditChoiceNavigation) && GetKeyState(VK_SHIFT) >= 0 &&
           GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_CONTROL) >= 0;
}
} // namespace pulse::ui
