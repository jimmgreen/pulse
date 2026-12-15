#pragma once
namespace pulse {
struct AppState;
struct DialogManagementUiState;
namespace ui { struct WindowViewModel; }
void DialogManagementReady(AppState& state);
void DialogManagementAction(AppState& state, int action);
void TickDialogManagement(AppState& state);
void FillDialogManagementVm(AppState& state, ui::WindowViewModel& vm);
void OnDialogBridgeProvisionFinished(AppState& state, unsigned long error, bool enable_after);
void OnDialogBridgeRemovalFinished(AppState& state, unsigned long error);
}
