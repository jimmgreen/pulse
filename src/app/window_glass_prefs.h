#pragma once
#include "../common/json_utils.h"
#include "../ui/window_glass_settings.h"

namespace pulse::app {
inline ui::WindowGlassSettings ParseWindowGlassSettings(const std::wstring& json) {
    ui::WindowGlassSettings g;
    g.ApplyPreset(pulse::json::ExtractInt(json, L"window_glass_preset", g.preset));
    g.rate = ui::WindowGlassSettings::LoadRate(pulse::json::ExtractInt(json, L"window_glass_rate", g.rate),
        pulse::json::ExtractInt(json, L"window_glass_rate_mode_version", 0) >= 1);
    g.opacity = pulse::json::ExtractInt(json, L"window_glass_opacity", g.opacity);
    g.thickness = pulse::json::ExtractInt(json, L"window_glass_thickness", g.thickness);
    g.dispersion = pulse::json::ExtractInt(json, L"window_glass_dispersion", g.dispersion);
    g.glare = pulse::json::ExtractInt(json, L"window_glass_glare", g.glare);
    g.angle = pulse::json::ExtractInt(json, L"window_glass_angle", g.angle);
    g.frost = pulse::json::ExtractInt(json, L"window_glass_frost", g.frost);
    g.menus = pulse::json::ExtractBool(json, L"window_glass_menus", g.menus);
    g.pointer = pulse::json::ExtractBool(json, L"window_glass_pointer", g.pointer);
    g.battery = pulse::json::ExtractBool(json, L"window_glass_battery", g.battery);
    g.sync = pulse::json::ExtractBool(json, L"window_glass_sync", g.sync);
    g.custom = pulse::json::ExtractBool(json, L"window_glass_custom", g.custom);
    g.ior = pulse::json::ExtractInt(json, L"window_glass_ior100", static_cast<int>(std::lround(g.ior * 100))) / 100.0;
    g.Normalize();
    return g;
}
} // namespace pulse::app
