// Exercise the real host message dispatch with model persistence redirected in-memory.
#include "../../../src/common/utf8_file.h"

#include <fstream>
#define PULSE_DESKTOP_DRAG_TEST 1
#define main DesktopPluginEntryForGroupTest
#include "host/host_main.cpp"
#undef main

namespace pulse::desktop::mount {
// A real surface on the private test desktop, with no Explorer icon enumeration or takeover.
struct DesktopMountTestAccess {
    static bool Create(DesktopMountHost& mount) {
        mount.ComputeBounds();
        auto b = mount.bounds_;
        mount.hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"Test surface", WS_POPUP,
                                      b.x, b.y, b.w, b.h, nullptr, nullptr, nullptr, nullptr);
        return mount.hwnd_ != nullptr;
    }
};
}

namespace pulse::desktop::overlays {
// The ⏻ panel's commands as its click regions send them, and its countdown brought forward.
struct DesktopDockPowerTestPeer {
    static bool Act(DesktopOverlayController& ov, const std::string& act) { return ov.HandleDockPanelAction(act); }
    static bool Confirming(const DesktopOverlayController& ov) { return ov.dock_power_confirm_.has_value(); }
    static void EndCountdownIn(DesktopOverlayController& ov, uint64_t ms) { ov.dock_power_deadline_ms_ = GetTickCount64() + ms; }
};
}

namespace {
struct DesktopGroupHostTestPeer {
#include "dock_front_test.inc"
#include "flow_work_area_checks.h"
    static int RunFullscreenDock() {
        int failed = 0;
        auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failed += !ok;
        };
        DesktopHostSession host({}, 0);
        if (!mount::DesktopMountTestAccess::Create(host.mount_)) return 2;
        host.state_.monitors = host.MonitorsInDip();
        const RECT mon = host.DockMonitorPx();
        wchar_t exe[32768]{};
        GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
        auto cmd = L"\"" + std::wstring(exe) + L"\" --edge-cover-fixture";
        auto desktop = L"PulseEdgeDockTest-" + std::to_wstring(GetCurrentProcessId());
        STARTUPINFOW si{sizeof(si)};
        si.lpDesktop = desktop.data();
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) return 2;
        CloseHandle(pi.hThread);
        HWND cover = nullptr;
        for (int n = 0; n < 250 && !cover; ++n) {
            cover = FindWindowW(L"STATIC", L"Pulse fullscreen fixture");
            if (!cover) Sleep(20);
        }
        check(cover && host.FullscreenDockWindow(cover), "external borderless fixture covers the physical monitor");
        if (!cover) { CloseHandle(pi.hProcess); return 2; }
        const HWND foreground = GetForegroundWindow();
        host.state_.settings.dock_enabled = true;
        host.state_.settings.dock_hide_mode = 2;
        host.state_.settings.dock_minimize_effect = 1;
        host.dock_bar_reveal_ = 0;
        host.live_data_.dock.BuildDemoItems();
        const bool gpu = host.renderer_.InitializeOffscreen(640, 480);
        check(gpu, "real D2D compositor initialized");
        host.renderer_.SetActivitySuspended(true);
        const POINT middle{(mon.left + mon.right) / 2, (mon.top + mon.bottom) / 2};
        const POINT bottom{middle.x, mon.bottom - 1};
        const auto tick = [&](POINT pt, double t) { host.UpdateEdgeDock(cover, pt, t); };
        tick(bottom, 100); tick(middle, 450); tick(bottom, 500); tick(bottom, 919);
        check(!host.edge_dock_.Window(), "brief or interrupted dwell does not reveal");
        tick(bottom, 920);
        HWND popup = host.edge_dock_.Window();
        check(popup && IsWindowVisible(popup), "continuous dwell reveals a real layered Dock while suspended");
        if (popup) {
            RECT r{}; GetWindowRect(popup, &r);
            bool above = false;
            for (HWND w = GetWindow(cover, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV))
                if (w == popup) { above = true; break; }
            check(above, "Dock is above even a topmost fullscreen app in the actual Z order");
            const auto ex = GetWindowLongPtrW(popup, GWL_EXSTYLE);
            check((ex & (WS_EX_NOACTIVATE | WS_EX_TOPMOST)) == (WS_EX_NOACTIVATE | WS_EX_TOPMOST) &&
                  SendMessageW(popup, WM_MOUSEACTIVATE, 0, 0) == MA_NOACTIVATE &&
                  GetForegroundWindow() == foreground && host.renderer_.ActivitySuspended(),
                  "no activation, no desktop resume");
            check(r.right > r.left && r.bottom > r.top && r.bottom-r.top < mon.bottom-mon.top,
                  "only the Dock, not the desktop, is promoted");
            // It slides up from the edge as the desktop's Dock does (0.30 s), drawn frame by frame.
            const float first_reveal = host.edge_motion_.reveal;
            double t = 920;
            for (; t <= 1300; t += 16) host.EdgeDockFrame(t, &bottom);
            check(first_reveal < 0.1f && host.edge_motion_.reveal >= 0.999f, "it slides up from the edge in about 0.30 s");
            const auto& dock = host.edge_dock_layout_;
            const auto it = std::find_if(dock.items.begin(), dock.items.end(), [](const auto& item) {
                return item.kind == render::DockBarItemKind::App && !item.is_ghost;
            });
            if (it != dock.items.end()) {
                const size_t item_index = static_cast<size_t>(it - dock.items.begin());
                POINT icon = host.mount_.ClientDipToScreenPx({static_cast<LONG>(it->draw_cx),
                                                            static_cast<LONG>(it->draw_cy)});
                const UINT w = static_cast<UINT>(r.right-r.left), h = static_cast<UINT>(r.bottom-r.top);
                const auto origin = host.edge_motion_.origin_dip;
                const float scale = static_cast<float>(host.mount_.CurrentDpi()) / 96.0f;
                // Behind it, vertical stripes (24 px dark / light), then the same stripes inverted: Liquid Glass shows
                // what is behind it, so the two differ inside the capsule; a solid body hides it, so they match.
                std::vector<uint32_t> stripes(static_cast<size_t>(w)*h), inverted(stripes.size());
                for (UINT y = 0; y < h; ++y)
                    for (UINT x = 0; x < w; ++x) {
                        const bool light = (x / 24) % 2 != 0;
                        stripes[static_cast<size_t>(y)*w + x] = light ? 0xFFE8ECF2u : 0xFF20242Cu;
                        inverted[static_cast<size_t>(y)*w + x] = light ? 0xFF20242Cu : 0xFFE8ECF2u;
                    }
                uint64_t serial = 77;
                auto paint = [&](bool glass, const std::vector<uint32_t>& behind, std::vector<uint32_t>& pixels) {
                    pixels.assign(static_cast<size_t>(w)*h, 0);
                    render::DesktopInteractionState in{};
                    in.transparency_enabled = glass;
                    in.dock_bar_reveal = 1.0f;
                    host.state_.settings.default_material = glass ? model::CardMaterial::LiquidGlass : model::CardMaterial::Solid;
                    const render::DesktopRenderer::EdgeDockBackdrop back{behind.data(), w, h, 0, 0, ++serial};
                    return host.renderer_.RenderEdgeDock(dock, host.state_.settings, in, back, origin,
                                                         host.mount_.CurrentDpi(), pixels.data(), w, h);
                };
                // Pixels inside the capsule whose colour moved by more than 24 levels between the two backdrops.
                auto moved = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
                    size_t n = 0;
                    for (LONG y = static_cast<LONG>((dock.pill_rect.top + 4.0f - origin.y) * scale);
                         y < static_cast<LONG>((dock.pill_rect.bottom - 4.0f - origin.y) * scale); ++y)
                        for (LONG x = static_cast<LONG>((dock.pill_rect.left + 24.0f - origin.x) * scale);
                             x < static_cast<LONG>((dock.pill_rect.right - 24.0f - origin.x) * scale); ++x) {
                            if (x < 0 || y < 0 || static_cast<UINT>(x) >= w || static_cast<UINT>(y) >= h) continue;
                            const size_t i = static_cast<size_t>(y)*w + x;
                            n += std::abs(static_cast<int>((a[i] >> 8) & 0xFF) - static_cast<int>((b[i] >> 8) & 0xFF)) > 24;
                        }
                    return n;
                };
                std::vector<uint32_t> solid_a, solid_b, glass_px, glass_b;
                const auto saved_material = host.state_.settings.default_material;
                const bool solid_ok = paint(false, stripes, solid_a) && paint(false, inverted, solid_b);
                const bool glass_ok = paint(true, stripes, glass_px) && paint(true, inverted, glass_b);
                host.state_.settings.default_material = saved_material;
                const size_t solid_moved = moved(solid_a, solid_b), glass_moved = moved(glass_px, glass_b);
                std::printf("       capsule pixels that follow the backdrop: solid %zu, glass %zu\n", solid_moved, glass_moved);
                check(solid_ok && glass_ok && solid_moved == 0 && glass_moved > 2000,
                      "material: Liquid Glass shows what is behind it, the solid body does not");
                {   // for a look: raw BGRA, its size in the name
                    wchar_t tmp[MAX_PATH]{};
                    GetTempPathW(MAX_PATH, tmp);
                    const std::wstring raw = std::wstring(tmp) + L"pulse-edge-dock-" + std::to_wstring(w) + L"x" + std::to_wstring(h) + L".bgra";
                    FILE* f = nullptr;
                    if (_wfopen_s(&f, raw.c_str(), L"wb") == 0 && f) {
                        std::fwrite(glass_px.data(), 4, glass_px.size(), f);
                        std::fclose(f);
                    }
                }
                unsigned ink = 0;
                for (LONG y = icon.y-r.top-8; y <= icon.y-r.top+8; ++y)
                    for (LONG x = icon.x-r.left-8; x <= icon.x-r.left+8; ++x)
                        if (x >= 0 && y >= 0 && static_cast<UINT>(x) < w && static_cast<UINT>(y) < h &&
                            (glass_px[static_cast<size_t>(y)*w + x] >> 24) >= 250) ++ink;
                check(glass_px.front() == 0 && ink > 32,
                      "opaque icon ink at its hit point and transparent outside the rounded Dock at monitor DPI");
                host.renderer_.ResetEdgeDock();
                const float rest_size = it->draw_size;
                tick(icon, 1500);
                check(host.edge_dock_.Window() == popup, "pointer can travel from edge to icon");
                host.edge_motion_.frames = 0;
                host.edge_motion_.frame_ms_sum = 0;
                for (t = 1500; t <= 1900; t += 16) host.EdgeDockFrame(t, &icon);
                const auto& grown = host.edge_dock_layout_.items[item_index];
                std::printf("       icon %.1f -> %.1f DIP under the pointer; %u frames, %.2f ms each to draw and present\n",
                            rest_size, grown.draw_size, host.edge_motion_.frames,
                            host.edge_motion_.frames ? host.edge_motion_.frame_ms_sum / host.edge_motion_.frames : 0.0);
                check(grown.draw_size > rest_size * 1.15f, "fisheye: the icon under the pointer grows");
                check(host.edge_motion_.tip_alpha > 0.9f && host.edge_motion_.tip_index == static_cast<int>(item_index),
                      "its name tip fades in");
                icon = host.mount_.ClientDipToScreenPx({static_cast<LONG>(grown.draw_cx), static_cast<LONG>(grown.draw_cy)});
                const POINT icon_screen = icon;
                const auto expected = L"act:" + (grown.launch_path.empty() ? grown.key : grown.launch_path);
                ScreenToClient(popup, &icon);
                const LPARAM coords = MAKELPARAM(icon.x, icon.y);
                SendMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, coords);
                host.EdgeDockFrame(t += 16, &icon_screen);
                check(host.edge_motion_.pressed == static_cast<int>(item_index), "the icon under the button is drawn pressed");
                SendMessageW(popup, WM_LBUTTONUP, 0, coords);
                check(!host.test_dock_activations_.empty() && host.test_dock_activations_.back() == expected,
                      "popup click dispatches the displayed app to the production Dock action");
            } else check(false, "clickable app fixture exists");
            tick(middle, 2200); tick(middle, 2560);
            check(host.edge_dock_.Window() && host.edge_dock_.Leaving(), "away from it, it starts to slide out");
            for (t = 2560; t <= 3000 && host.edge_dock_.Window(); t += 16) host.EdgeDockFrame(t, &middle);
            check(!host.edge_dock_.Window(), "leave grace slides it out, then removes the topmost window");
        }
        for (uint8_t side : {uint8_t{1}, uint8_t{2}}) {
            host.state_.settings.dock_position = side;
            const POINT edge{side == 1 ? mon.left : mon.right - 1, middle.y};
            tick(bottom, 4000); tick(bottom, 4600);
            check(!host.edge_dock_.Window(), "wrong edge ignored");
            tick(edge, 5000); tick(edge, 5450);
            RECT rc = host.edge_dock_.Bounds();
            check(host.edge_dock_.Window() && rc.bottom-rc.top > rc.right-rc.left, "side edge reveals vertical layout");
            host.session_locked_ = true; tick(edge, 5500); host.session_locked_ = false;
            check(!host.edge_dock_.Window(), "lock drops the popup immediately");
        }
        host.state_.settings.dock_position = 0;
        host.state_.settings.dock_style = 1;
        host.state_.settings.dock_hide_mode = 0;
        tick(middle, 5600);
        const HWND flow_popup = host.edge_dock_.Window();
        for (double t = 5616; t < 6190; t += 16) host.EdgeDockFrame(t, &middle);
        tick(middle, 6300);
        bool above_cover = false;
        for (HWND w = GetWindow(cover, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV))
            if (w == flow_popup) { above_cover = true; break; }
        check(flow_popup && IsWindowVisible(flow_popup) && host.edge_dock_layout_.flow_style &&
                  host.edge_motion_.reveal >= 0.999f && above_cover && !host.edge_dock_.Leaving() &&
                  GetForegroundWindow() == foreground && host.renderer_.ActivitySuspended(),
              "always-visible flow bar appears over fullscreen without edge dwell or focus change");
        tick(middle, 7500);
        check(flow_popup && flow_popup == host.edge_dock_.Window() && !host.edge_dock_.Leaving(),
              "flow bar stays visible while pointer remains in the application");
        host.display_off_ = true; tick(middle, 7540); host.display_off_ = false;
        check(!host.edge_dock_.Window(), "display off removes the fullscreen flow bar immediately");
        for (const uint8_t mode : {uint8_t{1}, uint8_t{2}}) {
            host.state_.settings.dock_hide_mode = mode;
            tick(middle, 7600); tick(bottom, 7700); tick(bottom, 7949);
            check(!host.edge_dock_.Window(), "smart and auto hide still require edge dwell");
            tick(bottom, 7950);
            check(host.edge_dock_.Window() && host.edge_dock_layout_.flow_style,
                  "smart and auto hide reveal a real flow bar at the bottom edge");
            host.CloseEdgeDock();
        }
        host.state_.settings.dock_hide_mode = 0;
        // The borderless fixture deliberately occupies the physical monitor,
        // even after Explorer has reserved the Flow Bar strip.
        host.flow_work_areas_.Begin();
        host.flow_work_areas_.Reserve(mon, 92, &FlowShell::Send);
        host.flow_work_areas_.End();
        tick(middle, 7960);
        check(!host.edge_dock_.Window(), "a borderless window bypassing rcWork has no permanent obstruction");
        tick(bottom, 7980); tick(bottom, 8230);
        check(host.edge_dock_.Window() && host.edge_dock_layout_.flow_style,
              "the bottom edge still reveals Flow Bar over a borderless fullscreen window");
        host.CloseEdgeDock();
        host.flow_work_areas_.Clear();
        host.state_.settings.dock_enabled = false; tick(bottom, 8300); tick(bottom, 8500);
        check(!host.edge_dock_.Window(), "disabled Dock stays hidden");
        host.state_.settings.dock_enabled = true;
        tick(middle, 8550);
        check(host.edge_dock_.Window() != nullptr, "re-enabling the flow bar restores it above the fullscreen app");
        SetWindowPos(cover, nullptr, mon.left+80, mon.top+80, 400, 300, SWP_NOACTIVATE | SWP_NOZORDER);
        tick(middle, 8600); tick(bottom, 8700); tick(bottom, 9300);
        check(!host.edge_dock_.Window(), "normal windows do not promote the always-visible flow bar");
        host.state_.settings.dock_style = 0;
        host.state_.settings.dock_hide_mode = 2;
        tick(bottom, 9400); tick(bottom, 9900);
        check(!host.edge_dock_.Window(), "ordinary window does not arm fullscreen reveal");

        // The OS minimize notification often arrives after the app is iconic. Feed the same cached
        // frame the production hook consumes, with another real window covering the Dock underneath.
        render::DockWindowSnapshot snap{};
        snap.width = 320; snap.height = 200; snap.screen_rect = mon;
        snap.pixels.assign(320u * 200u, 0xff6699cc);
        host.RememberWindowSnap(cover, std::move(snap), false, NowAnimMs());
        host.live_data_.dock.ComputeGeometry(host.PrimaryWorkAreaClient(), host.state_.settings, -1, 0, NowAnimMs());
        ShowWindow(cover, SW_MINIMIZE);
        check(host.IsDockBarOccludedByOtherWindow(cover), "second external window really covers the desktop Dock");
        host.MinimizeWindowWithGenie(cover, 0, true);
        check(host.dock_genie_.IsActive(), "iconic fullscreen app starts real Genie using cached frame while suspended");
        bool handled = false;
        host.OnSurfaceMessage(nullptr, kMsgAnimFrame, 0, 0, handled);
        // The animation worker presents on its own clock. Advancing only the UI timestamp
        // cannot complete its final frame.
        const ULONGLONG genie_deadline = GetTickCount64() + 3500;
        while (host.dock_genie_.IsActive() && GetTickCount64() < genie_deadline) {
            Sleep(5);
            host.dock_genie_.Tick(NowAnimMs());
        }
        check(!host.dock_genie_.IsActive() && IsIconic(cover), "Genie completes with target minimized");
        // 通知 in the 日历 panel: the host's own shell-hook path, with the fixture as the app asking.
        {
            host.OnShellAttentionHook(live::kShellHookFlash, cover);
            const auto& items = host.attention_log_.Items();
            check(items.size() == 1 && items[0].unread && items[0].count == 1 && items[0].hwnd == cover &&
                      items[0].app == L"pulse_desktop_group_host_test",
                  "notices: a window asking for attention is an unread row, named after its app");
            host.OnShellAttentionHook(live::kShellHookFlash, cover);
            check(host.attention_log_.Items().size() == 1 && host.attention_log_.Items()[0].count == 1,
                  "notices: the same window asking again is the same request");
            host.MarkForegroundNoticeRead(cover);
            check(host.attention_log_.Unread() == 0 && host.attention_log_.Items().size() == 1,
                  "notices: bringing that app to the front marks it read");
            host.HandleDockSystemPanelAction("notice-clear");
            check(host.attention_log_.Items().empty(), "notices: 清除 empties the list");
        }
        PostMessageW(cover, WM_CLOSE, 0, 0);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        return failed ? 1 : 0;
    }

    static int RunAiVisibility() {
        wchar_t path[MAX_PATH * 4]{};
        const DWORD length = GetEnvironmentVariableW(L"PULSE_DESKTOP_AI_TEST_DIR", path, ARRAYSIZE(path));
        if (!length || length >= ARRAYSIZE(path)) return 2;
        const std::wstring settings = std::wstring(path, length) + L"\\ai.json";
        DesktopHostSession host({}, 0);
        Prepare(host);
        int failures = 0;
        const auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failures += !ok;
        };
        check(pulse::WriteUtf8FileAtomic(settings, L"{\"enabled\":false}"), "write isolated master switch off");
        overlays::ContextMenuSpec spec{};
        host.FillGroupContextMenuSpec(0, spec);
        check(!spec.ai_organize_enabled, "real group menu spec derives master visibility from saved settings");
        host.ExecuteContextMenuCommand("ai-organize-group", spec);
        host.ExecuteContextMenuCommand("ai-organize", {});
        check(!host.overlays_.IsOpen() && host.ai_req_seq_ == 0, "stale group and desktop commands do not open drawer");
        host.StartAiPlanRequest(ai::AiOrganizeStrategy::ArchiveClutter, {}, true);
        check(!host.active_ai_session_ && host.ai_req_seq_ == 0, "master off blocks even a stale local-only drawer request");
        check(pulse::WriteUtf8FileAtomic(settings, L"{}"), "set master on without a model key");
        host.FillGroupContextMenuSpec(0, spec);
        host.OpenAiOrganizeDrawer();
        check(spec.ai_organize_enabled && host.overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer &&
              host.ai_view_state_.phase == overlays::AiDrawerPhase::UnconfiguredGuide && !host.active_ai_session_,
            "master on restores actual drawer with unconfigured guide (no provider call)");
        check(pulse::WriteUtf8FileAtomic(settings, L"{\"enabled\":false}"), "disable while drawer is open");
        bool handled = false;
        host.OnSurfaceMessage(nullptr, WM_TIMER, kTimerHeartbeat, 0, handled);
        check(handled && !host.overlays_.IsOpen() && !host.active_ai_session_,
            "desktop heartbeat dismisses active AI drawer after disabling");
        return failures ? 1 : 0;
    }

    // The real host's ⏻ slot and panel on a private desktop. PULSE_DESKTOP_DRAG_TEST records the
    // action ("power:<key>") instead of locking, signing out, restarting or shutting down.
    static int RunDockPower() {
        int failures = 0;
        auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failures += !ok;
        };
        DesktopHostSession host({}, 0);
        if (!mount::DesktopMountTestAccess::Create(host.mount_) || !host.renderer_.InitializeOffscreen(640, 480)) return 2;
        host.state_.monitors = host.MonitorsInDip();
        host.state_.settings.dock_enabled = true;
        host.state_.settings.dock_system_area = true;
        host.SetupOverlays();
        host.live_data_.dock.BuildDemoItems();
        host.live_data_.dock.ComputeGeometry(host.PrimaryWorkAreaClient(), host.state_.settings, -1.0f, 0.0f, 0.0);
        const auto* found = host.live_data_.dock.FindSysSlotByKey(L"power");
        check(found && found->kind == render::DockSysSlotKind::Power, "real Dock lays out the power slot");
        if (!found) return 1;
        const render::DockSysSlotRect power = *found;
        using Peer = overlays::DesktopDockPowerTestPeer;
        auto& ov = host.overlays_;
        auto& ran = host.test_dock_activations_;
        const auto pump = [](uint64_t ms) {
            const uint64_t end = GetTickCount64() + ms;
            while (GetTickCount64() < end) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
            }
        };
        const auto open = [&]() {
            if (ov.IsOpen()) ov.Dismiss();
            host.OpenDockSystemPanelForSlot(power, false);
            return ov.ActiveDockPanelKind() == overlays::DockPanelKind::Power;
        };
        const std::vector<std::wstring> none;

        check(open() && host.interaction_.dock_sys_open_kind == render::DockSysSlotKind::Power,
              "clicking the power slot opens the power panel");
        ran.clear();
        Peer::Act(ov, "dk:power:lock");
        check(!ov.IsOpen() && ran == std::vector<std::wstring>{L"power:lock"}, "lock runs at once and closes the panel");

        ran.clear();
        check(open(), "panel reopens");
        Peer::Act(ov, "dk:power:shutdown");
        check(ov.IsOpen() && Peer::Confirming(ov) && ran == none, "shut down asks first and runs nothing yet");
        Peer::Act(ov, "dk:power-confirm");
        check(!ov.IsOpen() && ran == std::vector<std::wstring>{L"power:shutdown"}, "confirming runs shut down once");

        ran.clear();
        check(open(), "panel reopens");
        Peer::Act(ov, "dk:power:restart");
        Peer::Act(ov, "dk:power-cancel");
        check(ov.ActiveDockPanelKind() == overlays::DockPanelKind::Power && !Peer::Confirming(ov) && ran == none,
              "cancel goes back to the list without running");
        Peer::Act(ov, "dk:power:signout");
        Peer::EndCountdownIn(ov, 300);
        pump(1500);
        check(!ov.IsOpen() && ran == std::vector<std::wstring>{L"power:signout"}, "the countdown ending runs sign out");

        ran.clear();
        check(open(), "panel reopens");
        Peer::Act(ov, "dk:power:restart");
        Peer::EndCountdownIn(ov, 300);
        ov.Dismiss();
        pump(1500);
        check(ran == none, "closing the panel cancels a running countdown");

        check(open(), "panel reopens");
        host.OpenDockSystemPanelForSlot(power, false);
        check(!ov.IsOpen(), "clicking the power slot again closes the panel");
        std::printf("Dock power: %d failures\n", failures);
        return failures ? 1 : 0;
    }

    // 台前调度 on a private desktop with real windows of separate fixture processes (one exe per app):
    // the real catalog, model and switcher minimise and restore them. The user's windows are never seen.
    static int RunDriveSync(const char* output) {
        int failures = 0;
        const auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failures += !ok;
        };
        DesktopHostSession host({}, 0);
        if (!mount::DesktopMountTestAccess::Create(host.mount_)) return 2;
        host.state_.monitors = host.MonitorsInDip();
        auto& cfg = host.state_.settings;
        cfg.dock_enabled = cfg.stage_manager = cfg.pause_on_fullscreen_or_battery = false;
        cfg.tiles_enabled = true;
        cfg.widgets.system_refresh_s = 1;
        host.tile_board_rect_ = host.PrimaryWorkAreaClient();
        host.last_sys_wallpaper_token_ = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
        model::DesktopTile disk, system;
        disk.id = "disk"; disk.kind = model::TileKind::DiskRing;
        wchar_t dir[MAX_PATH]{};
        if (GetWindowsDirectoryW(dir, MAX_PATH) < 3) return 2;
        disk.target_path = std::wstring(dir, 3);
        system.id = "sys"; system.kind = model::TileKind::System;
        host.state_.tiles = {disk, system};
        const auto& data = host.live_data_;
        const auto stale = [&] {
            host.live_data_.drives = {{disk.target_path, 39ull << 30, 512ull << 30}};
            host.live_data_.system.disk_free = 88ull << 30;
        };
        auto current = [&]() -> mount::DriveSpaceStats {
            for (const auto& d : data.drives)
                if (!_wcsicmp(d.root_path.c_str(), disk.target_path.c_str())) return d;
            return {};
        };
        const auto receive = [&] {
            const auto deadline = GetTickCount64() + 2500;
            do {
                MSG msg{};
                if (PeekMessageW(&msg, host.mount_.Hwnd(), kMsgDrivesReady, kMsgDrivesReady, PM_REMOVE)) {
                    bool handled = false;
                    host.OnSurfaceMessage(msg.hwnd, msg.message, msg.wParam, msg.lParam, handled);
                    return handled;
                }
                Sleep(5);
            } while (GetTickCount64() < deadline);
            return false;
        };
        const auto tick = [&] {
            bool handled = false;
            host.OnSurfaceMessage(host.mount_.Hwnd(), WM_TIMER, kTimerHeartbeat, 0, handled);
            check(handled && receive(), "heartbeat delivers a background capacity sample");
        };
        const auto matches_disk = [&] {
            const auto d = current();
            const auto now = mount::QueryDriveSpaceStats(disk.target_path);
            const auto delta = std::max(now.free_bytes, d.free_bytes) - std::min(now.free_bytes, d.free_bytes);
            return now.total_bytes && now.total_bytes == d.total_bytes && delta < (512ull << 20);
        };
        stale();
        tick();
        const auto drive = current();
        check(data.system.valid && matches_disk(), "heartbeat replaces stale drive ring with the local volume sample");
        check(drive.total_bytes && drive.free_bytes == data.system.disk_free &&
              data.system.disk_used_pct == static_cast<int>(std::lround(100.0 * static_cast<double>(drive.total_bytes -
                  std::min(drive.free_bytes, drive.total_bytes)) / static_cast<double>(drive.total_bytes))),
              "system monitor and disk ring publish the same bytes and usage");
        const auto detail = host.MakeWidgetDetail(model::TileKind::DiskRing);
        check(matches_disk() && std::any_of(detail.drives.begin(), detail.drives.end(), [&](const auto& d) {
            return d.root_path == drive.root_path && d.free_bytes == detail.system.disk_free;
        }), "detail card uses the same live drive snapshot");
        if (output) {
            constexpr int unit = model::kTileUnitPx, gap = model::kTileGapPx;
            const int w = 4 * unit + 3 * gap, h = 2 * unit + gap;
            render::DesktopRenderer renderer;
            model::DesktopModelState scene;
            scene.settings.organize_enabled = scene.settings.tiles_enabled = true;
            disk.size = {1, 1}; disk.free_placed = true; disk.x = 20; disk.y = 20; disk.w = disk.h = unit;
            system.size = {4, 2}; system.free_placed = true; system.x = 20 + unit + gap; system.y = 20;
            system.w = w; system.h = h;
            scene.tiles = {disk, system};
            std::filesystem::create_directories(output);
            if (!renderer.InitializeOffscreen(40 + unit + gap + w, 40 + h)) return 2;
            for (const bool dark : {false, true}) {
                scene.settings.dark_mode = dark;
                scene.settings.wallpaper_preset = dark ? model::WallpaperPreset::Dusk : model::WallpaperPreset::Forest;
                const auto path = std::filesystem::path(output) / (dark ? L"drive-dark.png" : L"drive-light.png");
                check(renderer.RenderCompositePng(path.wstring(), scene, {}, {}, data, {}),
                      "render disk and system widgets from the sampled host data");
            }
        }
        host.ApplyDriveSample({{disk.target_path, 0, 0}});
        check(current().free_bytes == drive.free_bytes && current().total_bytes == drive.total_bytes &&
              data.system.disk_free == drive.free_bytes, "failed volume query retains the last good capacity");
        host.state_.tiles = {disk};
        stale();
        tick();
        check(matches_disk(), "a disk ring alone refreshes without any desktop file changes");
        host.display_off_ = true;
        host.UpdateDesktopActivity();
        stale();
        host.RequestDriveSample();
        check(host.renderer_.ActivitySuspended(), "display off suspends desktop sampling");
        host.display_off_ = false;
        host.UpdateDesktopActivity();
        check(!host.drive_sampler_.Request(host.mount_.Hwnd(), kMsgDrivesReady, true),
              "duplicate refresh requests coalesce while a sample awaits dispatch");
        check(receive() && matches_disk(), "desktop resume updates capacity before the next scheduled tick");
        host.state_.tiles = {system};
        stale();
        tick();
        check(matches_disk() && data.system.disk_free == current().free_bytes && data.drives.size() == 1,
              "system-only monitoring reads only the Windows volume");
        return failures ? 1 : 0;
    }

    static int RunStageEdge() {
        int failed = 0;
        const auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failed += !ok;
        };
        DesktopHostSession host({}, 0);
        if (!mount::DesktopMountTestAccess::Create(host.mount_)) return 2;
        host.state_.monitors = host.MonitorsInDip();
        host.stage_.SetSystemAnimationGuard(false);
        auto& settings = host.state_.settings;
        settings.dock_enabled = settings.tiles_enabled = false;
        settings.organize_enabled = true;
        settings.stage_manager = false;
        const auto wa = host.PrimaryWorkAreaClient();
        model::DesktopGroup group;
        group.id = "movable"; group.title = L"Movable";
        group.cols = 3; group.visible_rows = 3;
        group.x = wa.x + 360; group.y = wa.y + 72;
        host.state_.groups.push_back(group);
        const auto drag_left = [&] {
            host.state_.groups[0].x = wa.x + 360;
            host.RecomputeLayout();
            const int x = host.state_.groups[0].x + 30, y = host.state_.groups[0].y + 15;
            host.BeginGroupDrag(0, x, y, false);
            host.UpdateGroupDrag(wa.x + 1, y, GetTickCount64());
            const bool active = host.group_drag_session_.Active();
            host.FinishGroupDrag(wa.x + 1, y);
            host.RecomputeLayout();
            return active ? host.state_.groups[0].x : wa.right();
        };
        const int normal = drag_left();
        check(normal >= wa.x && normal < wa.x + 32, "ordinary drag reaches the first usable desktop column");
        settings.stage_manager = true;
        host.ApplyStageSettings();
        check(host.stage_.Enabled() && host.state_.groups[0].x == normal,
              "enabling Stage does not push a group away from the edge");
        check(drag_left() == normal && !host.test_saved_model_.empty(),
              "drag and layout commit reach the same left edge with Stage on");
        host.RecomputeLayout();
        check(host.state_.groups[0].x == normal, "a later reflow keeps the group at the edge");
        settings.stage_manager = false;
        host.ApplyStageSettings();
        check(!host.stage_.Enabled() && host.state_.groups[0].x == normal, "disabling Stage keeps the manually placed group");

        // This standalone Win32 test has no package identity or borderless capability.
        stage::PictureWorker worker;
        worker.Request({host.mount_.Hwnd()});
        worker.RequestMonitor(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), RECT{0, 0, 32, 32});
        check(!stage::PictureWorker::Available() && worker.Idle() && worker.Batches() == 0,
              "a host without a borderless grant queues no window or monitor capture sessions");
        return failed ? 1 : 0;
    }

    static int RunStage() {
        int failures = 0;
        auto check = [&](bool ok, const char* name) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
            failures += !ok;
        };
        wchar_t self[32768]{};
        GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
        const auto scratch = std::filesystem::temp_directory_path() / (L"PulseStage-" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::create_directories(scratch, ec);
        wchar_t desk_name[256]{};
        DWORD needed = 0;
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desk_name, sizeof(desk_name), &needed);
        std::vector<HANDLE> procs;
        auto spawn = [&](const wchar_t* app, const wchar_t* kind, int count) {
            const auto exe = scratch / (std::wstring(app) + L".exe");
            CopyFileW(self, exe.c_str(), FALSE);
            std::wstring cmd = L"\"" + exe.wstring() + L"\" --stage-fixture " + app + L" " + kind + L" " + std::to_wstring(count);
            STARTUPINFOW si{sizeof(si)};
            si.lpDesktop = desk_name;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                procs.push_back(pi.hProcess);
            }
        };
        auto find = [](const wchar_t* title) { return FindWindowW(L"PulseStageFixture", title); };
        auto pump = [](DWORD ms) {
            const ULONGLONG end = GetTickCount64() + ms;
            while (GetTickCount64() < end) {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
            }
        };
        // Bottom to top: the fullscreen app first, Alpha last (so it is in front).
        spawn(L"StageCad", L"full", 1);
        spawn(L"StagePin", L"topmost", 1);
        spawn(L"StageGamma", L"app", 1);
        spawn(L"StageBeta", L"app", 1);
        pump(400);
        spawn(L"StageAlpha", L"app", 2);
        HWND cad = nullptr, pin = nullptr, gamma = nullptr, beta = nullptr, a1 = nullptr, a2 = nullptr;
        for (int i = 0; i < 300 && !(cad && pin && gamma && beta && a1 && a2); ++i) {
            pump(20);
            cad = find(L"StageCad 1"); pin = find(L"StagePin 1"); gamma = find(L"StageGamma 1");
            beta = find(L"StageBeta 1"); a1 = find(L"StageAlpha 1"); a2 = find(L"StageAlpha 2");
        }
        check(cad && pin && gamma && beta && a1 && a2, "fixture windows of five separate apps exist");
        auto cleanup = [&]() {
            for (HANDLE h : procs) { TerminateProcess(h, 0); WaitForSingleObject(h, 2000); CloseHandle(h); }
            std::filesystem::remove_all(scratch, ec);
        };
        if (!(cad && pin && gamma && beta && a1 && a2)) { cleanup(); return 2; }

        DesktopHostSession host({}, 0);
        if (!mount::DesktopMountTestAccess::Create(host.mount_)) { cleanup(); return 2; }
        host.state_.monitors = host.MonitorsInDip();
        host.stage_.SetSystemAnimationGuard(false);
        host.stage_.SetNotify(host.mount_.Hwnd(), kMsgStageWindows);
        auto settle = [&]() { pump(500); host.SyncStage(); pump(100); host.SyncStage(); };
        auto group_of = [&](HWND w) { const auto* g = host.stage_.Model().GroupOf(reinterpret_cast<stage::WinId>(w)); return g ? g->id : 0u; };

        host.state_.settings.stage_seats = 1;   // the Mac's rule first: a pick swaps the whole stage
        host.state_.settings.stage_manager = true;
        host.ApplyStageSettings();
        settle();
        check(!IsIconic(a1) && !IsIconic(a2), "on: the front app keeps both its windows");
        check(IsIconic(beta) && IsIconic(gamma), "on: the other apps are tucked away");
        check(!IsIconic(cad) && host.stage_.Model().Managed(reinterpret_cast<stage::WinId>(cad)),
              "on: the fullscreen app is never minimised, it stays behind");
        check(!IsIconic(pin) && !host.stage_.Model().Managed(reinterpret_cast<stage::WinId>(pin)),
              "on: an always-on-top window is not managed");
        check(host.stage_.Model().Strip().size() == 3, "on: three cards (beta, gamma, the fullscreen app)");
        host.stage_.Pointer(GetTickCount64());
        pump(400);
        host.stage_.Tick(GetTickCount64());
        HWND strip = FindWindowW(L"PulseStageStrip", nullptr);
        // AutoCAD (fullscreen) waits behind the stage, so the strip comes out on its own sheet.
        check(strip && IsWindowVisible(strip) && host.stage_.StripMode() == stage::StageView::Mode::Overlay,
              "strip: shown with its cards, on a sheet over the fullscreen app behind");
        {
            RECT sr{};
            GetWindowRect(strip, &sr);
            const LONG ex = GetWindowLongW(strip, GWL_EXSTYLE);
            check((ex & WS_EX_NOACTIVATE) && (ex & WS_EX_TOOLWINDOW) && sr.left == host.stage_.Monitor().left,
                  "strip: a non-activating tool window on the screen's left edge");
        }

        {
            // What a click costs the host's thread: plan, pictures, the strip's new cards, flights, the queued minimise / restore.
            LARGE_INTEGER f{}, t0{}, t1{}, t2{};
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            host.stage_.Pick(group_of(beta), GetTickCount64());
            QueryPerformanceCounter(&t1);
            host.SyncStage();
            QueryPerformanceCounter(&t2);
            const double pick_ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);
            const double sync_ms = 1000.0 * static_cast<double>(t2.QuadPart - t1.QuadPart) / static_cast<double>(f.QuadPart);
            std::printf("       pick %.2f ms, sync %.2f ms on the host thread\n", pick_ms, sync_ms);
            check(pick_ms < 50.0, "pick: the host thread is free again within 50 ms");
        }
        settle();
        check(!IsIconic(beta) && IsIconic(a1) && IsIconic(a2) && IsIconic(gamma) && !IsIconic(cad),
              "pick: Beta comes up, Alpha goes down, AutoCAD stays");
        check(!host.stage_.Model().Strip().empty() && host.stage_.Model().Strip().front() == group_of(a1),
              "pick: Alpha is the first card");
        ShowWindow(beta, SW_MAXIMIZE);
        pump(300);
        host.stage_.Pointer(GetTickCount64());
        pump(450);
        host.stage_.Tick(GetTickCount64());
        check(host.stage_.StripMode() == stage::StageView::Mode::Hidden && !IsWindowVisible(FindWindowW(L"PulseStageStrip", nullptr)),
              "strip: a maximised stage window covers the band, the strip slides away");
        ShowWindow(beta, SW_RESTORE);
        pump(300);
        host.SyncStage();
        host.stage_.Pointer(GetTickCount64());

        ShowWindow(gamma, SW_RESTORE);   // what Alt+Tab or the Dock does
        settle();
        check(!IsIconic(gamma) && IsIconic(beta) && host.stage_.Model().Stage() &&
              host.stage_.Model().Stage()->id == group_of(gamma),
              "return: a tucked-away window brought back by the user takes the stage");

        host.stage_.Merge(group_of(a1), GetTickCount64());
        settle();
        check(!IsIconic(gamma) && !IsIconic(a1) && !IsIconic(a2) && group_of(a1) == group_of(gamma),
              "merge: Alpha joins Gamma on the stage");

        host.stage_.Detach(a2, GetTickCount64());
        settle();
        check(IsIconic(a2) && !IsIconic(a1) && host.stage_.Model().Strip().front() == group_of(a2),
              "detach: one Alpha window goes to the strip as the first card");

        ShowWindow(gamma, SW_MINIMIZE);   // the user's own minimise
        settle();
        check(IsIconic(gamma) && !host.stage_.Model().Managed(reinterpret_cast<stage::WinId>(gamma)) && !IsIconic(a1),
              "minimise: the user's own minimise leaves 台前调度 alone (the Dock has it)");

        SendMessageTimeoutW(a1, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 1000, nullptr);
        settle();
        check(!IsWindow(a1) && host.stage_.Model().Stage() && !IsIconic(reinterpret_cast<HWND>(host.stage_.Model().Stage()->windows.back())),
              "close: the stage's last window closed, the next card comes forward");

        host.state_.settings.stage_manager = false;
        host.ApplyStageSettings();
        // The windows come back under the animation guard, which only its Tick lets go: turned off, it must still tick
        // (it stopped, and the system's minimise animation stayed off for the session).
        check(host.stage_.NeedsTick(), "off: it keeps ticking while the windows come back");
        pump(600);
        check(!IsIconic(beta) && !IsIconic(a2) && IsIconic(gamma) && !host.stage_.Enabled(),
              "off: every tucked-away window comes back; the user's own minimise stays");
        // As the host's 50 ms stage timer does while NeedsTick (the test's mount does not route WM_TIMER to the host).
        for (int i = 0; i < 60 && host.stage_.NeedsTick(); ++i) {
            pump(50);
            host.stage_.Tick(GetTickCount64());
        }
        check(!host.stage_.NeedsTick(), "off: once they are back, nothing ticks any more");

        // Seats: three apps on the stage at once, with the real windows.
        ShowWindow(gamma, SW_RESTORE);
        pump(300);
        auto settle_ticks = [&]() {
            for (int i = 0; i < 2; ++i) {
                pump(i ? 150 : 550);
                host.stage_.Tick(GetTickCount64());
                host.SyncStage();
            }
        };
        const auto& sm = host.stage_.Model();
        auto down = [&](uint32_t gid) {   // every window of the group went down (a fullscreen one only waits behind)
            const auto* g = sm.Find(gid);
            if (!g) return false;
            for (const auto w : g->windows)
                if (!IsIconic(reinterpret_cast<HWND>(w)) && !sm.Fullscreen(w)) return false;
            return true;
        };
        auto up = [&](uint32_t gid) {
            const auto* g = sm.Find(gid);
            if (!g) return false;
            for (const auto w : g->windows)
                if (IsIconic(reinterpret_cast<HWND>(w))) return false;
            return true;
        };
        host.state_.settings.stage_seats = 3;
        host.state_.settings.stage_manager = true;
        // A desktop group at the left edge, where the strip's column goes.
        model::DesktopGroup edge_group;
        edge_group.id = "stage-edge";
        edge_group.title = L"截图与图片";
        edge_group.x = host.PrimaryWorkAreaClient().x + 24;
        edge_group.y = host.PrimaryWorkAreaClient().y + 40;
        host.state_.groups.push_back(edge_group);
        const int edge_x0 = edge_group.x;
        host.ApplyStageSettings();
        settle_ticks();
        {
            const auto f = model::ComputeGroupFrame(host.state_.groups.back(), host.state_.settings.icon_size);
            check(f.x == edge_x0, "desk: enabling the strip leaves the group at its chosen edge position");
        }
        check(sm.Seats() == 3 && sm.StageGroups().size() == 3 && sm.Strip().size() == 1 && down(sm.Strip().front()),
              "seats: on with three seats, three apps stay up and the fourth waits");
        const uint32_t waiting = sm.Strip().empty() ? 0 : sm.Strip().front();
        const uint32_t stalest = sm.StageGroups().empty() ? 0 : sm.StageGroups().back();
        host.stage_.Pick(waiting, GetTickCount64());
        settle_ticks();
        check(sm.OnStage(waiting) && up(waiting) && sm.StageGroups().size() == 3 && sm.Strip().size() == 1 &&
                  sm.Strip().front() == stalest && down(stalest),
              "seats: a pick brings the card up and only the stalest app goes down");
        host.stage_.LockStage();
        const uint32_t combo = sm.StageGroups().empty() ? 0 : sm.StageGroups().front();
        check(sm.StageGroups().size() == 1 && sm.Find(combo) && sm.Find(combo)->windows.size() >= 3,
              "combo: the stage's three apps locked into one group, nothing moves");
        host.stage_.Evict(combo, GetTickCount64());
        settle_ticks();
        check(down(combo) && sm.StageGroups().empty(), "combo: it goes back to the strip together");
        host.stage_.Pick(combo, GetTickCount64());
        settle_ticks();
        check(up(combo) && sm.StageGroups().size() == 1, "combo: and comes back together, one seat");
        host.stage_.Split(combo);
        check(sm.StageGroups().size() == 3 && sm.Strip().size() == 1, "combo: split back into its three apps, still up");
        const uint32_t front = sm.StageGroups().front();
        host.stage_.Evict(front, GetTickCount64());
        settle_ticks();
        check(!sm.OnStage(front) && down(front) && sm.StageGroups().size() == 2, "seats: × sends one app back, the other two stay up");
        const uint32_t alone = sm.Strip().front();
        host.stage_.Solo(alone, GetTickCount64());
        settle_ticks();
        check(sm.StageGroups().size() == 1 && sm.OnStage(alone) && up(alone) && sm.Strip().size() == 3,
              "seats: only-this leaves that app alone on the stage");
        host.stage_.Pick(sm.Strip().front(), GetTickCount64());
        settle_ticks();
        const bool two = sm.StageGroups().size() == 2;
        host.state_.settings.stage_seats = 1;
        host.ApplyStageSettings();
        settle_ticks();
        check(two && sm.StageGroups().size() == 1 && sm.Strip().size() == 3, "seats: back to one seat, the stalest app goes back at once");
        host.state_.settings.stage_manager = false;
        host.ApplyStageSettings();
        check(!host.state_.groups.empty() && host.state_.groups.back().x == edge_x0,
              "desk: 台前调度 off, the group goes back to where it was");
        host.state_.groups.clear();
        for (int i = 0; i < 60 && host.stage_.NeedsTick(); ++i) {
            pump(50);
            host.stage_.Tick(GetTickCount64());
        }
        check(!IsIconic(beta) && !IsIconic(a2) && !IsIconic(gamma), "seats: off brings every app back");

        // Switching back and forth (three seats): what a click costs the host thread, and how long until the picked
        // window is up. A private desktop has no screen to copy, so the host's fallback supplies the pictures (as the
        // 神奇效果 frames do on a real desktop) and the flights and the wait for them really run. Ticks every ~5 ms,
        // finer than the host's 50 ms timer: compare runs of this check with each other, not with the live strip.
        {
            host.stage_.SetSnapshotFallback([](HWND, stage::StageImage& out) {
                out.width = 640;
                out.height = 400;
                out.bgra.assign(static_cast<size_t>(out.width) * out.height, 0xFF3060A0u);
                return true;
            });
            host.state_.settings.stage_seats = 3;
            host.state_.settings.stage_manager = true;
            host.ApplyStageSettings();
            settle_ticks();
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            auto ms_since = [&](const LARGE_INTEGER& t0) {
                LARGE_INTEGER t{};
                QueryPerformanceCounter(&t);
                return 1000.0 * static_cast<double>(t.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
            };
            struct Sample { bool rapid; double click, cards, flights, pictures, ready; };
            std::vector<Sample> samples;
            bool all_up = true;
            for (int i = 0; i < 16 && !sm.Strip().empty(); ++i) {
                const bool rapid = i % 2 == 1;   // this pick comes 120 ms after the previous one, else 700 ms
                const uint32_t gid = sm.Strip().front();   // the app just sent back: back and forth
                const auto* g = sm.Find(gid);
                const HWND w = g ? reinterpret_cast<HWND>(g->windows.back()) : nullptr;
                LARGE_INTEGER t0{};
                QueryPerformanceCounter(&t0);
                host.stage_.Pick(gid, GetTickCount64());
                const double click = ms_since(t0);
                double ready = -1;
                for (int k = 0; k < 400 && w; ++k) {
                    if (!IsIconic(w)) { ready = ms_since(t0); break; }
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                    Sleep(4);
                    host.stage_.Tick(GetTickCount64());
                }
                all_up = all_up && ready >= 0;
                const auto& t = host.stage_.LastSwitch();
                samples.push_back(Sample{rapid, click, t.cards_ms, t.flights_ms, t.pictures_ms, ready});
                const double rest = (i % 2 == 0 ? 120.0 : 700.0) - ms_since(t0);   // the gap before the next pick
                if (rest > 0) pump(static_cast<DWORD>(rest));
                host.SyncStage();
            }
            auto median = [&](bool rapid, double Sample::*f) {
                std::vector<double> v;
                for (const auto& s : samples) if (s.rapid == rapid && s.ready >= 0) v.push_back(s.*f);
                if (v.empty()) return -1.0;
                std::sort(v.begin(), v.end());
                return v[v.size() / 2];
            };
            for (const bool rapid : {false, true})
                std::printf("       bench %s: click %.2f ms (pictures %.2f, cards %.2f, flights %.2f), window up after %.0f ms\n",
                            rapid ? "rapid (120 ms apart)" : "calm (700 ms apart) ", median(rapid, &Sample::click),
                            median(rapid, &Sample::pictures), median(rapid, &Sample::cards), median(rapid, &Sample::flights),
                            median(rapid, &Sample::ready));
            check(all_up && samples.size() == 16, "bench: every picked window came up");
            host.state_.settings.stage_manager = false;
            host.ApplyStageSettings();
            for (int i = 0; i < 60 && host.stage_.NeedsTick(); ++i) {
                pump(50);
                host.stage_.Tick(GetTickCount64());
            }
        }

        // An app that closes to the tray (QQ): closed while tucked away (minimised by 台前调度), it only hides its
        // minimised window; shown again from its tray icon it must come back up, not stay minimised out of reach.
        {
            spawn(L"StageTray", L"tray", 1);
            HWND tray = nullptr;
            for (int i = 0; i < 300 && !tray; ++i) {
                pump(20);
                tray = find(L"StageTray 1");
            }
            check(tray != nullptr, "tray: the tray app's window exists");
            host.state_.settings.stage_seats = 1;
            host.state_.settings.stage_manager = true;
            host.ApplyStageSettings();
            settle_ticks();
            const uint32_t tray_group = group_of(tray);
            if (tray && !sm.OnStage(tray_group) && tray_group) host.stage_.Pick(tray_group, GetTickCount64());
            settle_ticks();
            if (!sm.Strip().empty()) host.stage_.Pick(sm.Strip().front(), GetTickCount64());   // another app: the tray app is tucked away
            settle_ticks();
            check(tray && IsIconic(tray) && sm.Stashed(reinterpret_cast<stage::WinId>(tray)), "tray: tucked away (minimised)");
            host.stage_.CloseGroup(group_of(tray), GetTickCount64());   // its card's 关闭窗口: the app only hides it
            settle_ticks();
            check(tray && IsWindow(tray) && !IsWindowVisible(tray), "tray: closing only hid it, the app lives on");
            ShowWindow(tray, SW_SHOW);   // what its tray icon does
            settle_ticks();
            settle_ticks();
            check(tray && IsWindowVisible(tray) && !IsIconic(tray) && group_of(tray) && sm.OnStage(group_of(tray)),
                  "tray: shown again by its app, it comes back up on the stage");
            host.state_.settings.stage_manager = false;
            host.ApplyStageSettings();
            for (int i = 0; i < 60 && host.stage_.NeedsTick(); ++i) {
                pump(50);
                host.stage_.Tick(GetTickCount64());
            }
        }
        cleanup();
        std::printf("Stage on a private desktop: %d failures\n", failures);
        return failures ? 1 : 0;
    }

    static void Prepare(DesktopHostSession& host) {
        host.CancelGroupDrag(false);
        host.group_springs_.Clear();
        host.group_ghost_.Hide();
        host.group_hover_.Reset();
        host.state_ = {};
        host.state_.settings.organize_enabled = true;
        host.state_.settings.tiles_enabled = false;
        for (int i = 0; i < 3; ++i) {
            model::DesktopGroup group;
            group.id = "group-" + std::to_string(i); group.title = L"Fixture";
            group.x = 24 + i * 360; group.y = 80; group.cols = 3; group.visible_rows = 3;
            host.state_.groups.push_back(group);
            for (int j = 0; j < 7; ++j) {
                model::DesktopItem item;
                item.path = L"C:\\fixture\\" + std::to_wstring(i) + L"-" + std::to_wstring(j) + L".txt";
                item.name = std::to_wstring(j) + L".txt"; item.extension = L".txt";
                item.pinned_group_id = group.id; item.loose_pos = {1700, 900};
                host.state_.items.push_back(item);
            }
        }
        host.interaction_ = {};
        host.undo_.Clear(); host.test_saved_model_.clear();
        host.RefreshGroupViews();
    }
    static int Run() {
        int count = 0, failed = 0;
        auto check = [&](bool ok, const char* name) {
            ++count; failed += !ok; std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        };
        DesktopHostSession host({}, 0);
        auto send = [&](UINT msg, WPARAM wp = 0, LPARAM lp = 0) {
            bool handled = false; host.OnSurfaceMessage(nullptr, msg, wp, lp, handled);
        };
        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        const auto original = model::SerializeModelStateJson(host.state_);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(63, 98));
        check(!host.group_drag_session_.Active(), "group header movement below six DIP stays pending");
        send(WM_LBUTTONUP, 0, MAKELPARAM(63, 98));
        check(host.undo_.UndoDepth() == 0 && host.test_saved_model_.empty(), "header click creates no layout undo or save");
        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        const auto before = model::SerializeModelStateJson(host.state_);
        const auto* cached_members = host.group_views_[0].visible_item_indices.data();
        const auto cached_item_rect = model::GroupItemRect(host.group_views_[0], 0);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300));
        check(host.group_views_[0].visible_item_indices.data() == cached_members,
              "ordinary group movement reuses cached membership without regrouping");
        const auto moved_item_rect = model::GroupItemRect(host.group_views_[0], 0);
        check(moved_item_rect.x - cached_item_rect.x == host.state_.groups[0].x - 24 &&
              moved_item_rect.y - cached_item_rect.y == host.state_.groups[0].y - 80,
              "cached group movement translates shared item hit rectangles");
        check(host.group_drag_session_.Active(), "real mouse dispatch starts group drag after threshold");
        const auto once = model::SerializeModelStateJson(host.state_);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300));
        check(model::SerializeModelStateJson(host.state_) == once, "same cursor replays snapshot without cumulative collision drift");
        host.SaveModel();
        check(host.test_saved_model_ == before, "background SaveModel excludes group preview");
        send(WM_KEYDOWN, VK_ESCAPE);
        check(model::SerializeModelStateJson(host.state_) == before && !host.group_drag_session_.Pending(),
              "Escape restores original groups and clears transaction");
        check(!host.undo_.CanUndo(), "Escape adds no undo entry");
        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        const auto capture_before = model::SerializeModelStateJson(host.state_);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300)); send(WM_CAPTURECHANGED);
        check(model::SerializeModelStateJson(host.state_) == capture_before, "capture loss restores group preview");
        host.BeginGroupDrag(0, 60, 95, false);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300)); send(WM_CANCELMODE);
        check(model::SerializeModelStateJson(host.state_) == capture_before, "cancel mode restores group preview");
        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300));
        send(WM_LBUTTONUP, 0, MAKELPARAM(200, 300));
        check(host.undo_.UndoDepth() == 1 && !host.test_saved_model_.empty(), "group release creates exactly one undo and persists");
        check(host.undo_.Undo(host.state_) && host.state_.groups[0].x == 24, "group move undo restores origin");

        Prepare(host);
        pulse::desktop::interaction::GroupDragSession session;
        session.Begin(host.state_.groups, host.group_views_, 0, {60,95}, false, {0,0,1920,1080},
                      model::DesktopIconSize::Medium, {});
        session.Update(host.state_.groups, {440,95}, 1000);
        check(!session.MergeReady(1599) && session.MergeReady(1600), "merge requires complete 600ms dwell");
        session.Update(host.state_.groups, {700,600}, 1601);
        check(session.MergeTarget().empty() && !session.MergeReady(3000), "leaving target cancels merge dwell");
        session.Update(host.state_.groups, {440,95}, 3100);
        bool merged = false;
        check(session.Commit(host.state_.groups, 3700, merged) && merged &&
              model::TabMembers(host.state_.groups, "group-0").size() == 2, "dwell commit merges the intended two groups");
        host.RefreshGroupViews();
        check(host.CurrentGroupFrames().size() == 2, "inactive tab contributes no duplicate obstacle frame");
        const auto stack = model::TabMembers(host.state_.groups, "group-0");
        const int old_x = host.state_.groups[stack[0]].x;
        host.BeginGroupDrag(stack[0], old_x + 30, 95, false);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(old_x + 130, 400));
        check(host.state_.groups[stack[0]].x == host.state_.groups[stack[1]].x &&
              host.state_.groups[stack[0]].y == host.state_.groups[stack[1]].y, "stack drag moves every member together");
        send(WM_CAPTURECHANGED);
        check(host.state_.groups[stack[0]].x == old_x && host.state_.groups[stack[1]].x == old_x,
              "stack capture cancellation restores every member");

        Prepare(host);
        const auto approach_groups = host.state_.groups;
        host.BeginGroupDrag(0, 60, 95, false);
        bool fixed_during_approach = true;
        int first_displaced_cursor = -1;
        const auto approach_start = GetTickCount64() - 1400;
        for (int cursor = 72; cursor <= 432; cursor += 12) {
            host.UpdateGroupDrag(cursor, 95, approach_start + static_cast<uint64_t>(cursor - 60));
            for (size_t i = 1; i < approach_groups.size(); ++i) {
                if (host.state_.groups[i].x != approach_groups[i].x || host.state_.groups[i].y != approach_groups[i].y) {
                    fixed_during_approach = false;
                    if (first_displaced_cursor < 0) first_displaced_cursor = cursor;
                }
            }
        }
        std::printf("approach first_displaced_cursor=%d\n", first_displaced_cursor);
        check(fixed_during_approach, "incremental approach keeps every non-source group stationary before merge zone");
        host.UpdateGroupDrag(440, 95, approach_start + 500);
        send(WM_LBUTTONUP, 0, MAKELPARAM(440,95));
        check(model::TabMembers(host.state_.groups,"group-0").size() == 2 && host.undo_.UndoDepth() == 1,
              "incremental approach and dwell release merge once without chasing target");

        Prepare(host);
        const auto before_overlap=model::SerializeModelStateJson(host.state_);
        host.BeginGroupDrag(0,60,95,false);
        host.UpdateGroupDrag(300,95,1000);
        check(host.group_drag_session_.MergeTarget().empty()&&host.state_.groups[1].x==384&&
              model::ComputeGroupFrame(host.state_.groups[0]).intersects(model::ComputeGroupFrame(host.state_.groups[1])),
              "pre-zone overlap changes only source preview and has no collision side effects");
        send(WM_LBUTTONUP,0,MAKELPARAM(300,95));
        bool separated=true;
        for(size_t i=0;i<host.state_.groups.size();++i)
            for(size_t j=i+1;j<host.state_.groups.size();++j)
                separated=separated&&!model::ComputeGroupFrame(host.state_.groups[i]).intersects(model::ComputeGroupFrame(host.state_.groups[j]));
        check(separated&&host.undo_.UndoDepth()==1&&model::TabMembers(host.state_.groups,"group-0").size()==1,
              "ordinary release resolves preview overlap once without merging");
        check(host.undo_.Undo(host.state_)&&model::SerializeModelStateJson(host.state_)==before_overlap,
              "ordinary release undo restores source and all affected neighbors");
        Prepare(host);
        const auto before_cancel=model::SerializeModelStateJson(host.state_);
        host.BeginGroupDrag(0,60,95,false);
        for(int cursor=72;cursor<=432;cursor+=12)host.UpdateGroupDrag(cursor,95,1000+cursor);
        send(WM_CAPTURECHANGED);
        check(model::SerializeModelStateJson(host.state_)==before_cancel&&host.undo_.UndoDepth()==0,
              "capture cancellation restores whole incremental trajectory snapshot");
        Prepare(host);
        const auto before_resize=model::SerializeModelStateJson(host.state_);
        host.BeginGroupDrag(0,100,100,true);
        bool resize_neighbors_fixed=true;
        for(int delta=12;delta<=240;delta+=12) {
            host.UpdateGroupDrag(100+delta,100,1000+delta);
            resize_neighbors_fixed=resize_neighbors_fixed&&host.state_.groups[1].x==384&&host.state_.groups[1].y==80&&
                host.state_.groups[2].x==744&&host.state_.groups[2].y==80;
        }
        check(resize_neighbors_fixed&&host.state_.groups[0].cols>3,
              "incremental resize preview leaves every non-source group stationary");
        send(WM_CAPTURECHANGED);
        check(model::SerializeModelStateJson(host.state_)==before_resize&&host.undo_.UndoDepth()==0,
              "resize cancellation restores original geometry without undo");

        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        host.UpdateGroupDrag(440, 95, GetTickCount64() - 700);
        check(host.state_.groups[1].x == 384 && host.state_.groups[1].y == 80,
              "merge dwell does not push the target away from pointer");
        send(WM_LBUTTONUP, 0, MAKELPARAM(440,95));
        check(model::TabMembers(host.state_.groups,"group-0").size() == 2 && host.undo_.UndoDepth() == 1,
              "real release commits dwell merge with exactly one undo");
        check(host.undo_.Undo(host.state_) && model::TabMembers(host.state_.groups,"group-0").size() == 1,
              "merge undo restores independent groups");
        Prepare(host);
        model::MergeGroupTabs(host.state_.groups,"group-0","group-1"); host.RefreshGroupViews();
        host.BeginGroupDrag(0, 600, 250, true);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(690,330));
        check(host.state_.groups[0].cols == host.state_.groups[1].cols &&
              host.state_.groups[0].visible_rows == host.state_.groups[1].visible_rows && host.state_.groups[0].cols > 3,
              "stack resize updates all members from starting geometry");
        send(WM_LBUTTONUP,0,MAKELPARAM(690,330));
        check(host.undo_.UndoDepth()==1, "stack resize release adds one undo");
        Prepare(host);
        const auto resize_cell=model::IconCellMetrics(model::DesktopIconSize::Medium);
        session.Begin(host.state_.groups,host.group_views_,0,{100,100},true,{0,0,1920,1080},model::DesktopIconSize::Medium,{});
        session.Update(host.state_.groups,{100+resize_cell.x,100},1000);
        check(host.state_.groups[0].cols==4,"positive one-cell resize expands exactly one column");
        session.Update(host.state_.groups,{100-resize_cell.x,100},1100);
        check(host.state_.groups[0].cols==2,"negative one-cell resize shrinks exactly one column");
        session.Cancel(host.state_.groups);
        Prepare(host);
        for (int i=3;i<9;++i) {
            auto group=host.state_.groups[1]; group.id="group-"+std::to_string(i);
            host.state_.groups.push_back(group);
            model::MergeGroupTabs(host.state_.groups,group.id,"group-1");
        }
        model::MergeGroupTabs(host.state_.groups,"group-2","group-1");
        model::SelectGroupTab(host.state_.groups,"group-1"); host.RefreshGroupViews();
        const auto full=model::SerializeModelStateJson(host.state_);
        session.Begin(host.state_.groups,host.group_views_,0,{60,95},false,{0,0,1920,1080},model::DesktopIconSize::Medium,{});
        session.Update(host.state_.groups,{440,95},1000);
        check(!session.Commit(host.state_.groups,1600,merged) && !merged && model::SerializeModelStateJson(host.state_)==full,
              "over-limit merge rolls back atomically instead of moving source");

        Prepare(host);
        model::MergeGroupTabs(host.state_.groups, "group-0", "group-1"); host.RefreshGroupViews();
        const auto tab_layout = render::ComputeGroupTabLayout(host.group_views_[0]);
        const auto tab = std::find_if(tab_layout.tabs.begin(), tab_layout.tabs.end(), [](const auto& t) { return t.group_id == "group-1"; });
        if (tab != tab_layout.tabs.end()) {
            const int x = tab->rect.x + tab->rect.w / 2, y = tab->rect.y + tab->rect.h / 2;
            send(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x,y)); send(WM_LBUTTONUP, 0, MAKELPARAM(x,y));
        }
        check(tab != tab_layout.tabs.end() && host.state_.groups[1].tab_active && !host.state_.groups[0].tab_active,
              "actual tab click changes active member");
        check(host.undo_.UndoDepth() == 1 && !host.test_saved_model_.empty(), "tab switch is persisted once without drag undo");
        check(!host.FindItemCellRect(host.state_.items[0].path).has_value(), "inactive tab item has no loose or drag anchor");
        host.undo_.Clear(); host.test_saved_model_.clear();
        const auto inactive_layout=render::ComputeGroupTabLayout(host.group_views_[1]);
        const auto inactive_tab=std::find_if(inactive_layout.tabs.begin(),inactive_layout.tabs.end(),[](const auto& t){return t.group_id=="group-0";});
        if(inactive_tab!=inactive_layout.tabs.end()) {
            const int x=inactive_tab->rect.x+inactive_tab->rect.w/2,y=inactive_tab->rect.y+inactive_tab->rect.h/2;
            send(WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(x,y));
            send(WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(x,y+250));
            send(WM_LBUTTONUP,0,MAKELPARAM(x,y+250));
        }
        check(inactive_tab!=inactive_layout.tabs.end()&&host.undo_.UndoDepth()==1&&host.state_.groups[0].tab_active,
              "dragging inactive tab combines selection and movement in one undo");
        overlays::ContextMenuSpec spec; host.FillGroupContextMenuSpec(0, spec);
        check(spec.group_tabbed, "group menu detects tab stack");
        host.ExecuteContextMenuCommand("group-detach-tab", spec);
        check(model::TabMembers(host.state_.groups, "group-1").size() == 1 &&
              model::TabMembers(host.state_.groups, "group-0").size() == 1, "menu command detaches active group");

        for (int mode = 0; mode < 4; ++mode) {
            Prepare(host); overlays::ContextMenuSpec view_spec; host.FillGroupContextMenuSpec(0, view_spec);
            host.ExecuteContextMenuCommand("group-view:" + std::to_string(mode), view_spec);
            host.RefreshGroupViews();
            const auto& view = host.group_views_[0];
            bool hits = !view.visible_item_indices.empty();
            for (size_t i = 0; i < view.visible_item_indices.size(); ++i) {
                const auto rect = model::GroupItemRect(view, i);
                const auto hit = host.HitTestItem(rect.x + rect.w / 2, rect.y + rect.h / 2);
                hits = hits && !rect.empty() && hit && *hit == view.visible_item_indices[i];
            }
            check(hits, "every group view uses matching rendered item index for clicks");
            check(host.state_.groups[1].view_mode == model::GroupViewMode::Icons, "view change remains per group");
        }

        Prepare(host); host.state_.groups[0].collapsed = true; host.RefreshGroupViews();
        const auto collapsed = model::SerializeModelStateJson(host.state_);
        host.UpdateGroupHoverAt(60,95,true,1000); host.UpdateGroupHoverAt(60,95,true,1249);
        check(!host.group_views_[0].expanded, "hover waits 250ms before expansion");
        host.UpdateGroupHoverAt(60,95,true,1250);
        check(host.group_views_[0].temporarily_expanded && host.state_.groups[0].collapsed,
              "hover expands only runtime view, preserving collapsed setting");
        host.SaveModel(); check(host.test_saved_model_ == collapsed, "temporary expansion is absent from persisted state");
        const auto content = model::GroupItemRect(host.group_views_[0],0);
        host.UpdateGroupHoverAt(content.x+4,content.y+4,true,1500);
        check(host.group_views_[0].temporarily_expanded, "entering expanded content keeps group open");
        host.interaction_.dragging_items = true;
        host.UpdateGroupHoverAt(content.x+4,content.y+4,true,1550);
        check(host.group_views_[0].temporarily_expanded, "dragged file stays inside expanded group");
        host.interaction_.dragging_items = false;
        host.state_.groups[1].x=host.state_.groups[0].x; host.state_.groups[1].y=content.y;
        host.RefreshGroupViews();
        const auto top_item=model::GroupItemRect(host.group_views_[0],0);
        send(WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(top_item.x+8,top_item.y+8));
        check(host.pending_item_drag_&&!host.group_drag_session_.Pending()&&
              host.interaction_.focused_path==host.state_.items[host.group_views_[0].visible_item_indices[0]].path,
              "temporary content click wins over underlying group header");
        send(WM_CAPTURECHANGED);
        host.UpdateGroupHoverAt(1800,1000,false,1600); host.UpdateGroupHoverAt(1800,1000,false,1999);
        check(host.group_views_[0].temporarily_expanded, "leave grace retains expansion for 400ms");
        host.UpdateGroupHoverAt(1800,1000,false,2000);
        check(!host.group_views_[0].expanded && host.state_.groups[0].collapsed, "leave closes only transient expansion");
        pulse::desktop::interaction::GroupHoverSession hover;
        hover.Update("one",true,false,100); hover.Update("one",true,false,350);
        hover.Update({},false,true,1000); hover.Update({},false,true,3000);
        check(hover.Expanded() == "one", "menu hold preserves expanded group without pointer on surface");
        hover.Update({},false,false,3100); hover.Update({},false,false,3500);
        check(hover.Expanded().empty(), "closing menu starts delayed collapse");
        Prepare(host);
        host.pending_tile_idx_ = 9;
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(300,300));
        check(!host.pending_tile_idx_ && !host.tile_drag_session_.Active(), "stale pending tile index is cancelled before drag access");

        // Reference-aligned group drag ghost preview, calm non-pushing nearest free spot, and spring snap-back.
        Prepare(host);
        host.BeginGroupDrag(0, 60, 95, false);
        send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(207, 307));
        check(host.interaction_.dragging_group && host.interaction_.dragging_group_id == "group-0" &&
              !host.interaction_.drag_group_preview_rect.empty(),
              "group drag activates smooth translucent target ghost preview");
        const model::RectI predicted_ghost = host.interaction_.drag_group_preview_rect;
        const int release_x = host.state_.groups[0].x;
        const int release_y = host.state_.groups[0].y;
        send(WM_LBUTTONUP, 0, MAKELPARAM(207, 307));
        check(!host.interaction_.dragging_group &&
              host.state_.groups[0].x == predicted_ghost.x && host.state_.groups[0].y == predicted_ghost.y &&
              host.state_.groups[1].x == 384 && host.state_.groups[2].x == 744,
              "group release commits exact ghost target while keeping sibling groups stationary");
        check((release_x != predicted_ghost.x || release_y != predicted_ghost.y) &&
              !host.group_springs_.Empty() && host.interaction_.group_anim_positions.contains("group-0"),
              "off-grid group release launches SwiftUI spring snap-back animation");
        host.TickMotionAnimations(NowAnimMs() + 200.0);
        check(host.interaction_.group_anim_positions.contains("group-0"),
              "group spring snap-back animates smoothly mid-flight");
        host.TickMotionAnimations(NowAnimMs() + 800.0);
        check(host.group_springs_.Empty() && host.interaction_.group_anim_positions.empty(),
              "group spring snap-back settles cleanly to committed slot");

        // 查看: 整理 + 小组件 / 只显示小组件, and 显示小组件 on its own.
        Prepare(host);
        host.ExecuteContextMenuCommand("view-mode-widgets", {});
        check(!host.state_.settings.organize_enabled && host.state_.settings.tiles_enabled && !host.test_saved_model_.empty(),
              "只显示小组件 turns organizing off, shows widgets and persists");
        host.ExecuteContextMenuCommand("view-mode-organize", {});
        check(host.state_.settings.organize_enabled && host.state_.settings.tiles_enabled, "整理 + 小组件 brings groups back");
        host.ExecuteContextMenuCommand("toggle-tiles", {});
        check(host.state_.settings.organize_enabled && !host.state_.settings.tiles_enabled,
              "显示小组件 toggles widgets without touching organizing");

        // 新建分组: a free spot, the next free name, one undo; selected files move in; beside a group's 「+」.
        Prepare(host);
        const std::wstring new_title = l10n::Get(l10n::StringId::DesktopGroupNew);
        const std::string g1 = host.CreateNewGroupNear(1000, 600);
        const auto new_group = [&](const std::string& id) -> const model::DesktopGroup* {
            for (const auto& g : host.state_.groups) if (g.id == id) return &g;
            return nullptr;
        };
        const auto overlaps_other = [&](const std::string& id) {
            const auto* g = new_group(id);
            if (!g) return true;
            const auto f = model::ComputeGroupFrame(*g);
            for (const auto& o : host.state_.groups)
                if (o.id != id && model::ComputeGroupFrame(o).intersects(f)) return true;
            return false;
        };
        check(host.state_.groups.size() == 4 && new_group(g1) && new_group(g1)->title == new_title &&
              !overlaps_other(g1) && host.undo_.UndoDepth() == 1 && !host.test_saved_model_.empty(),
              "新建分组 adds one titled, non-overlapping group with one undo");
        const std::string g2 = host.CreateNewGroupNear(1000, 600);
        check(new_group(g2) && new_group(g2)->title == new_title + L" 2" && g2 != g1 && !overlaps_other(g2),
              "a second new group takes the next free name and its own spot");
        const std::wstring moved = host.state_.items[0].path;
        const std::string g3 = host.CreateNewGroupNear(1000, 600, {moved});
        check(host.state_.items[0].pinned_group_id == g3 && !host.state_.items[0].force_loose,
              "新建分组并移入 moves the selected file into the new group");
        {
            const auto keep = host.state_;
            // A fresh desktop with room right of the middle card (the test work area is 1280 wide).
            Prepare(host);
            host.state_.groups[2].y = 460; host.RefreshGroupViews();
            const auto f1 = model::ComputeGroupFrame(host.state_.groups[1]);
            const std::string g4 = host.CreateNewGroupNear(0, 0, {}, "group-1");
            const auto* n4 = new_group(g4);
            if (n4) std::printf("beside: card right=%d y=%d, new x=%d y=%d\n", f1.right(), f1.y, n4->x, n4->y);
            check(n4 && n4->x >= f1.right() && n4->x <= f1.right() + 2 * model::kSnapGridPx &&
                  n4->y == host.state_.groups[1].y && !overlaps_other(g4),
                  "the header 「+」 places the new group right beside its card");
            host.state_ = keep; host.RefreshGroupViews();
        }
        host.state_.settings.organize_enabled = false;
        const std::string g5 = host.CreateNewGroupNear(1000, 600);
        check(new_group(g5) && host.state_.settings.organize_enabled, "a new group switches 整理 back on so it is seen");
        check(host.undo_.Undo(host.state_) && !new_group(g5), "undo removes the new group");

        // 任意拖动: the slot under the pointer, an indexed drop, and reordering inside a group.
        Prepare(host);
        {
            const auto& view = host.group_views_[0];
            const auto r4 = model::GroupItemRect(view, 4);
            host.drop_insert_index_.reset(); host.interaction_.drop_insert_caret = {};
            host.UpdateItemDropSlot(0, r4.x + 2, r4.y + r4.h / 2);
            check(host.drop_insert_index_ && *host.drop_insert_index_ == 4 && !host.interaction_.drop_insert_caret.empty(),
                  "pointer at an icon's left edge targets the slot before it, with a caret");
        }
        const auto member_paths = [&](size_t gi) {
            std::vector<std::wstring> out;
            for (const size_t idx : host.group_views_[gi].member_item_indices) out.push_back(host.state_.items[idx].path);
            return out;
        };
        const auto before_drop = model::SerializeModelStateJson(host.state_);
        const std::wstring foreign = L"C:\\fixture\\1-0.txt";
        host.DropItemsIntoGroup("group-0", {foreign}, size_t{2});
        auto order = member_paths(0);
        check(order.size() == 8 && order[2] == foreign && host.state_.groups[0].sort_by == model::GroupSortBy::Manual &&
              host.undo_.UndoDepth() == 1, "a file dropped between icons lands exactly there and the group turns manual");
        host.DropItemsIntoGroup("group-0", {L"C:\\fixture\\0-6.txt"}, size_t{0});
        order = member_paths(0);
        check(order.size() == 8 && order[0] == L"C:\\fixture\\0-6.txt" && order[3] == foreign,
              "dragging inside the group reorders it");
        host.DropItemsIntoGroup("group-0", {L"C:\\fixture\\2-0.txt"}, std::nullopt);
        order = member_paths(0);
        check(order.size() == 9 && order.back() == L"C:\\fixture\\2-0.txt", "a plain drop on a manual group appends");
        check(host.undo_.Undo(host.state_) && host.undo_.Undo(host.state_) && host.undo_.Undo(host.state_) &&
              model::SerializeModelStateJson(host.state_) == before_drop, "each drop undoes on its own back to the start");

        // Holding a dragged file on 下一页 turns the page; leaving or ending the drag disarms it.
        Prepare(host);
        host.state_.groups[0].visible_rows = 1; host.RefreshGroupViews();
        const int pages = host.group_views_[0].page_count;
        host.interaction_.dragging_items = true;
        host.drag_flip_group_ = "group-0"; host.drag_flip_step_ = 1;
        host.FlipDragPage();
        const int p1 = host.group_views_[0].page_index;
        host.FlipDragPage(); host.FlipDragPage(); host.FlipDragPage();
        check(pages >= 3 && p1 == 1 && host.group_views_[0].page_index == pages - 1, "page flips forward and stops at the last page");
        host.drag_flip_step_ = -1; host.FlipDragPage();
        check(host.group_views_[0].page_index == pages - 2, "下一页 / 上一页 both flip");
        host.interaction_.dragging_items = false; host.FlipDragPage();
        check(host.drag_flip_group_.empty(), "flipping stops when the drag ends");
        host.drag_flip_group_ = "group-0"; host.drag_flip_step_ = 1;
        host.drop_insert_index_ = 3; host.interaction_.drop_insert_caret = {10, 10, 3, 40};
        host.pending_item_drag_ = true;
        send(WM_CAPTURECHANGED);
        check(host.drag_flip_group_.empty() && !host.drop_insert_index_ && host.interaction_.drop_insert_caret.empty(),
              "capture loss clears the caret, the slot and the page flip");

        // 锁定分组: a locked card ignores drags and resizes but still takes header clicks.
        Prepare(host);
        {
            overlays::ContextMenuSpec lspec{};
            host.FillGroupContextMenuSpec(0, lspec);
            check(!lspec.group_locked, "a group starts unlocked");
            host.ExecuteContextMenuCommand("toggle-lock", lspec);
            check(host.state_.groups[0].locked && !host.test_saved_model_.empty(), "锁定分组 locks the card and saves");
            host.FillGroupContextMenuSpec(0, lspec);
            check(lspec.group_locked, "the menu shows the lock as checked");
            const int x0 = host.state_.groups[0].x, y0 = host.state_.groups[0].y, c0 = host.state_.groups[0].cols;
            host.test_info_toasts_.clear();
            host.BeginGroupDrag(0, 60, 95, false);
            send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300));
            send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(260, 320));
            send(WM_LBUTTONUP, 0, MAKELPARAM(260, 320));
            check(host.state_.groups[0].x == x0 && host.state_.groups[0].y == y0 && !host.group_drag_session_.Pending() &&
                  host.undo_.UndoDepth() == 0, "a locked card does not move");
            check(host.test_info_toasts_.size() == 1, "dragging a locked card says once why it stays");
            host.BeginGroupDrag(0, 300, 300, true);
            check(!host.group_drag_session_.Pending() && host.state_.groups[0].cols == c0, "a locked card does not resize");
            host.ExecuteContextMenuCommand("group-cols:5", lspec);
            check(host.state_.groups[0].cols == c0, "nor change its width from the menu");
            host.ExecuteContextMenuCommand("toggle-lock", lspec);
            host.BeginGroupDrag(0, 60, 95, false);
            send(WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(200, 300));
            send(WM_LBUTTONUP, 0, MAKELPARAM(200, 300));
            check(!host.state_.groups[0].locked && (host.state_.groups[0].x != x0 || host.state_.groups[0].y != y0),
                  "unlocked, it moves again");
        }

        // Dock: files dropped on an app open with it; the wheel steps through an app's windows.
        {
            render::DockBarItem app;
            app.kind = render::DockBarItemKind::App; app.key = L"c:\\apps\\editor.exe";
            app.launch_path = L"C:\\Apps\\Editor.exe"; app.title = L"Editor"; app.pinned = true;
            render::DockBarItem link = app;
            link.key = L"ms-settings:"; link.launch_path = L"ms-settings:"; link.title = L"Settings";
            render::DockBarItem viewer = app;
            viewer.key = L"c:\\apps\\viewer.exe"; viewer.launch_path = L"C:\\Apps\\Viewer.exe";
            viewer.windows = {reinterpret_cast<HWND>(0x10), reinterpret_cast<HWND>(0x20), reinterpret_cast<HWND>(0x30)};
            const auto keep_items = host.live_data_.dock.items;
            host.live_data_.dock.items = {app, link, viewer};
            check(host.DockItemOpensFiles(app) && !host.DockItemOpensFiles(link) && host.DockItemOpensFiles(viewer),
                  "an exe or a running app takes files; a settings link does not");
            check(host.DockOpenWithLabel(app).find(L"Editor") != std::wstring::npos, "the drop pill names the app");
            check(host.IsAppLikePath(L"C:\\x\\Tool.EXE") && host.IsAppLikePath(L"C:\\x\\a.lnk") && !host.IsAppLikePath(L"C:\\x\\a.txt"),
                  "programs and shortcuts are pinned rather than opened");
            check(host.QuoteCommandArgument(L"C:\\a b\\x.txt") == L"\"C:\\a b\\x.txt\"" &&
                  host.QuoteCommandArgument(L"C:\\") == L"\"C:\\\\\"", "file arguments are quoted the way the app reads them");
            host.test_dock_activations_.clear();
            host.DropPathsOnDockApp(app.key, {L"C:\\d\\a b.txt", L"C:\\d\\c.md"});
            check(host.test_dock_activations_.size() == 1 &&
                  host.test_dock_activations_[0] == L"open-with:C:\\Apps\\Editor.exe|C:\\d\\a b.txt|C:\\d\\c.md",
                  "files dropped on a Dock app open with it");
            host.test_dock_activations_.clear();
            host.dock_wheel_key_.clear();
            for (int i = 0; i < 4; ++i) host.CycleDockAppWindows(2, -WHEEL_DELTA);
            check(host.test_dock_activations_ == std::vector<std::wstring>{L"cycle:0", L"cycle:1", L"cycle:2", L"cycle:0"},
                  "wheel down steps through the app's windows and wraps");
            host.CycleDockAppWindows(2, WHEEL_DELTA);
            check(host.test_dock_activations_.back() == L"cycle:2", "wheel up steps back");
            host.CycleDockAppWindows(2, -40); host.CycleDockAppWindows(2, -40);
            check(host.test_dock_activations_.size() == 5, "small touchpad steps add up first");
            host.CycleDockAppWindows(2, -40);
            check(host.test_dock_activations_.size() == 6 && host.test_dock_activations_.back() == L"cycle:0",
                  "a full notch of them moves one window");
            check(!host.CycleDockAppWindows(0, -WHEEL_DELTA), "an app with no windows leaves the wheel to the desktop");
            host.live_data_.dock.items = keep_items;
        }

        // 筛选: the keyword narrows a card without saving or undo; drops count among the shown icons.
        Prepare(host);
        {
            overlays::ContextMenuSpec fl_spec{};
            host.FillGroupContextMenuSpec(0, fl_spec);
            check(!fl_spec.group_filtered, "a group starts unfiltered");
            host.SetGroupFilter("group-0", L"3");
            check(host.group_views_[0].total_item_count == 1 && host.group_views_[0].unfiltered_item_count == 7 &&
                  host.group_views_[0].member_item_indices.size() == 7, "筛选 shows only matching names");
            check(host.undo_.UndoDepth() == 0 && host.test_saved_model_.empty(), "filtering neither saves nor adds undo");
            host.FillGroupContextMenuSpec(0, fl_spec);
            check(fl_spec.group_filtered, "the menu offers 清除筛选 while filtered");
            host.ExecuteContextMenuCommand("group-filter-clear", fl_spec);
            check(host.state_.groups[0].filter_text.empty() && host.group_views_[0].total_item_count == 7, "清除筛选 shows everything again");
            host.SetGroupFilter("group-0", L"5");
            const std::wstring fl_foreign = L"C:\\fixture\\1-0.txt";
            host.DropItemsIntoGroup("group-0", {fl_foreign}, size_t{0});
            const auto fl_order = member_paths(0);
            const auto fl_new = std::find(fl_order.begin(), fl_order.end(), fl_foreign);
            check(fl_new != fl_order.end() && fl_new + 1 != fl_order.end() && *(fl_new + 1) == L"C:\\fixture\\0-5.txt",
                  "a drop before the only shown icon lands before it in the full order");
            host.SetGroupFilter("group-0", {});
            host.state_.groups[1].collapsed = true; host.RefreshGroupViews();
            check(!host.group_views_[1].expanded, "a rolled-up card shows no icons");
            host.BeginGroupFilter("group-1");
            check(host.group_hover_.Expanded() == "group-1" && host.group_views_[1].temporarily_expanded &&
                  host.state_.groups[1].collapsed, "筛选 opens a rolled-up card for the search without unrolling it");
            host.group_hover_.Reset();
        }

        // 窗口预览: resting on a running app opens live previews; they stay while the pointer is on them.
        Prepare(host);
        {
            render::DockBarItem pv_app;
            pv_app.kind = render::DockBarItemKind::App; pv_app.key = L"c:\\apps\\editor.exe";
            pv_app.launch_path = L"C:\\Apps\\Editor.exe"; pv_app.title = L"Editor"; pv_app.pinned = true;
            render::DockBarItem pv_viewer = pv_app;
            pv_viewer.key = L"c:\\apps\\viewer.exe"; pv_viewer.running = true;
            pv_viewer.windows = {reinterpret_cast<HWND>(0x10), reinterpret_cast<HWND>(0x20), reinterpret_cast<HWND>(0x30)};
            pv_viewer.draw_cx = 640.0f; pv_viewer.draw_cy = 690.0f; pv_viewer.draw_size = 48.0f;
            const auto pv_keep = host.live_data_.dock.items;
            host.live_data_.dock.items = {pv_app, pv_viewer};
            host.state_.settings.dock_enabled = true;
            host.dock_preview_hover_.Reset();
            host.dock_bar_pointer_inside_ = true; host.dock_bar_reveal_ = 1.0f; host.dock_bar_hovered_idx_ = 1;
            host.test_pointer_over_preview_ = false;
            host.TickDockPreview(1000);
            host.TickDockPreview(1000 + overlays::DockPreviewHover::kEnterMs - 1);
            check(!host.dock_preview_.IsOpen(), "no preview the instant the pointer arrives");
            host.TickDockPreview(1000 + overlays::DockPreviewHover::kEnterMs);
            check(host.dock_preview_.IsOpenFor(pv_viewer.key) && host.dock_preview_.Windows().size() == 3 &&
                  host.dock_preview_.Layout().shown == 3, "resting on a running app previews each of its windows");
            const RECT pv_panel = host.dock_preview_.Layout().panel;
            const RECT pv_icon = host.BuildDockStackRequest(1).icon_screen;
            check(pv_panel.bottom <= pv_icon.top && pv_panel.left < (pv_icon.left + pv_icon.right) / 2 &&
                  pv_panel.right > (pv_icon.left + pv_icon.right) / 2, "the previews sit above the icon, centred on it");
            host.dock_bar_hovered_idx_ = -1; host.dock_bar_pointer_inside_ = false; host.test_pointer_over_preview_ = true;
            host.TickDockPreview(1500); host.TickDockPreview(2400);
            check(host.dock_preview_.IsOpen(), "moving onto the previews keeps them open");
            host.test_pointer_over_preview_ = false;
            host.TickDockPreview(2500);
            check(host.dock_preview_.IsOpen(), "leaving gives a moment of grace");
            host.TickDockPreview(2900);
            check(!host.dock_preview_.IsOpen(), "then the previews close");
            host.dock_bar_pointer_inside_ = true; host.dock_bar_hovered_idx_ = 1;
            host.TickDockPreview(3000); host.TickDockPreview(3500);
            check(host.dock_preview_.IsOpen(), "coming back opens them again");
            host.DismissDockPreview();
            host.TickDockPreview(3600); host.TickDockPreview(4600);
            check(!host.dock_preview_.IsOpen(), "a click on the icon closes them until the pointer leaves it");
            host.dock_bar_hovered_idx_ = 0; host.TickDockPreview(4700);
            host.dock_bar_hovered_idx_ = 1; host.TickDockPreview(4800); host.TickDockPreview(5300);
            check(host.dock_preview_.IsOpen(), "after leaving the icon it previews again");
            host.dock_bar_hovered_idx_ = 0; host.TickDockPreview(5400); host.TickDockPreview(5800);
            check(!host.dock_preview_.IsOpen(), "an app without windows has no preview");
            host.dock_bar_hovered_idx_ = 1; host.TickDockPreview(5900); host.TickDockPreview(6400);
            host.interaction_.dragging_items = true; host.TickDockPreview(6450);
            check(!host.dock_preview_.IsOpen(), "a drag closes the previews at once");
            host.interaction_.dragging_items = false;
            host.state_.settings.dock_window_preview = false;
            host.TickDockPreview(7000); host.TickDockPreview(8000);
            check(!host.dock_preview_.IsOpen(), "turned off in the Dock settings, there are no previews");
            host.state_.settings.dock_window_preview = true;
            // Layout: a side Dock puts them beside the icon; too many shrink, then the rest is left out.
            const RECT pv_work{0, 0, 1280, 720}, pv_side_icon{0, 300, 56, 356};
            const auto pv_side = overlays::LayoutDockWindowPreview({SIZE{1600, 900}, SIZE{800, 1200}}, pv_side_icon, pv_work, 1.0f, 1);
            check(pv_side.shown == 2 && pv_side.panel.left >= pv_side_icon.right && pv_side.cards[1].top > pv_side.cards[0].top,
                  "beside a left Dock the previews stack to the right of it");
            const RECT pv_t0 = pv_side.thumbs[0], pv_t1 = pv_side.thumbs[1];
            check((pv_t0.right - pv_t0.left) > (pv_t0.bottom - pv_t0.top) && (pv_t1.bottom - pv_t1.top) > (pv_t1.right - pv_t1.left),
                  "each thumbnail keeps its window's shape");
            const auto pv_many = overlays::LayoutDockWindowPreview(std::vector<SIZE>(12, SIZE{1600, 1000}), RECT{600, 670, 648, 718},
                                                                   pv_work, 1.0f, 0);
            check(pv_many.shown < 12 && pv_many.shown >= 4 && pv_many.panel.left >= 0 && pv_many.panel.right <= 1280,
                  "many windows shrink to fit the screen and the rest is left out");
            // A minimised window's card shows the frame the host captured before it went down, in its shape;
            // the host is asked only for minimised windows.
            {
                const HINSTANCE pv_inst = GetModuleHandleW(nullptr);
                HWND pv_min = CreateWindowExW(0, L"STATIC", L"pv-min", WS_OVERLAPPEDWINDOW, 0, 0, 400, 300,
                                              nullptr, nullptr, pv_inst, nullptr);
                HWND pv_live = CreateWindowExW(0, L"STATIC", L"pv-live", WS_OVERLAPPEDWINDOW, 0, 0, 400, 300,
                                               nullptr, nullptr, pv_inst, nullptr);
                ShowWindow(pv_min, SW_SHOWMINNOACTIVE);
                int pv_asked = 0;
                overlays::DockWindowPreview pv_box;
                overlays::DockWindowPreviewRequest pv_rq;
                pv_rq.key = L"pv";
                pv_rq.windows = {pv_min, pv_live};
                pv_rq.icon_screen = RECT{600, 670, 648, 718};
                pv_rq.work_screen = pv_work;
                pv_rq.headless = true;
                pv_rq.snapshot_fn = [&](HWND h, overlays::DockPreviewImage& out) {
                    ++pv_asked;
                    out.width = 300;
                    out.height = 200;
                    out.bgra.assign(300u * 200u, 0xFF336699u);
                    return h == pv_min;
                };
                const bool pv_ok = pv_box.Show(pv_rq);
                const RECT pv_t = pv_ok ? pv_box.Layout().thumbs[0] : RECT{};
                const float pv_aspect = static_cast<float>(pv_t.right - pv_t.left) /
                                        static_cast<float>(std::max<LONG>(1, pv_t.bottom - pv_t.top));
                check(pv_ok && IsIconic(pv_min) && pv_box.ShowsSnapshot(0) && !pv_box.ShowsSnapshot(1) && pv_asked == 1 &&
                          std::fabs(pv_aspect - 1.5f) < 0.08f,
                      "a minimised window's card shows the frame captured before it went down, in its shape");
                pv_box.Close();
                check(!pv_box.ShowsSnapshot(0), "closing the previews lets the captured frames go");
                DestroyWindow(pv_min);
                DestroyWindow(pv_live);
            }
            // 神奇效果 follows frameless app windows too (QQ, WeChat draw their own title bars), not tool windows.
            {
                const HINSTANCE gc_inst = GetModuleHandleW(nullptr);
                HWND gc_frameless = CreateWindowExW(0, L"STATIC", L"frameless", WS_POPUP | WS_MINIMIZEBOX, 0, 0, 300, 200,
                                                    nullptr, nullptr, gc_inst, nullptr);
                HWND gc_caption = CreateWindowExW(0, L"STATIC", L"caption", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200,
                                                  nullptr, nullptr, gc_inst, nullptr);
                HWND gc_tool = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"tool", WS_OVERLAPPEDWINDOW, 0, 0, 300, 200,
                                               nullptr, nullptr, gc_inst, nullptr);
                HWND gc_bare = CreateWindowExW(0, L"STATIC", L"bare", WS_POPUP, 0, 0, 300, 200, nullptr, nullptr, gc_inst, nullptr);
                check(host.IsGenieCandidateWindow(gc_frameless) && host.IsGenieCandidateWindow(gc_caption) &&
                          !host.IsGenieCandidateWindow(gc_tool) && !host.IsGenieCandidateWindow(gc_bare),
                      "神奇效果 takes captioned and frameless app windows, never tool windows or bare popups");
                DestroyWindow(gc_frameless);
                DestroyWindow(gc_caption);
                DestroyWindow(gc_tool);
                DestroyWindow(gc_bare);
            }
            host.dock_preview_.Close();
            host.dock_preview_hover_.Reset();
            host.dock_bar_pointer_inside_ = false; host.dock_bar_hovered_idx_ = -1;
            host.live_data_.dock.items = pv_keep;
        }

        // 弹簧文件夹: a file drag resting on a Dock folder opens it; a subfolder held under the drag opens in
        // turn; the drop lands in the folder under the pointer.
        Prepare(host);
        {
            const std::filesystem::path sp_tmp = std::filesystem::current_path();
            const std::filesystem::path sp_dir = sp_tmp / (L"pulse_spring_" + std::to_wstring(GetCurrentProcessId()));
            std::error_code sp_ec;
            std::filesystem::remove_all(sp_dir, sp_ec);
            std::filesystem::create_directories(sp_dir / L"Sub", sp_ec);
            { std::ofstream(sp_dir / L"a.txt") << "x"; }
            const std::wstring sp_src = (sp_tmp / L"pulse_spring_src.txt").wstring();
            render::DockBarItem sp_folder;
            sp_folder.kind = render::DockBarItemKind::Folder; sp_folder.key = L"special:downloads";
            sp_folder.launch_path = sp_dir.wstring(); sp_folder.title = L"下载";
            sp_folder.draw_cx = 700.0f; sp_folder.draw_cy = 690.0f; sp_folder.draw_size = 48.0f;
            render::DockBarItem sp_apps = sp_folder;
            sp_apps.key = L"special:apps"; sp_apps.launch_path.clear();
            const auto sp_keep = host.live_data_.dock.items;
            host.live_data_.dock.items = {sp_folder, sp_apps};
            check(host.DockItemTakesFilesAsFolder(sp_folder) && !host.DockItemTakesFilesAsFolder(sp_apps),
                  "a Dock folder takes dropped files; the 应用程序 stack does not");
            host.ArmSpringLoad(sp_folder.key);
            host.TickSpringLoad(GetTickCount64());
            check(!host.dock_stack_.IsOpen(), "the folder does not spring open at once");
            host.TickSpringLoad(GetTickCount64() + 1000);
            check(host.dock_stack_.IsOpenFor(sp_folder.key) && host.dock_stack_.IsSpringLoaded(), "resting on it opens its stack");
            const int sp_sub = host.dock_stack_.EntryIndexByName(L"Sub");
            const POINT sp_sub_pt = host.dock_stack_.EntryCenterDip(sp_sub);
            const ULONGLONG sp_t0 = 50000;
            const DWORD sp_eff = host.dock_stack_.SimulateDragOver({sp_src}, static_cast<float>(sp_sub_pt.x),
                                                                   static_cast<float>(sp_sub_pt.y), 0, sp_t0);
            check(sp_sub >= 0 && sp_eff == DROPEFFECT_MOVE, "over a subfolder on the same drive the drop is a move");
            host.dock_stack_.SimulateSpringTick(sp_t0 + 300);
            check(_wcsicmp(host.dock_stack_.CurrentFolder().c_str(), sp_dir.wstring().c_str()) == 0, "not yet inside");
            host.dock_stack_.SimulateSpringTick(sp_t0 + 700);
            check(_wcsicmp(host.dock_stack_.CurrentFolder().c_str(), (sp_dir / L"Sub").wstring().c_str()) == 0,
                  "holding the drag on a subfolder opens it inside the stack");
            host.test_dock_activations_.clear();
            const POINT sp_any{40, 80};
            host.dock_stack_.SimulateDrop({sp_src}, static_cast<float>(sp_any.x), static_cast<float>(sp_any.y), 0);
            check(host.test_dock_activations_.size() == 1 &&
                  host.test_dock_activations_[0] == L"spring-move:" + (sp_dir / L"Sub").wstring() + L"|" + sp_src &&
                  !host.dock_stack_.IsOpen(), "the drop lands in the open subfolder and the stack closes");
            host.OpenSpringLoadedStack(0);
            const int sp_file = host.dock_stack_.EntryIndexByName(L"a.txt");
            const POINT sp_file_pt = host.dock_stack_.EntryCenterDip(sp_file);
            host.test_dock_activations_.clear();
            host.dock_stack_.SimulateDrop({sp_src}, static_cast<float>(sp_file_pt.x), static_cast<float>(sp_file_pt.y), MK_CONTROL);
            check(sp_file >= 0 && host.test_dock_activations_.size() == 1 &&
                  host.test_dock_activations_[0] == L"spring-copy:" + sp_dir.wstring() + L"|" + sp_src,
                  "Ctrl copies, and a drop on a file goes into the folder shown");
            using overlays::DockStackDropEffect;
            check(DockStackDropEffect({L"C:\\d\\a.txt"}, L"C:\\d", 0) == DROPEFFECT_NONE &&
                  DockStackDropEffect({L"C:\\d\\sub"}, L"C:\\d\\sub\\deeper", 0) == DROPEFFECT_NONE &&
                  DockStackDropEffect({L"C:\\d\\a.txt"}, L"D:\\e", 0) == DROPEFFECT_COPY &&
                  DockStackDropEffect({L"C:\\d\\a.txt"}, L"D:\\e", MK_SHIFT) == DROPEFFECT_MOVE &&
                  DockStackDropEffect({L"C:\\d\\a.txt"}, L"c:/E/", 0) == DROPEFFECT_MOVE &&
                  DockStackDropEffect({L"C:\\d\\a.txt"}, L"C:\\", MK_CONTROL) == DROPEFFECT_COPY &&
                  DockStackDropEffect({L"C:\\d\\a.txt"}, L"", 0) == DROPEFFECT_NONE,
                  "move on the same drive, copy across drives, never into the same folder or itself");
            host.dock_stack_.Close(false);

            // A running app springs its window forward instead (drop into a chat); one that is not
            // running does not spring at all.
            render::DockBarItem sp_chat;
            sp_chat.kind = render::DockBarItemKind::App;
            sp_chat.key = L"demo:chat";
            sp_chat.launch_path = L"C:\\Demo\\Chat.exe";
            sp_chat.title = L"聊天";
            sp_chat.running = true;
            sp_chat.windows = {reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234))};
            sp_chat.draw_cx = 760.0f; sp_chat.draw_cy = 690.0f; sp_chat.draw_size = 48.0f;
            render::DockBarItem sp_idle = sp_chat;
            sp_idle.key = L"demo:idle";
            sp_idle.running = false;
            sp_idle.windows.clear();
            host.live_data_.dock.items = {sp_chat, sp_idle};
            check(host.DockItemSpringsWindow(sp_chat) && !host.DockItemSpringsWindow(sp_idle),
                  "a running app springs its window; one that is not running does not");
            host.test_dock_activations_.clear();
            host.ArmSpringLoad(sp_chat.key);
            host.TickSpringLoad(GetTickCount64());
            const bool chat_waits = host.test_dock_activations_.empty();
            host.TickSpringLoad(GetTickCount64() + 1000);
            check(chat_waits && host.test_dock_activations_.size() == 1 &&
                      host.test_dock_activations_[0] == L"act:C:\\Demo\\Chat.exe" && !host.dock_stack_.IsOpen(),
                  "resting a file drag on a running app brings its window forward after a moment");
            host.live_data_.dock.items = sp_keep;
            std::filesystem::remove_all(sp_dir, sp_ec);
        }

        // 布局快照: save, list, restore as one undo, the daily snapshot, and nothing outside the folder.
        Prepare(host);
        {
            const std::filesystem::path dir = std::filesystem::current_path() /
                (L"group_host_snapshots_" + std::to_wstring(GetCurrentProcessId()));
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            host.snapshot_dir_override_ = dir.wstring();
            host.state_.groups[1].locked = true;
            check(host.SaveLayoutSnapshot(false), "保存当前布局 writes a snapshot");
            const auto files = host.ListLayoutSnapshots();
            const auto name = files.empty() ? std::nullopt : model::ParseLayoutSnapshotFileName(files[0]);
            check(files.size() == 1 && name && !name->automatic, "the snapshot is listed by its time");
            check(host.LayoutSnapshotMenuEntries().size() == 1, "the desktop menu lists it");
            host.state_.groups[1].locked = false;
            host.state_.groups.pop_back();
            host.state_.items[0].pinned_group_id = "group-1";
            host.undo_.Clear();
            const bool restored = !files.empty() && host.RestoreLayoutSnapshot(files[0]);
            check(restored && host.state_.groups.size() == 3 && host.state_.groups[1].locked &&
                  host.state_.items[0].pinned_group_id == "group-0", "restoring puts the groups and file places back");
            check(host.undo_.UndoDepth() == 1 && host.undo_.Undo(host.state_) && host.state_.groups.size() == 2,
                  "the restore undoes in one step");
            check(!host.RestoreLayoutSnapshot(L"..\\layout_state.json"), "only snapshot names are restored");
            host.MaybeTakeDailyLayoutSnapshot();
            check(host.ListLayoutSnapshots().size() == 2, "the first start of the day takes a daily snapshot");
            host.MaybeTakeDailyLayoutSnapshot();
            check(host.ListLayoutSnapshots().size() == 2, "and only one a day");
            std::filesystem::remove_all(dir, ec);
            host.snapshot_dir_override_.clear();
        }

        std::printf("Group host interaction: %d cases, %d failures\n", count, failed);
        return failed ? 1 : 0;
    }
};
}
// A fixture app for RunStage: `count` top-level windows titled "<app> <n>" (kind app), one window covering
// the primary monitor (full), an always-on-top one (topmost), or one that closes to the tray (tray: WM_CLOSE only
// hides it, the process lives on, as QQ does). Quits after 180 s.
static LRESULT CALLBACK TrayFixtureProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) {
        ShowWindow(h, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static int StageFixture(const char* app, const char* kind, int count) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::string k(kind);
    WNDCLASSW wc{};
    wc.lpfnWndProc = k == "tray" ? TrayFixtureProc : DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseStageFixture";
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    RegisterClassW(&wc);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    for (int i = 1; i <= std::max(1, count); ++i) {
        const std::wstring title = std::wstring(app, app + std::strlen(app)) + L" " + std::to_wstring(i);
        if (k == "full") {
            const RECT r = mi.rcMonitor;
            CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_POPUP | WS_VISIBLE, r.left, r.top, r.right - r.left,
                            r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        } else {
            CreateWindowExW(k == "topmost" ? WS_EX_TOPMOST : 0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                            mi.rcWork.left + 520 + i * 60, mi.rcWork.top + 120 + i * 40, 640, 420, nullptr, nullptr, wc.hInstance, nullptr);
        }
    }
    const ULONGLONG end = GetTickCount64() + 180000;   // the whole stage scenario (benchmark and tray steps included)
    while (GetTickCount64() < end) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    }
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout,nullptr,_IONBF,0);
    if (argc == 5 && std::string_view(argv[1]) == "--stage-fixture") return StageFixture(argv[2], argv[3], std::atoi(argv[4]));
    if (argc == 2 && std::string_view(argv[1]) == "--edge-cover-fixture") {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        const auto r = mi.rcMonitor;
        auto create = [&](const wchar_t* title) {
            return CreateWindowExW(WS_EX_TOPMOST, L"STATIC", title, WS_POPUP | WS_VISIBLE,
                r.left, r.top, r.right-r.left, r.bottom-r.top, nullptr, nullptr, nullptr, nullptr);
        };
        HWND behind = create(L"Pulse covered desktop fixture");
        HWND cover = create(L"Pulse fullscreen fixture");
        const auto deadline = GetTickCount64() + 90000;
        while (IsWindow(cover) && GetTickCount64() < deadline) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        }
        if (IsWindow(cover)) DestroyWindow(cover);
        if (behind) DestroyWindow(behind);
        return 0;
    }
    const bool front = argc == 2 && std::string_view(argv[1]) == "--dock-front";
    const bool power = argc == 2 && std::string_view(argv[1]) == "--dock-power";
    const bool stage = argc == 2 && std::string_view(argv[1]) == "--stage";
    const bool stage_edge = argc == 2 && std::string_view(argv[1]) == "--stage-edge";
    const bool drives = (argc == 2 || argc == 3) && std::string_view(argv[1]) == "--drive-sync";
    const bool flow_work = argc == 2 && std::string_view(argv[1]) == "--flow-work-area";
    if (front || power || stage || stage_edge || drives || flow_work || (argc == 2 && std::string_view(argv[1]) == "--fullscreen-dock")) {
        // Never switch input desktops or move the user's actual cursor.
        const auto name = (front ? L"PulseDockFrontTest-" : power ? L"PulseDockPowerTest-" : stage ? L"PulseStageTest-" : L"PulseEdgeDockTest-") +
                          std::to_wstring(GetCurrentProcessId());
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        HDESK original = GetThreadDesktop(GetCurrentThreadId());
        HDESK isolated = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!isolated || !SetThreadDesktop(isolated)) return 2;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int result = front ? DesktopGroupHostTestPeer::RunDockFront()
                         : power ? DesktopGroupHostTestPeer::RunDockPower()
                         : flow_work ? DesktopGroupHostTestPeer::RunFlowWorkArea()
                         : drives ? DesktopGroupHostTestPeer::RunDriveSync(argc == 3 ? argv[2] : nullptr)
                         : stage_edge ? DesktopGroupHostTestPeer::RunStageEdge()
                         : stage ? DesktopGroupHostTestPeer::RunStage()
                                 : DesktopGroupHostTestPeer::RunFullscreenDock();
        CoUninitialize();
        SetThreadDesktop(original);
        CloseDesktop(isolated);
        return result;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const int result = argc == 2 && std::string_view(argv[1]) == "--ai-visibility"
        ? DesktopGroupHostTestPeer::RunAiVisibility()
        : DesktopGroupHostTestPeer::Run();
    CoUninitialize();
    return result;
}

