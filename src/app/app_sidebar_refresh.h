#pragma once
#include <windows.h>
#include <functional>
#include <string>

namespace pulse {
struct AppState;
struct SidebarRefreshLoad;
struct SidebarKnownFolderOpen;
enum class SidebarFolderOpenMode { Current, NewTab, BackgroundTab };
bool OpenSidebarKnownFolder(AppState& state, int builtin, SidebarFolderOpenMode mode);
void RequestSidebarRefresh(AppState& state, bool rebuild = false);
// Run Shell edits on a COM worker. Only the UI thread handles the result.
void RunSidebarFolderEdit(AppState& state, std::function<HRESULT(std::wstring&)> work,
                          std::function<void(AppState&, HRESULT, const std::wstring&)> finish);
// Call once per shared core on a confirmed eject/removal or arrival (A = bit 0).
void UpdateSidebarVolumePresence(AppState& state, DWORD removed_letters, DWORD arrived_letters);
bool TickSidebarRefresh(AppState& state, ULONGLONG now);
void CancelSidebarRefresh(AppState& state);
// Phone rows (DeviceRegistry) into state.sidebar.devices; true when changed.
bool SyncDeviceSidebar(AppState& state);
} // namespace pulse
