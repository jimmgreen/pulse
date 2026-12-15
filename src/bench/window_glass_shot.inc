// Included inside app_main's namespace, exclusively in isolated self-test builds.
static bool RunWindowGlassShot(AppState& state, HWND hwnd) {
    if (GetEnvironmentVariableW(L"PULSE_TEST_WINDOW_GLASS_SETTINGS", nullptr, 0)) {
        SetWindowPos(hwnd, nullptr, 0, 0, 900, 880, SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
        OpenSettingsTab(state, 0);
        for (int scroll = 0; scroll < 1800; scroll += 120) {
            state.settings.SetScroll(static_cast<float>(scroll), 1800.0f);
            Render(state);
            const auto vm = BuildVm(state, false);
            const auto bounds = D2D1::RectF(0,0,static_cast<float>(state.compositor.Width()),
                                                 static_cast<float>(state.compositor.Height()));
            for (int y = 100; y < static_cast<int>(bounds.bottom) - 16; y += 20) {
                for (int x = 20; x < static_cast<int>(bounds.right) - 16; x += 24) {
                    const auto hit = state.renderer.HitTest(vm, bounds, static_cast<float>(x), static_cast<float>(y));
                    if (hit.region != ui::HitTestResult::SettingsEffect || hit.index != 4) continue;
                    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x,y));
                    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x,y));
                    Render(state); // First material paint queues the asynchronous wallpaper decode.
                    const auto until = GetTickCount64() + 600;
                    do {
                        MSG msg{};
                        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
                        Sleep(10);
                    } while (GetTickCount64() < until);
                    Render(state);
                    return state.appPrefs.window_effect == L"liquid-glass" &&
                        state.compositor.SaveSnapshot((state.shot.output + L".settings.png").c_str());
                }
            }
        }
        return false;
    }
    FILE* output = nullptr;
    if (_wfopen_s(&output, (state.shot.output + L".csv").c_str(), L"w") || !output) return false;
    RECT start{};
    GetWindowRect(hwnd, &start);
    ui::Compositor::SharedThreadDevices dev{};
    if (!ui::Compositor::AcquireSharedThreadDevices(dev)) { fclose(output); return false; }
    ui::ComPtr<ID3D11DeviceContext> context;
    dev.d3d->GetImmediateContext(&context);
    D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
    ui::ComPtr<ID3D11Query> done;
    bool ok = SUCCEEDED(dev.d3d->CreateQuery(&desc, &done));
    ui::ComPtr<ID3D11Query> clock, first, last;
    desc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    ok = ok && SUCCEEDED(dev.d3d->CreateQuery(&desc, &clock));
    desc.Query = D3D11_QUERY_TIMESTAMP;
    ok = ok && SUCCEEDED(dev.d3d->CreateQuery(&desc, &first)) && SUCCEEDED(dev.d3d->CreateQuery(&desc, &last));
    UINT before = 0, after = 0;
    fprintf(output, "phase,sample,elapsed_ms,presents,gpu_span_ms\n");
    for (int phase = 0; ok && phase != 2; ++phase) {
        for (int i = 0; ok && i != 36; ++i) {
            state.compositor.LastPresentCountForTest(&before);
            const auto t = std::chrono::steady_clock::now();
            if (phase && !SetWindowPos(hwnd, nullptr, start.left + (i % 16) * 5,
                start.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)) { ok = false; break; }
            context->Begin(clock.get());
            context->End(first.get());
            Render(state);
            context->End(last.get());
            context->End(clock.get());
            context->End(done.get());
            context->Flush();
            HRESULT hr;
            while ((hr = context->GetData(done.get(), nullptr, 0, 0)) == S_FALSE &&
                std::chrono::steady_clock::now() - t < std::chrono::seconds(3)) SwitchToThread();
            const double ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();
            ok = hr == S_OK && SUCCEEDED(state.compositor.LastPresentCountForTest(&after)) && after > before;
            UINT64 begin_ticks = 0, end_ticks = 0;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT ticks{};
            const bool valid_ticks = context->GetData(clock.get(), &ticks, sizeof(ticks), 0) == S_OK &&
                !ticks.Disjoint && ticks.Frequency &&
                context->GetData(first.get(), &begin_ticks, sizeof(begin_ticks), 0) == S_OK &&
                context->GetData(last.get(), &end_ticks, sizeof(end_ticks), 0) == S_OK && end_ticks >= begin_ticks;
            fprintf(output,"%s,%d,%.4f,%u,%.4f\n",phase ? "moving" : "stationary",i,ms,after-before,
                    valid_ticks ? (end_ticks-begin_ticks)*1000.0/ticks.Frequency : -1.0);
        }
    }
    if (ok) ok = state.compositor.SaveSnapshot((state.shot.output + L".moved.png").c_str());
    // Drain pending WM_MOVE/WM_PAINT, then measure actual message-driven idle, no forced Render.
    const auto pump = [](DWORD duration) {
        const auto until = GetTickCount64() + duration;
        do {
            MSG msg{};
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            Sleep(5);
        } while (GetTickCount64() < until);
    };
    if (ok) {
        pump(400);
        state.compositor.LastPresentCountForTest(&before);
        fprintf(output,"idle_begin,0,0,0\n"); fflush(output);
        pump(3500);
        state.compositor.LastPresentCountForTest(&after);
        fprintf(output,"idle,0,3500,%u\n",after-before);
    }
    ui::Compositor::ReleaseSharedThreadDevices(dev.d3d);
    fclose(output);
    return ok;
}
