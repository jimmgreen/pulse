// dialog_pack.h - On-demand dialog takeover enhancement pack.
//
// To avoid antivirus false positives on machines that never enable system-wide
// file dialog takeover, the injection/hook binaries (PulseDialogStub64.dll,
// PulseDialogCore64.dll, PulseDialogBroker.exe, PulseDialogOverlay.exe,
// PulseDialogAdminAuto.exe) are excluded from the default PulseSetup installer.
// When the user enables dialog takeover in Settings, pulse.exe downloads them
// into %LOCALAPPDATA%\Pulse\packs\dialog\<version>\, verifies every file's
// size and SHA-256 against dialog_pack_catalog.h while holding read-only locks,
// and invokes {app}\uninstall.exe /PROVISION-DIALOG-BRIDGE elevated to stage
// C:\Program Files\Common Files\Pulse\DialogBridge and start PulseDialogBroker.
#pragma once
#include "../common/windows_compat.h"
#include "content_pack.h"
#include "pack_catalog.h"
#include <string>
#include <vector>

namespace pulse::app {

using DialogPackState = ContentPackState;

const PackRelease& DialogPackRelease() noexcept;

// True when a bundled dev build or compiled-in dialog pack catalog is available.
bool DialogPackAvailable();

DialogPackState QueryDialogPackState();
inline bool DialogPackInstallable(DialogPackState state) { return ContentPackInstallable(state); }
inline bool DialogPackReady(DialogPackState state) {
    return state == DialogPackState::Ready || state == DialogPackState::Bundled;
}

// Opens and SHA-256-verifies all required dialog pack files, returning their
// directory and open FILE_SHARE_READ handles that prevent modification on disk
// while elevated provisioning copies them into Common Files.
bool AcquireVerifiedDialogPackFiles(std::wstring& out_directory, std::vector<HANDLE>& out_holds, DWORD& out_error);

// Resolves a single file from a verified or bundled dialog pack (e.g. PulseDialogAdminAuto.exe).
std::wstring LocateDialogPackFile(const wchar_t* filename);

void ForgetVerifiedDialogPack();
bool RemoveDialogPack(DWORD& error);

// True when the PulseDialogBroker Windows service is currently in SERVICE_RUNNING state.
bool QueryDialogBrokerRunning() noexcept;

// Resolves the Pulse installation root from the running pulse.exe path (empty in portable/uninstalled runs).
std::wstring ResolveDialogInstallRoot();

// Runs elevated {app}\uninstall.exe /PROVISION-DIALOG-BRIDGE while holding read
// locks on the verified dialog pack files. Safe to call on a background worker thread.
DWORD ProvisionDialogBridgeFromVerifiedPack();

// Runs elevated {app}\uninstall.exe /DISABLE-DIALOG-BRIDGE to stop/remove
// PulseDialogBroker and clean up Common Files\Pulse\DialogBridge.
DWORD DisableDialogBridgeServiceElevated();

} // namespace pulse::app
