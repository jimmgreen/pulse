#pragma once

#include <windows.h>
#include <array>
#include <cstddef>

namespace pulse::desktop::overlays::dock_trace {

// The private desktop benchmark attaches a counter on its message thread.
// Other callers never read the clock or retain event history.
enum class Stage : size_t {
    Hit, Tip, Layout, Draw, Upload, Move, Hide, Preview, Open, Flow, Geometry, Input, Animation, Tick, Count
};
struct Counter {
    unsigned calls = 0;
    double total = 0;
    double longest = 0;
};
using Counters = std::array<Counter, static_cast<size_t>(Stage::Count)>;
inline thread_local Counters* active = nullptr;

class Scope {
public:
    explicit Scope(Stage stage) noexcept : counter_(active ? &(*active)[static_cast<size_t>(stage)] : nullptr) {
        if (counter_) QueryPerformanceCounter(&start_);
    }
    ~Scope() {
        if (!counter_) return;
        LARGE_INTEGER end;
        QueryPerformanceCounter(&end);
        static const double ms = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return 1000. / static_cast<double>(frequency.QuadPart);
        }();
        const double elapsed = static_cast<double>(end.QuadPart - start_.QuadPart) * ms;
        ++counter_->calls;
        counter_->total += elapsed;
        if (elapsed > counter_->longest) counter_->longest = elapsed;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    Counter* counter_;
    LARGE_INTEGER start_{};
};

} // namespace pulse::desktop::overlays::dock_trace
