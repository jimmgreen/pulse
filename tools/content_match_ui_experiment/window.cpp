// Isolated desktop probe: use the same app objects, production query dispatch,
// result model and compositor as the UI; no external index service is started.
#define RunAnimationIntegrationProbe PriorAnimationIntegrationProbe
#include "../../src/bench/animation_integration_probe.cpp"
#undef RunAnimationIntegrationProbe
#include "../../src/app/content_pack.h"
#include "../../src/app/search_query.h"
#include <chrono>

namespace pulse {
int RunAnimationIntegrationProbe(AppState& s, const std::wstring& logfile) {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    const fs::path base = fs::path(logfile).parent_path(), data = base / L"files";
    wchar_t local[32768]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, ARRAYSIZE(local));
    if (!s.isolatedTest || fs::path(local) != base / L"local") return 9;
    std::ofstream log{fs::path(logfile)};
    const auto wait = [&](auto&& ready, DWORD ms) {
        const auto end = GetTickCount64() + ms;
        do {
            MSG msg{};
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message != WM_QUIT) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            } else Sleep(1);
            if (ready()) return true;
        } while (GetTickCount64() < end);
        return false;
    };
    if (app::QueryContentPackState() != app::ContentPackState::Ready) { log << "not ready\n"; return 2; }
    ShowWindow(s.hwnd, SW_SHOWNOACTIVATE);
    index::ContentIndexConfig config;
    config.roots.push_back({data.wstring()});
    s.contentSearch.Start(s.hwnd, WM_CONTENT_SEARCH, index::ContentAgentMode::Instant);
    s.contentSearch.Configure(config);
    const auto run = [&]() -> int {
        if (!wait([&] { auto c = s.contentSearch.GetConfig(); return c.roots.size() == 1 &&
                !_wcsicmp(c.roots[0].path.c_str(), data.c_str()); }, 7000)) return 3;
        NavigateTo(s, data.wstring());
        if (!wait([&] { auto* t = ActiveTab(s); return t && !t->loading && t->EntryCount() == 4; }, 7000)) return 4;
        auto* t = ActiveTab(s);
        s.compositor.SetFrameCopyEnabled(true);
        for (unsigned i = 0; i < 6; ++i) {
            const std::wstring term = L"ReportMarkerQX" + std::to_wstring(i);
            app::AdvancedSearchSpec q;
            q.content = term;
            q.case_sensitive = false; // normal user default; exact/mixed-CJK are separate IPC controls
            q.location = app::LocationScope::CurrentFolder;
            q.current_folder = data.wstring();
            const auto query = app::MakeSearchPath(app::CompileSearchQuery(q));
            const auto start = Clock::now();
            NavigateTo(s, query);
            auto right = [&] {
                if (!t->content_results || t->EntryCount() != 1) return false;
                index::ContentResultStore::Row row;
                return t->content_results->Get(0, row) && row.entry.name == L"report.txt" &&
                       row.snippet.find(term) != std::wstring::npos &&
                       row.snippet.find(L"L" + std::to_wstring(16385+i)) != std::wstring::npos;
            };
            if (!wait(right, 15000)) {
                log << "wrong row " << i << " pending=" << t->pending_generation
                    << " rows=" << t->EntryCount() << " scan_error=" << t->content_scan_error
                    << " final=" << t->content_count_final << std::endl;
                Render(s);
                s.compositor.SaveSnapshot((base / L"failed-frame.png").c_str());
                return 5;
            }
            const auto row_time = Clock::now();
            Render(s);
            const auto rendered = Clock::now(); // before PNG encoding; not monitor vsync time
            if (!s.compositor.SaveSnapshot((base / (L"frame-" + std::to_wstring(i) + L".png")).c_str())) return 6;
            if (!wait([&] { return !t->pending_generation && t->content_count_final; }, 15000) ||
                    !right() || t->content_scan_error) return 7;
            log << "sample " << i << ' ' << std::chrono::duration<double,std::milli>(row_time-start).count() << ' '
                << std::chrono::duration<double,std::milli>(rendered-start).count() << std::endl;
        }
        return 0;
    };
    const int ret = run();
    log << "result " << ret << std::endl;
    s.contentSearch.Stop();
    return ret;
}
}
