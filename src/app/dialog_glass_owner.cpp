#include "app_internal.h"
#include "../ui/ui_renderer.h"
#include "../ui/window_material.h"
#include "theme_packs.h"
#include "../ui/dialog_glass_link.h"
#ifdef PULSE_WINDOW_GLASS
#include "../ui/menu_flyout_glass.h"
#include "local_menu_glass.h"
#endif

namespace pulse {
void RegisterDialogGlassOwner(AppState& s) {
#ifdef PULSE_WINDOW_GLASS
    using namespace ui::dialog_glass;
    RegisterOwnerMenuOptics();
    struct OpticalSession final : Session {
        AppState& state;
        HWND window;
        ui::MenuFlyoutGlass material;
        explicit OpticalSession(AppState& owner, HWND popup) : state(owner), window(popup) {
            state.compositor.TrackFlyoutFrames(true);
            state.uiDirty = true;
            InvalidateRect(state.hwnd, nullptr, FALSE);
        }
        ~OpticalSession() override { state.compositor.TrackFlyoutFrames(false); }
        bool Draw(ui::Compositor& dst, const D2D1_RECT_F& area, float scale, bool dark, bool& light) override {
            POINT origin{}, popup{};
            RECT screen{};
            GetClientRect(window, &screen);
            MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&screen), 2);
            if (!state.renderer.HasFlyoutBackdropPixels() || ui::Compositor::FrameSourceUnder(window, screen) != &state.compositor ||
                !ClientToScreen(state.hwnd, &origin) || !ClientToScreen(window, &popup)) return false;
            auto* dc = dst.Dc();
            const bool ok = material.Draw(dc, state.compositor.GlassSourceDevice(), state.compositor.FrameCopy(),
                state.compositor.FrameCopySerial(), origin, popup, area, radius_px >= 0 ? radius_px : 8*scale, scale, dark, EffectiveWindowGlass(state.appPrefs), light);
            if (ok && material.NeedsSettle()) InvalidateRect(window, nullptr, FALSE);
            return ok;
        }
    };
    hosts[s.hwnd] = {&s, [](void* context) {
        auto& app = *static_cast<AppState*>(context);
        if (app.safeMode || EffectiveWindowEffect(app.appPrefs) != ui::WindowEffect::LiquidGlass) return Policy::Default;
        // The power/transparency policy can read the registry and battery state.
        // Account for changes while a dialog is open, never poll it per frame.
        static thread_local ULONGLONG last_check = 0;
        static thread_local bool system_allows = false;
        const auto now = GetTickCount64();
        if (!last_check || now - last_check >= 1000) {
            system_allows = ui::SystemAllowsPopupAcrylic();
            last_check = now;
        }
        if (!system_allows || app.shot_high_contrast || ui::IsHighContrast() || !EffectiveWindowGlass(app.appPrefs).menus)
            return Policy::Solid;
        return Policy::Optical;
    }, [](void* context, HWND popup) -> std::unique_ptr<Session> {
        auto& app = *static_cast<AppState*>(context);
        if (!app.renderer.HasFlyoutBackdropPixels()) return {};
        return std::make_unique<OpticalSession>(app, popup);
    }};
#else
    (void)s;
#endif
}
}
