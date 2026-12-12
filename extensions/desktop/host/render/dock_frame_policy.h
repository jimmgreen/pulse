#pragma once

#include <algorithm>

namespace pulse::desktop::render::dock_motion {

// Keep real elapsed time for exponential fades and the linear reveal. A delayed
// desktop compositor must not turn a 300 ms transition into seconds of catch-up.
inline float HoverSeconds(double elapsed_ms) noexcept {
    return static_cast<float>(std::clamp(elapsed_ms, 0., 400.) * .001);
}

// Springs use 4 ms integration steps. Preserve the first step after an idle
// period, and catch up only while the spring was already in motion.
inline double FlowStep(double last, double now, bool moving) noexcept {
    if (last <= 0. || now <= last) return 0.;
    return std::min(now - last, moving ? 480. : 48.);
}

inline bool NeedsBody(bool reveal, bool effects, bool hover, bool tip, bool external_tip,
                      bool stable_material, bool magnifies) noexcept {
    if (reveal || effects || (tip && !external_tip)) return true;
    if ((hover || tip) && !stable_material) return true;
    return hover && magnifies;
}

} // namespace pulse::desktop::render::dock_motion
