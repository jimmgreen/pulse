#pragma once

#include <windows.h>
#include <array>
#include <cstddef>

namespace pulse::desktop::overlays::dock_trace {

// The private desktop benchmark attaches a counter on its message thread.
// Other callers never read the clock or retain event history.
enum class Stage : size_t {
    Hit, Tip, Layout, Draw, Upload, Move, Hide, Preview, Open, Flow, Geometry, Input, Animation, Tick,
    Window, DC, Factory, Target, Write, Font, Bitmap, Bind, Body, Glyphs, Finish, Store, Layer, Reveal, Monitor,
    Prepare, Deferred,
    PreviewWindow, PreviewStyle, PreviewRelease, PreviewSource, PreviewRegister, PreviewPresent, PreviewUpdate, PreviewIcons, PreviewReuse,
    PreviewPanel, PreviewFirst, PreviewComplete, PreviewStep, PreviewCancel, Count
};
struct Counter {
    unsigned calls = 0;
    double total = 0;
    double longest = 0;
};
using Counters = std::array<Counter, static_cast<size_t>(Stage::Count)>;
inline thread_local Counters* active = nullptr;
inline thread_local Counters* prepared = nullptr;

inline void Record(Counter& counter, LARGE_INTEGER start) noexcept {
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    static const double ms = [] {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return 1000. / static_cast<double>(frequency.QuadPart);
    }();
    const double elapsed = static_cast<double>(end.QuadPart - start.QuadPart) * ms;
    ++counter.calls;
    counter.total += elapsed;
    if (elapsed > counter.longest) counter.longest = elapsed;
}

// Only the private desktop benchmark requests these milestones. An update
// measures successful handoff to DWM, not physical display scanout.
struct PreviewTimes {
    LARGE_INTEGER start{};
    bool painted = false, first = false, complete = false;

    void Begin() noexcept {
        *this = {};
        if (active) QueryPerformanceCounter(&start);
    }
    void Mark(Stage stage) noexcept {
        if (!active || !start.QuadPart) return;
        bool& done = stage == Stage::PreviewPanel ? painted : stage == Stage::PreviewFirst ? first : complete;
        if (!done) {
            done = true;
            Record((*active)[static_cast<size_t>(stage)], start);
        }
    }
};

class Scope {
public:
    explicit Scope(Stage stage) noexcept : counter_(active ? &(*active)[static_cast<size_t>(stage)] : nullptr) {
        if (counter_) QueryPerformanceCounter(&start_);
    }
    ~Scope() {
        if (!counter_) return;
        Record(*counter_, start_);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    Counter* counter_;
    LARGE_INTEGER start_{};
};

} // namespace pulse::desktop::overlays::dock_trace
