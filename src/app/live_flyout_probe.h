#pragma once

// Only included by the isolated test dispatcher. The fixture is a different
// process on the same private desktop; never capture the user's active screen.
namespace pulse::ui {
struct LiveFlyoutReadback {
    static bool Native(const FluentMenu& menu) {
        return menu.native_acrylic_active_ && menu.surf_.native.Ready();
    }
    static bool Save(FluentMenu& menu, const std::filesystem::path& path) {
        const auto& b = menu.surf_;
        if (!IsWindowVisible(menu.hwnd_) || !b.bits || b.w <= 0 || b.h <= 0) return false;
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(&b.w), sizeof(b.w));
        f.write(reinterpret_cast<const char*>(&b.h), sizeof(b.h));
        f.write(static_cast<const char*>(b.bits), static_cast<std::streamsize>(b.w) * b.h * 4);
        return static_cast<bool>(f);
    }
};
}

static int RunLiveFlyoutProbe(AppState& s, const wchar_t* output) {
    if (!s.isolatedTest) return 2;
    wchar_t desktop[128]{}, nonce[96]{};
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), nullptr) ||
        std::wstring_view(desktop).find(L"PulseGlassLive_") != 0 ||
        !GetEnvironmentVariableW(L"PULSE_TEST_LIVE_FLYOUT", nonce, ARRAYSIZE(nonce))) return 3;
    const HWND fixture = FindWindowW(L"PulseMovingGlassFixture", nonce);
    DWORD pid = 0;
    if (!fixture || !GetWindowThreadProcessId(fixture, &pid) || pid == GetCurrentProcessId()) return 4;
    const auto dir = std::filesystem::path(output).parent_path();
    std::ofstream log(output);
    s.appPrefs.persist = false;
    s.appPrefs.window_effect = L"liquid-glass";
    using Settings = ui::WindowGlassSettings;
    static_assert(Settings::LoadRate(60, false) == Settings::kFollowDisplay);
    static_assert(Settings::LoadRate(30, false) == 30 && Settings::LoadRate(0, false) == 0);
    static_assert(Settings::LoadRate(60, true) == 60 && Settings{}.rate == Settings::kFollowDisplay);
    for (int old : {0, 30, 60}) {
        app::AppPrefs loaded;
        const int expected = Settings::LoadRate(old, false);
        if (!loaded.FromJson(L"{\"window_glass_rate\":" + std::to_wstring(old) + L"}") ||
            loaded.window_glass.rate != expected) return 5;
    }
    for (int choice : {0, 30, 60, Settings::kFollowDisplay}) {
        app::AppPrefs saved, loaded;
        saved.window_glass.rate = choice;
        if (!loaded.FromJson(saved.ToJson()) || loaded.window_glass.rate != choice) return 6;
    }
    log << "prefs: legacy 0/30/60 migrate to 0/30/auto; static/30/60/auto roundtrip OK" << std::endl;
    s.appPrefs.window_glass.rate = Settings::kFollowDisplay;
    s.appPrefs.window_glass.menus = true;
    s.appPrefs.window_glass.battery = false;
    s.appPrefs.background_image.clear();
    const bool copies = ui::Compositor::FrameCopyEnabled();
    ui::Compositor::SetFrameCopyEnabled(false);
    ShowAddressSearch(s);
    SetWindowTextW(s.hwndAddressEdit, L"glass");
    s.addressLiveDue = s.addressHistoryDue = 0;
    Render(s);
    struct Session {
        AppState& app;
        HWND fixture;
        std::filesystem::path dir;
        std::ofstream& log;
        int route = 0, phase = 0, ticks = 0, saved = 0;
        HWND window{};
    } test{s, fixture, dir, log};
    static Session* session = nullptr;
    session = &test;
    log << "configured capture rate=auto; monitor_hz=" << ui::GlassDisplayRate(s.hwnd, s.appPrefs.window_glass.rate) << "; no wallpaper override; changing fixture pid=" << pid << std::endl;
    for (test.route = 0; test.route < 6; ++test.route) {
        test.window = nullptr; test.ticks = test.phase = 0;
        PostMessageW(fixture, WM_APP + 17, 0, 0);
        const UINT_PTR timer = SetTimer(nullptr, 0, 90, [](HWND, UINT, UINT_PTR id, DWORD) {
            auto& t = *session;
            auto& state = t.app;
            if (++t.ticks < 15) return;
            t.ticks = 0;
            HWND popup = nullptr;
            EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM p) -> BOOL {
                wchar_t title[32]{};
                if (IsWindowVisible(w) && GetWindowTextW(w, title, ARRAYSIZE(title)) && !wcscmp(title, L"PulseMenu"))
                    *reinterpret_cast<HWND*>(p) = w;
                return TRUE;
            }, reinterpret_cast<LPARAM>(&popup));
            if (t.phase == 0) t.window = popup;
            const int phase = t.phase;
            const auto name = std::to_wstring(t.route) + L"-" + std::to_wstring(phase);
            const bool ack = reinterpret_cast<UINT_PTR>(GetPropW(t.fixture,L"PulseFixturePhase")) == 1u + (phase & 1u);
            const bool open = popup && popup == t.window && state.menu && state.menu->IsOpen();
            const bool saved = open && ui::LiveFlyoutReadback::Save(*state.menu, t.dir / (name + L".bgra"));
            if (open && ack && saved) ++t.saved;
            t.log << "route=" << t.route << " phase=" << phase << " same_window=" << open << " source_ack=" << ack
                << " saved=" << saved << " owner_complete=" << state.renderer.HasFlyoutBackdropPixels()
                << " native_surface=" << (open && ui::LiveFlyoutReadback::Native(*state.menu)) << " sampled_ink=" << (open && state.menu->HasSampledMaterialInk()) << " owner_serial="
                << state.compositor.FrameCopySerial() << std::endl;
            if (++t.phase < 3) PostMessageW(t.fixture, WM_APP + 17, t.phase & 1, 0);
            else {
                KillTimer(nullptr, id);
                if (state.menu) state.menu->Dismiss();
            }
        });
        if (!timer) break;
        POINT at{180,110}; ClientToScreen(s.hwnd,&at);
        switch (test.route) {
        case 0: ShowAddressSearchHistory(s); break;
        case 1: ShowAddressSearchScope(s); break;
        case 2: ShowSearchOptions(s); break;
        case 3: {
            HideAddressEditor(s, false);
            auto* tab = ActiveTab(s);
            tab->current_path = dir.wstring();
            auto listing = std::make_shared<std::vector<fs::DirEntry>>(1);
            listing->front().name = L"fixture.txt";
            tab->SetSnapshot(listing);
            tab->SelectOnly(0);
            ShowItemContextMenu(s, at);
            break;
        }
        case 4: ShowBackgroundContextMenu(s, at); break;
        default: ShowStatusBarMenu(s, at); break;
        }
        KillTimer(nullptr, timer);
    }
    session = nullptr;
    const bool released = !s.compositor.TrackingFlyoutFrames();
    ui::Compositor::SetFrameCopyEnabled(copies);
    log << "samples=" << test.saved << " released=" << released << std::endl;
    return test.saved == 18 && released ? 0 : 1;
}
