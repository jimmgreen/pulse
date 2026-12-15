#pragma once

#include "../ui/ui_compositor.h"
#include <cstdio>
#include <vector>

namespace pulse::bench {

// Isolated instances only. Read back the damaged pixels in a separate run
// from timing measurements so GPU readback never enters the measured path.
inline void TraceCaretBlink(ui::Compositor& compositor, RECT rect, bool shortcut, bool scene = false) {
    static const bool read = GetEnvironmentVariableW(L"PULSE_TEST_CARET_PIXELS", nullptr, 0) != 0;
    if (scene && !read) return;
    static FILE* output = []() -> FILE* {
        WCHAR path[MAX_PATH]{};
        const auto n = GetEnvironmentVariableW(L"PULSE_TEST_CARET_CSV", path, ARRAYSIZE(path));
        FILE* file = nullptr;
        if (n && n < ARRAYSIZE(path) && !_wfopen_s(&file, path, L"wb"))
            std::fputs("t_ms,shortcut,x,y,w,h,hash,changed,dx,dy,scene\n", file);
        return file;
    }();
    if (!output) return;
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    const LONG w = rect.right - rect.left, h = rect.bottom - rect.top;
    LONG x0 = w, y0 = h, x1 = 0, y1 = 0;
    unsigned hash = 0, changed = 0;
    if (read) {
        if (scene && FAILED(compositor.Dc()->Flush())) return;
        static RECT previous{};
        static std::vector<uint32_t> before, after;
        if (compositor.ReadPixels(rect, after)) {
            const bool comparable = EqualRect(&rect, &previous) && before.size() == after.size();
            for (size_t i = 0; i < after.size(); ++i) {
                hash = (hash ^ after[i]) * 16777619u;
                if (!comparable || after[i] == before[i]) continue;
                ++changed;
                const LONG x = static_cast<LONG>(i % w), y = static_cast<LONG>(i / w);
                x0 = (std::min)(x0, x);
                y0 = (std::min)(y0, y);
                x1 = (std::max)(x1, x + 1);
                y1 = (std::max)(y1, y + 1);
            }
            previous = rect;
            before.swap(after);
        }
    }
    std::fprintf(output, "%.3f,%d,%ld,%ld,%ld,%ld,%08x,%u,%ld,%ld,%d\n",
                 1000.0 * now.QuadPart / frequency.QuadPart, int(shortcut), rect.left, rect.top, w, h,
                 hash, changed, changed ? x1 - x0 : 0L, changed ? y1 - y0 : 0L, int(scene));
    std::fflush(output);
}

} // namespace pulse::bench
