// Real HWND regression on a private Windows desktop. Never switch desktops, move the mouse,
// enable icon takeover. Feed deterministic cursor samples to the host translation unit only;
// WindowFromPoint, activation, drawing, window creation and z-order are the real Win32 APIs.
#include <windows.h>
namespace {
POINT qa_cursor{};
BOOL WINAPI SampleQaCursor(LPPOINT pt) { *pt = qa_cursor; return TRUE; }
}
#define GetCursorPos SampleQaCursor
#define main DesktopPluginEntryForHoverLayerTest
#include "host/host_main.cpp"
#undef main
#undef GetCursorPos

namespace {
bool Above(HWND front, HWND back) {
    if (!front || !back || front == back || !IsWindowVisible(front) || !IsWindowVisible(back)) return false;
    for (HWND h = GetWindow(back, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
        if (h == front) return true;
    return false;
}
POINT Center(RECT r) { return {(r.left + r.right) / 2, (r.top + r.bottom) / 2}; }

struct DesktopPreviewHostTestPeer {
    static int Run() {
        int failures = 0;
        const auto check = [&](bool ok, const char* msg) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", msg); failures += !ok;
        };
        for (int style = 0; style != 4; ++style) {
            render::LiquidDockBarState bar;
            model::BeautifySettings cfg;
            cfg.dock_enabled = true;
            cfg.dock_position = static_cast<uint8_t>(style == 3 ? 0 : style);
            cfg.dock_style = static_cast<uint8_t>(style == 3);
            cfg.dock_system_area = true;
            bar.BuildDemoSystemSnapshot(true, false);
            for (int i = 0; i < 73; ++i) {
                render::DockBarItem it{};
                it.key = L"test:" + std::to_wstring(i);
                it.pinned = true;
                bar.items.push_back(std::move(it));
            }
            const model::RectI work{-540, 20, 540, 480};
            auto layout = [&] { bar.ComputeGeometry(work, cfg, -1, 0, 0); };
            layout();
            bool valid = bar.HasAppOverflow() && bar.effective_base_icon >= 30.0f && !bar.ScrollApps(-1);
            std::vector<bool> reached(bar.items.size());
            for (int page = 0; page < bar.app_page_count && page <= 73; ++page) {
                layout();
                const auto& r = bar.app_next_rect;
                const float x = (r.left + r.right) * 0.5f, y = (r.top + r.bottom) * 0.5f;
                valid &= bar.app_page == page && bar.HitTestAppScroll(x, y) == 1 && bar.HitTestItem(x, y) < 0;
                for (size_t i = 0; i < bar.items.size(); ++i) {
                    const auto& it = bar.items[i];
                    if (it.draw_size <= 0) continue;
                    reached[i] = true;
                    const float half = it.draw_size * 0.5f;
                    valid &= it.draw_size >= 30 && it.draw_cx - half >= work.x && it.draw_cx + half <= work.right() &&
                             it.draw_cy - half >= work.y && it.draw_cy + half <= work.bottom() &&
                             bar.HitTestItem(it.draw_cx, it.draw_cy) == static_cast<int>(i);
                }
                if (!bar.ScrollApps(1)) break;
            }
            valid &= !bar.ScrollApps(1) && bar.ScrollApps(-1) && bar.items.size() == 73 &&
                     std::find(reached.begin(), reached.end(), false) == reached.end();
            check(valid, style == 3 ? "crowded flow bar reaches all 73 apps with bounded, clickable targets"
                                    : "crowded Dock pages keep every app reachable without changing indices");
            if (style == 3) {
                bar.ScrollApps(-100);
                layout();
                std::vector<render::LiquidDockBarState::FlowPill> pills(6);
                for (auto& pill : pills) pill.title = L"Very long window title for narrow monitor";
                pills.back().title = L"+10";
                pills.back().overflow = 10;
                bar.OpenFlowPills(bar.items.front().key, pills, 0);
                layout();
                valid = bar.flow_pills_above && bar.flow_pills_clip.top >= work.y &&
                        bar.flow_pills_clip.right <= work.right() && bar.flow_pills_clip.bottom <= bar.pill_rect.top;
                for (size_t i = 0; i < bar.flow_pills.size(); ++i) {
                    const auto& r = bar.flow_pills[i].rect;
                    const float x = (r.left + r.right) * 0.5f, y = (r.top + r.bottom) * 0.5f;
                    valid &= r.right - r.left >= 32 && r.left >= work.x && r.right <= work.right() &&
                             bar.HitTestBar(x, y, false) && bar.HitTestFlowPill(x, y) == static_cast<int>(i) &&
                             bar.HitTestItem(x, y) == -1;
                }
                check(valid && bar.flow_pills.size() == 6 && bar.flow_pills.back().overflow == 10,
                      "six long window capsules including +10 stay clickable above a narrow flow bar");
                bar.items.resize(3);
                bar.ComputeGeometry({0, 0, 1920, 1080}, cfg, -1, 0, 0);
                check(!bar.HasAppOverflow() && !bar.flow_pills_above && bar.flow_pills_clip.top > bar.pill_rect.top &&
                      bar.flow_pills_clip.right < bar.sys_capsule_rect.left,
                      "wide flow bar uses the original inline row and keeps system controls separate");
                const size_t slots = bar.sys_slots.size();
                size_t reached_slots = 0;
                const model::RectI compact{0, 0, 300, 480};
                bar.CloseFlowPills();
                bool fits = true;
                do {
                    bar.ComputeGeometry(compact, cfg, -1, 0, 0);
                    for (const auto& s : bar.sys_slots) {
                        const float x = (s.rect.left + s.rect.right) * 0.5f;
                        const float y = (s.rect.top + s.rect.bottom) * 0.5f;
                        fits &= s.rect.left >= bar.app_prev_rect.right && s.rect.right <= bar.app_next_rect.left &&
                                bar.HitTestSysSlot(x, y) == &s;
                        ++reached_slots;
                    }
                } while (bar.ScrollApps(1));
                check(fits && slots > 0 && reached_slots == slots,
                      "on a very short edge paging still reaches every system control");
            }
        }
        DesktopHostSession host({}, 0);
        mount::MountHostCallbacks callbacks{};
        callbacks.on_message = [&](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, bool& handled) -> LRESULT {
            if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE)
                return host.OnSurfaceMessage(hwnd, msg, wp, lp, handled);
            handled = false; return 0;
        };
        if (FindWindowW(L"Progman", nullptr) || FindWindowW(L"WorkerW", nullptr)) return 4;
        if (!host.mount_.Mount(false, L"NUL", std::move(callbacks))) return 5;
        HWND dock = host.mount_.Hwnd();
        host.state_.settings.dock_enabled = true;
        host.state_.settings.dock_window_preview = true;
        // Same non-headless initialization as DesktopHostSession::Run, without joining the live desktop.
        host.interaction_.external_dock_name_tip = !host::IsHeadlessTestMode();
        host.dock_bar_reveal_ = 1.0f;
        host.interaction_.dock_bar_reveal = 1.0f;
        render::DockBarItem item{};
        item.kind = render::DockBarItemKind::App;
        item.key = L"qa:foreground"; item.title = L"Editor"; item.pinned = true;
        host.live_data_.dock.items = {item};
        const auto tick = static_cast<double>(GetTickCount64());
        host.live_data_.dock.ComputeGeometry(host.PrimaryWorkAreaClient(), host.state_.settings,
                                            -1.0f, 0.0f, tick, nullptr, 0.016f, 1.0f);
        const auto geo = host.BuildDockStackRequest(0);
        const POINT icon = Center(geo.icon_screen);
        const auto dpi = host.mount_.CurrentDpi();
        POINT lp_icon = host.mount_.ScreenPxToClientDip(icon);
        std::printf("[INFO] icon=(%ld,%ld)-(%ld,%ld) dip=(%ld,%ld) dpi=%u\n", geo.icon_screen.left,
            geo.icon_screen.top, geo.icon_screen.right, geo.icon_screen.bottom, lp_icon.x, lp_icon.y, dpi);
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"PulseDockLayerQAApp";
        if (!RegisterClassW(&wc)) return 6;
        HWND app = CreateWindowExW(0, wc.lpszClassName, L"QA editor", WS_OVERLAPPEDWINDOW, 0, 0,
            900, 600, nullptr, nullptr, wc.hInstance, nullptr);
        if (!app) return 7;
        const int top = geo.icon_screen.top - 400;
        SetWindowPos(app, HWND_TOP, icon.x - 420, top, 840, geo.icon_screen.top - top, SWP_SHOWWINDOW);
        SetActiveWindow(app); SetFocus(app);
        const auto focus_intact = [&] { return GetActiveWindow() == app && GetFocus() == app; };
        check(Above(app, dock) && focus_intact(), "regular app above desktop Dock owns local active window and focus");
        check(WindowFromPoint(icon) == dock, "icon is exposed and receives pointer hit before hover");
        const auto move_icon = [&] {
            POINT pt = icon; ScreenToClient(dock, &pt);
            SendMessageW(dock, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y));
        };
        qa_cursor = icon; move_icon();
        host.TickMotionAnimations(tick + 16);
        check(host.dock_bar_hovered_idx_ == 0 && host.interaction_.dock_bar_tooltip_alpha > 0.01f,
              "real mouse dispatch and animation select the icon and request its label");
        HWND tip = FindWindowW(L"PulseDesktopDockNameTip", nullptr);
        RECT tr{}; GetWindowRect(tip, &tr);
        POINT p = Center(tr);
        RECT ar{}; GetWindowRect(app, &ar);
        check(tip && PtInRect(&ar, p) && Above(tip, app), "visible label above overlapping app");
        const auto ex_tip = GetWindowLongPtrW(tip, GWL_EXSTYLE);
        check(tip && (ex_tip & WS_EX_NOACTIVATE) && WindowFromPoint(p) == app && focus_intact(),
              "label passes actual point hit to app and leaves focus there");
        {
            namespace trace = overlays::dock_trace;
            trace::Counters counts{};
            auto* previous = trace::active;
            trace::active = &counts;
            const auto calls = [&](trace::Stage stage) { return counts[static_cast<size_t>(stage)].calls; };
            const auto hits = [&] { return calls(trace::Stage::Hit); };
            const auto initial = host.interaction_.dock_bar_tooltip_alpha;
            for (int i = 0; i < 80; ++i) move_icon();
            std::printf("[TIP] repeated=80 queries=%u uploads=%u\n", hits(), calls(trace::Stage::Upload));
            check(hits() == 0 && calls(trace::Stage::Upload) == 0 && IsWindowVisible(tip),
                  "identical pointer messages do not re-query or upload an unchanged visible label");
            counts = {};
            host.interaction_.dock_bar_tooltip_alpha = 0;
            move_icon();
            check(!IsWindowVisible(tip) && hits() == 0, "invisible label fades out without a window lookup");
            host.interaction_.dock_bar_tooltip_alpha = initial;
            move_icon();
            check(IsWindowVisible(tip) && hits() == 1, "redisplaying a hidden label requires a fresh window hit");
            counts = {};
            qa_cursor.x += 1;
            move_icon();
            check(hits() == 1, "changed screen coordinates revalidate even within the same icon");
            qa_cursor = icon;
            move_icon();
            counts = {};
            host.live_data_.dock.items[0].title = L"Renamed editor";
            move_icon();
            check(IsWindowVisible(tip) && hits() == 1 && calls(trace::Stage::Upload) == 1,
                  "renaming an icon under a stationary pointer refreshes the label");
            host.live_data_.dock.items[0].title = item.title;
            move_icon();
            SetWindowPos(app, HWND_TOP, ar.left, ar.top, ar.right - ar.left, icon.y + 64 - ar.top, SWP_NOACTIVATE);
            check(WindowFromPoint(icon) == app, "foreground window can cover the stationary pointer");
            host.SyncDockNameTip();
            check(!IsWindowVisible(tip) && focus_intact(), "visibility refresh hides an unchanged but occluded tip");
            move_icon();
            check(!IsWindowVisible(tip), "late move cannot resurrect a covered tip");
            SetWindowPos(app, HWND_TOP, ar.left, ar.top, ar.right - ar.left, ar.bottom - ar.top, SWP_NOACTIVATE);
            move_icon();
            check(IsWindowVisible(tip) && focus_intact() && WindowFromPoint(icon) == dock,
                  "uncovering restores the label without activation");
            trace::active = previous;
        }
        host.live_data_.dock.items[0].running = true;
        host.live_data_.dock.items[0].windows = {app};
        const ULONGLONG start = GetTickCount64();
        host.TickDockPreview(start); host.TickDockPreview(start + 500);
        host.TickMotionAnimations(tick + 40);
        HWND pv = host.dock_preview_.Hwnd();
        const RECT panel = host.dock_preview_.Layout().panel;
        POINT card = Center(panel);
        check(pv && IsWindowVisible(pv) && Above(pv, app) && PtInRect(&ar, card) && WindowFromPoint(card) == pv,
              "hover opens a real clickable preview above overlapping app");
        check(focus_intact(), "preview keeps app active and focused");
        check(!IsWindowVisible(tip), "preview replaces the icon label rather than stacking both");
        const RECT live_icon = host.BuildDockStackRequest(0).icon_screen;
        const POINT bridge{(live_icon.left + live_icon.right) / 2, (panel.bottom + live_icon.top) / 2};
        std::printf("[INFO] panel=(%ld,%ld)-(%ld,%ld) icon_top=%ld gap_point=(%ld,%ld)\n",
            panel.left, panel.top, panel.right, panel.bottom, live_icon.top, bridge.x, bridge.y);
        const bool gap = pv && bridge.y >= panel.bottom && bridge.y < live_icon.top;
        check(gap && WindowFromPoint(bridge) == app, "gap does not take mouse input from the app");
        qa_cursor = bridge;
        SendMessageW(dock, WM_MOUSELEAVE, 0, 0);
        host.TickDockPreview(start + 550); host.TickDockPreview(start + 1100);
        check(gap && host.dock_preview_.IsOpen() && IsWindowVisible(pv),
              "slow crossing keeps the actual preview HWND after original leave timeout");
        qa_cursor = POINT{ar.left + 10, ar.top + 10};
        host.TickDockPreview(start + 1200); host.TickDockPreview(start + 1600);
        check(!host.dock_preview_.IsOpen(), "ordinary point away from icon and preview closes the actual preview HWND");
        for (int i = 1; i <= 25; ++i) host.TickMotionAnimations(tick + 100 + i * 50);
        check(!IsWindowVisible(pv) && !IsWindowVisible(tip) && Above(app, dock) && focus_intact() &&
              WindowFromPoint(card) == app, "dismissal restores app hit with no visible hover layer or focus change");

        // The last two windows deliberately have identical titles, both beyond the old 12-window cap.
        overlays::DockWindowPreviewRequest rq;
        rq.key = item.key;
        rq.icon_screen = geo.icon_screen;
        rq.work_screen = geo.work_screen;
        rq.scale = geo.scale;
        rq.windows.push_back(app);
        for (int i = 1; i < 15; ++i) {
            const std::wstring caption = i >= 13 ? L"文档 Plan" : L"Editor " + std::to_wstring(i);
            HWND w = CreateWindowExW(0, wc.lpszClassName, caption.c_str(), WS_OVERLAPPEDWINDOW, 0, 0,
                                     320, 180, nullptr, nullptr, wc.hInstance, nullptr);
            if (!w) return 8;
            ShowWindow(w, SW_SHOWNOACTIVATE);
            rq.windows.push_back(w);
        }
        auto& preview = host.dock_preview_;
        HWND chosen = nullptr, closed = nullptr;
        preview.SetActivateHandler([&](HWND w) { chosen = w; });
        preview.SetCloseHandler([&](HWND w) { closed = w; });
        const auto click = [&](HWND target, POINT point) {
            const auto lp = MAKELPARAM(point.x, point.y);
            SendMessageW(target, WM_LBUTTONDOWN, MK_LBUTTON, lp);
            SendMessageW(target, WM_LBUTTONUP, 0, lp);
        };
        const auto click_screen = [&](RECT rect) {
            POINT point = Center(rect);
            ScreenToClient(pv, &point);
            click(pv, point);
        };
        const auto& cards = preview.Layout();
        check(preview.Show(rq) && preview.Windows() == rq.windows && !preview.IsPickerOpen() && focus_intact() &&
              cards.shown > 0 && cards.shown < 15 && !IsRectEmpty(&cards.all_windows) &&
              cards.cards.back().bottom < cards.all_windows.top && cards.all_windows.bottom <= cards.panel.bottom,
              "15-window hover has an explicit all-windows row and still leaves focus in the application");
        RedrawWindow(pv, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        click_screen(cards.all_windows);
        HWND edit = FindWindowExW(pv, nullptr, L"EDIT", nullptr);
        HWND list = FindWindowExW(pv, nullptr, L"LISTBOX", nullptr);
        const auto count = [&] { return SendMessageW(list, LB_GETCOUNT, 0, 0); };
        check(preview.IsPickerOpen() && edit && list && IsWindowVisible(edit) && GetFocus() == edit &&
              count() == 15 && !(GetWindowLongPtrW(pv, GWL_EXSTYLE) & WS_EX_NOACTIVATE),
              "clicking through focuses the native search edit with all 15 windows available");
        RedrawWindow(pv, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        host.TickDockPreview(start + 2500);
        host.TickDockPreview(start + 4000);
        check(preview.IsPickerOpen(), "moving away does not dismiss a deliberately opened picker");
        SetWindowTextW(edit, L"missing-unique");
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        check(count() == 0 && preview.IsPickerOpen() && !chosen, "an empty search cannot activate a stale selection");
        SetWindowTextW(edit, L"文档 PLAN");
        SendMessageW(edit, WM_KEYDOWN, VK_DOWN, 0);
        check(count() == 2 && SendMessageW(list, LB_GETCURSEL, 0, 0) == 1 && GetFocus() == edit,
              "Unicode title filtering is case insensitive and navigation keeps typing focus");
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        check(chosen == rq.windows[14] && !preview.IsOpen() && !closed,
              "Enter selects the exact 15th HWND even when the two results share a title");
        chosen = nullptr;
        rq.dark = false;
        check(preview.ShowPicker(rq) && count() == 15 && GetWindowTextLengthW(edit) == 0,
              "direct picker opening clears the old query and selection");
        SendMessageW(edit, WM_KEYDOWN, VK_NEXT, 0);
        SendMessageW(edit, WM_KEYDOWN, VK_NEXT, 0);
        check(SendMessageW(list, LB_GETCURSEL, 0, 0) == 14 && SendMessageW(list, LB_GETTOPINDEX, 0, 0) > 0,
              "Page Down reaches windows beyond the visible list");
        SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 0);
        check(!preview.IsOpen() && !preview.IsPickerOpen() && !chosen && !closed,
              "Escape cancels without activating or closing any source");
        preview.ShowPicker(rq);
        SetWindowTextW(edit, L"Plan");
        RECT row{};
        SendMessageW(list, LB_GETITEMRECT, 1, reinterpret_cast<LPARAM>(&row));
        click(list, Center(row));
        check(!preview.IsOpen() && chosen == rq.windows[14], "a mouse click selects the filtered HWND");
        chosen = nullptr;
        preview.ShowPicker(rq);
        SetWindowTextW(edit, L"Plan");
        SendMessageW(edit, WM_KEYDOWN, VK_DOWN, 0);
        DestroyWindow(rq.windows.back());
        rq.windows.pop_back();
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        check(preview.IsPickerOpen() && count() == 1 && !chosen && preview.Windows() == rq.windows,
              "a result closed during selection is discarded without activating a different window");
        SetActiveWindow(app);
        SetFocus(app);
        check(!preview.IsOpen() && !chosen, "focus loss dismisses the picker");
        preview.Show(rq);
        if (!cards.closes.empty()) click_screen(cards.closes.front());
        check(closed == app && preview.Windows().size() == 13 && preview.Windows().back() == rq.windows.back() &&
              !IsRectEmpty(&cards.all_windows) && (GetWindowLongPtrW(pv, GWL_EXSTYLE) & WS_EX_NOACTIVATE) &&
              focus_intact(), "closing a card retains overflow windows and subsequent hovers remain nonactivating");
        preview.Close();
        for (size_t i = 1; i < rq.windows.size(); ++i) DestroyWindow(rq.windows[i]);
        DestroyWindow(app);

        // A second display inside the private surface. Use the real layered
        // window, renderer, input callbacks and timers without changing monitors.
        const auto surface = host.mount_.SurfaceBoundsDip();
        host.state_.monitors = {{L"private", surface, surface, dpi, true}};
        const auto a = host.mount_.ClientDipToScreenPx({32, 32});
        const auto b = host.mount_.ClientDipToScreenPx({672, 512});
        const RECT secondary{a.x, a.y, b.x, b.y};
        host.dock_displays_ = {{L"first", L"", {}, {}, true}, {L"other", L"", secondary, secondary, false}};
        const auto work_area = host.DisplayWorkAreaClient(1);
        check(work_area.w == 640 && work_area.h == 480,
              "private monitor maps physical pixels to a 640 by 480 DIP work area");
        host.state_.settings.dock_display_mode = live::kDockDisplayAll;
        host.state_.settings.dock_system_area = false;
        host.desktop_layer_top_ = dock;
        double now = NowAnimMs();
        host.desktop_layer_due_ = now + 30000;
        if (!host.renderer_.InitializeForHwnd(nullptr, 960, 720, true, false)) return 9;
        host.renderer_.Backdrop().SetUseVectorIconsOnly(true);
        for (const bool flow : {false, true}) {
            host.state_.settings.dock_style = flow ? 1 : 0;
            auto& primary = host.live_data_.dock;
            primary = {};
            for (int i = 0; i < 73; ++i) {
                auto it = item;
                it.key += std::to_wstring(i);
                primary.items.push_back(std::move(it));
            }
            qa_cursor = {a.x, a.y};
            host.SyncScreenDocks(now);
            if (host.screen_docks_.size() != 1 || !host.screen_docks_.front()->win.Window()) {
                const DWORD err = GetLastError();
                std::printf("[FAIL] secondary overlay setup flow=%d requested=%d windows=%zu error=%lu\n",
                            flow, host.WantScreenDocks(), host.screen_docks_.size(), err);
                if (!host.screen_docks_.empty()) {
                    auto& screen = *host.screen_docks_.front();
                    const auto rect = screen.m.window_px;
                    const auto viewport = host.DisplayWorkAreaClient(1);
                    std::printf("[INFO] layout=%zu frames=%u bounds=%ld,%ld,%ld,%ld work=%d,%d,%d,%d\n",
                        screen.layout.items.size(), screen.m.frames, rect.left, rect.top, rect.right, rect.bottom,
                        viewport.x, viewport.y, viewport.w, viewport.h);
                }
                return 10;
            }
            auto& sd = *host.screen_docks_.front();
            auto& bar = sd.layout;
            HWND layer = sd.win.Window();
            auto pointer = [&](POINT pos, bool click) {
                qa_cursor = pos;
                ScreenToClient(layer, &pos);
                const LPARAM xy = MAKELPARAM(pos.x, pos.y);
                SendMessageW(layer, WM_MOUSEMOVE, 0, xy);
                if (click) {
                    SendMessageW(layer, WM_LBUTTONDOWN, MK_LBUTTON, xy);
                    SendMessageW(layer, WM_LBUTTONUP, 0, xy);
                }
            };
            auto step = [&] { now += 16; host.FrameScreenDocks(now); };
            auto settle = [&] {
                for (int i = 0; host.screen_clock_armed_ && i < 90; ++i) step();
            };
            const auto arrow = bar.app_next_rect;
            const auto next = host.mount_.ClientDipToScreenPx({
                static_cast<LONG>((arrow.left + arrow.right) / 2), static_cast<LONG>((arrow.top + arrow.bottom) / 2)});
            check(bar.HasAppOverflow() && PtInRect(&sd.m.window_px, next),
                  "real secondary overlay contains its next-page arrow");
            pointer(next, true);
            check(host.screen_clock_armed_ && sd.m.page_dirty && bar.app_page == 1 && primary.app_page == 0,
                  "secondary arrow wakes the overlay and advances only its own page");
            step();
            const auto visible = std::find_if(bar.items.begin(), bar.items.end(),
                                              [](const auto& it) { return it.draw_size > 0; });
            if (visible == bar.items.end()) return 11;
            const int index = static_cast<int>(visible - bar.items.begin());
            pointer(host.mount_.ClientDipToScreenPx({static_cast<LONG>(visible->draw_cx),
                                                       static_cast<LONG>(visible->draw_cy)}), false);
            settle();
            check(index > 0 && sd.m.hovered == index && sd.m.tip_alpha == 1.f && !host.screen_clock_armed_,
                  "secondary app finishes its hover and disarms the fast timer");
            const auto hovered_x = bar.items[static_cast<size_t>(index)].draw_cx;
            const auto painted = sd.m.frames;
            step();
            check(sd.m.frames == painted, "a late timer does not repaint a resting secondary overlay");
            now = sd.next_draw + 1;
            host.SyncScreenDocks(now);
            check(bar.app_page == 1 && sd.m.hovered == index && sd.m.tip_alpha == 1.f &&
                  !host.screen_clock_armed_ && index > 0 && static_cast<size_t>(index) < bar.items.size() &&
                  bar.items[static_cast<size_t>(index)].draw_cx == hovered_x &&
                  (!flow || !bar.HasActiveFlowMotion(now)),
                  "clock and badge refresh preserves page, label and icon position without restarting hover motion");
            qa_cursor = {a.x, a.y};
            SendMessageW(layer, WM_MOUSELEAVE, 0, 0);
            check(host.screen_clock_armed_, "leaving a sleeping secondary overlay wakes the fade");
            settle();
            check(!host.screen_clock_armed_ && !sd.m.inside && sd.m.presence == 0.f && sd.m.tip_index == -1,
                  "secondary pointer exit rests with no stale label");
            pointer(next, false);
            check(host.screen_clock_armed_, "pointer movement wakes a rested screen without waiting for slow sync");
            host.state_.settings.dock_enabled = false;
            host.SyncScreenDocks(now);
            check(host.screen_docks_.empty() && !IsWindow(layer) && !host.screen_clock_armed_,
                  "disabling the Dock destroys its secondary HWND and armed timer");
            host.state_.settings.dock_enabled = true;
        }
        return failures ? 1 : 0;
    }
};
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    const auto name = L"PulseDockLayerQA-" + std::to_wstring(GetCurrentProcessId());
    const auto desk = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desk || !SetThreadDesktop(desk)) { std::printf("private desktop error=%lu\n", GetLastError()); return 2; }
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 3;
    const int result = DesktopPreviewHostTestPeer::Run();
    CoUninitialize();
    SetThreadDesktop(original); CloseDesktop(desk);
    return result;
}
