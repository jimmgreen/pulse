// dock_device_use.h - Puts "this app uses the microphone / camera" on its Dock icon.
#pragma once
#include "host/live/capability_usage.h"
#include "host/render/liquid_dock_bar.h"

namespace pulse::desktop::live {

// True when a usage record belongs to this Dock app: the same executable path (or, for an app that
// moved to a versioned folder, the same file name), or the same package for a packaged app.
bool CapabilityUseMatchesDockItem(const CapabilityUse& use, const render::DockBarItem& item) noexcept;

// Rebuilds dock.mic_item_keys / dock.cam_item_keys. Returns true when they changed.
bool ApplyDockCapabilityUse(render::LiquidDockBarState& dock, const std::vector<CapabilityUse>& uses);

} // namespace pulse::desktop::live
