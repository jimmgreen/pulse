// dock_now_playing.h - Puts the system media session (what plays now) on its player's Dock icon.
#pragma once
#include "host/live/widget_live_extras.h"
#include "host/render/liquid_dock_bar.h"

#include <cstdint>

namespace pulse::desktop::live {

// Rebuilds dock.now_playing from the media session snapshot. `now_anim_ms` (the Dock animation clock)
// and `now_tick_ms` (GetTickCount64) are the same instant; they convert the snapshot's sample time.
// Returns true when the icon looks different: another app, play / pause, track length, cover art, or
// the position left where steady playback would have put it.
bool ApplyDockNowPlaying(render::LiquidDockBarState& dock, const MediaSessionSnapshot& media, bool enabled,
                         double now_anim_ms, uint64_t now_tick_ms);

// The progress ring moves only while a matched player plays a track with a known length.
bool DockNowPlayingNeedsTicks(const render::LiquidDockBarState& dock) noexcept;

} // namespace pulse::desktop::live
