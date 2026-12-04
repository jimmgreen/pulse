#include "app_internal.h"
#include "../ui/ui_renderer.h"
#include "../ui/window_material.h"
#include "theme_packs.h"
#include "../ui/dialog_glass_link.h"
#ifdef PULSE_WINDOW_GLASS
#include "../ui/menu_flyout_glass.h"
#include "standalone_popup_glass.h"
#include "../ui/main_live_glass.h"
#include "local_menu_glass.h"
#endif

namespace pulse {
void RegisterDialogGlassOwner(AppState& s) {
#ifdef PULSE_WINDOW_GLASS
    using namespace ui::dialog_glass;
    RegisterOwnerMenuOptics();
    RegisterStandalonePopupGlass();
    struct OpticalSession final : Session {
        AppState& state;
        HWND window;
        ui::MenuFlyoutGlass material;
        ui::MainLiveGlass native;
        ui::Compositor* attached = nullptr;
        bool complete = false;
        void Detach() {
            if (attached) native.Detach(*attached);
            attached = nullptr;
        }
        bool CompleteFrame() const override { return complete; }
        explicit OpticalSession(AppState& owner, HWND popup) : state(owner), window(popup) {
            state.compositor.TrackFlyoutFrames(true);
            state.uiDirty = true;
            InvalidateRect(state.hwnd, nullptr, FALSE);
        }
        ~OpticalSession() override { Detach(); state.compositor.TrackFlyoutFrames(false); }
        bool Draw(ui::Compositor& dst, const D2D1_RECT_F& area, float scale, bool dark, bool& light) override {
            const auto settings = EffectiveWindowGlass(state.appPrefs);
            POINT origin{}, popup{};
            RECT screen{static_cast<LONG>(std::floor(area.left)), static_cast<LONG>(std::floor(area.top)),
                        static_cast<LONG>(std::ceil(area.right)), static_cast<LONG>(std::ceil(area.bottom))};
            MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&screen), 2);
            complete = state.renderer.HasFlyoutBackdropPixels() &&
                ui::Compositor::FrameSourceUnder(window, screen) == &state.compositor &&
                ClientToScreen(state.hwnd, &origin) && ClientToScreen(window, &popup) &&
                material.Draw(dst.Dc(), state.compositor.GlassSourceDevice(), state.compositor.FrameCopy(),
                    state.compositor.FrameCopySerial(), origin, popup, area,
                    radius_px >= 0 ? radius_px : 8*scale, scale, dark, settings, light);
            if (complete) {
                Detach();
                if (material.NeedsSettle()) InvalidateRect(window, nullptr, FALSE);
                return true;
            }
            // A WUC backdrop is absent from the owner swapchain. Attach directly
            // to the popup so DWM, not a stale snapshot, samples the z-ordered scene.
            if (dst.Hwnd() != window || !settings.rate || ui::MainLiveGlass::IsBatteryStatic(settings.battery)) {
                Detach();
                return false;
            }
            light = dark;
            attached = &dst;
            return native.Update(dst, settings, scale, dark, &area, radius_px >= 0 ? radius_px : 8*scale);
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
        return std::make_unique<OpticalSession>(app, popup);
    }, [](void* context) {
        const auto settings = EffectiveWindowGlass(static_cast<AppState*>(context)->appPrefs);
        return settings.rate != 0 && !ui::MainLiveGlass::IsBatteryStatic(settings.battery);
    }};
#else
    (void)s;
#endif
}
}
