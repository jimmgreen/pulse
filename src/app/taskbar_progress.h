#pragma once
// File operations on Pulse's taskbar button (design 2): the system progress
// bar, a badge for what runs (copy, delete, waiting for you, done, failed),
// a thumbnail tooltip with the percentage and time left, and thumbnail
// buttons to pause or resume, show the progress card and cancel. A window
// hidden to the notification area shows the same text as the icon's tip.
// The rules live in taskbar_progress_model.h.
#include <windows.h>

namespace pulse {
struct AppState;

// Brings the taskbar up to date for the window that shows operations
// (OpsManager::UiWindow). Called from UpdateOperationWindow; throttled to
// 10 Hz unless `force`, with a trailing timer so the last change is not lost.
void SyncTaskbarProgress(AppState& s, bool force);
// TaskbarButtonCreated: the button is new (Explorer restarted, the window was
// shown again), so the bar, badge and thumbnail buttons are set again.
void ResetTaskbarProgressButton(AppState& s);
// WM_COMMAND from a thumbnail button (THBN_CLICKED). True when handled.
bool HandleTaskbarProgressCommand(AppState& s, WPARAM wparam);
// WM_ACTIVATE: the window is in front, a waiting check or cross was seen.
void NoteTaskbarProgressActivated(AppState& s);
// WM_DESTROY.
void ReleaseTaskbarProgress(AppState& s);
// While the progress badge is up it takes the overlay slot from the window's
// identity dot (SyncWindowOverlay leaves the overlay alone).
bool TaskbarProgressOwnsOverlay(const AppState& s);
}  // namespace pulse
