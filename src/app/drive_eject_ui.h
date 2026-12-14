#pragma once
#include <windows.h>
#include <string>
#include <cstdint>
namespace pulse {
namespace app { struct DriveVerbResult; }
namespace ops { struct LockOwner; }
struct AppState;
struct DriveEjectTask;
bool StartPreparedDriveEject(AppState& state, const std::wstring& root, uint8_t type,
                             const app::DriveVerbResult* previous = nullptr, const ops::LockOwner* selected = nullptr);
void ApplyDriveEjectReady(AppState* state, LPARAM payload);
void InheritHoverArchiveSuspension(AppState& state);
void InheritDriveEjectSuspension(AppState& state);
void HandleExternalDismount(AppState& state, DWORD letters, bool pending);
void ExpireExternalDismounts(AppState& state, ULONGLONG now);
void NoteChangedEjectLetters(AppState& state, DWORD changed_letters);
void ApplyVolumePresenceChange(AppState& state, DWORD removed_letters, DWORD arrived_letters);
void CompletePreparedDriveEject(AppState& state, const std::wstring& root, bool succeeded);
}
