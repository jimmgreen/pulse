#pragma once
#include "app_hosted_edit.h"
#include "../ui/FluentTokens.h"
#include <fstream>
#include <filesystem>

// Called only by the isolated --test-instance render probe.
static int RunHostedEditGlassProbe(pulse::AppState& s, const std::filesystem::path& output) {
    using namespace pulse;
    ui::Compositor::SetFrameCopyEnabled(false);
    std::ofstream log(output / L"colors.txt");
    if (!log) return 2;
    for (int n = 0; n < 4; ++n) {
        const bool glass = n < 2, dark = n % 2 != 0;
        s.darkMode = dark;
        s.appPrefs.window_effect = glass ? L"liquid-glass" : L"none";
        s.appPrefs.background_image = (output.parent_path() / (dark ? L"light.png" : L"dark.png")).wstring();
        s.appPrefs.window_glass.rate = 0;
        ShowAddressSearch(s);
        HWND edit = s.hwndAddressEdit;
        if (!edit || !s.addressSearching || GetFocus() != edit) return 3;
        SetWindowTextW(edit, L"");
        LayoutAddressEditor(s);
        auto vm = BuildVm(s, false);
        vm.window_effect = glass ? ui::WindowEffect::LiquidGlass : ui::WindowEffect::None;
        vm.dark = dark; vm.window_glass.rate = 0; vm.background_image = s.appPrefs.background_image;
        const auto theme = ui::MakeTheme(dark, s.accentColor);
        auto draw = [&] {
            auto* dc = s.compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg);
            s.renderer.Render(vm, D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                static_cast<float>(s.compositor.Height())), theme);
            return SUCCEEDED(dc->EndDraw());
        };
        auto save = [&](const wchar_t* label) {
            return draw() && s.compositor.SaveSnapshot((output / (std::to_wstring(n)+L"-"+label+L".png")).c_str());
        };
        for (int i=0; i<16; ++i) { if (!draw()) return 4; Sleep(35); }
        RECT r{}; GetWindowRect(edit, &r); MapWindowPoints(nullptr, s.hwnd, reinterpret_cast<POINT*>(&r), 2);
        SetWindowLongPtrW(edit, GWL_STYLE, GetWindowLongPtrW(edit, GWL_STYLE) & ~WS_VISIBLE);
        const bool got_reference = save(L"reference");
        SetWindowLongPtrW(edit, GWL_STYLE, GetWindowLongPtrW(edit, GWL_STYLE) | WS_VISIBLE);
        if (!got_reference || !save(L"cue")) return 5;
        WCHAR cue[256]{};
        if (!SendMessageW(edit, EM_GETCUEBANNER, reinterpret_cast<WPARAM>(cue), 256)) return 9;
        SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L""));
        if (!save(L"empty")) return 9;
        SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
        const auto layered = GetWindowLongPtrW(edit, GWL_EXSTYLE) & WS_EX_LAYERED;
        RedrawWindow(edit, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        auto dc = GetDC(edit);
        const auto legacy = GetPixel(dc, (r.right-r.left)*9/10, (r.bottom-r.top)/2);
        ReleaseDC(edit,dc);
        for (wchar_t ch : std::wstring(L"ab")) SendMessageW(edit, WM_CHAR, ch, 0);
        SendMessageW(edit, EM_SETSEL, 1, 1);
        SendMessageW(edit, WM_IME_STARTCOMPOSITION, 0, 0);
        for (wchar_t ch : std::wstring(L"中文")) SendMessageW(edit, WM_CHAR, ch, 0);
        SendMessageW(edit, WM_IME_ENDCOMPOSITION, 0, 0);
        wchar_t text[32]{}; GetWindowTextW(edit,text,32);
        DWORD from=0, to=0;
        auto selection = [&] { SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to)); };
        selection();
        if (std::wstring_view(text) != L"a中文b" || from != 3 || to != 3 || !save(L"typed")) return 6;
        SendMessageW(edit, EM_SETSEL, 1, 3);
        selection();
        if (from != 1 || to != 3 || !save(L"selected")) return 7;
        const auto menu = BuildAddressEditContextMenu(edit);
        if (std::none_of(menu.begin(), menu.end(), [](const auto& item) {
            return item.shortcut == L"Ctrl+C" && item.enabled;
        })) return 10;
        POINT pt{r.right-8, (r.bottom+r.top)/2};
        if (ChildWindowFromPointEx(s.hwnd, pt, CWP_SKIPINVISIBLE|CWP_SKIPDISABLED) != edit) return 11;
        // Switch the live presentation without replacing the real input HWND.
        // This is deliberately tested with a selection and a focused control.
        if (glass) {
            vm.window_effect = ui::WindowEffect::None;
            if (!draw() || !(GetWindowLongPtrW(edit, GWL_EXSTYLE)&WS_EX_LAYERED)) return 12;
            vm.window_effect = ui::WindowEffect::LiquidGlass;
            if (!draw() || (GetWindowLongPtrW(edit, GWL_EXSTYLE)&WS_EX_LAYERED)) return 12;
            selection();
            if (GetFocus()!=edit || from!=1 || to!=3) return 13;
        }
        log << n << ' ' << r.left << ' ' << r.top << ' ' << r.right << ' ' << r.bottom << ' '
            << !!layered << ' ' << legacy << ' ' << s.compositor.CustomEditEnabled() << std::endl;
        SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 0);
        if (s.addressSearching) SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 0);
        if (s.addressSearching) return 8;
    }
    // Different controls that share this factory must not need per-control
    // glass patches. Exercise real navigation/search activation, not mock EDITs.
    s.appPrefs.window_effect = L"liquid-glass";
    auto check_shared = [&](HWND edit, const wchar_t* name) {
        if (!edit || GetFocus()!=edit || !(GetWindowLongPtrW(edit,GWL_STYLE)&WS_VISIBLE)) return false;
        auto vm = BuildVm(s, false);
        vm.window_effect = ui::WindowEffect::LiquidGlass;
        auto* dc=s.compositor.Dc(); dc->BeginDraw();
        s.renderer.Render(vm,D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height())),
            ui::MakeTheme(s.darkMode,s.accentColor));
        return SUCCEEDED(dc->EndDraw()) && !(GetWindowLongPtrW(edit,GWL_EXSTYLE)&WS_EX_LAYERED) &&
            s.compositor.SaveSnapshot((output / name).c_str());
    };
    ShowAddressEditor(s);
    if (!check_shared(s.hwndAddressEdit,L"address.png")) return 14;
    HideAddressEditor(s,false);
    ShowFilterEditor(s);
    for (int i=0; s.filterFocusPending && i<60; ++i) {
        SendMessageW(s.hwnd,WM_TIMER,kTimerUi,0); Sleep(16);
    }
    if (!check_shared(s.hwndFilterEdit,L"filter.png")) return 16;
    HideFilterEditor(s,false);
    OpenSettingsTab(s,0);
    StartSettingsSearch(s);
    if (!check_shared(s.hwndSettingsSearchEdit,L"settings.png")) return 15;
    return 0;
}
