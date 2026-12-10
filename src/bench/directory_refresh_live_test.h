#pragma once
#include <windows.h>

namespace pulse {
struct AppState;
namespace app {
// Test-only entry point compiled in when PULSE_TEST_HOOKS is effective.
// Returns 0 when every live check passed.
int RunDirectoryRefreshLiveTest(AppState& state, HWND hwnd);
}  // namespace app
}  // namespace pulse
