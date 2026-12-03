// dialog_pack_ui.h - On-demand download and elevated provisioning of the
// dialog takeover pack when the user enables file dialog takeover in Settings.
#pragma once
#include "../common/windows_compat.h"
#include "dialog_pack.h"
#include <string>

namespace pulse {
struct AppState;

// Starts downloading (if not yet ready) and provisioning Common Files\Pulse\DialogBridge,
// then automatically invokes EnableAuto() on the dialog management controller.
bool StartDialogTakeoverProvisionAndEnable(AppState& s);

// After takeover is turned off: if the shared bridge (broker service, Common
// Files binaries) is installed, removes it through one elevated setup run on a
// worker, then calls OnDialogBridgeRemovalFinished. The installed check runs on
// the worker too, so nothing touches the disk or the SCM on the UI thread.
bool StartDialogBridgeRemoval(AppState& s);

// Pack state for the UI without hashing on the UI thread: Refresh starts one
// background check when the state is not known yet; Known reports the last result.
void RefreshDialogPackStateAsync(HWND notify);
bool KnownDialogPackState(app::DialogPackState& state) noexcept;

bool DialogPackWorking() noexcept;
std::wstring DialogPackStatusNote();

void TickDialogPackInstall(AppState& s);
bool RetryDialogPackInstall(AppState& s);

} // namespace pulse
