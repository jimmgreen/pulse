#pragma once
#include <windows.h>
#include <string>
namespace pulse::app {
int RunPickerRemoteHost(const std::wstring& pipe, DWORD parent_pid);
// Explicit standalone entry point for isolated host checks.
int RunPickerWarmRemoteHost(const std::wstring& override_pipe, const std::wstring& stop_event_name);
void RequestPickerStandbyStop() noexcept;
void JoinPickerStandby() noexcept;
bool PickerStandbyWindowVisible() noexcept;
}
