#include "../ui/file_operation_dialog.h"
#include "../ui/ui_motion.h"
#include "../app/frame_pump.h"
#include <dwmapi.h>

namespace pulse::ui {
struct OperationFlightTestAccess {
    static void Animations(FileOperationWindow& w, bool enabled) { w.flight_animations_override_ = enabled; }
    static void LocateAfter(FileOperationWindow& w) { w.locate_after_ = true; }
    static void Dismiss(FileOperationWindow& w) { w.RequestDismiss(); }
    static void Cancel(FileOperationWindow& w) { w.RequestCancel(); }
    static void Sample(FileOperationWindow& w, float t) { w.flight_.Sample(t); }
    static bool Shot(FileOperationWindow& w, const wchar_t* path) { return w.flight_.SaveSnapshot(path); }
    static RECT Bounds(const FileOperationWindow& w) { return w.flight_.Bounds(); }
    static float Opacity(const FileOperationWindow& w) { return w.flight_.Opacity(); }
    static bool Active(const FileOperationWindow& w) { return w.flight_.Active(); }
    static bool PumpArmed(const FileOperationWindow& w) { return w.frame_pump_ && w.frame_pump_->Armed(); }
    static HWND Layer(const FileOperationWindow& w) { return w.flight_.Window(); }
    static HWND Window(const FileOperationWindow& w) { return w.hwnd_; }
    static void Gpu(FileOperationWindow& w, bool enabled) { w.flight_.SetGpuEnabledForTest(enabled); }
    static bool OverlayFrames(const FileOperationWindow& w, DCOMPOSITION_FRAME_STATISTICS* stats) {
        return w.flight_.OverlayFrameStatistics(stats);
    }
    static bool GpuActive(const FileOperationWindow& w) { return w.flight_.GpuActive(); }
    static bool Closing(const FileOperationWindow& w) { return w.closing_; }
    static bool Opening(const FileOperationWindow& w) { return w.opening_; }
    static ULONGLONG Deadline(const FileOperationWindow& w) { return w.success_dismiss_at_; }
    static void FinishHide(FileOperationWindow& w) { w.FinishHideToStatus(); }
    static void FinishShow(FileOperationWindow& w) { w.FinishShowFromStatus(); }
    static constexpr UINT HideMs() { return FileOperationWindow::kHideZoomMs; }
    static constexpr UINT ShowMs() { return FileOperationWindow::kShowZoomMs; }
    static constexpr ULONGLONG CloseDelay() { return FileOperationWindow::kSuccessDismissMs; }
};
}

int RunOperationFlightProbe(pulse::AppState& s) {
    using namespace pulse;
    using Access = ui::OperationFlightTestAccess;
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << message << std::endl;
        failures += !ok;
    };
    LARGE_INTEGER qpc_frequency{};
    QueryPerformanceFrequency(&qpc_frequency);
    const auto now_ms = [&] {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return static_cast<double>(counter.QuadPart) * 1000.0 /
            static_cast<double>(qpc_frequency.QuadPart);
    };
    wchar_t output_env[1024]{};
    const std::filesystem::path output = std::filesystem::absolute(
        GetEnvironmentVariableW(L"PULSE_TEST_OPERATION_OUTPUT", output_env, 1024) > 0
            ? std::filesystem::path(output_env)
            : std::filesystem::path(L"bench_data/operation_flight_exact")).lexically_normal();
    std::filesystem::create_directories(output);
    wchar_t theme_env[32]{};
    const bool dark = GetEnvironmentVariableW(L"PULSE_TEST_THEME", theme_env, 32) > 0 &&
        (_wcsicmp(theme_env, L"dark") == 0 || _wcsicmp(theme_env, L"1") == 0);
    std::ofstream metrics(output / L"metrics.tsv");
    metrics << "case\tduration_ms\tsample_avg_ms\tsample_max_ms\tframes\twall_ms\tcpu_ms\n";
    std::ofstream real_frames(output / L"real-frames.tsv");
    real_frames << "phase\telapsed_ms\tinterval_ms\tleft\ttop\tright\tbottom\topacity\n";
    std::ofstream dwm_frames(output / L"dwm-frames.tsv");
    dwm_frames << "phase\telapsed_ms\tframes_delta\ttotal_frames\trefresh_hz\n";
    std::ofstream dcomp_frames(output / L"dcomp-frames.tsv");
    dcomp_frames << "phase\telapsed_ms\tframe_delta\tlast_frame_qpc\tcurrent_qpc\trefresh_hz\n";
    const auto dwm_timing = [](ULONGLONG& frames, double& refresh_hz) {
        DWM_TIMING_INFO timing{};
        timing.cbSize = sizeof(timing);
        frames = 0;
        refresh_hz = 0;
        // Windows 8.1+ requires a null HWND. These are desktop-wide counters.
        const HRESULT hr = DwmGetCompositionTimingInfo(nullptr, &timing);
        if (SUCCEEDED(hr)) {
            frames = timing.cFramesDisplayed;
            if (timing.rateRefresh.uiNumerator && timing.rateRefresh.uiDenominator)
                refresh_hz = static_cast<double>(timing.rateRefresh.uiNumerator) /
                    static_cast<double>(timing.rateRefresh.uiDenominator);
        }
    };
    int dismisses = 0, arrivals = 0, cancels = 0, located = 0;
    auto* tab = ActiveTab(s);
    check(tab && s.compositor.Dc(), "fixture has active tab and D2D context");
    if (!tab || !s.compositor.Dc()) return 1;
    tab->current_path = output.wstring(); tab->loading = false; tab->view_mode = ui::ViewMode::Details;
    auto listing = std::make_shared<std::vector<fs::DirEntry>>();
    fs::DirEntry entry; entry.name = L"flight-example.txt"; entry.full_path = (output/L"flight-example.txt").wstring();
    entry.attrs = FILE_ATTRIBUTE_NORMAL; listing->push_back(std::move(entry)); tab->SetSnapshot(listing);
    // Keep the real-DPI path (the reported environment is 200%) and exercise
    // the same physical card size as the application, not a 96-DPI miniature.
    const float probe_scale = (std::max)(1.0f, static_cast<float>(pulse::compat::WindowDpi(s.hwnd)) / 96.0f);
    const int main_width = static_cast<int>(1100 * probe_scale);
    const int main_height = static_cast<int>(720 * probe_scale);
    int origin_x = 0, origin_y = 0;
    wchar_t origin_env[64]{};
    if (GetEnvironmentVariableW(L"PULSE_TEST_WINDOW_ORIGIN", origin_env, 64) > 0)
        swscanf_s(origin_env, L"%d,%d", &origin_x, &origin_y);
    SetWindowPos(s.hwnd, nullptr, origin_x, origin_y, main_width, main_height,
        SWP_NOZORDER | SWP_NOACTIVATE);
    s.scale = probe_scale;
    s.compositor.Resize(main_width, main_height); s.renderer.SetScale(probe_scale);
    s.compositor.RecreateTextFormats(probe_scale);
    auto main_vm = BuildVm(s, false);
    main_vm.status.task_id = 81001; main_vm.status.task_active = true;
    main_vm.status.task_text = L"正在复制 24 个文件"; main_vm.status.task_progress = 46;
    main_vm.status.hint_text.clear(); main_vm.status.hint_action_text.clear();
    const auto main_bounds = D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
    s.compositor.Dc()->BeginDraw(); s.renderer.Render(main_vm, main_bounds, ui::MakeTheme(dark,ui::HexColor(0x6474C7)));
    check(SUCCEEDED(s.compositor.Dc()->EndDraw()) && s.compositor.SaveSnapshot((output/L"main-background.png").c_str()),
        "main window task-pill background captured by application compositor");
    const auto pill = s.renderer.TaskPillRect();
    check(pill.right>pill.left, "running task pill has actual renderer geometry");
    POINT anchor = s.renderer.TaskPillCenter();
    check(std::abs(anchor.x - (pill.left + pill.right) * 0.5f) <= 0.5f &&
          std::abs(anchor.y - (pill.top + pill.bottom) * 0.5f) <= 0.5f, "flight targets pill center");
    ClientToScreen(s.hwnd,&anchor);
    POINT owner_origin{}; ClientToScreen(s.hwnd,&owner_origin);
    std::ofstream frames(output/L"frames.tsv");
    frames << "frame\tleft\ttop\tright\tbottom\topacity\towner_left\towner_top\n";
    ui::FileOperationCallbacks callbacks;
    callbacks.status_anchor = [&]() -> std::optional<POINT> { return anchor; };
    callbacks.dismiss = [&] { ++dismisses; };
    callbacks.reached_status = [&] { ++arrivals; };
    callbacks.cancel = [&] { ++cancels; };
    callbacks.locate_results = [&](uint64_t) { ++located; };
    ui::FileOperationWindow card;
    check(card.Create(s.hwnd, std::move(callbacks)), "real operation card created with status-pill screen anchor");
    if (!Access::Window(card)) return 1;
    card.SetTheme(dark, ui::HexColor(0x6474C7));
    ops::OpStatus running;
    running.task_id = 81001; running.type = ops::OpType::Copy; running.phase = ops::OpPhase::Running;
    running.active = true; running.percent = 46; running.summary = L"复制 24 个文件";
    running.total_items = 24; running.completed_items = 11;
    running.destination_dir = L"C:\\Fixture\\Target";
    Access::Animations(card, true);
    Access::LocateAfter(card);
    card.Update(running); card.Show(false);
    RECT start{}; GetWindowRect(Access::Window(card), &start);
    check(Access::HideMs() == 340 && Access::ShowMs() == 260 && Access::CloseDelay() == 1200,
        "HTML durations are hide 340ms, show 260ms, completion delay 1200ms");
    const auto sequence = [&](const wchar_t* name) {
        double sample_total = 0, sample_max = 0;
        for (int step = 0; step <= 20; ++step) {
            const float t = static_cast<float>(step) / 20.0f;
            const double sample_start = now_ms();
            Access::Sample(card, t);
            if (wcscmp(name, L"hide") == 0 && (step == 8 || step == 14))
                check(std::abs(Access::Opacity(card) - (step == 8 ? 1.0f : 0.5f)) < 0.002f,
                      "hide preserves legibility then fades smoothly");
            const double sample_ms = now_ms() - sample_start;
            sample_total += sample_ms;
            sample_max = (std::max)(sample_max, sample_ms);
            const auto file = output / (std::wstring(name) + L"-" + std::to_wstring(static_cast<int>(t * 100)) + L".png");
            check(Access::Shot(card, file.c_str()), "actual flight layer sequential frame saved");
            const auto bounds = Access::Bounds(card);
            frames << (wcscmp(name, L"hide") == 0 ? "hide" : "show") << "-" << static_cast<int>(t*100) << ".png\t"
                << bounds.left << '\t' << bounds.top << '\t' << bounds.right << '\t' << bounds.bottom << '\t'
                << Access::Opacity(card) << '\t' << owner_origin.x << '\t' << owner_origin.y << '\n';
            frames.flush();
        }
        metrics << (wcscmp(name, L"hide") == 0 ? "hide-manual" : "show-manual") << "\t0\t"
                << sample_total / 21.0 << "\t" << sample_max << "\t21\t0\t0\n";
    };
    const double dismiss_start = now_ms();
    // Pixel regression uses the CPU resampler as its reference; the GPU
    // path is exercised by the real-timer section below.
    Access::Gpu(card, false);
    Access::Dismiss(card);
    metrics << "dismiss\t" << now_ms() - dismiss_start << "\t0\t0\t0\t0\t0\n";
    check(dismisses == 1 && cancels == 0, "manual hide dismisses card without cancelling task");
    {
        check(Access::Closing(card) && Access::Active(card), "manual hide starts cross-window flight layer");
        sequence(L"hide");
        const auto end = Access::Bounds(card);
        check(std::abs((end.left + end.right) * 0.5f - anchor.x) <= 2 &&
            std::abs((end.top + end.bottom) * 0.5f - anchor.y) <= 2,
            "hide reaches actual status-pill screen point");
        check(std::abs(static_cast<float>(end.right-end.left)/(start.right-start.left)-0.08f) < 0.015f &&
            std::abs(Access::Opacity(card))<0.002f, "hide ends at scale .08 fully transparent");
        const double finish_hide_start = now_ms();
        Access::FinishHide(card);
        metrics << "finish-hide\t" << now_ms() - finish_hide_start << "\t0\t0\t0\t0\t0\n";
        check(!card.IsVisible() && !Access::Active(card) && arrivals == 1, "hide completion removes overlay and reaches status once");
        const double show_start = now_ms();
        card.Show(false, true);
        metrics << "show\t" << now_ms() - show_start << "\t0\t0\t0\t0\t0\n";
        check(Access::Opening(card) && Access::Active(card), "status reopen starts expansion flight");
        sequence(L"show");
        const double finish_show_start = now_ms();
        Access::FinishShow(card);
        metrics << "finish-show\t" << now_ms() - finish_show_start << "\t0\t0\t0\t0\t0\n";
        check(card.IsVisible() && !Access::Active(card), "reopen restores card and disposes overlay");
        Access::Dismiss(card); Access::Sample(card, 0.5f);
        const auto reverse_start = Access::Bounds(card);
        card.Show(false, true); Access::Sample(card, 0);
        const auto reverse = Access::Bounds(card);
        check(std::abs(reverse.left-reverse_start.left)<=2 && std::abs(reverse.top-reverse_start.top)<=2 &&
            std::abs(reverse.right-reverse_start.right)<=2, "rapid hide/reopen reverses from sampled frame without jumping");
        Access::Sample(card,1); Access::FinishShow(card);
    }
    Access::Gpu(card, true);
    // Real timer path: no manual Sample, dispatch WM_TIMER/WM_PAINT and record
    // each presented frame proxy (flight bounds change) and process CPU time.
    const auto pump_real_flight = [&](const char* phase) {
        // Sleep(1) is quantised to the 15.6 ms system tick unless a process
        // raises global timer resolution. Use a high-resolution waitable
        // timer for this probe so the sample loop, not the animation, does
        // not define the apparent frame rate.
        HANDLE frame_wait = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        const auto wait_tick = [&] {
            if (!frame_wait) { Sleep(1); return; }
            LARGE_INTEGER due{};
            due.QuadPart = -5000;  // 0.5 ms
            SetWaitableTimer(frame_wait, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(frame_wait, 2);
        };
        const ULONGLONG wall_start = GetTickCount64();
        LARGE_INTEGER qf{}, q0{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        const auto qms = [&] {
            LARGE_INTEGER q{};
            QueryPerformanceCounter(&q);
            return qf.QuadPart ? static_cast<double>(q.QuadPart - q0.QuadPart) * 1000.0 /
                                     static_cast<double>(qf.QuadPart) : 0.0;
        };
        FILETIME creation{}, exit{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
        const auto cpu_start = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
            (static_cast<uint64_t>(user.dwHighDateTime) << 32 | user.dwLowDateTime);
        RECT last = Access::Bounds(card);
        int frame_count = 0;
        double last_ms = 0;
        ULONGLONG dwm_last = 0, dwm_total = 0;
        double dwm_hz = 0;
        dwm_timing(dwm_total, dwm_hz);
        dwm_last = dwm_total;
        DCOMPOSITION_FRAME_STATISTICS dcomp{};
        const bool dcomp_ok = Access::OverlayFrames(card, &dcomp);
        LONGLONG dcomp_last = dcomp_ok ? dcomp.lastFrameTime.QuadPart : 0;
        const auto dcomp_hz = [&] {
            return dcomp.currentCompositionRate.Denominator
                ? static_cast<double>(dcomp.currentCompositionRate.Numerator) /
                    static_cast<double>(dcomp.currentCompositionRate.Denominator) : 0.0;
        };
        real_frames << phase << "-start\t0\t0\t" << last.left << '\t' << last.top << '\t'
            << last.right << '\t' << last.bottom << '\t' << Access::Opacity(card) << '\n';
        dwm_frames << phase << "-start\t0\t0\t" << dwm_total << '\t' << dwm_hz << '\n';
        dcomp_frames << phase << "-start\t0\t0\t" << dcomp_last << '\t' << dcomp.currentTime.QuadPart << '\t'
            << (dcomp_ok ? dcomp_hz() : 0.0) << '\n';
        const bool gpu_path = Access::GpuActive(card);
        while (Access::Active(card) && GetTickCount64() - wall_start < 2500) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            // DwmGetCompositionTimingInfo and DComp statistics are useful on
            // the compositor path, but querying them from the CPU fallback
            // loop adds work that the fallback itself never does.
            if (gpu_path) {
                ULONGLONG dwm_now = 0;
                double dwm_now_hz = 0;
                dwm_timing(dwm_now, dwm_now_hz);
                if (dwm_now != dwm_total) {
                    dwm_total = dwm_now;
                    dwm_hz = dwm_now_hz;
                    dwm_frames << phase << '\t' << (GetTickCount64() - wall_start) << '\t'
                        << (dwm_now - dwm_last) << '\t' << dwm_now << '\t' << dwm_hz << '\n';
                    dwm_last = dwm_now;
                }
                DCOMPOSITION_FRAME_STATISTICS dcomp_now{};
                if (Access::OverlayFrames(card, &dcomp_now) &&
                    dcomp_now.lastFrameTime.QuadPart != dcomp_last) {
                    dcomp = dcomp_now;
                    dcomp_frames << phase << '\t' << (GetTickCount64() - wall_start) << "\t1\t"
                        << dcomp_now.lastFrameTime.QuadPart << '\t' << dcomp_now.currentTime.QuadPart << '\t'
                        << dcomp_hz() << '\n';
                    dcomp_last = dcomp_now.lastFrameTime.QuadPart;
                }
            }
            const RECT bounds = Access::Bounds(card);
            if (!EqualRect(&bounds, &last)) {
                const double now = qms();
                real_frames << phase << '\t' << now << '\t' << (now - last_ms) << '\t'
                    << bounds.left << '\t' << bounds.top << '\t' << bounds.right << '\t' << bounds.bottom << '\t'
                    << Access::Opacity(card) << '\n';
                last = bounds;
                last_ms = now;
                ++frame_count;
            }
            wait_tick();
        }
        if (frame_wait) CloseHandle(frame_wait);
        FILETIME creation2{}, exit2{}, kernel2{}, user2{};
        GetProcessTimes(GetCurrentProcess(), &creation2, &exit2, &kernel2, &user2);
        const auto cpu_end = (static_cast<uint64_t>(kernel2.dwHighDateTime) << 32 | kernel2.dwLowDateTime) +
            (static_cast<uint64_t>(user2.dwHighDateTime) << 32 | user2.dwLowDateTime);
        const double wall_ms = static_cast<double>(GetTickCount64() - wall_start);
        const double cpu_ms = static_cast<double>(cpu_end - cpu_start) / 10000.0;
        real_frames << phase << "-end\t" << wall_ms << "\t0\t" << last.left << '\t' << last.top << '\t'
            << last.right << '\t' << last.bottom << '\t' << Access::Opacity(card) << '\n';
        ULONGLONG dwm_end = 0;
        double dwm_end_hz = 0;
        dwm_timing(dwm_end, dwm_end_hz);
        dwm_frames << phase << "-end\t" << wall_ms << "\t" << (dwm_end - dwm_last) << '\t'
            << dwm_end << '\t' << dwm_end_hz << '\n';
        DCOMPOSITION_FRAME_STATISTICS dcomp_end{};
        const bool dcomp_end_ok = Access::OverlayFrames(card, &dcomp_end);
        dcomp_frames << phase << "-end\t" << wall_ms << "\t0\t"
            << (dcomp_end_ok ? dcomp_end.lastFrameTime.QuadPart : dcomp_last) << '\t'
            << (dcomp_end_ok ? dcomp_end.currentTime.QuadPart : 0) << '\t'
            << (dcomp_end_ok && dcomp_end.currentCompositionRate.Denominator
                ? static_cast<double>(dcomp_end.currentCompositionRate.Numerator) /
                    static_cast<double>(dcomp_end.currentCompositionRate.Denominator) : 0.0) << '\n';
        metrics << phase << "\t0\t0\t0\t" << frame_count << "\t" << wall_ms << "\t" << cpu_ms << "\n";
    };
    card.Show(false);
    const double real_dismiss_start = now_ms();
    Access::Dismiss(card);
    metrics << "dismiss-real\t" << now_ms() - real_dismiss_start << "\t0\t0\t0\t0\t0\n";
    check(Access::GpuActive(card), "real hide uses the GPU compositor overlay");
    check(!Access::PumpArmed(card), "GPU hide needs no UI frame posts");
    pump_real_flight("hide-real");
    check(!card.IsVisible() && !Access::Active(card), "real timer hide completes and disposes overlay");
    const double real_show_start = now_ms();
    card.Show(false, true);
    metrics << "show-real\t" << now_ms() - real_show_start << "\t0\t0\t0\t0\t0\n";
    check(Access::GpuActive(card), "real reopen uses the GPU compositor overlay");
    pump_real_flight("show-real");
    check(card.IsVisible() && !Access::Active(card), "real timer show completes and restores card");
    // The sampler above wakes every 0.5 ms. Repeat without polling to isolate
    // the UI work needed by a flight, including the landing callback.
    Access::Dismiss(card);
    const bool quiet_gpu = Access::GpuActive(card);
    const double quiet_start = now_ms();
    unsigned timers = 0, app_posts = 0;
    while (Access::Active(card) && now_ms() - quiet_start < 2000.0) {
        if (MsgWaitForMultipleObjectsEx(0, nullptr, 2000, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_OBJECT_0)
            break;
        MSG msg{};
        while (Access::Active(card) && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.hwnd == Access::Window(card)) {
                if (msg.message == WM_TIMER) ++timers;
                if (msg.message >= WM_APP && msg.message < 0xC000) ++app_posts;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    std::cout << "[INFO] unpolled GPU hide: " << now_ms() - quiet_start
              << " ms, timers=" << timers << ", app posts=" << app_posts << std::endl;
    check(quiet_gpu && !Access::Active(card) && !Access::PumpArmed(card) &&
          timers <= 2 && app_posts <= 2, "GPU hide finishes without per-frame UI work");
    card.Show(false);
    // Same binary, same window and target frame: exercise the
    // synchronous Render + CPU layered-window fallback.
    Access::Gpu(card, false);
    const double legacy_dismiss_start = now_ms();
    Access::Dismiss(card);
    metrics << "dismiss-legacy\t" << now_ms() - legacy_dismiss_start << "\t0\t0\t0\t0\t0\n";
    check(Access::PumpArmed(card), "layered fallback follows the frame pump");
    pump_real_flight("hide-legacy");
    check(!Access::PumpArmed(card), "frame pump sleeps after layered hide");
    check(!card.IsVisible() && !Access::Active(card), "legacy CPU hide completes");
    const double legacy_show_start = now_ms();
    card.Show(false, true);
    metrics << "show-legacy\t" << now_ms() - legacy_show_start << "\t0\t0\t0\t0\t0\n";
    check(Access::PumpArmed(card), "layered reopen follows the frame pump");
    pump_real_flight("show-legacy");
    check(card.IsVisible() && !Access::Active(card), "legacy CPU show completes");
    Access::Gpu(card, true);
    Access::Animations(card, false);
    Access::Dismiss(card);
    check(!card.IsVisible() && !Access::Active(card), "forced reduced motion hides immediately without overlay");
    card.Show(false, true);
    check(card.IsVisible() && !Access::Active(card), "forced reduced motion reopens immediately without overlay");
    Access::Animations(card, true);
    auto done = running; done.active = false; done.phase = ops::OpPhase::Completed; done.percent = 100;
    Access::LocateAfter(card);
    // Match the QPC clock used by SyncSuccessDismiss, including its epoch.
    const auto before = ui::motion::NowMs(); card.Update(done);
    check(located == 0, "completion does not locate results before flight arrives");
    check(Access::Deadline(card) >= before + 1200 && Access::Deadline(card) <= ui::motion::NowMs() + 1200 && card.IsVisible(),
        "completion keeps card visible for full 1200ms delay");
    const auto timer_deadline = GetTickCount64()+2500;
    while ((card.IsVisible() || Access::Active(card)) && GetTickCount64()<timer_deadline) {
        MSG message{};
        while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
        Sleep(5);
    }
    check(!card.IsVisible() && !Access::Active(card), "real timer completes delayed success flight and overlay cleanup");
    check(!Access::PumpArmed(card), "countdown releases the pump after landing");
    check(located == 1, "completion locates results exactly once after flight arrives");
    card.Hide(); running.task_id++; card.Update(running); card.Show(false);
    Access::Cancel(card);
    check(cancels == 1 && !card.IsVisible() && !Access::Active(card), "cancel closes immediately and leaves no status flight");
    card.Show(false); Access::Dismiss(card);
    const HWND layer = Access::Layer(card);
    card.Destroy();
    check(!Access::Window(card) && (!layer || !IsWindow(layer)), "dispose during flight destroys owned overlay");
    return failures ? 1 : 0;
}
