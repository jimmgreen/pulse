#include "host/live/dock_now_playing.h"

#include <cmath>
#include <memory>

namespace pulse::desktop::live {

bool ApplyDockNowPlaying(render::LiquidDockBarState& dock, const MediaSessionSnapshot& media, bool enabled,
                         double now_anim_ms, uint64_t now_tick_ms) {
    render::DockNowPlaying np;
    if (enabled && media.active) {
        const int idx = dock.FindMediaSourceItem(media.source_aumid);
        if (idx >= 0) {
            np.item_key = dock.items[static_cast<size_t>(idx)].key;
            np.playing = media.playing;
            np.duration_s = media.duration_s;
            np.position_s = media.position_s;
            const uint64_t age = (media.sampled_tick_ms != 0 && now_tick_ms >= media.sampled_tick_ms)
                ? now_tick_ms - media.sampled_tick_ms
                : 0;
            np.sampled_ms = now_anim_ms - static_cast<double>(age);
            np.cover_hash = media.cover_bytes.empty() ? 0 : media.cover_hash;
            if (np.cover_hash != 0) {
                const auto& prev = dock.now_playing;
                np.cover = (prev.cover_hash == np.cover_hash && prev.cover)
                    ? prev.cover
                    : std::make_shared<const std::vector<uint8_t>>(media.cover_bytes);
            }
        }
    }
    const auto& old = dock.now_playing;
    const bool changed = np.item_key != old.item_key || np.playing != old.playing ||
                         np.cover_hash != old.cover_hash || std::fabs(np.duration_s - old.duration_s) > 0.5 ||
                         std::fabs(np.Progress(now_anim_ms) - old.Progress(now_anim_ms)) > 0.002f;
    dock.now_playing = std::move(np);
    return changed;
}

bool DockNowPlayingNeedsTicks(const render::LiquidDockBarState& dock) noexcept {
    const auto& np = dock.now_playing;
    return !np.item_key.empty() && np.playing && np.duration_s > 0.0;
}

} // namespace pulse::desktop::live
