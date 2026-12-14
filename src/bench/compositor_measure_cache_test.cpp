#include "../ui/ui_compositor.h"
#include "../ui/lumatext_renderer.h"
#include "../ui/typography.h"
#include "../ui/text_contrast_scope.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static bool IdleText(pulse::ui::Compositor& main) {
    const auto* stats = main.GetLumaTextStats();
    if (!stats || !main.LumaTextEnabled()) return false;
    const auto label = [&](int id, float width = 280.0f) {
        return main.DrawLumaText(L"文档 Report " + std::to_wstring(id), main.TextFormat(),
                                 {0, 0, width, 22}, {0, 0, 0, 1}, {1, 1, 1, 1});
    };
    auto* dc = main.Dc();
    if (!dc) return false;
    dc->BeginDraw();
    // At some font sizes the narrow layout still overflows after ellipsizing.
    // That case must take the same DirectWrite fallback before and after trim.
    const auto initial = *stats;
    const bool narrow = label(199, 92.0f);
    bool ok = stats->fail_bounds == initial.fail_bounds + !narrow;
    for (int i = 0; i < 200; ++i) ok &= label(i);
    if (FAILED(dc->EndDraw()) || !ok) return false;
    const auto before = *stats;
    main.TrimIdleTextCaches();
    main.TrimIdleTextCaches();
    dc->BeginDraw();
    const auto check = [&](int id, float width, bool hit) {
        const auto prev = *stats;
        const bool drawn = label(id, width);
        const auto hits = stats->surface_cache_hits - prev.surface_cache_hits;
        const auto misses = stats->surface_cache_misses - prev.surface_cache_misses;
        const bool valid = drawn && hits == (hit ? 1u : 0u) && misses == (hit ? 0u : 1u);
        std::printf("[%s] label=%d width=%.0f drawn=%d hits=%llu misses=%llu\n",
                    valid ? "PASS" : "FAIL", id, width, drawn, hits, misses);
        ok &= valid;
    };
    check(199, 280.0f, true);
    check(0, 280.0f, false);
    check(199, 240.0f, false);
    ok &= label(199, 92.0f) == narrow;
    ok &= stats->fail_bounds == before.fail_bounds + !narrow;
    check(199, 280.0f, true);
    ok &= SUCCEEDED(dc->EndDraw()) && stats->fallback_draws == before.fallback_draws + !narrow;
    std::printf("narrow_drawn=%d bounds_fallbacks=%llu\n", narrow, stats->fail_bounds - before.fail_bounds);
    std::printf("[%s] idle text retains hot commands, evicts cold ones and respects width changes\n",
                ok ? "PASS" : "FAIL");
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    const bool require_preserved = argc > 1 && wcscmp(argv[1], L"--expect-preserve") == 0;
    const int count = argc > 2 ? _wtoi(argv[2]) : 1024;
    if (count < 1 || count > 4096) return 2;
    using namespace pulse::ui;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto make_window = [] {
        return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"measure cache",
            WS_POPUP, -32000, -32000, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    };
    HWND main_window = make_window(), auxiliary_window = make_window();
    int failures = 0;
    {
        Compositor main;
        if (!main_window || !auxiliary_window || !main.Init(main_window)) return 2;
        main.RecreateTextFormats(1.0f);
        std::vector<std::wstring> text;
        for (int i = 0; i < count; ++i) text.push_back(L"Report document file " + std::to_wstring(i));
        if (argc > 1 && wcscmp(argv[1], L"--idle-text") == 0) {
            if (!IdleText(main)) ++failures;
        } else for (int round = 0; round < 5; ++round) {
            double expected = 0;
            for (const auto& line : text) expected += typography::MeasureLine(&main, main.TextFormat(), line);
            const auto generation = typography::Generation();
            Compositor auxiliary;
            if (!auxiliary.Init(auxiliary_window)) return 2;
            auxiliary.RecreateTextFormats(1.0f);
            const bool preserved = generation == typography::Generation();
            TextContrastScope text_contrast_scope(IsHighContrast());
            const auto start = std::chrono::steady_clock::now();
            double actual = 0;
            for (const auto& line : text) actual += typography::MeasureLine(&main, main.TextFormat(), line);
            const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const auto hot_start = std::chrono::steady_clock::now();
            double hot_sum = 0;
            for (int repeat = 0; repeat < 50; ++repeat)
                for (const auto& line : text) hot_sum += typography::MeasureLine(&main, main.TextFormat(), line);
            const double hot_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hot_start).count();
            if (std::abs(hot_sum - expected * 50) > 0.001) ++failures;
            std::printf("hot_lookups=%d hot_ms=%.6f\n", count * 50, hot_ms);
            const bool equal = std::abs(actual - expected) < 0.001;
            if (!equal || (require_preserved && !preserved)) ++failures;
            std::printf("round=%d preserved=%d widths_equal=%d measure_ms=%.6f checksum=%.6f\n",
                round, preserved, equal, elapsed, actual);
        }
    }
    DestroyWindow(auxiliary_window); DestroyWindow(main_window);
    if (SUCCEEDED(com)) CoUninitialize();
    std::printf("%s\n", failures ? "FAILED" : "ALL PASSED");
    return failures ? 1 : 0;
}
