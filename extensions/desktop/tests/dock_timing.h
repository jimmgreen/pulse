#pragma once

#include "dock_trace_data.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

struct DockTiming {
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
