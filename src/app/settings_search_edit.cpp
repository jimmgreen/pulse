#include "app_hosted_edit.h"
#include "app_navigation.h"
#include "../ui/ui_renderer.h"
#include "../ui/ui_renderer_internal.h"
#include <algorithm>
namespace pulse {
void SyncSettingsSearch(AppState& s) {
    const int n = GetWindowTextLengthW(s.hwndSettingsSearchEdit);
    std::wstring text(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(s.hwndSettingsSearchEdit, text.data(), n + 1);
    text.resize(n);
    if (s.settingsSearchQuery.empty() && !text.empty()) s.settingsDiscovery.pre_search_scroll = s.settings.scroll();
    const bool restore = text.empty() && !s.settingsSearchQuery.empty();
    s.settingsSearchQuery = std::move(text);
    s.settingsSearchSelected = 0;
    const float pos = restore ? s.settingsDiscovery.pre_search_scroll : 0.0f;
    s.settings.SetScroll(pos, pos);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
static LRESULT CALLBACK SearchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto& s = *reinterpret_cast<AppState*>(data);
    constexpr UINT hide_suggestions = WM_APP + 0x176;
    if (msg == hide_suggestions) {
        if (GetFocus() != hwnd) {
            ShowWindow(hwnd, SW_HIDE);
            InvalidateRect(s.hwnd, nullptr, FALSE);
        }
        return 0;
    }
    if (msg == WM_KILLFOCUS) {
        // The parent takes focus before hit testing mouse-down. Keep the
        // suggestion flyout alive through that click, without moving the page.
        const bool suggestions = s.settingsSearchQuery.empty() && !s.settingsDiscovery.editing &&
            ui::SettingsHubPage(s.settings.page()) && reinterpret_cast<HWND>(wp) == s.hwnd;
        if (!suggestions || !PostMessageW(hwnd, hide_suggestions, 0, 0)) ShowWindow(hwnd, SW_HIDE);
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
            if (count && !s.settingsDiscovery.editing) {
                s.settingsSearchSelected = (s.settingsSearchSelected + (wp == VK_UP ? count-1 : 1)) % count;
                const auto layout = ui::MakeSettingsLayout(vm, D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),
                    static_cast<float>(s.compositor.Height())),s.scale,s.renderer.TitleBarHeight(),s.renderer.StatusHeightDip()*s.scale,nullptr);
                if (static_cast<size_t>(s.settingsSearchSelected) >= layout.search_results.size()) return 0;
                const auto& row = layout.search_results[s.settingsSearchSelected];
                const float top = row.top-layout.content_origin;
                const float bottom = row.bottom-layout.content_origin;
                const float viewport = layout.content.bottom-layout.content.top;
                float scroll = s.settings.scroll();
                if (top < scroll) scroll = top;
                if (bottom > scroll+viewport) scroll = bottom-viewport;
                s.settings.SetScroll(scroll, s.renderer.SettingsMaxScroll(vm, static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height())));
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
    if (!(GetWindowLongPtrW(s.hwndSettingsSearchEdit, GWL_STYLE) & WS_VISIBLE)) return;
    auto vm = BuildVm(s, false);
    const auto layout = ui::MakeSettingsLayout(vm, D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),
        static_cast<float>(s.compositor.Height())),s.scale,s.renderer.TitleBarHeight(),s.renderer.StatusHeightDip()*s.scale,nullptr);
    EnsureEditVisuals(s);
    if (reinterpret_cast<HFONT>(SendMessageW(s.hwndSettingsSearchEdit, WM_GETFONT, 0, 0)) != s.editFont)
        SendMessageW(s.hwndSettingsSearchEdit, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), FALSE);
    auto bounds = layout.search_box;
    bounds.left += 34*s.scale;
    bounds.right -= 34*s.scale;
    PlaceHostedEdit(s.hwndSettingsSearchEdit, s.hwnd, bounds, s.scale, 2, 2);
}
void StartSettingsSearch(AppState& s) {
    if (!IsSettingsTab(ActiveTab(s))) return;
    app::EndPinnedSettingDrag(s, false);
    if (!s.hwndSettingsSearchEdit) s.hwndSettingsSearchEdit = CreateHostedEdit(s, SearchProc);
    if (!s.hwndSettingsSearchEdit) return;
    ShowWindow(s.hwndSettingsSearchEdit, SW_SHOW);
    LayoutSettingsSearch(s);
    SetFocus(s.hwndSettingsSearchEdit);
    SendMessageW(s.hwndSettingsSearchEdit, EM_SETSEL, 0, -1);
}
}
