#pragma once
#include "../ui/local_menu_glass_link.h"
#include "../ui/popup_live_glass.h"
#include "../ui/local_menu_glass_material.h"

namespace pulse {
inline void RegisterOwnerMenuOptics() {
    ui::local_menu_glass::binder = [](ui::FluentMenu& menu, ui::Compositor& source, HWND anchor, bool complete) {
        menu.SetNativeAcrylic(false);
        const HWND window = source.Hwnd();
        auto owner = ui::dialog_glass::Owner(window, GetAncestor(anchor ? anchor : window, GA_ROOT));
        auto info = ui::dialog_glass::hosts.find(owner);
        if (info == ui::dialog_glass::hosts.end()) { menu.SetMaterialTracking({}); return; }
        auto& s = *static_cast<AppState*>(info->second.context);
        if (s.safeMode || s.shot_high_contrast ||
            !EffectiveWindowGlass(s.appPrefs).menus || EffectiveWindowEffect(s.appPrefs) != ui::WindowEffect::LiquidGlass ||
            ui::IsHighContrast() || !ui::SystemAllowsPopupAcrylic()) { menu.SetMaterialTracking({}); return; }
        const auto settings = EffectiveWindowGlass(s.appPrefs);
        if (settings.rate != 0 && !ui::MainLiveGlass::IsBatteryStatic(settings.battery))
            ui::BindNativeMenuGlass(menu, settings, s.darkMode);
        ui::local_menu_glass::ConfigureMaterial(menu,source,complete,settings);
    };
}
}
