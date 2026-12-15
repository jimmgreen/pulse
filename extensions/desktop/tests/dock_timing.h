#pragma once

#include "dock_trace_data.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

// Record the first user-visible response, separately from later pointer motion.
// A submission with unchanged geometry does not count as a hover response.
struct DockFirstFrame {
    bool armed = false;
    double input{}, post{}, dispatch{}, wait{}, handler{}, tip{}, submit{}, row{}, half{}, close{}, closed{};
    double first_tick{}, draw{}, upload{}, setup{};
    const char* source = "none";
    unsigned timed = 0, worker = 0, pointer = 0;
    trace::Counters before{};
    std::array<double, static_cast<size_t>(trace::Stage::Count)> parts{};
    ULONG64 first_cycles{}, response_cycles{};

    void Arm() {
        *this = {};
        armed = true;
    }
    void OnInput(double now, const trace::Counters& counters) {
        if (!armed || input) return;
        input = now;
        before = counters;
        QueryThreadCycleTime(GetCurrentThread(), &first_cycles);
    }
    void OnFrame(double now, WPARAM wp, LPARAM lp) {
        if (!input) return;
        if (wp >= 2) ++worker;
        else if (wp) ++timed;
        else ++pointer;
        if (dispatch) return;
        dispatch = now;
        post = static_cast<double>(lp) / 1000.;
        source = wp >= 2 ? "dwm" : (wp ? "deadline" : "input");
        wait = wp >= 2 ? static_cast<double>(wp - 2) / 1000. : 0.;
    }
    void AfterMessage(double now, HWND label, const trace::Counters& counters) {
        if (!input) return;
        if (dispatch && !handler) handler = now;
        if (!tip && label && IsWindowVisible(label)) {
            tip = now;
            const auto elapsed = [&](trace::Stage stage) {
                const auto i = static_cast<size_t>(stage);
                return counters[i].total - before[i].total;
            };
            draw = elapsed(trace::Stage::Draw);
            upload = elapsed(trace::Stage::Upload);
            setup = elapsed(trace::Stage::Tip);
            ULONG64 cycles{};
            if (first_cycles && QueryThreadCycleTime(GetCurrentThread(), &cycles) && cycles >= first_cycles)
                response_cycles = cycles - first_cycles;
            for (size_t i = 0; i < parts.size(); ++i) parts[i] = counters[i].total - before[i].total;
        }
    }
    void OnSubmit(double now, double tick, float presence, float amount, bool opening) {
        if (!input) return;
        if (!submit && presence > .01f) {
            submit = now;
            first_tick = tick;
        }
        if (opening && amount >= .01f && !row) row = now;
        if (opening && amount >= .50f && !half) half = now;
        if (row && !opening && !close) close = now;
        if (close && !opening && amount == 0 && !closed) closed = now;
    }
    void Report(int round, const char* phase) {
        if (!input) return;
        const auto delay = [&](double at) { return at ? at - input : -1.; };
        std::printf("[FIRST] round=%d phase=%s source=%s wait=%.3f post=%.3f queue=%.3f dispatch=%.3f "
                    "handler=%.3f tip=%.3f tip_work=%.3f draw=%.3f upload=%.3f submit=%.3f tick=%.3f "
                    "row=%.3f half=%.3f fold_start=%.3f folded=%.3f worker=%u deadline=%u pointer=%u\n",
                    round, phase, source, wait, delay(post), dispatch ? dispatch - post : -1.,
                    delay(dispatch), handler ? handler - dispatch : -1., delay(tip), setup, draw, upload,
                    delay(submit), first_tick, delay(row), delay(half), delay(close), delay(closed),
                    worker, timed, pointer);
        if (tip) {
            std::printf("[TIP_FIRST] round=%d phase=%s thread_cycles=%llu", round, phase, response_cycles);
            for (size_t i = 0; i < parts.size(); ++i) {
                // Window through Monitor are nested within Tip, Draw or Upload.
                if (i < static_cast<size_t>(trace::Stage::Window) &&
                    i != static_cast<size_t>(trace::Stage::Hit) && i != static_cast<size_t>(trace::Stage::Layout)) continue;
                std::printf(" %s=%.3f", DockTraceData::names[i], parts[i]);
            }
            std::putchar('\n');
        }
        *this = {};
    }
};

struct DockTiming {
    DockFirstFrame first;
    DockTraceData trace_data;
    struct Samples {
        std::vector<double> values;

        void Add(double value) { values.push_back(value); }
        void Print(const char* name) {
            if (values.empty()) return;
            std::sort(values.begin(), values.end());
            const auto percentile = [&](double fraction) {
                return values[static_cast<size_t>(std::ceil(values.size() * fraction)) - 1];
            };
            std::printf(" %s=%.3f,%.3f,%.3f", name, percentile(.5), percentile(.95), values.back());
            values.clear();
        }
    };

    Samples input, late, frame_handler, intervals, tick, scene, end_draw, commit, updates, wait_first;
    Samples input_to_submit, draw_gap, moved_to_submit;
    double first_moved = 0;
    LPARAM last_point{};
    unsigned changes = 0;
    double pending_submit = 0;
    double last_submit = 0;
    double last_frame = 0;
    double first_input = 0;
    uint64_t pixels = 0;
    unsigned icon_requests = 0;

    void OnInput(double now, LPARAM point) {
        first.OnInput(now, trace_data.counters);
        if (!changes || point != last_point) {
            last_point = point;
            ++changes;
            if (!first_moved) {
                first_moved = now;
                trace_data.Start();
            }
        }
        if (!first_input) first_input = now;
        if (!pending_submit) pending_submit = now;
    }
    void OnFrame(double now) {
        if (last_frame) intervals.Add(now - last_frame);
        last_frame = now;
        if (first_input) {
            wait_first.Add(now - first_input);
            first_input = 0;
        }
    }
    void OnRender(double now, double elapsed, const pulse::desktop::render::RenderMetrics& m) {
        if (first_moved) {
            trace_data.Submitted(now - first_moved);
            moved_to_submit.Add(now - first_moved);
            first_moved = 0;
        }
        if (pending_submit) {
            input_to_submit.Add(now - pending_submit);
            pending_submit = 0;
        }
        if (last_submit) draw_gap.Add(now - last_submit);
        last_submit = now;
        tick.Add(elapsed);
        scene.Add(m.last_scene_ms);
        end_draw.Add(m.last_end_draw_ms);
        commit.Add(m.last_commit_ms);
        updates.Add(static_cast<double>(m.last_update_pixels));
        pixels += m.last_update_pixels;
    }
    void Report(int round, const char* phase) {
        std::printf("[TIME] round=%d phase=%s submitted=%zu pixels=%llu icon_requests=%u", round, phase,
                    tick.values.size(), static_cast<unsigned long long>(pixels), icon_requests);
        late.Print("late");
        input.Print("input");
        wait_first.Print("input_to_frame");
        intervals.Print("interval");
        std::printf(" input_batches=%zu", input_to_submit.values.size());
        input_to_submit.Print("input_submit");
        draw_gap.Print("submit_gap");
        std::printf(" changes=%u changed_batches=%zu", changes, moved_to_submit.values.size());
        moved_to_submit.Print("changed_submit");
        changes = 0;
        first_moved = last_submit = pending_submit = 0;
        frame_handler.Print("handler");
        tick.Print("tick");
        scene.Print("scene");
        end_draw.Print("end_draw");
        commit.Print("commit");
        updates.Print("area");
        std::putchar('\n');
        first.Report(round, phase);
        trace_data.Report(round, phase);
        pixels = icon_requests = 0;
        first_input = last_frame = 0;
    }
};

LRESULT CALLBACK SampleWindowProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(l);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    if (msg == WM_GETICON) {
        auto* stats = reinterpret_cast<DockTiming*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (stats) ++stats->icon_requests;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

} // namespace
