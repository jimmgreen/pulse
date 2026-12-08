// system_power.h - the Dock's ⏻ panel: lock, sleep, sign out, restart and shut down, done the way the
// Start menu's power button does them.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <optional>
#include <string_view>

namespace pulse::desktop::live {

enum class SystemPowerAction : uint8_t { Lock, Sleep, SignOut, Restart, Shutdown };

// The panel's "dk:power:<key>" / "dk:power-run:<key>" commands.
std::string_view SystemPowerActionKey(SystemPowerAction action) noexcept;
std::optional<SystemPowerAction> ParseSystemPowerAction(std::string_view key) noexcept;

// Sign out, restart and shut down close every app, so they ask first (with a countdown, as macOS
// does); lock and sleep keep everything open and run at once.
constexpr bool SystemPowerActionNeedsConfirm(SystemPowerAction action) noexcept {
    return action == SystemPowerAction::SignOut || action == SystemPowerAction::Restart ||
           action == SystemPowerAction::Shutdown;
}

// The InitiateShutdownW flags the Start menu would use: a restart reopens restartable apps when
// 自动保存可重启的应用 is on; a shutdown is a hybrid one (快速启动) when fast startup is on.
DWORD SystemShutdownFlags(SystemPowerAction action, bool restart_apps, bool fast_startup) noexcept;

// Whether 睡眠 can be offered: S1-S3, or Modern Standby (where turning the screen off enters it).
bool SystemSleepAvailable() noexcept;

// Runs the action. Lock, sign out, restart and shut down only start it and return; sleep returns
// after the PC wakes, so call it off the UI thread. False when Windows refused (the error is in
// GetLastError).
bool RunSystemPowerAction(SystemPowerAction action, HWND owner) noexcept;

}  // namespace pulse::desktop::live
