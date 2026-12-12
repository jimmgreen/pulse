#pragma once

// Included only by the isolated desktop benchmark. Pass timestamps with the
// actual queued message, so a later clock tick cannot replace their values.
namespace dock_bench_clock {
inline thread_local double wait_start = 0;

inline void Stamp(WPARAM& source, LPARAM& posted, double now) {
    // 0 = pointer, 1 = deadline, 2 + elapsed microseconds = compositor worker.
    if (wait_start) source = 2 + static_cast<WPARAM>((now - wait_start) * 1000.);
    posted = static_cast<LPARAM>(now * 1000.);
}
} // namespace dock_bench_clock
