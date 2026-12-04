#pragma once
#include "../ui/standalone_popup_surface.h"
#include "../ui/main_live_glass.h"
#include "../ui/window_material.h"

namespace pulse {
inline void RegisterStandalonePopupGlass() {
    ui::standalone_popup_factory = [](const ui::WindowGlassSettings& settings) -> std::unique_ptr<ui::dialog_glass::Session> {
        struct Session final : ui::dialog_glass::Session {
            ui::WindowGlassSettings settings;
            ui::MainLiveGlass live;
            ui::Compositor* attached = nullptr;
            explicit Session(const ui::WindowGlassSettings& s) : settings(s) {}
            ~Session() override { if (attached) live.Detach(*attached); }
            bool Draw(ui::Compositor& dst, const D2D1_RECT_F& area, float scale, bool dark, bool& light) override {
                if (!ui::SystemAllowsPopupAcrylic() || ui::MainLiveGlass::IsBatteryStatic(settings.battery) ||
                    !dst.UsesTransparentComposition()) {
                    if (attached) live.Detach(*attached);
                    attached = nullptr;
                    return false;
                }
                attached = &dst;
                light = dark;
                return live.Update(dst, settings, scale, dark, &area, radius_px) && live.Refracting();
            }
        };
        return std::make_unique<Session>(settings);
    };
}
}
