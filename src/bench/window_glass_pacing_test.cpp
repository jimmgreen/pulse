// Direct test of the same WGC producer/consumer gate used by the UI.
#include "../ui/window_underlay_source.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

using Gate = pulse::ui::detail::UnderlayPacingGate;
namespace {
bool Deterministic(unsigned hz) {
    Gate gate{};
    gate.fps.store(hz);
    const auto period = 1000000LL / hz;
    if (Gate::WgcMinUpdateIntervalUs(hz) >= period || Gate::WgcMinUpdateIntervalUs(hz) < period / 2) return false;
    int consumed = 0;
    int64_t last = 0, delay = 0;
    for (unsigned i = 0; i < hz * 2; ++i) {
        const auto t = 1000000LL + i * period;
        const auto res = gate.OnFrameArrived(t, false);
        if (res.action != Gate::ArriveAction::PostNow ||
            !gate.BeginConsume(t, consumed != 0, last, true, delay)) return false;
        ++consumed;
        last = t;
    }
    // A tail frame that arrives early must be collected exactly once.
    const auto tail = gate.OnFrameArrived(last + 1, false);
    if (tail.action != Gate::ArriveAction::DeferTimer || tail.defer_delay_us <= 0) return false;
    const auto wake = last + 1 + tail.defer_delay_us;
    if (gate.OnDeferredTimer(wake).action != Gate::ArriveAction::PostNow ||
        !gate.BeginConsume(wake, true, last, true, delay)) return false;
    std::printf("simulated_hz=%u interval_us=%lld sdk_min_us=%lld frames=%d tail=1\n",
        hz, Gate::IntervalUs(hz), Gate::WgcMinUpdateIntervalUs(hz), consumed);
    return true;
}

double NowUs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000000.0 / static_cast<double>(freq.QuadPart);
}
bool Timed(unsigned hz) {
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 2 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!timer) return false;
    Gate gate{};
    gate.fps.store(hz);
    const double start = NowUs(), step = 1000000.0 / hz;
    int accepted = 0, deferred = 0, produced = 0;
    int64_t last = 0;
    for (unsigned i = 1; i <= hz * 2; ++i) {
        const auto left = start + i*step - NowUs();
        if (left > 0) {
            LARGE_INTEGER due{}; due.QuadPart = -std::max<LONGLONG>(1, static_cast<LONGLONG>(10*left));
            if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(timer, 2000) != WAIT_OBJECT_0) { CloseHandle(timer); return false; }
        }
        ++produced;
        const auto t = static_cast<int64_t>(NowUs());
        const auto res = gate.OnFrameArrived(t, false);
        int64_t delay = 0;
        if (res.action == Gate::ArriveAction::PostNow && gate.BeginConsume(t, accepted != 0, last, true, delay)) {
            ++accepted;
            last = t;
        } else ++deferred;
    }
    const double secs = (NowUs() - start) / 1000000.0;
    CloseHandle(timer);
    std::printf("wall_target_hz=%u synthetic_source=%.2f accepted_gate_hz=%.2f coalesced=%d elapsed_s=%.3f display_not_measured=1\n",
                hz, produced/secs, accepted/secs, deferred, secs);
    return true;
}
}
int main(int argc, char** argv) {
    bool ok = true;
    for (unsigned hz : {1u,24u,30u,60u,75u,90u,120u,144u,165u,240u,360u,500u,1000u}) {
        if (!Deterministic(hz)) { std::printf("[FAIL] hz=%u\n",hz); ok = false; }
    }
    if (argc == 2 && !std::strcmp(argv[1], "--timed")) {
        for (unsigned hz : {60u,144u,240u}) ok = Timed(hz) && ok;
    }
    return ok ? 0 : 1;
}
