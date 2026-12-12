#include "app_hosted_edit.h"
#include "app_navigation.h"
#include "../ui/ui_renderer.h"
#include <algorithm>
namespace pulse {
void SyncSettingsSearch(AppState& s) {
    const int n = GetWindowTextLengthW(s.hwndSettingsSearchEdit);
    std::wstring text(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(s.hwndSettingsSearchEdit, text.data(), n + 1);
    text.resize(n);
    s.settingsSearchQuery = std::move(text);
    s.settingsSearchSelected = 0;
    s.settings.SetScroll(0, 0);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
static LRESULT CALLBACK SearchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto& s = *reinterpret_cast<AppState*>(data);
    if (msg == WM_KILLFOCUS) {
        ShowWindow(hwnd, SW_HIDE);
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
    if (msg == WM_KEYDOWN) {
        if (wp == VK_ESCAPE) {
            SetWindowTextW(hwnd, L""); ShowWindow(hwnd, SW_HIDE); SetFocus(s.hwnd); return 0;
        }
        if (wp == VK_RETURN) {
            OpenSettingsSearchResult(s, s.settingsSearchSelected);
            return 0;
        }
        if (wp == VK_UP || wp == VK_DOWN) {
            auto vm = BuildVm(s, false);
            const int count = static_cast<int>(vm.settings_search_results.size());
            if (count) {
                s.settingsSearchSelected = (s.settingsSearchSelected + (wp == VK_UP ? count-1 : 1)) % count;
                float maximum = 0;
                const float scroll = s.renderer.SettingsSearchScroll(vm, s.settingsSearchSelected,
                    static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()), maximum);
                s.settings.SetScroll(scroll, maximum);
            }
            InvalidateRect(s.hwnd, nullptr, FALSE); return 0;
        }
    }
    LRESULT result = 0;
    if (HandleHostedEditMessage(s, hwnd, msg, wp, lp, result)) return result;
    if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) return DefSubclassProc(hwnd, msg, wp, lp);
    return DefPresentedHostedEditProc(&s, hwnd, msg, wp, lp);
}
void LayoutSettingsSearch(AppState& s) {
    if (!s.hwndSettingsSearchEdit) return;
    if (!IsSettingsTab(ActiveTab(s))) { ShowWindow(s.hwndSettingsSearchEdit, SW_HIDE); return; }
    if (!IsWindowVisible(s.hwndSettingsSearchEdit)) return;
    auto vm = BuildVm(s, false);
    const auto bounds = s.renderer.SettingsSearchEditRect(vm, static_cast<float>(s.compositor.Width()),
                                                          static_cast<float>(s.compositor.Height()));
    EnsureEditVisuals(s);
    if (reinterpret_cast<HFONT>(SendMessageW(s.hwndSettingsSearchEdit, WM_GETFONT, 0, 0)) != s.editFont)
        SendMessageW(s.hwndSettingsSearchEdit, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), FALSE);
    PlaceHostedEdit(s.hwndSettingsSearchEdit, s.hwnd, bounds, s.scale, 2, 2);
}
void StartSettingsSearch(AppState& s) {
    if (!IsSettingsTab(ActiveTab(s))) return;
    if (!s.hwndSettingsSearchEdit) s.hwndSettingsSearchEdit = CreateHostedEdit(s, SearchProc);
    if (!s.hwndSettingsSearchEdit) return;
    ShowWindow(s.hwndSettingsSearchEdit, SW_SHOW);
    LayoutSettingsSearch(s);
    SetFocus(s.hwndSettingsSearchEdit);
    SendMessageW(s.hwndSettingsSearchEdit, EM_SETSEL, 0, -1);
}
}
