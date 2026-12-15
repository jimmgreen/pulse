#pragma once
#include "companion_bar.h"
#include "../app/window_glass_prefs.h"
#include "../common/config_json.h"
#include "../common/utf8_file.h"
#include "../ui/window_effect_support.h"

namespace pulse::dialog_overlay {
// Read only presentation policy: no list-order/places catalog, session mutation or repair.
inline bool ReadCompanionAppearance(const std::wstring& file, CompanionAppearance& result) {
    std::wstring data;
    if (!ReadUtf8File(file, data) || !json::ValidConfigObject(data)) return false;
    CompanionAppearance prefs;
    prefs.liquid = ui::WindowEffectFromId(json::ExtractString(data, L"window_effect", L"")) == ui::WindowEffect::LiquidGlass;
    prefs.glass = app::ParseWindowGlassSettings(data);
    prefs.theme = json::ExtractInt(data, L"theme_mode", -1);
    result = prefs;
    return true;
}
}
