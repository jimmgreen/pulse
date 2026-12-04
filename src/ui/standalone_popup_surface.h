#pragma once
#include "dialog_glass_link.h"
#include "window_glass_settings.h"

namespace pulse::ui {
// Copied to the jump thread with its preferences. The session is constructed
// and destroyed on the popup's own thread, never borrowing the host HWND.
using StandalonePopupFactory = std::unique_ptr<dialog_glass::Session> (*)(const WindowGlassSettings&);
inline StandalonePopupFactory standalone_popup_factory = nullptr;
struct StandalonePopupPolicy {
    WindowGlassSettings settings{};
    StandalonePopupFactory create = nullptr;
};
struct StandalonePopupSurface {
    std::unique_ptr<dialog_glass::Session> session;
    WindowGlassSettings applied{};
    bool Draw(const StandalonePopupPolicy& policy, Compositor& dst, const D2D1_RECT_F& pixels,
              float scale, float radius, bool dark, bool& light) {
        if (!policy.create || !policy.settings.menus || policy.settings.rate == 0 || !IsWindowVisible(dst.Hwnd())) {
            session.reset();
            return false;
        }
        if (!session || applied != policy.settings) {
            session.reset();
            session = policy.create(policy.settings);
            applied = policy.settings;
        }
        if (!session) return false;
        session->radius_px = radius;
        return session->Draw(dst, pixels, scale, dark, light);
    }
};
}
