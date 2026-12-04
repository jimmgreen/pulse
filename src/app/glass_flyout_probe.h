#pragma once

// Isolated production-window regression probe, included only in app test builds.
static int RunGlassHistoryFocusTest(AppState& s, const wchar_t* output) {
    std::ofstream log{std::filesystem::path(output)};
    s.appPrefs.persist = false;
    s.appPrefs.window_effect = L"liquid-glass";
    s.appPrefs.window_glass.rate = 0;
    s.appPrefs.window_glass.menus = true;
    const auto background = std::filesystem::path(output).parent_path() / L"underlay.bmp";
    if (std::filesystem::is_regular_file(background)) s.appPrefs.background_image = background.wstring();
    ShowAddressSearch(s);
    const HWND edit = s.hwndAddressEdit;
    if (!s.addressSearching || !IsWindow(edit)) return 1;
    SetWindowTextW(edit, L"glass");
    SendMessageW(edit, EM_SETSEL, 5, 5);
    s.addressLiveDue = s.addressHistoryDue = 0;
    Render(s);
    struct Check {
        AppState* s;
        HWND edit;
        int stage = 0, ticks = 0;
        bool open = false, typed = false, restored = false, optical[6]{};
        RECT bounds[6]{}, owner{};
        bool tracked[6]{}, source[6]{}, owner_pixels[6]{};
    };
    Check probe{&s, edit};
    static Check* current = nullptr;
    current = &probe;
    for (probe.stage = 0; probe.stage < 6; ++probe.stage) {
        probe.ticks = 0;
        const UINT_PTR timer = SetTimer(nullptr, 0, 80, [](HWND, UINT, UINT_PTR id, DWORD) {
            auto& t = *current;
            auto& state = *t.s;
            HWND popup = nullptr;
            EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM arg) -> BOOL {
                wchar_t title[32]{};
                if (IsWindowVisible(w) && GetWindowTextW(w, title, 32) && !wcscmp(title, L"PulseMenu"))
                    *reinterpret_cast<HWND*>(arg) = w;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&popup));
            const bool visible = popup && state.menu && state.menu->IsOpen();
            if (popup) GetWindowRect(popup, &t.bounds[t.stage]);
            GetClientRect(state.hwnd, &t.owner);
            MapWindowPoints(state.hwnd, nullptr, reinterpret_cast<POINT*>(&t.owner), 2);
            t.tracked[t.stage] = state.compositor.TrackingFlyoutFrames();
            t.source[t.stage] = state.compositor.FrameCopy() != nullptr;
            t.owner_pixels[t.stage] = state.renderer.HasFlyoutBackdropPixels();
            t.optical[t.stage] = visible && state.menu->HasSampledMaterialInk() &&
                state.compositor.TrackingFlyoutFrames() && state.compositor.FrameCopy();
            if (!t.optical[t.stage] && ++t.ticks < 20) return;
            KillTimer(nullptr, id);
            if (!t.stage) {
                t.open = visible && state.searchHistoryOpen && GetFocus() == t.edit && IsWindowVisible(t.edit);
                if (t.open) {
                    SendMessageW(t.edit, WM_CHAR, L'x', 0);
                    wchar_t text[32]{};
                    GetWindowTextW(t.edit, text, 32);
                    t.typed = !wcscmp(text, L"glassx") && GetFocus() == t.edit;
                    state.addressLiveDue = state.addressHistoryDue = 0;
                }
            }
            if (state.menu) state.menu->Dismiss();
        });
        if (!timer) break;
        if (probe.stage == 0) ShowAddressSearchHistory(s);
        else if (probe.stage == 1) ShowAddressSearchScope(s);
        else if (probe.stage == 2) ShowSearchOptions(s);
        else {
            POINT at{static_cast<LONG>(s.compositor.Width() / 3), 110};
            ClientToScreen(s.hwnd, &at);
            if (probe.stage == 3) {
                wchar_t text[32]{};
                GetWindowTextW(edit, text, 32);
                probe.restored = !s.searchHistoryOpen && s.addressSearching && IsWindowVisible(edit) &&
                    GetFocus() == edit && !wcscmp(text, L"glassx");
                HideAddressEditor(s, false);
                // Keep every Shell query on a real file in the isolated profile.
                auto* tab = ActiveTab(s);
                tab->current_path = background.parent_path().wstring();
                auto listing = std::make_shared<std::vector<fs::DirEntry>>(1);
                listing->front().name = background.filename().wstring();
                tab->SetSnapshot(listing);
                tab->SelectOnly(0);
                ShowItemContextMenu(s, at);
            } else if (probe.stage == 4) ShowBackgroundContextMenu(s, at);
            else ShowStatusBarMenu(s, at);
        }
        KillTimer(nullptr, timer);
        s.addressLiveDue = s.addressHistoryDue = 0;
    }
    current = nullptr;
    const bool restored = probe.restored && (!s.menu || !s.menu->IsOpen()) && !s.compositor.TrackingFlyoutFrames();
    log << "real glass search editor and history popup visible with edit focus=" << probe.open
        << "\ncontinuous typing while popup visible=" << probe.typed
        << "\ndraft and focus retained after dismissal=" << restored << "\n";
    log << "history used optical glass=" << probe.optical[0] << "\n"
        << "scope used optical glass=" << probe.optical[1] << "\n"
        << "options used optical glass=" << probe.optical[2] << "\n";
    log << "file context menu used optical glass=" << probe.optical[3] << "\n"
        << "background context menu used optical glass=" << probe.optical[4] << "\n"
        << "status context menu used optical glass=" << probe.optical[5] << "\n";
    // Paint the same production tooltip over exactly the same client scene.
    // The runner compares the two captured tooltip rectangles for a material change.
    for (int i = 0; i != 6; ++i) {
        const auto& r = probe.bounds[i];
        log << "menu " << i << ": bounds " << r.left << "," << r.top << "," << r.right << "," << r.bottom
            << "; tracking/frame/opaque " << probe.tracked[i] << "/" << probe.source[i] << "/" << probe.owner_pixels[i] << "\n";
    }
    log << "owner client: " << probe.owner.left << "," << probe.owner.top << "," << probe.owner.right << "," << probe.owner.bottom << "\n";
    // These snapshots are deliberately taken after EndDraw but BEFORE Present; never read the last menu's rotated frame.
    const bool copied_frames = ui::Compositor::FrameCopyEnabled();
    ui::Compositor::SetFrameCopyEnabled(false);
    ActiveTab(s)->ClearSelection();
    auto vm = BuildVm(s, false);
    vm.tooltip_text = L"Glass tooltip";
    vm.tooltip_x = 240; vm.tooltip_y = 220;
    const auto theme = ui::MakeTheme(s.darkMode, s.accentColor);
    const auto rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()));
    const auto dest = background.parent_path();
    bool captured = true;
    const auto capture_pair = [&](const wchar_t* name) {
        for (int mode = 0; mode != 2; ++mode) {
            vm.window_glass.menus = mode != 0;
            for (int i = 0; i < 3; ++i) {
                auto* dc = s.compositor.Dc();
                dc->BeginDraw();
                static thread_local std::vector<D2D1_RECT_F> plates;
                plates.clear();
                if (i == 2 && GetEnvironmentVariableW(L"PULSE_TEST_GLASS_COVERAGE", nullptr, 0))
                    ui::flyout_probe::painted = [](const D2D1_RECT_F& r) { plates.push_back(r); };
                s.renderer.Render(vm, rect, theme);
                if (i == 0 && !wcsncmp(name, L"ai-", 3)) Sleep(400);
                if (wcscmp(name, L"hover-card") == 0) {
                    ui::HoverPreviewView hover;
                    hover.visible = hover.metadata_only = true;
                    hover.path = background.wstring(); hover.name = L"underlay.bmp";
                    hover.anchor = D2D1::RectF(320,180,640,212);
                    hover.pointer = D2D1::Point2F(380,200);
                    s.renderer.DrawHoverPreview(hover, rect, theme, false);
                }
                if (!wcscmp(name, L"notification") || !wcsncmp(name, L"snack-", 6))
                    s.notification_toast.Draw(s.compositor, theme, s.scale, false,
                        [&](const D2D1_RECT_F& r, float radius, ui::Theme& ink, float opacity) {
                            const bool ok = s.renderer.DrawInFrameFlyout(r, radius, ink, opacity);
                            if (i == 2) log << "notification: mode " << mode << " allowed " << vm.window_glass.menus
                                << " owner pixels " << s.renderer.HasFlyoutBackdropPixels() << " rect " << r.left << "," << r.top
                                << "," << r.right << "," << r.bottom << " opacity " << opacity << " drew " << ok << "\n";
                            return ok;
                        });
                ui::flyout_probe::painted = nullptr;
                if (i == 2) for (const auto& r : plates) {
                    log << "plate " << std::filesystem::path(name).string() << " " << mode << " "
                        << r.left << " " << r.top << " " << r.right << " " << r.bottom << "\n";
                }
                captured = SUCCEEDED(dc->EndDraw()) && captured;
            }
            const auto file = std::wstring(name) + (mode ? L"-glass.png" : L"-control.png");
            captured = s.compositor.SaveSnapshot((dest / file).c_str()) && captured;
        }
    };
    capture_pair(L"tooltip");
    vm.tooltip_text.clear();
    vm.status.history_open = true;
    capture_pair(L"undo-history");
    vm.status.history_open = false;
    vm.address_editing = true;
    vm.address_searching = false;
    vm.address_suggestions.push_back({L"Example", L"C:\\Example", L"Folder", true});
    capture_pair(L"address-suggestion");
    vm.address_editing = false;
    vm.address_suggestions.clear();
    vm.filter_tag_anchor = D2D1::RectF(100,110,360,140);
    vm.filter_tag_suggestions.push_back({L"Sample", D2D1::ColorF(0x6BA4EA), 3});
    capture_pair(L"tag-suggestion");
    vm.filter_tag_suggestions.clear();
    vm.change_popover.visible = true;
    vm.change_popover.x = 200; vm.change_popover.y = 200;
    vm.change_popover.summary = L"Example";
    capture_pair(L"change-summary");
    vm.change_popover.visible = false;
    ui::TabMruData mru;
    mru.title = L"Recent tabs"; mru.rows = {{L"Docs",L"Example"}, {L"Notes",L"Example"}};
    s.renderer.TabMru().Show(std::move(mru), rect, s.scale);
    Sleep(300);
    capture_pair(L"tab-switcher");
    s.renderer.TabMru().Hide();
    ui::WindowSwitcherData switches;
    switches.cards.resize(2); switches.cards[0].name = L"Docs"; switches.cards[1].name = L"Notes";
    s.renderer.WindowSwitcher().Show(std::move(switches), rect, s.scale);
    Sleep(300);
    capture_pair(L"window-switcher");
    s.renderer.WindowSwitcher().Hide();
    ui::GroupWheelData wheel;
    wheel.options.resize(2); wheel.options[0].name = L"Name"; wheel.options[1].name = L"Date";
    s.renderer.GroupWheelPicker().Open(std::move(wheel), D2D1::RectF(400,160,580,206), rect, s.scale, false);
    capture_pair(L"group-wheel");
    s.renderer.GroupWheelPicker().Close();
    ActiveTab(s)->SelectOnly(0);
    vm = BuildVm(s, false);
    capture_pair(L"selection-actions");
    ActiveTab(s)->ClearSelection();
    vm = BuildVm(s, false);
    capture_pair(L"hover-card");
    s.notification_toast.Show(s.hwnd, L"Files moved", L"Action completed");
    Sleep(350);
    capture_pair(L"notification");
    if (GetEnvironmentVariableW(L"PULSE_TEST_GLASS_COVERAGE", nullptr, 0)) {
        vm = BuildVm(s, false);
        vm.tooltip_text.clear();
        vm.layout_controls.visible = vm.layout_controls.compact = vm.layout_controls.tray_open = true;
        vm.layout_controls.pane_names = {L"Left pane", L"Right pane"};
        vm.layout_controls.pane_paths = {L"Folder A", L"Folder B"};
        vm.layout_controls.pane_previews = {{L"Notes.txt"}, {L"Report.txt"}};
        capture_pair(L"pane-tray");
        vm.layout_controls.tray_open = false;
        vm.layout_controls.peek_index = 1;
        capture_pair(L"pane-peek");
        vm.layout_controls.peek_index = -1;
        vm.layout_controls.preview_preset = 1;
        vm.layout_controls.preview_names = {L"Left pane", L"Right pane"};
        capture_pair(L"layout-capsules");
        vm.layout_controls.preview_preset = -1;
        const auto old_chrome = s.renderer.UiChrome();
        auto chrome = old_chrome;
        chrome.sidebar_mode = 1;
        s.renderer.SetUiChrome(chrome);
        s.renderer.SetSidebarPeek(true);
        capture_pair(L"sidebar-peek");
        s.renderer.SetSidebarPeek(false);
        s.renderer.SetUiChrome(old_chrome);
        vm.tray_deck.hidden = vm.tray_deck.hide_empty = false;
        vm.tray_deck.cmp_shown = true;
        vm.tray_deck.compare.name[0] = L"Before"; vm.tray_deck.compare.name[1] = L"After";
        capture_pair(L"tray-compare");
        vm.tray_deck.cmp_shown = false;
        vm.status.hidden_items &= ~ui::kStatusHideAi;
        vm.status.ai_state = ui::StatusAiState::Done;
        vm.status.ai_text = L"Completed";
        vm.ai_panel.peek.on = true;
        vm.ai_panel.peek.title = L"Completed";
        vm.ai_panel.peek.text = L"Two files were organized.";
        capture_pair(L"ai-peek");
        vm.ai_panel.peek.on = false;
        vm.status.ai_state = ui::StatusAiState::Hidden;
        s.renderer.AiPanel().SetState(true, ui::AiPanelMode::Floating, false);
        capture_pair(L"ai-floating");
        vm.ai_panel.menu_open = true;
        capture_pair(L"ai-effort");
        vm.ai_panel.menu_open = false;
        s.renderer.AiPanel().SetState(false, ui::AiPanelMode::Floating, false);
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Tab, L"First notification", L"Stack", {});
        Sleep(500);
        capture_pair(L"snack-front");
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo, L"Next notification", L"Stack", {});
        Sleep(500);
        capture_pair(L"snack-stack");
    }
    ui::Compositor::SetFrameCopyEnabled(copied_frames);
    log << "in-frame tooltip pair captured=" << captured << "\n";
    return probe.open && probe.typed && restored && captured &&
        std::all_of(std::begin(probe.optical), std::end(probe.optical), [](bool drawn){ return drawn; }) ? 0 : 1;
}
