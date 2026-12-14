// Desktop host benchmark. Uses an isolated Win32 desktop and the production animation
// clock, renderer and input dispatch. No desktop switch, native icon takeover, shell
// enumeration, persisted layout, wallpaper loading or synthetic system input.
#include <windows.h>
#include <psapi.h>
#include <charconv>
#include <cstdio>
#include <string_view>

namespace {
POINT sample_cursor{};
BOOL WINAPI ReadSampleCursor(LPPOINT point) { *point = sample_cursor; return TRUE; }
}
#define GetCursorPos ReadSampleCursor
#include "dock_first_frame.h"
#define PULSE_DESKTOP_CLOCK_PROBE
#define main DesktopPluginEntryForIdleBench
#include "host/host_main.cpp"
#undef main
#undef PULSE_DESKTOP_CLOCK_PROBE
#undef GetCursorPos
#include "dock_timing.h"
#include "dock_cache_checks.h"
#include "dock_damage_checks.h"
#include "dock_tip_checks.h"
#include "dock_flow_material_checks.h"
#include "dock_search_edit_checks.h"

namespace pulse::desktop::mount {

// Mount(false) still obtains an Explorer icon snapshot through Shell COM, even on
// a private desktop. Create only the surface using the real mount window procedure.
struct DesktopMountTestAccess {
    static bool Isolated(const DesktopMountHost& host) {
        return host.IsMounted() && IsWindowVisible(host.Hwnd()) &&
               GetWindowThreadProcessId(host.Hwnd(), nullptr) == GetCurrentThreadId() &&
               !host.takeover_icons_ && !host.HidNativeIcons() && !host.icons_taken_ &&
               !host.LayerHostHwnd() && !host.Hierarchy().sys_listview32 && host.InitialSnapshot().items.empty() &&
               !FindWindowW(L"Progman", nullptr) && !FindWindowW(L"WorkerW", nullptr);
    }

    static bool Attach(DesktopMountHost& host, MountHostCallbacks callbacks) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &DesktopMountHost::StaticWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"PulsePrivateIdleSurface";
        if (!RegisterClassExW(&wc)) return false;
        host.callbacks_ = std::move(callbacks);
        host.ComputeBounds();
        const auto b = host.SurfaceBounds();
        if (!CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Pulse idle benchmark",
                             WS_POPUP, b.x, b.y, b.w, b.h, nullptr, nullptr, wc.hInstance, &host)) return false;
        host.mounted_ = true;
        ShowWindow(host.Hwnd(), SW_SHOWNOACTIVATE);
        return Isolated(host);
    }
};

} // namespace pulse::desktop::mount

namespace {

struct ProcessSample {
    double at_ms = 0;
    ULONGLONG cpu = 0, cycles = 0;
    SIZE_T private_bytes = 0, working_set = 0;
    DWORD handles = 0, user = 0, gdi = 0;
    render::RenderMetrics metrics{};
    unsigned frames = 0, moves = 0;

    bool Read(const render::DesktopRenderer& renderer, unsigned frame_count, unsigned move_count) {
        HANDLE process = GetCurrentProcess();
        FILETIME created{}, exited{}, kernel{}, app{};
        PROCESS_MEMORY_COUNTERS_EX memory{};
        memory.cb = sizeof(memory);
        if (!GetProcessTimes(process, &created, &exited, &kernel, &app) ||
            !GetProcessHandleCount(process, &handles) ||
            !GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) return false;
        const auto ticks = [](FILETIME time) {
            return (static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        };
        cpu = ticks(kernel) + ticks(app);
        if (!QueryProcessCycleTime(process, &cycles)) cycles = 0;
        private_bytes = memory.PrivateUsage;
        working_set = memory.WorkingSetSize;
        user = GetGuiResources(process, GR_USEROBJECTS);
        gdi = GetGuiResources(process, GR_GDIOBJECTS);
        metrics = renderer.Metrics();
        frames = frame_count;
        moves = move_count;
        at_ms = NowAnimMs();
        return true;
    }

    void Report(int round, const char* phase, const ProcessSample& before) const {
        const double wall = at_ms - before.at_ms;
        const double used = static_cast<double>(cpu - before.cpu) * 0.0001;
        const auto delta = [](auto value, auto start) {
            return static_cast<long long>(value) - static_cast<long long>(start);
        };
        if (before.cycles && cycles >= before.cycles)
            std::printf("[WORK] round=%d phase=%s process_cycles=%llu\n", round, phase, cycles - before.cycles);
        std::printf("round=%d phase=%s elapsed_ms=%.2f cpu_ms=%.2f cpu_one_core_pct=%.3f "
                    "private_bytes=%zu private_delta=%lld working_set=%zu ws_delta=%lld "
                    "handles=%lu handles_delta=%lld user=%lu user_delta=%lld gdi=%lu gdi_delta=%lld "
                    "moves=%u anim_frames=%u presents=%lld dirty_presents=%lld glass_only=%lld idle_skips=%lld\n",
                    round, phase, wall, used, wall > 0 ? 100.0 * used / wall : 0.0,
                    private_bytes, delta(private_bytes, before.private_bytes), working_set, delta(working_set, before.working_set),
                    handles, delta(handles, before.handles), user, delta(user, before.user), gdi, delta(gdi, before.gdi),
                    moves - before.moves, frames - before.frames, delta(metrics.total_presents, before.metrics.total_presents),
                    delta(metrics.dirty_presents, before.metrics.dirty_presents),
                    delta(metrics.glass_only_presents, before.metrics.glass_only_presents),
                    delta(metrics.idle_ticks_skipped, before.metrics.idle_ticks_skipped));
    }
};

int Fail(const char* what) {
    std::printf("[FAIL] %s (last_error=%lu)\n", what, GetLastError());
    return 1;
}

struct BenchWindows {
    std::vector<HWND> handles;
    ~BenchWindows() { for (HWND w : handles) DestroyWindow(w); }
};

struct DesktopPreviewHostTestPeer {
    static bool FrameChecks(DesktopHostSession& host, const model::RectI& work);
    static bool IdleTipChecks(DesktopHostSession& host);
    static bool ProgressiveChecks(DesktopHostSession& host, const std::vector<HWND>& sources);
    static bool PreviewReuseChecks(DesktopHostSession& host, HWND one, HWND two);
    static int Run(int phase_ms, int rounds, bool flow) {
        if (FindWindowW(L"Progman", nullptr) || FindWindowW(L"WorkerW", nullptr))
            return Fail("private desktop contains shell windows");
        DockTiming timing;
        BenchWindows windows;
        WNDCLASSW sample_class{};
        sample_class.lpfnWndProc = SampleWindowProc;
        sample_class.hInstance = GetModuleHandleW(nullptr);
        sample_class.lpszClassName = L"PulseDockTimingSample";
        if (!RegisterClassW(&sample_class)) return Fail("sample window class");
        unsigned frames = 0, moves = 0, unmatched_leaves = 0;
        bool sending_leave = false;
        DesktopHostSession host({}, 0);
        mount::MountHostCallbacks callbacks{};
        callbacks.on_message = [&](HWND h, UINT msg, WPARAM wp, LPARAM lp, bool& handled) -> LRESULT {
            // TrackMouseEvent observes the physical desktop, while GetCursorPos above
            // follows our sampled input. Reject only contradictory physical leave events
            // while the private desktop's real hit test still reports the host.
            if (msg == WM_MOUSELEAVE && !sending_leave && WindowFromPoint(sample_cursor) == h) {
                ++unmatched_leaves;
                handled = true;
                return 0;
            }
            // Run only the idle-label part of the 120 ms host timer. The rest
            // would touch the real taskbar and sample unrelated foreground windows.
            if (msg == WM_TIMER && wp == kTimerDockAutoHide) {
                KillTimer(h, kTimerDockAutoHide);
                host.PrepareIdleDockTip();
                handled = true;
                return 0;
            }
            if (msg == kMsgDockTipReady) {
                const auto result = host.OnSurfaceMessage(h, msg, wp, lp, handled);
                timing.first.AfterMessage(NowAnimMs(), host.dock_name_tip_.Hwnd(), timing.trace_data.counters);
                return result;
            }
            if (msg == kMsgAnimFrame || msg == WM_MOUSEMOVE) {
                const double start = NowAnimMs();
                if (msg == kMsgAnimFrame) {
                    ++frames;
                    timing.first.OnFrame(start, wp, lp);
                    timing.OnFrame(start);
                } else {
                    ++moves;
                    timing.OnInput(start, lp);
                }
                trace::Scope dispatch(msg == kMsgAnimFrame ? trace::Stage::Animation : trace::Stage::Input);
                const LRESULT result = host.OnSurfaceMessage(h, msg, wp, lp, handled);
                const double end = NowAnimMs();
                timing.first.AfterMessage(end, host.dock_name_tip_.Hwnd(), timing.trace_data.counters);
                (msg == kMsgAnimFrame ? timing.frame_handler : timing.input).Add(end - start);
                if (msg == WM_MOUSEMOVE && !host.vsync_active_.load() && !host.renderer_.HasDirtyWork())
                    timing.pending_submit = 0;
                return result;
            }
            if (msg == WM_MOUSELEAVE || msg == render::kDockIconsReady ||
                (msg == WM_TIMER && (wp == kTimerHoverGlass || wp == kTimerDockPreview)))
                return host.OnSurfaceMessage(h, msg, wp, lp, handled);
            handled = false;
            return 0;
        };
        if (!mount::DesktopMountTestAccess::Attach(host.mount_, std::move(callbacks)))
            return Fail("isolated mount without shell attachment or icon takeover");
        HWND hwnd = host.mount_.Hwnd();
        const auto bounds = host.mount_.SurfaceBounds();
        const auto dpi = host.mount_.CurrentDpi();
        auto& renderer = host.renderer_;
        renderer.SetSurfaceGeometry(dpi, host.PrimaryMonitorPx(), bounds);
        if (!renderer.InitializeForHwnd(hwnd, static_cast<uint32_t>(bounds.w), static_cast<uint32_t>(bounds.h), true, false))
            return Fail("initialize renderer without wallpaper");
        renderer.Backdrop().SetUseVectorIconsOnly(true);
        auto& settings = host.state_.settings;
        settings.dock_enabled = true;
        settings.dock_hide_taskbar = false;
        settings.dock_style = flow ? 1 : 0;
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_BENCH_GLASS", nullptr, 0)) {
            settings.default_material = model::CardMaterial::LiquidGlass;
            host.interaction_.host_material = model::CardMaterial::LiquidGlass;
        }
        settings.dock_window_preview = true;
        settings.dock_system_area = false;
        settings.stage_manager = false;
        settings.tiles_enabled = false;
        host.interaction_.external_dock_name_tip = true;
        host.dock_bar_reveal_ = host.interaction_.dock_bar_reveal = 1.0f;
        const auto dip_bounds = host.mount_.SurfaceBoundsDip();
        host.state_.monitors = {{L"private", dip_bounds, dip_bounds, dpi, true}};
        const auto work = host.DockWorkAreaClient();
        if (work.empty()) return Fail("empty work area");
        auto& dock = host.live_data_.dock;
        for (int i = 0; i < 8; ++i) {
            render::DockBarItem item{};
            item.kind = render::DockBarItemKind::App;
            item.key = L"bench:" + std::to_wstring(i);
            item.title = L"Sample " + std::to_wstring(i);
            item.pinned = true;
            dock.items.push_back(std::move(item));
        }
        const bool with_icons = GetEnvironmentVariableW(L"PULSE_DESKTOP_BENCH_ICONS", nullptr, 0) != 0;
        // Leave one pinned shortcut without a window for stationary name-tip checks.
        constexpr int parked_index = 5;
        if (with_icons) {
            wchar_t exe[32768]{};
            const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
            if (!n || n >= std::size(exe)) return Fail("resolve pinned executable");
            dock.items[parked_index].launch_path.assign(exe, n);
        }
        const int window_count = with_icons ? 21 : 15;
        for (int i = 0; i < window_count; ++i) {
            const auto text = L"Sample report " + std::to_wstring(i + 1);
            HWND child = CreateWindowExW(0, sample_class.lpszClassName, text.c_str(), WS_OVERLAPPEDWINDOW,
                                         bounds.x + 10, bounds.y + 10, 240, 140, nullptr, nullptr, sample_class.hInstance, &timing);
            if (!child) return Fail("create private source window");
            windows.handles.push_back(child);
            if (with_icons) {
                const HICON icon = LoadIconW(nullptr, IDI_APPLICATION);
                if (!icon) return Fail("load window icon");
                SendMessageW(child, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
                if (i >= 15) {
                    const int slot = i - 14;
                    auto& item = dock.items[static_cast<size_t>(slot + (slot >= parked_index ? 1 : 0))];
                    item.running = true;
                    item.windows = {child};
                }
            }
            ShowWindow(child, SW_SHOWNOACTIVATE);
        }
        dock.items[0].running = true;
        dock.items[0].windows.assign(windows.handles.begin(), windows.handles.begin() + 15);
        dock.ComputeGeometry(work, settings, -1, 0, 0);
        if (dock.HasAppOverflow()) return Fail("screen too narrow for fixed eight-icon sample");
        std::vector<POINT> targets;
        for (const auto& item : dock.items) {
            targets.push_back({static_cast<LONG>(std::lround(item.draw_cx)), static_cast<LONG>(std::lround(item.draw_cy))});
        }
        wchar_t checks[32]{};
        const DWORD check_len = GetEnvironmentVariableW(L"PULSE_DESKTOP_BENCH_CHECKS", checks, ARRAYSIZE(checks));
        if (check_len) {
            if (check_len < ARRAYSIZE(checks) && std::wstring_view(checks) == L"drawer") {
                const bool ok = overlays::DesktopAppDrawerUiTestPeer::Run(renderer);
                renderer.Shutdown();
                host.mount_.Unmount(false);
                return ok ? 0 : Fail("drawer input checks");
            }
            const bool materials_only = check_len < ARRAYSIZE(checks) && std::wstring_view(checks) == L"materials";
            if (!materials_only) {
                if (!render::DockCacheTestAccess::Run(hwnd, windows.handles[1], windows.handles[2],
                        render::DesktopRendererTestAccess::Context(renderer), timing.icon_requests)) return Fail("icon checks");
                if (!IdleTipChecks(host)) return Fail("idle name tip checks");
            }
            const HWND idle_tip = host.dock_name_tip_.Hwnd();
            if (!render::DesktopRendererTestAccess::Native(renderer, work, host.live_data_)) return Fail("backdrop checks");
            if (!render::DesktopRendererTestAccess::Pixels()) return Fail("partial frame checks");
            if (!render::CheckFlowMaterials(renderer, work)) return Fail("flow material checks");
            if (materials_only) {
                renderer.Shutdown();
                host.mount_.Unmount(false);
                return 0;
            }
            if (!render::DesktopRendererTestAccess::CompareArt()) return Fail("icon vector checks");
            if (!overlays::DockNameTipTestAccess::Run()) return Fail("preview dwell and live tip checks");
            if (!FrameChecks(host, work)) return Fail("animation frame checks");
            // Exercise real preview HWND replacement, including the timer path when
            // no further mouse message arrives after settling on the third app.
            settings.dock_style = 0;
            dock.ComputeGeometry(work, settings, -1, 0, NowAnimMs());
            host.dock_preview_hover_.Reset();
            host.dock_bar_pointer_inside_ = true;
            const auto focus = GetFocus();
            const auto active = GetActiveWindow();
            const auto point = [&](int index, uint64_t now) {
                const auto& item = dock.items[static_cast<size_t>(index)];
                sample_cursor = host.mount_.ClientDipToScreenPx({static_cast<LONG>(item.draw_cx),
                                                                 static_cast<LONG>(item.draw_cy)});
                host.dock_bar_hovered_idx_ = index;
                host.TickDockPreview(now);
            };
            for (size_t i = 0; i < 3; ++i) {
                dock.items[i].running = true;
                dock.items[i].windows = {windows.handles[i]};
            }
            using Hover = overlays::DockPreviewHover;
            const auto& preview = host.dock_preview_;
            const auto shown = [&](size_t index) {
                return preview.IsOpenFor(dock.items[index].key) && IsWindowVisible(preview.Hwnd()) &&
                       preview.Windows() == dock.items[index].windows;
            };
            const auto open_count = [&] {
                return timing.trace_data.counters[static_cast<size_t>(trace::Stage::Open)].calls;
            };
            const auto initial = open_count();
            point(0, 1000);
            point(0, 1000 + Hover::kEnterMs);
            point(1, 1200);
            point(2, 1240);
            host.TickDockPreview(1240 + Hover::kSwitchMs - 1);
            if (!shown(0) || open_count() != initial + 1 || !host.dock_preview_timer_armed_)
                return Fail("host rebuilt the preview during a fast crossing");
            std::printf("[PASS] intermediate app did not replace the live preview\n");
            host.TickDockPreview(1240 + Hover::kSwitchMs);
            if (!shown(2) || open_count() != initial + 2 || GetFocus() != focus || GetActiveWindow() != active)
                return Fail("settled host preview did not follow the final app without activation");
            std::printf("[PASS] live preview switched once to the final HWND without activation\n");
            point(1, 1400);
            host.interaction_.dock_bar_drag.active = true;
            host.TickDockPreview(1420);
            host.interaction_.dock_bar_drag.active = false;
            host.TickDockPreview(1800);
            if (preview.IsOpen() || host.dock_preview_timer_armed_ || open_count() != initial + 2)
                return Fail("drag reopened a pending preview");
            std::printf("[PASS] drag cancels pending replacement and disarms preview timer\n");

            // Only the external label changes when a stationary preview opens or closes.
            host.dock_preview_hover_.Reset();
            host.interaction_.dock_bar_tooltip_alpha = 1.f;
            host.interaction_.dock_bar_tooltip_index = 0;
            point(0, 2000);
            host.SyncDockNameTip();
            const HWND tip = host.dock_name_tip_.Hwnd();
            const auto paint = [&] {
                return renderer.Tick(host.state_, {}, {}, host.live_data_, host.interaction_);
            };
            renderer.InvalidateAll();
            if (!IsWindowVisible(tip) || !paint() || renderer.HasDirtyWork())
                return Fail("stationary preview needs a visible label and a clean frame");
            if (tip != idle_tip) return Fail("first label replaced its idle window");
            std::printf("[PASS] the first displayed label reuses the hidden window\n");
            const auto before = renderer.Metrics().total_presents;
            point(0, 2000 + Hover::kEnterMs);
            if (!shown(0) || IsWindowVisible(tip) || renderer.HasDirtyWork())
                return Fail("opening a preview should hide the external label without repainting the bar");
            std::printf("[PASS] opening a preview hides the external label without repainting the bar\n");
            point(1, 2300);
            point(1, 2300 + Hover::kSwitchMs);
            if (!shown(1) || IsWindowVisible(tip) || renderer.HasDirtyWork())
                return Fail("switching a preview should keep the external bar clean");
            std::printf("[PASS] switching the preview keeps the external label hidden and bar clean\n");
            point(parked_index, 2500);
            point(parked_index, 2500 + Hover::kLeaveMs);
            if (preview.IsOpen() || !IsWindowVisible(tip) || renderer.HasDirtyWork() ||
                renderer.Metrics().total_presents != before)
                return Fail("leaving a preview should restore the external label without submitting a frame");
            std::printf("[PASS] closing the preview restores the external label without a bar frame\n");

            host.dock_name_tip_.Hide();
            host.interaction_.external_dock_name_tip = false;
            point(0, 3000);
            point(0, 3000 + Hover::kEnterMs);
            if (!shown(0) || !renderer.HasDirtyWork() || !paint() || renderer.HasDirtyWork())
                return Fail("opening a preview still needs an inline label repaint");
            point(parked_index, 3300);
            point(parked_index, 3300 + Hover::kLeaveMs);
            if (preview.IsOpen() || !renderer.HasDirtyWork() || !paint())
                return Fail("closing a preview still needs an inline label repaint");
            std::printf("[PASS] both preview transitions still repaint an inline label\n");
            if (!ProgressiveChecks(host, windows.handles)) return Fail("progressive preview");
            if (!PreviewReuseChecks(host, windows.handles[1], windows.handles[2]))
                return Fail("live preview reuse");
            renderer.Shutdown();
            host.mount_.Unmount(false);
            return 0;
        }
        unsigned render_failures = 0;
        const auto render_frame = [&] {
            const double start = NowAnimMs();
            const auto before = renderer.Metrics().total_presents;
            bool ok;
            {
                trace::Scope tick(trace::Stage::Tick);
                ok = renderer.Tick(host.state_, host.group_views_, host.tile_board_rect_, host.live_data_, host.interaction_);
            }
            if (renderer.Metrics().total_presents != before) {
                if (!ok) ++render_failures;
                const double end = NowAnimMs();
                timing.OnRender(end, end - start, renderer.Metrics());
                timing.first.OnSubmit(end, end - start, host.dock_bar_hover_presence_,
                                      dock.flow_open_amt, dock.flow_open_target);
            }
            host.SyncHoverGlassTimer();
        };
        host.StartVsyncClockThread();
        if (!host.vsync_wake_event_) return Fail("initialize host animation clock");
        render_frame();
        if (renderer.Metrics().total_presents == 0) return Fail("first frame did not present");
        std::printf("[INFO] isolated=1 takeover=0 shell_snapshot=0 surface=%dx%d dpi=%u backend=%s style=%s phase_ms=%d rounds=%d icons=8 windows=%d "
                    "clock=host-vsync input_ms=40 cpu=process-100pct-per-core present=renderer-counter\n",
                    bounds.w, bounds.h, dpi, renderer.UsingVirtualSurface() ? "virtual" :
                    (renderer.UsingComposition() ? "composition" : "hwnd"), flow ? "flow" : "dock", phase_ms, rounds, window_count);

        // Block on the queue while idle. Rendering once after each dispatch batch mirrors the
        // live host loop; the harness does not poll Tick or drive synthetic frame timers.
        const auto pump_until = [&](double deadline, bool stop_at_rest = false) {
            for (;;) {
                if (stop_at_rest && !host.vsync_active_.load() && !renderer.HasDirtyWork() &&
                    !host.HasActiveMotion() && !host.dock_preview_.IsOpen())
                    return true;
                const double remaining = deadline - NowAnimMs();
                if (remaining <= 0.0) return !stop_at_rest;
                const DWORD timeout = static_cast<DWORD>(std::ceil(remaining));
                if (MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED)
                    return false;
                MSG msg{};
                if (!PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) continue;
                for (int drained = 0;; ++drained) {
                    if (msg.message == WM_QUIT || !IsWindow(hwnd)) return false;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                    if (drained >= 16 || !PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE) ||
                        (msg.message != WM_MOUSEMOVE && msg.message != kMsgAnimFrame) ||
                        !PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) break;
                }
                render_frame();
            }
        };
        const auto diagnose = [&](const char* phase) {
            const auto dip = host.mount_.ScreenPxToClientDip(sample_cursor);
            const auto& r = dock.pill_rect;
            std::printf("[INPUT] %s screen=%ld,%ld dip=%ld,%ld received=%d,%d work=%d,%d,%d,%d "
                        "bar=%.1f,%.1f,%.1f,%.1f host=%p under=%p active=%p inside=%d hover=%d hit=%d "
                        "open=%d preview=%d clock=%d unmatched_leaves=%u\n",
                        phase, sample_cursor.x, sample_cursor.y, dip.x, dip.y,
                        host.interaction_.cursor_pos.x, host.interaction_.cursor_pos.y,
                        work.x, work.y, work.w, work.h, r.left, r.top, r.right, r.bottom,
                        static_cast<void*>(hwnd), static_cast<void*>(WindowFromPoint(sample_cursor)),
                        static_cast<void*>(GetActiveWindow()), host.dock_bar_pointer_inside_, host.dock_bar_hovered_idx_,
                        dock.HitTestItem(static_cast<float>(dip.x), static_cast<float>(dip.y)), dock.flow_open_target,
                        host.dock_preview_.IsOpen(), host.vsync_active_.load(), unmatched_leaves);
        };
        const auto sample = [&](POINT dip) {
            sample_cursor = host.mount_.ClientDipToScreenPx(dip);
            POINT client = sample_cursor;
            if (!ScreenToClient(hwnd, &client)) return false;
            SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(client.x, client.y));
            render_frame();
            if (std::abs(host.interaction_.cursor_pos.x - dip.x) > 1 ||
                std::abs(host.interaction_.cursor_pos.y - dip.y) > 1) {
                diagnose("coordinate mismatch");
                return false;
            }
            return true;
        };
        const auto leave = [&] {
            if (!sample({work.x + 20, work.y + 20})) return false;
            sending_leave = true;
            SendMessageW(hwnd, WM_MOUSELEAVE, 0, 0);
            sending_leave = false;
            render_frame();
            return true;
        };
        const auto settled = [&] {
            return pump_until(NowAnimMs() + 8000.0, true) && !host.dock_bar_pointer_inside_ &&
                   !host.dock_preview_.IsOpen() && host.interaction_.dock_bar_tooltip_alpha < 0.01f;
        };
        if (!pump_until(NowAnimMs() + 300.0) || !settled()) return Fail("initial frame never settled");
        std::printf("[INFO] timing_ms=p50,p95,max area=pixels input_to_frame=oldest_move_to_next_animation_dispatch "
                    "requested_material=%s\n", host.interaction_.host_material == model::CardMaterial::LiquidGlass ?
                    "glass" : "acrylic");
        if (with_icons) {
            const double end = NowAnimMs() + 5000.;
            while (!render::DesktopRendererTestAccess::HasIcons(renderer, dock)) {
                if (NowAnimMs() >= end || !pump_until(NowAnimMs() + 50.)) {
                    render::DesktopRendererTestAccess::ReportIcons(renderer, dock);
                    return Fail("window icon upload timeout");
                }
            }
        }
        std::printf("[INFO] artwork=%s magnification=%d\n", with_icons ? "window" : "fallback", settings.dock_magnification);
        timing.Report(0, "init");
        if (!SetTimer(hwnd, kTimerDockAutoHide, 120, nullptr)) return Fail("idle label timer");
        for (int round = 1; round <= rounds; ++round) {
            ProcessSample previous{};
            if (!previous.Read(renderer, frames, moves)) return Fail("initial process sample");
            const auto report = [&](const char* phase) {
                if (!mount::DesktopMountTestAccess::Isolated(host.mount_)) return false;
                ProcessSample current{};
                if (!current.Read(renderer, frames, moves)) return false;
                current.Report(round, phase, previous);
                timing.Report(round, phase);
                previous = current;
                return true;
            };
            const auto idle = [&](const char* phase) {
                const auto before = previous.metrics.total_presents;
                return pump_until(NowAnimMs() + phase_ms) && report(phase) &&
                       previous.metrics.total_presents == before && !host.vsync_active_.load() &&
                       !host.hover_glass_timer_active_;
            };
            if (!idle("idle")) return Fail("idle work unexpectedly presented or failed");
            const HWND idle_tip = host.dock_name_tip_.Hwnd();
            if (round == 1 && (!IsWindow(idle_tip) || IsWindowVisible(idle_tip)))
                return Fail("idle window missing or unexpectedly visible");
            const double begin = NowAnimMs();
            const auto before = previous.metrics.total_presents;
            timing.first.Arm();
            bool hit = false, expanded = false;
            for (int ms = 0; ms < phase_ms; ms += 40) {
                if (!pump_until(begin + ms)) return Fail("interaction message pump");
                timing.late.Add(std::max(0.0, NowAnimMs() - begin - ms));
                // Pause on the many-window app, then sweep across the rest of the bar.
                const int step = (ms / 40) % 20;
                if (!sample(targets[step < 10 ? 0u : static_cast<size_t>(1 + (step - 10) % 7)]))
                    return Fail("sample dispatch");
                if (ms == 0) {
                    diagnose("entry");
                    if (host.dock_bar_hovered_idx_ != 0 || WindowFromPoint(sample_cursor) != hwnd)
                        return Fail("first input did not hit the many-window app");
                }
                hit |= host.dock_bar_pointer_inside_ && host.dock_bar_hovered_idx_ >= 0;
                expanded |= flow ? dock.flow_open_target && dock.flow_pills.size() == 6 : host.dock_preview_.IsOpen();
            }
            if (!pump_until(begin + phase_ms) || !report("hover")) return Fail("interaction sample");
            if (host.dock_name_tip_.Hwnd() != idle_tip) return Fail("prepared label replaced the idle window");
            if (!hit || !expanded || previous.metrics.total_presents <= before) {
                diagnose("hover");
                return Fail("interaction did not hit, expand or present");
            }
            // Leave the many-window row first: its folding shifts the neighboring icons.
            // Start the dwell only after the layout returns to its resting coordinates.
            if (!leave() || !settled()) return Fail("bar did not settle before stationary hover");
            timing.first.Arm();
            const POINT parked = targets[parked_index];
            if (!sample(parked)) return Fail("stationary sample dispatch");
            const auto still_hovered = [&] {
                return host.dock_bar_pointer_inside_ && host.dock_bar_hovered_idx_ == parked_index &&
                       dock.HitTestItem(static_cast<float>(parked.x), static_cast<float>(parked.y)) == parked_index &&
                       !host.dock_preview_.IsOpen() && !dock.flow_open_target;
            };
            if (!pump_until(NowAnimMs() + 1200.0) || !still_hovered() || !report("park_warmup")) {
                diagnose("park_warmup");
                return Fail("stationary hover did not settle on the ordinary app");
            }
            const unsigned parked_moves = moves;
            if (!pump_until(NowAnimMs() + phase_ms) || !report("parked") || moves != parked_moves || !still_hovered()) {
                diagnose("parked");
                return Fail("stationary hover was interrupted");
            }
            diagnose("parked");
            if (!leave()) return Fail("leave dispatch");
            const bool stable = settled();
            if (!report("settle") || !stable) return Fail("hover did not return to rest within 8 seconds");
            if (!idle("recovered")) return Fail("recovered idle unexpectedly presented or failed");
        }
        host.StopVsyncClockThread();
        if (render_failures) return Fail("renderer returned an unsuccessful update");
        renderer.Shutdown();
        host.mount_.Unmount(false);
        return 0;
    }
};

#include "dock_frame_checks.h"
#include "dock_idle_checks.h"
#include "dock_preview_reuse_checks.h"
#include "dock_progressive_checks.h"

bool ParseBounded(std::string_view text, int low, int high, int& out) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && out >= low && out <= high;
}

bool OnDesktop(std::wstring_view expected) {
    wchar_t actual[128]{};
    DWORD bytes = 0;
    return expected.starts_with(L"PulseIdleQA-") &&
           GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, actual, sizeof(actual), &bytes) &&
           actual == expected;
}

// Text services and DirectComposition can retain helper windows until process
// teardown. Inspect the desktop only after the GUI process and its threads exit.
bool EmptyDesktop(HDESK desktop, const std::wstring& name) {
    bool empty = false;
    std::thread inspect([&] {
        if (!SetThreadDesktop(desktop) || !OnDesktop(name)) return;
        const HWND root = GetDesktopWindow();
        if (!root || !IsWindow(root)) return;
        SetLastError(ERROR_SUCCESS);
        const HWND first = GetWindow(root, GW_CHILD);
        const auto error = GetLastError();
        empty = !first && error == ERROR_SUCCESS;
        std::printf("[CLEANUP] root=%p first_child=%p lookup_error=%lu\n",
                    static_cast<void*>(root), static_cast<void*>(first), error);
    });
    inspect.join();
    return empty;
}

struct BenchHandle {
    HANDLE value = nullptr;
    ~BenchHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

int RunPrivate(std::wstring& name, int phase_ms, int rounds, bool flow) {
    wchar_t exe[32768]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (len == 0 || len >= ARRAYSIZE(exe)) return Fail("resolve benchmark executable");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    BenchHandle input, output, reader;
    input.value = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (input.value == INVALID_HANDLE_VALUE || !CreatePipe(&reader.value, &output.value, &sa, 0) ||
        !SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0)) return Fail("child I/O");
    STARTUPINFOW start{sizeof(start)};
    start.lpDesktop = name.data();
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = input.value;
    start.hStdOutput = start.hStdError = output.value;
    auto command = L"\"" + std::wstring(exe) + L"\" " + std::to_wstring(phase_ms) + L" " +
                   std::to_wstring(rounds) + (flow ? L" flow " : L" dock ") + name;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &process))
        return Fail("launch isolated process");
    CloseHandle(process.hThread);
    CloseHandle(output.value);
    output.value = nullptr;
    char buf[4096]{};
    DWORD count = 0;
    while (ReadFile(reader.value, buf, sizeof(buf), &count, nullptr)) std::fwrite(buf, 1, count, stdout);
    const bool read_ok = GetLastError() == ERROR_BROKEN_PIPE;
    DWORD result = 1;
    const bool exited = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(process.hProcess, &result);
    CloseHandle(process.hProcess);
    return read_ok && exited && !result ? 0 : Fail("private process or output failed");
}
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    int phase_ms = 2000, rounds = 2;
    const std::string_view style = argc > 3 ? argv[3] : "flow";
    if (argc > 5 || (argc > 1 && !ParseBounded(argv[1], 800, 600000, phase_ms)) ||
        (argc > 2 && !ParseBounded(argv[2], 1, 100, rounds)) || (style != "flow" && style != "dock"))
        return Fail("usage: desktop_idle_bench [phase_ms 800..600000] [rounds 1..100] [flow|dock]");
    if (argc == 5) {
        const std::string_view arg = argv[4];
        if (!OnDesktop(std::wstring(arg.begin(), arg.end()))) return Fail("wrong GUI desktop");
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return Fail("COM");
        const int result = DesktopPreviewHostTestPeer::Run(phase_ms, rounds, style == "flow");
        CoUninitialize();
        return result;
    }
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    if (!original) return Fail("cannot identify original desktop");
    auto name = L"PulseIdleQA-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    HDESK desktop = nullptr;
    std::thread creator([&] { desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr); });
    creator.join();
    if (!desktop) return Fail("private desktop unavailable");
    const int result = RunPrivate(name, phase_ms, rounds, style == "flow");
    const bool empty = EmptyDesktop(desktop, name);
    const bool unchanged = GetThreadDesktop(GetCurrentThreadId()) == original;
    if (!CloseDesktop(desktop) || !empty || !unchanged) return Fail("private desktop cleanup");
    if (!result) {
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_BENCH_CHECKS", nullptr, 0))
            std::printf("[PASS] private desktop closed after requested checks\n");
        else std::printf("[PASS] isolated DesktopHostSession returned to zero-present idle\n");
    }
    return result;
}
