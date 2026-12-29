#pragma once

namespace pulse::app {

// The desktop clock can tick faster than the monitor containing this window.
// Carry fractional ticks across frames (e.g. 160 -> 60 Hz), never catch up
// missed frames in a burst. A slower compositor remains authoritative.
struct DisplayCadence {
    double due_ms = 0;
    unsigned rate = 0;

    bool Accept(double now_ms, unsigned hz) noexcept {
        const double period = 1000.0 / hz;
        if (rate != hz || now_ms >= due_ms + period) {
            rate = hz;
            due_ms = now_ms + period;
            return true;
        }
        if (now_ms + period * 0.15 < due_ms) return false;
        due_ms += period;
        return true;
    }
};

} // namespace pulse::app
