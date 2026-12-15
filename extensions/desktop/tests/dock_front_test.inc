    static int RunDockFront() {
        const std::wstring id = std::to_wstring(GetCurrentProcessId());
        wchar_t self[32768]{};
        GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
        const auto fixture = std::filesystem::path(self).parent_path() / L"pulse_desktop_dock_front_fixture.exe";
        const auto scratch = std::filesystem::temp_directory_path() / (L"PulseDockFront-" + id);
        if (!std::filesystem::create_directory(scratch)) return 2;
        const auto selected = scratch / (L"DockTarget-" + id + L".exe");
        if (!CopyFileW(fixture.c_str(), selected.c_str(), TRUE)) return 2;
        std::wstring cmd = L"\"" + fixture.wstring() + L"\" " + id;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(fixture.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) return 2;
        CloseHandle(pi.hThread);
        HWND cover = nullptr, target = nullptr;
        for (int i=0; i<200 && !cover; ++i) {
            Sleep(20); cover = FindWindowW(L"STATIC", L"Pulse Dock previous app");
        }
        int failures = 0;
        auto check = [&](bool ok, const char* label) {
            printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
            failures += !ok;
        };
        const auto above = [](HWND w, HWND old) {
            for (HWND h=GetWindow(old,GW_HWNDPREV); h; h=GetWindow(h,GW_HWNDPREV)) if (h==w) return true;
            return false;
        };
        DesktopHostSession host({}, 0);
        if (!cover || !mount::DesktopMountTestAccess::Create(host.mount_) || !host.renderer_.InitializeOffscreen(640,480)) return 2;
        host.state_.monitors=host.MonitorsInDip();
        host.state_.settings.dock_enabled=true;
        host.state_.settings.dock_pinned_paths={selected.wstring()};
        host.test_real_dock_app_=true;
        host.renderer_.SetActivitySuspended(true);
        const RECT mon=host.DockMonitorPx();
        POINT edge{(mon.left+mon.right)/2,mon.bottom-1};
        auto click = [&](double t) {
            host.UpdateEdgeDock(cover,edge,t);
            host.UpdateEdgeDock(cover,edge,t+450);
            for (double f=t+466; f<=t+850; f+=16) host.EdgeDockFrame(f,&edge);   // up from the edge first
            HWND popup=host.edge_dock_.Window();
            if (!popup) return false;
            const auto& list=host.edge_dock_layout_.items;
            const auto it=std::find_if(list.begin(),list.end(),[&](const auto& i) {
                return _wcsicmp(i.launch_path.c_str(),selected.c_str())==0 && !i.is_ghost;
            });
            if (it==list.end()) return false;
            POINT p=host.mount_.ClientDipToScreenPx({static_cast<LONG>(it->draw_cx),static_cast<LONG>(it->draw_cy)});
            ScreenToClient(popup,&p);
            SendMessageW(popup,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(p.x,p.y));
            SendMessageW(popup,WM_LBUTTONUP,0,MAKELPARAM(p.x,p.y));
            return true;
        };
        check(click(100),"click pinned app through real edge Dock");
        for (int n=0;n<120;++n) {
            target=FindWindowW(L"STATIC",L"Pulse Dock selected app");
            host.dock_handoff_.Tick(cover,GetTickCount64());
            if (target && above(target,cover)) break;
            Sleep(50);
        }
        check(target && IsWindowVisible(target),"Shell launched a separate GUI process with a delayed normal window");
        check(target && above(target,cover),"cold-launched app above the previous topmost fullscreen window");
        if (target) {
            const auto pause_until = [](const auto& ready) {
                for (int i=0;i<80 && !ready();++i) Sleep(10);
                return ready();
            };
            const auto pinned = [](HWND w) { return (GetWindowLongPtrW(w,GWL_EXSTYLE)&WS_EX_TOPMOST)!=0; };
            host.dock_handoff_.Tick(target,GetTickCount64()+1000);
            check(above(target,cover) && pinned(cover) && !IsIconic(cover),
                  "previous app stays open and retains its own topmost setting");
            host.dock_handoff_.Tick(cover,GetTickCount64()+1100);
            check(pause_until([&] { return !pinned(target) && !above(target,cover); }),
                  "switching away restores selected app's normal Z band");
            host.CloseEdgeDock();
            check(click(3000) && pause_until([&] { return above(target,cover); }),
                  "click running app through Dock brings its actual window above cover");
            host.dock_handoff_.Reset();
            pause_until([&] { return !pinned(target); });
            ShowWindow(target,SW_MINIMIZE);
            host.CloseEdgeDock();
            check(click(5000) && pause_until([&] { return !IsIconic(target) && above(target,cover); }),
                  "click minimized app restores and shows it above cover");
            host.dock_handoff_.Reset();
            pause_until([&] { return !pinned(target); });
            auto report = [&](const char* phase) {
                printf("[INFO] %s: selected_topmost=%d previous_topmost=%d selected_above=%d "
                       "selected_iconic=%d previous_iconic=%d selected_hung=%d foreground_selected=%d\n",
                       phase, pinned(target), pinned(cover), above(target,cover), IsIconic(target),
                       IsIconic(cover), IsHungAppWindow(target), GetForegroundWindow()==target);
            };
            const auto arrange = [](HWND w, HWND after) {
                DWORD_PTR result = 0;
                return SendMessageTimeoutW(w, WM_APP + 150, reinterpret_cast<WPARAM>(after), 0,
                                           SMTO_ABORTIFHUNG, 1500, &result) && result;
            };
            arrange(cover, HWND_NOTOPMOST);
            arrange(target, cover);
            check(pause_until([&] { return !pinned(cover) && !pinned(target); }), "both ordinary before switch");
            host.ActivateWindowReliably(target,cover);
            check(pause_until([&] { return above(target,cover) && !pinned(target); }),
                  "ordinary previous window needs no topmost setting");
            report("ordinary switch");
            arrange(cover, HWND_TOPMOST);
            arrange(target, HWND_TOPMOST);
            arrange(target, cover);
            check(pause_until([&] { return pinned(target) && pinned(cover) && !above(target,cover); }),
                  "both explicitly pinned, previous window above target before selection");
            host.ActivateWindowReliably(target,cover);
            host.dock_handoff_.Reset();
            check(pause_until([&] { return above(target,cover) && pinned(target); }),
                  "target that was already topmost keeps its setting");
            report("pinned switch");

            auto receipt=host.dock_handoff_.Begin(cover,1000);
            receipt->exe=selected.wstring();
            receipt->launched=true;
            receipt->ready.store(true);
            HWND third=FindWindowW(L"STATIC", L"Pulse Dock other app");
            host.dock_handoff_.Tick(third,1200);
            check(third && receipt.use_count()==1,"late launch cancelled on an unrelated foreground window");
        }
        HANDLE target_process = nullptr;
        if (target) {
            DWORD pid=0; GetWindowThreadProcessId(target,&pid);
            target_process=OpenProcess(SYNCHRONIZE,FALSE,pid);
            PostMessageW(target,WM_CLOSE,0,0);
        }
        PostMessageW(cover,WM_CLOSE,0,0);
        WaitForSingleObject(pi.hProcess,3000); CloseHandle(pi.hProcess);
        if (target_process) { WaitForSingleObject(target_process,3000); CloseHandle(target_process); }
        std::error_code ec;
        std::filesystem::remove(selected,ec);
        std::filesystem::remove(scratch,ec);
        return failures ? 1 : 0;
    }
