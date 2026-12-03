#pragma once
#include <windows.h>

namespace pulse {
struct AppState;
// UI thread, one window (including its inactive layouts and split panes).
void HandleRemovedVolumeTabs(AppState& s, DWORD removed_mask);
}
