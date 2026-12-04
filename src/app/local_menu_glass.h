#pragma once
#include "../ui/local_menu_glass_link.h"
#include "../ui/local_menu_glass_material.h"

namespace pulse {
inline void RegisterOwnerMenuOptics() {
    ui::local_menu_glass::binder = [](ui::FluentMenu& menu, ui::Compositor& source, HWND anchor, bool complete) {
        const HWND window = source.Hwnd();
        auto owner = ui::dialog_glass::Owner(window, GetAncestor(anchor ? anchor : window, GA_ROOT));
        auto info = ui::dialog_glass::hosts.find(owner);
        if (info == ui::dialog_glass::hosts.end()) { menu.SetMaterialTracking({}); return; }
        auto& s = *static_cast<AppState*>(info->second.context);
        if ((!complete && !ui::dialog_glass::HasOpticalPixels(window)) || s.safeMode || s.shot_high_contrast ||
            !EffectiveWindowGlass(s.appPrefs).menus || EffectiveWindowEffect(s.appPrefs) != ui::WindowEffect::LiquidGlass ||
            ui::IsHighContrast() || !ui::SystemAllowsPopupAcrylic()) { menu.SetMaterialTracking({}); return; }
        const auto settings = EffectiveWindowGlass(s.appPrefs);
        ui::local_menu_glass::ConfigureMaterial(menu,source,complete,settings);
    };
}
}
