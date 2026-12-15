#pragma once
namespace pulse::app { int RunDialogJumpPlacementCapture(const wchar_t*, const ui::StandalonePopupPolicy*); }
// Observe the real standalone WUC session rather than a mock bitmap or a policy flag.
static int RunStandaloneGlassProbe(pulse::AppState& s, const wchar_t* output) {
    using namespace pulse;
    namespace fsys = std::filesystem;
    const auto dir = fsys::path(output).parent_path();
    std::ofstream log{fsys::path(output)};
    if (!ui::standalone_popup_factory) { log << "no production factory\n"; return 2; }
    s.appPrefs.persist = false;
    s.appPrefs.window_effect = L"liquid-glass";
    s.appPrefs.window_glass.menus = true;
    s.appPrefs.window_glass.rate = -1;
    s.appPrefs.window_glass.battery = false;
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST), &monitor);
    ShowWindow(s.hwnd, SW_RESTORE);
    SetWindowPos(s.hwnd, nullptr, monitor.rcWork.left+10, monitor.rcWork.top+10, 640, 500, SWP_NOZORDER|SWP_NOACTIVATE);
    Render(s);
    POINT origin{monitor.rcWork.right-24, monitor.rcWork.bottom-24};
    struct PanelProbe { const wchar_t* cls{}; HWND window{}; int ticks{}; bool live{}, transparent{}, center{}, native{}; };
    static thread_local PanelProbe panel;
    bool modal_ok = true;
    const wchar_t* names[]{L"PulseFluentColorPicker", L"PulseQuickAccessEditor", L"PulseTagManager"};
    for (int i=0; i<3; ++i) {
        panel = {}; panel.cls = names[i];
        auto timer = SetTimer(nullptr, 0, 40, [](HWND,UINT,UINT_PTR id,DWORD) {
            HWND w = FindWindowW(panel.cls, nullptr);
            if (!w || GetWindowThreadProcessId(w,nullptr)!=GetCurrentThreadId() || !IsWindowVisible(w)) return;
            panel.window = w;
            if (++panel.ticks < 4) return;
            RedrawWindow(w,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW);
            RECT r{}; GetWindowRect(w,&r);
            panel.live = ui::dialog_glass::HasOpticalPixels(w) && !ui::dialog_glass::HasCompleteFrame(w);
            panel.native = (GetWindowLongPtrW(w,GWL_EXSTYLE)&WS_EX_LAYERED)==0;
            panel.transparent = SendMessageW(w,WM_NCHITTEST,0,MAKELPARAM(r.left+1,r.top+1))==HTTRANSPARENT;
            panel.center = SendMessageW(w,WM_NCHITTEST,0,MAKELPARAM((r.left+r.right)/2,(r.top+r.bottom)/2))==HTCLIENT;
            if (!panel.live && panel.ticks<32) return;
            KillTimer(nullptr,id);
            PostMessageW(w,WM_CLOSE,0,0);
        });
        if (!timer) return 3;
        if (i==0) {
            uint32_t rgb=0;
            ui::ColorPickerPopup::Pick(s.hwnd,&s.compositor,s.menu.get(),s.scale,origin,0x2687bc,false,rgb);
        } else if (i==1) {
            ui::QuickAccessEditorText words{}; words.title=L"Quick access";
            std::vector<ui::QuickAccessEditorRow> rows(1); rows[0].label=L"Documents";
            ui::QuickAccessEditorPopup::Edit(s.hwnd,&s.compositor,s.scale,origin,false,s.accentColor,words,rows);
        } else {
            ui::TagManagerText words{}; words.title=L"Tags";
            std::vector<ui::TagManagerRow> rows(1); rows[0].name=L"Blue";
            ui::TagManagerView view{};
            ui::TagManagerPopup::Edit(s.hwnd,&s.compositor,s.scale,origin,false,s.accentColor,words,rows,view,9);
        }
        KillTimer(nullptr,timer);
        const bool released = panel.window && !IsWindow(panel.window) && !ui::dialog_glass::HasOpticalPixels(panel.window);
        log << "panel " << i << " native/live/shadow-transparent/center/releases " << panel.native << "/" << panel.live
            << "/" << panel.transparent << "/" << panel.center << "/" << released << std::endl;
        modal_ok = modal_ok && panel.native && panel.live && panel.transparent && panel.center && released;
    }
    struct Captured final : ui::dialog_glass::Session {
        std::unique_ptr<ui::dialog_glass::Session> real;
        HWND window = nullptr;
        std::map<HWND, bool>* windows;
        Captured(const ui::WindowGlassSettings& settings, std::map<HWND,bool>* result)
            : real(ui::standalone_popup_factory(settings)), windows(result) {}
        bool Draw(ui::Compositor& dst, const D2D1_RECT_F& bounds, float scale, bool dark, bool& light) override {
            window = dst.Hwnd();
            if (!real || !IsWindowVisible(window)) return false;
            real->radius_px = radius_px;
            const bool live = real->Draw(dst, bounds, scale, dark, light);
            (*windows)[window] |= live;
            return live;
        }
    };
    static thread_local std::map<HWND,bool> windows;
    windows.clear();
    ui::StandalonePopupPolicy policy;
    policy.settings.rate = -1;
    policy.settings.battery = false;
    policy.create = [](const ui::WindowGlassSettings& g) -> std::unique_ptr<ui::dialog_glass::Session> {
        return std::make_unique<Captured>(g, &windows);
    };
    const HWND toast = ui::ShowPickerSavedToast(s.hwnd, false, s.accentColor, L"Saved", L"Standalone optical probe", {}, policy);
    if (toast) {
        for (int i = 0; i < 20; ++i) {
            Sleep(35);
            RedrawWindow(toast, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
    }
    const bool saved = toast && windows[toast] && IsWindowVisible(toast);
    if (toast) SendMessageW(toast, WM_CLOSE, 0, 0);
    log << "saved toast actual native refracting=" << saved << " closed=" << !IsWindow(toast) << "\n";
    const bool copies = ui::Compositor::FrameCopyEnabled();
    ui::Compositor::SetFrameCopyEnabled(true);
    windows.clear();
    const int result = app::RunDialogJumpPlacementCapture((dir/L"jump").c_str(), &policy);
    ui::Compositor::SetFrameCopyEnabled(copies);
    const auto refracted = std::count_if(windows.begin(), windows.end(), [](const auto& pair) { return pair.second; });
    log << "jump bar and popup actual native refracting count=" << refracted << " geometry/focus exit=" << result << "\n";
    return modal_ok && saved && !IsWindow(toast) && refracted == 2 && !result ? 0 : 1;
}
