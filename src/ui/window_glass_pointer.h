#pragma once
#include <windows.h>

namespace pulse::ui {
// Updates an attached WUC lens on this client HWND without repainting its
// foreground swapchain. Returns false for unchanged points or non-WUC material.
bool UpdateWindowGlassPointer(HWND hwnd, POINT client) noexcept;
}
