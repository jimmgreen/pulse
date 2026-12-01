// dialog_pack_ui.h - On-demand download and elevated provisioning of the
// dialog takeover pack when the user enables file dialog takeover in Settings.
#pragma once
#include "../common/windows_compat.h"
#include <string>

namespace pulse {
struct AppState;

// Starts downloading (if not yet ready) and provisioning Common Files\Pulse\DialogBridge,
// then automatically invokes EnableAuto() on the dialog management controller.
bool StartDialogTakeoverProvisionAndEnable(AppState& s);

bool DialogPackWorking() noexcept;
std::wstring DialogPackStatusNote();

void TickDialogPackInstall(AppState& s);
bool RetryDialogPackInstall(AppState& s);

} // namespace pulse
