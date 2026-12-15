int RunSharedSearchHeaderTests(const std::filesystem::path& output) {
    using State = pulse::GlobalSearchWindowTestPeer::State;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    std::filesystem::create_directories(output);
    const auto profile = std::filesystem::absolute(output / L"profile");
    std::filesystem::create_directories(profile);
    SetEnvironmentVariableW(L"LOCALAPPDATA", profile.c_str());
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n'; if (!ok) ++failures;
    };
    {
        State state; state.dark = false; state.animations = false;
        check(state.Create(), "shared search header creates only a hidden owner");
        if (!state.hwnd || !state.edit) return 2;
        state.context.show_apps = false;
        state.context.height = 420;
        state.context.recent_files = {{profile.wstring(), true}};
        state.context.recent_queries = {L"old query"};
        state.BuildScopes(); state.ApplyAppearance();
        const auto bar = [&] {
            RECT rc{}; GetClientRect(state.hwnd, &rc);
            return rc.bottom == state.Px(state.Header()) && rc.right == state.Px(state.width);
        };
        const auto capture = [&](const std::wstring& stem) {
            KillTimer(state.hwnd, pulse::kDebounce);
            state.appear_start = 0;
            state.compositor.CaptureNextFrame(); state.Render();
            const auto frame = output / (stem + L"-presented.png");
            const bool saved = CapturePresentedFrame(state, frame.wstring());
            state.compositor.ReleaseHeldFrame();
            return saved && Capture(state, (output / (stem + L".png")).wstring(), frame.wstring());
        };
        const auto matches = [&] {
            pulse::index::SearchResult result;
            pulse::index::Hit hit; hit.name = L"Pulse 搜索文件.txt"; hit.path = (profile / hit.name).wstring();
            result.hits.push_back(std::move(hit)); result.total = 1;
            return result;
        };
        const auto edit_matches = [&] {
            RECT rect{}; GetWindowRect(state.edit, &rect);
            MapWindowPoints(HWND_DESKTOP, state.hwnd, reinterpret_cast<POINT*>(&rect), 2);
            const auto layout = state.SearchFieldLayout();
            return std::abs(rect.left - state.Px(layout.input.left)) <= 1 &&
                std::abs(rect.right - state.Px(layout.input.right)) <= 1 &&
                rect.left >= state.Px(layout.scope.right) && rect.right <= state.Px(layout.mode.left);
        };
        for (const float scale : {1.0f, 1.5f, 2.0f}) {
            for (const int width : {960, 640}) {
                state.scale = scale;
                state.dark = width == 640;
                state.ApplyAppearance();
                SetWindowPos(state.hwnd, nullptr, -30000, -30000, state.Px(static_cast<float>(width)), state.Px(420), SWP_NOACTIVATE | SWP_NOZORDER);
                state.Layout();
                SendMessageW(state.edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(
                    pulse::l10n::Get(pulse::l10n::StringId::SearchNameHint).c_str()));
                SetWindowTextW(state.edit, L"");
                state.Changed(true);
                const std::wstring suffix = std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(width);
                check(bar() && edit_matches() && capture(L"idle-" + suffix), "idle window is exactly the rounded header despite recent history");
                check(std::all_of(state.hot.begin(), state.hot.end(), [&](const auto& h) { return h.rect.bottom <= state.Header(); }),
                    "hidden list, sidebar and footer expose no hit targets");
                HRGN region = CreateRectRgn(0, 0, 0, 0);
                check(GetWindowRgn(state.hwnd, region) == COMPLEXREGION && !PtInRegion(region, 0, 0) &&
                    PtInRegion(region, state.Px(20), state.Px(2)), "rounded bar clips the actual native window");
                DeleteObject(region);
                state.Key(VK_DOWN);
                check(!state.keyboard_nav && bar(), "arrow keys cannot select hidden recent files");
                SetWindowTextW(state.edit, L"上周的图片");
                check(!state.parsed_query.tokens.empty() && edit_matches(), "shared field keeps native edit between chips at each DPI/width");
                state.SetMode(true); check(state.content_mode && edit_matches(), "mode toggle preserves native edit bounds");
                state.SetMode(false);
                if (state.scopes.size() > 1) { state.SetScope(1); check(edit_matches(), "scope change preserves native edit bounds"); state.SetScope(0); }
                state.Render();
                const auto close = state.SearchFieldLayout().close;
                state.Click((close.left + close.right) / 2, (close.top + close.bottom) / 2);
                check(GetWindowTextLengthW(state.edit) == 0 && state.raw_query.empty() && state.parsed_query.tokens.empty() && state.showing_recent && bar(),
                    "shared trailing clear refreshes query and parsed filters");
                SetWindowTextW(state.edit, L"previous");
                const auto old_generation = state.generation;
                SetWindowTextW(state.edit, L"Pulse 搜索文件");
                const auto normal_right = state.SearchFieldLayout().input.right;
                state.AcceptFilenames(false, old_generation, matches());
                check(bar() && state.busy && state.rows.empty(), "pending search ignores late hits and stays compact");
                state.providers.ExpectNetwork(false);
                state.AcceptFilenames(false, state.generation, {});
                check(bar() && !state.busy && state.SearchFieldLayout().input.right < normal_right && edit_matches() &&
                    capture(L"empty-" + suffix), "zero results reserve a readable inline status beside the editor");
                state.kind_filter = 2;
                state.Changed();
                state.providers.ExpectNetwork(false);
                state.AcceptFilenames(false, state.generation, {});
                check(bar() && edit_matches() && capture(L"filtered-" + suffix),
                    "a zero-hit filter leaves an action in the bar");
                const auto reset = std::find_if(state.hot.begin(), state.hot.end(),
                    [](const auto& h) { return h.kind == State::HotClearFilters; });
                if (reset != state.hot.end()) state.Click((reset->rect.left + reset->rect.right) / 2, state.Header() / 2);
                check(state.kind_filter == 0 && state.raw_query == L"Pulse 搜索文件" && state.busy && bar(),
                    "clear filters keeps the typed query and waits for fresh hits");
                state.providers.ExpectNetwork(false);
                state.AcceptFilenames(false, state.generation, matches());
                check(!bar() && state.rows.size() == 1 && state.SearchFieldLayout().input.right == normal_right &&
                    edit_matches() && capture(L"results-" + suffix), "first real hit expands and restores the full text field");
                state.compositor.CaptureNextFrame(); state.Render();
                const auto file = output / (L"header-" + std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(width) + L".png");
                check(CapturePresentedFrame(state, file.wstring()), "capture hidden shared search header");
                state.compositor.ReleaseHeldFrame();
                SetWindowTextW(state.edit, L"");
                state.AcceptFilenames(false, old_generation, matches());
                check(bar() && state.showing_recent, "clear collapses and obsolete replies cannot reopen the panel");
                SetWindowTextW(state.edit, L"1+2");
                check(state.calculation && !bar(), "a calculation alone is an immediate result");
                SetWindowTextW(state.edit, L"   ");
                check(bar() && !state.busy, "whitespace returns to the idle bar");
                state.SetMode(true);
                SetWindowTextW(state.edit, L"source");
                check(bar() && state.busy, "content mode stays compact until a match arrives");
                state.merged_rows.push_back({});
                state.merged_rows.back().name = L"sample.txt";
                state.merged_rows.back().cls = pulse::app::GlobalSearchRowClass::Content;
                state.Arrange(); state.BuildLayout();
                check(!bar(), "a streamed content row expands the panel before completion");
                state.merged_rows.clear(); state.Arrange(); state.busy = false; state.BuildLayout();
                check(bar() && edit_matches(), "removing the last content hit returns to a single bar");
                SetWindowTextW(state.edit, L"");
                state.SetMode(false);
                check(!IsWindowVisible(state.hwnd), "header verification never shows the owner");
            }
        }
    }
    CoUninitialize();
    return failures ? 1 : 0;
}
