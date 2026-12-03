#pragma once
#include <windows.h>

namespace pulse::app {
// Capture before restoring/creating a window or changing the active tab.
struct LocationActivation {
    HWND previous = nullptr;
    DWORD thread = 0, pid = 0;
    LASTINPUTINFO input{sizeof(LASTINPUTINFO), 0};
    bool input_known = false;
};
LocationActivation CaptureLocationActivation();
// Only for an external request to open a folder or select a shell item.
void FinishLocationActivation(HWND target, const LocationActivation& origin);
}
