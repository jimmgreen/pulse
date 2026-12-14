#include "app_internal.h"
#include "../ui/ui_renderer.h"
#include "../ui/ui_renderer_internal.h"

#include <algorithm>

namespace pulse::app {
namespace {

UINT_PTR ScrollTimer(const AppState& s) {
    return reinterpret_cast<UINT_PTR>(&s.settingsDiscovery);
}

ui::SettingsLayout PinLayout(AppState& s) {
    const auto window = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()));
    return ui::MakeSettingsLayout(BuildVm(s, false), window, s.scale, s.renderer.TitleBarHeight(),
                                  s.renderer.StatusHeightDip() * s.scale, nullptr);
}

// Keep scrolling while the pointer rests at an edge, even without WM_MOUSEMOVE.
// Stop at the last pinned row, never scroll into the list of available settings.
void CALLBACK ScrollPinnedRows(HWND hwnd, UINT, UINT_PTR timer, DWORD) {
    auto* state = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!state || timer != ScrollTimer(*state) || state->settings.menu_drag_item() < kPinnedSettingDragBase) {
        KillTimer(hwnd, timer);
        return;
    }
    auto& s = *state;
    if (GetCapture() != hwnd || !s.settingsDiscovery.editing || !s.settingsSearchQuery.empty() ||
        !IsSettingsTab(ActiveTab(s))) {
        EndPinnedSettingDrag(s, false);
        return;
    }
    if (!s.settings.menu_drag_live()) return;
    const float y = s.settings.menu_drag_pos();
    const float band = 36.0f * s.scale;
    const float bottom = static_cast<float>(s.compositor.Height()) - s.renderer.StatusHeightDip() * s.scale;
    const auto body = D2D1::RectF(0, s.renderer.TitleBarHeight(), static_cast<float>(s.compositor.Width()), bottom);
    if (y > ui::HubSearchBox(body, s.scale).bottom + band + 16*s.scale && y < bottom - band - 16*s.scale) return;
    const auto layout = PinLayout(s);
    const auto& area = layout.content;
    const auto& card = layout.hub.card;
    const float step = 14.0f * s.scale;
    float dy = 0;
    if (y < area.top + band && card.top < area.top)
        dy = -(std::min)(area.top-card.top, step * std::clamp((area.top+band-y)/band, 0.2f, 1.0f));
    if (y > area.bottom - band && card.bottom > area.bottom)
        dy = (std::min)(card.bottom-area.bottom, step * std::clamp((y-area.bottom+band)/band, 0.2f, 1.0f));
    if (!dy) return;
    const float maximum = (std::max)(0.0f, layout.content_h - (area.bottom-area.top));
    s.settings.SetScroll(s.settings.scroll() + dy, maximum);
    RequestInteractiveDragFrame(s);
}

} // namespace

void BeginPinnedSettingDrag(AppState& s, int id, float y, float grab) {
    const auto& pins = s.settingsDiscovery.draft;
    if (!s.settingsDiscovery.editing || !s.settingsSearchQuery.empty() || pins.size() < 2 ||
        std::find(pins.begin(), pins.end(), id) == pins.end()) return;
    s.settings.BeginMenuDrag(kPinnedSettingDragBase + id, y, grab);
    SetCapture(s.hwnd);
    if (GetCapture() != s.hwnd) {
        s.settings.EndMenuDrag();
        return;
    }
    SetTimer(s.hwnd, ScrollTimer(s), 20, ScrollPinnedRows);
}

void EndPinnedSettingDrag(AppState& s, bool drop, float x, float y) {
    const int item = s.settings.menu_drag_item();
    if (item < kPinnedSettingDragBase) return;
    KillTimer(s.hwnd, ScrollTimer(s));
    if (drop && GetCapture() == s.hwnd && s.settingsDiscovery.editing && s.settingsSearchQuery.empty() &&
        IsSettingsTab(ActiveTab(s)) && s.settings.MenuDragMove(y)) {
        const auto layout = PinLayout(s);
        const auto& hub = layout.hub;
        auto& pins = s.settingsDiscovery.draft;
        const int id = item - kPinnedSettingDragBase;
        const auto it = std::find(pins.begin(), pins.end(), id);
        if (it != pins.end() && hub.drag_slot >= 0 && hub.drag_slot < static_cast<int>(pins.size()) &&
            x >= hub.card.left && x < hub.card.right && y >= layout.content.top && y < layout.content.bottom) {
            const auto dest = pins.begin() + hub.drag_slot;
            if (dest < it) std::rotate(dest, it, it+1);
            else if (dest > it) std::rotate(it, it+1, dest+1);
        }
    }
    // ReleaseCapture can synchronously dispatch WM_CAPTURECHANGED.
    s.settings.EndMenuDrag();
    if (GetCapture() == s.hwnd) ReleaseCapture();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace pulse::app
