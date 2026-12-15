#include "host/live/dock_downloads.h"

namespace pulse::desktop::live {

int ApplyDockDownloads(render::LiquidDockBarState& dock, const DownloadSnapshot& snap, size_t& seen_finished) {
    auto& d = dock.downloads;
    d.active = static_cast<int>(snap.active.size());
    d.bytes = 0;
    d.total_bytes = 0;
    d.bytes_per_sec = 0.0;
    bool all_known = !snap.active.empty();
    for (const auto& p : snap.active) {
        d.bytes += p.bytes;
        d.bytes_per_sec += p.bytes_per_sec;
        if (p.total_bytes == 0) all_known = false;
        d.total_bytes += p.total_bytes;
    }
    if (!all_known) d.total_bytes = 0; // a bar out of partly known totals would lie
    ++d.pulse_step;
    // The watcher keeps the last 20 finished downloads; a shorter list than counted means it
    // restarted, so count from scratch rather than miss or invent finishes.
    if (snap.finished.size() < seen_finished) seen_finished = 0;
    const int fresh = static_cast<int>(snap.finished.size() - seen_finished);
    seen_finished = snap.finished.size();
    d.unseen_finished += fresh;
    return fresh;
}

} // namespace pulse::desktop::live
