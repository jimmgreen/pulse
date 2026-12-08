// dock_attention.h - Which Dock icons and .dk-sys tray icons show that their app wants the user
// (Windows' HSHELL_FLASH: QQ, 微信 and most IM clients flash their window on a new message).
#pragma once
#include "host/live/shell_attention.h"
#include "host/render/liquid_dock_bar.h"

namespace pulse::desktop::live {

// Rebuilds dock.item_attention and dock.sys_attention from the flashing windows in `tracker`.
// - A Dock icon is marked when one of its windows, or a window of the same process, flashes.
// - A tray icon is marked when its process or executable flashes; if the Dock already shows that
//   app the tray mark is quiet (dot only), so the two never pulse at once.
// A mark that already existed keeps its start time, so a refresh never restarts its pulse; a Dock
// icon that newly asks for attention gets one bounce at `now_ms`.
// Returns true when any mark appeared, disappeared or changed quietness.
bool ResolveDockAttention(const ShellAttentionTracker& tracker, render::LiquidDockBarState& dock, double now_ms);

} // namespace pulse::desktop::live
