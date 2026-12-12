#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace pulse::ui {

struct ThumbnailScroll {
    uint64_t list_context = 0;
    int last_start = 0;
    uint64_t last_sample_ms = 0;
    uint64_t glide_until_ms = 0;

    bool Update(uint64_t context, int start, int span, uint64_t count, uint64_t now) {
        if (context != list_context || count < 256) {
            *this = {context, start, now, 0};
        } else if (start != last_start) {
            const uint64_t dt = now > last_sample_ms ? now - last_sample_ms : 0;
            const int delta = std::abs(start - last_start);
            const bool fast = delta >= span || (dt && delta >= (std::max)(4, span / 5) &&
                static_cast<uint64_t>(delta) * 400 >= static_cast<uint64_t>(span) * dt);
            // Allow half an interval of jitter. Waiting two full intervals
            // could push an otherwise settled 60 Hz view into a third frame.
            if (dt <= 60 && fast) glide_until_ms = now + std::clamp<uint64_t>(dt + dt / 2, 24, 75);
            last_start = start;
            last_sample_ms = now;
        }
        return now < glide_until_ms;
    }
};

} // namespace pulse::ui
