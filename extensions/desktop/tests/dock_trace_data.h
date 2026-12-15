#pragma once

#include "host/overlays/dock_trace.h"

namespace {
namespace trace = pulse::desktop::overlays::dock_trace;

struct DockTraceData {
    trace::Counters counters{}, before{}, worker{};
    struct Batch {
        double ms{}, cpu{};
        trace::Counters costs{};
    } worst{};
    ULONGLONG first_cpu = 0;
    static ULONGLONG Cpu() {
        FILETIME created{}, exited{}, system{}, user{};
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &system, &user)) return 0;
        const auto ticks = [](FILETIME t) {
            return (static_cast<ULONGLONG>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        };
        return ticks(user) + ticks(system);
    }
    DockTraceData() { trace::active = &counters; trace::prepared = &worker; }
    ~DockTraceData() { trace::active = nullptr; trace::prepared = nullptr; }
    void Start() {
        before = counters;
        first_cpu = Cpu();
    }
    void Submitted(double ms) {
        if (ms <= worst.ms) return;
        const auto end = Cpu();
        worst.ms = ms;
        worst.cpu = first_cpu && end >= first_cpu ? static_cast<double>(end - first_cpu) / 10000. : 0.;
        for (size_t i = 0; i < counters.size(); ++i) {
            worst.costs[i].calls = counters[i].calls - before[i].calls;
            worst.costs[i].total = counters[i].total - before[i].total;
        }
    }
    static constexpr const char* names[]{
        "hit", "tip", "layout", "draw", "upload", "move", "hide", "preview", "open", "flow",
        "geometry", "mouse", "animation", "tick", "window", "dc", "factory", "target", "write",
        "font", "bitmap", "bind", "body", "glyphs", "finish", "store", "layer", "reveal", "monitor", "prepare", "deferred",
        "pvwindow", "pvstyle", "pvrelease", "pvsource", "pvregister", "pvpresent", "pvupdate", "pvicons", "pvreuse",
        "pvpanel", "pvfirst", "pvcomplete", "pvstep", "pvcancel"
    };
    static_assert(std::size(names) == static_cast<size_t>(trace::Stage::Count));

    void Report(int round, const char* phase) {
        std::printf("[TRACE] round=%d phase=%s", round, phase);
        for (size_t i = 0; i < counters.size(); ++i) {
            const auto& c = counters[i];
            if (c.calls) std::printf(" %s=%u,%.3f,%.3f", names[i], c.calls, c.total, c.longest);
        }
        std::putchar('\n');
        if (worst.ms > 0) {
            std::printf("[SLOWEST] round=%d phase=%s elapsed=%.3f thread_cpu=%.3f", round, phase, worst.ms, worst.cpu);
            for (size_t i = 0; i < counters.size(); ++i) {
                const auto& c = worst.costs[i];
                if (c.calls) std::printf(" %s=%u,%.3f", names[i], c.calls, c.total);
            }
            std::putchar('\n');
        }
        if (worker[static_cast<size_t>(trace::Stage::Prepare)].calls) {
            std::printf("[PREPARE] round=%d phase=%s", round, phase);
            for (size_t i = 0; i < worker.size(); ++i)
                if (worker[i].calls) std::printf(" %s=%.3f", names[i], worker[i].total);
            std::putchar('\n');
            worker = {};
        }
        counters = {};
        worst = {};
    }
};
} // namespace
