#pragma once

#include <algorithm>
#include <cmath>

namespace pulse::desktop::render::dock_motion {

// Settle against remaining distance. Using per-frame movement as the stop
// condition makes a faster display stop the same animation farther from rest.
inline bool Approach(float& value, float target, float dt, float rate, float epsilon,
                     float max_trail = 1.e6f) noexcept {
    if (value == target) return false;
    const float remaining = (value - target) * std::exp(-rate * dt);
    value = std::fabs(remaining) <= epsilon
        ? target : target + std::clamp(remaining, -max_trail, max_trail);
    return true;
}

inline bool Slide(float& reveal, float target, float dt, float duration) noexcept {
    if (reveal == target) return false;
    const float distance = dt / duration;
    reveal = std::fabs(target - reveal) <= distance + .0005f
        ? target : reveal + std::copysign(distance, target - reveal);
    return true;
}

// An axis can be negative on screens above or left of the primary monitor.
// The caller supplies a tracking flag and initializes the first sample in place.
struct HoverTarget {
    bool tracking;
    float axis;
    float presence;
    int tip;

    bool Pending(float position, float amount, float alpha, int label) const noexcept {
        return amount != presence || (tracking && position != axis) ||
               alpha != (tip >= 0 ? 1.f : 0.f) || (tip >= 0 ? label != tip : label >= 0);
    }

    bool Advance(float dt, float& position, float& amount, float& alpha, int& label) const noexcept {
        bool changed = Approach(amount, presence, dt, presence > 0 ? 26.f : 20.f, .002f);
        if (tracking) changed |= Approach(position, axis, dt, 60.f, .125f, 32.f);
        changed |= Approach(alpha, tip >= 0 ? 1.f : 0.f, dt, 24.f, .004f);
        // Keep the old label for the entire fade, then clear the index.
        if (label != tip && (tip >= 0 || alpha == 0.f)) {
            label = tip;
            changed = true;
        }
        return changed;
    }
};

inline HoverTarget Target(bool inside, bool system, float reveal, float axis, int app,
                          bool preview = false) noexcept {
    const bool tracking = inside && !system;
    return {tracking, axis, tracking && reveal > .70f ? 1.f : 0.f,
            tracking && !preview && reveal > .85f && app >= 0 ? app : -1};
}

} // namespace pulse::desktop::render::dock_motion
