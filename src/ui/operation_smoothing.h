#pragma once
#include <cmath>

namespace pulse_progress {
inline bool moving(float value, float target) {
    return std::abs(target - value) > 0.001f;
}

// Exact response of two cascaded low-pass filters. A new sample changes
// acceleration continuously through the first stage, preserving bar velocity.
inline void advance(float& value, float& stage, float target, float dt, bool active) {
    if (!moving(value, target) || value < 0 || target < 0) {
        stage = value = target;
        return;
    }
    if (dt <= 0) return;
    if (active && target > value) {
        if (stage < value || stage > target) stage = value;
        const float t = dt / 0.08f;
        const float decay = std::exp(-t);
        value = target + ((value - target) + t * (stage - target)) * decay;
        stage = target + (stage - target) * decay;
    } else {
        value += (target - value) * (1.f - std::exp(-dt / 0.035f));
        stage = value;
    }
    if (!moving(value, target)) stage = value = target;
}
}
