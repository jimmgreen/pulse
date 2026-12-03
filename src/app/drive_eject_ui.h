#pragma once
#include <windows.h>
#include <string>
#include <cstdint>
namespace pulse {
struct AppState;
struct DriveEjectTask;
bool StartPreparedDriveEject(AppState& state, const std::wstring& root, uint8_t type);
void ApplyDriveEjectReady(AppState* state, LPARAM payload);
void InheritHoverArchiveSuspension(AppState& state);
void InheritDriveEjectSuspension(AppState& state);
void HandleExternalDismount(AppState& state, DWORD letters, bool pending);
void ExpireExternalDismounts(AppState& state, ULONGLONG now);
void NoteChangedEjectLetters(AppState& state, DWORD changed_letters);
void ApplyVolumePresenceChange(AppState& state, DWORD removed_letters, DWORD arrived_letters);
void CompletePreparedDriveEject(AppState& state, const std::wstring& root, bool succeeded);
}
