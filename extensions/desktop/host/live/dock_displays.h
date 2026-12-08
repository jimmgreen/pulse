// dock_displays.h - Which screen the Dock sits on (程序坞显示在): following the pointer (it moves to a screen
// whose Dock edge the pointer rests on, as on macOS), the primary screen only, one chosen screen, or every
// screen. A screen is remembered by its monitor's device-interface ID, so a chosen screen that is unplugged
// hands the Dock to the primary screen for the time being and gets it back when it returns.
//
// After Atrium Desktop's native/core/shell/displays.cpp and bar.cpp (MIT, wynter-yaxley and contributors).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pulse::desktop::live {

// BeautifySettings::dock_display_mode / DockPrefs::display_mode.
inline constexpr uint8_t kDockDisplayFollow = 0;   // 跟随: the screen the pointer summoned it to
inline constexpr uint8_t kDockDisplayPrimary = 1;  // 仅主屏
inline constexpr uint8_t kDockDisplayFixed = 2;    // 固定: the chosen screen
inline constexpr uint8_t kDockDisplayAll = 3;      // 所有屏幕 (the main Dock stays on the primary screen)
inline constexpr uint64_t kDockFollowDelayMs = 450; // resting at another screen's edge this long moves it

struct DockDisplay {
    std::wstring id;           // the monitor's device-interface path; the GDI device name when there is none
    std::wstring device_name;  // \\.\DISPLAY1
    RECT bounds{};             // in the units the caller works in (the desktop host: screen DIPs)
    RECT work{};
    bool primary = false;
};

// The screens as the desktop host knows them (screen DIPs), with their IDs looked up.
struct MonitorRects {
    std::wstring device_name;
    RECT bounds{};
    RECT work{};
    bool primary = false;
};
std::vector<DockDisplay> DockDisplaysFor(const std::vector<MonitorRects>& monitors);
// The monitor behind a GDI display device (\\.\DISPLAY1): its device-interface path, empty when unknown.
std::wstring DisplayDeviceInterfaceId(const std::wstring& device_name);
// A name for the settings: "显示器 2（主）· 2560×1440" style text is built by the caller from these.
std::wstring DisplayFriendlyName(const std::wstring& device_name);

// --- pure parts ---

int PrimaryDockDisplay(const std::vector<DockDisplay>& displays) noexcept;  // -1 when empty
int FindDockDisplay(const std::vector<DockDisplay>& displays, const std::wstring& id) noexcept;

// The screen the Dock sits on now: the chosen one (fixed) or the summoned one (follow) while it is connected,
// otherwise the primary screen. The saved IDs themselves are never cleared, so a screen coming back takes the
// Dock back.
int ResolveDockDisplay(const std::vector<DockDisplay>& displays, uint8_t mode, const std::wstring& fixed_id,
                       const std::wstring& follow_id) noexcept;

// The pointer rests on the strip along a screen's Dock side (0 bottom, 1 left, 2 right), `margin` deep,
// strictly inside that screen.
bool AtDockDisplayEdge(uint8_t side, POINT pointer, const RECT& bounds, LONG margin) noexcept;

// 跟随: the pointer resting `delay_ms` at the Dock edge of a screen other than `current` moves the Dock there.
struct DockFollowState {
    int candidate = -1;
    uint64_t since_ms = 0;
};
// The screen to move to, or -1. Feed it every pointer sample; leaving the edge restarts the wait.
int StepDockFollow(const std::vector<DockDisplay>& displays, int current, POINT pointer, uint8_t side, LONG margin,
                   uint64_t now_ms, uint64_t delay_ms, DockFollowState& state) noexcept;

// Test instances only: one screen split into two side by side (left primary), to try the modes on one monitor.
std::vector<DockDisplay> SplitForTest(const std::vector<DockDisplay>& displays);

} // namespace pulse::desktop::live
