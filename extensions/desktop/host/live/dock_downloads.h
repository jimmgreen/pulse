// dock_downloads.h - The user's downloads on the Dock's 下载 icon: a bar while something arrives,
// one bounce and a count when something finished that the user has not looked at yet.
#pragma once
#include "host/live/download_watch.h"
#include "host/render/liquid_dock_bar.h"

#include <cstddef>

namespace pulse::desktop::live {

// Folds a watcher snapshot into dock.downloads. `seen_finished` is how many finished downloads the
// Dock already counted (in/out). Returns how many finished since then (the caller bounces the icon).
int ApplyDockDownloads(render::LiquidDockBarState& dock, const DownloadSnapshot& snap, size_t& seen_finished);

} // namespace pulse::desktop::live
