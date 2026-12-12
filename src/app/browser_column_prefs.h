#pragma once

#include "media_column_prefs.h"
#include "../ui/details_column_set.h"
#include "../common/json_utils.h"

namespace pulse::app {

// A dialog can read the main preferences, but must never save a partial
// app.json or edit global settings in the calling process.
struct BrowserColumnPrefs {
    uint32_t details_columns = ui::kDetailsColumnsDefault;
    ui::DetailsColumnOrder details_column_order = ui::kDetailsColumnOrderDefault;
    bool media_columns = true;
    MediaViews media_views;
};

inline void ReadBrowserMediaPrefs(const std::wstring& json, bool& media_columns, MediaViews& media_views) {
    media_columns = pulse::json::ExtractBool(json, L"media_columns", true);
    media_views = {};
    for (size_t i = 0; i < media_views.profiles.size(); ++i) {
        const auto key = L"media_fields_" + std::to_wstring(i + 1);
        const int value = pulse::json::ExtractInt(json, key.c_str(), static_cast<int>(ui::kDefaultMediaMasks[i]));
        media_views.profiles[i].common.fields = value < 0 ? ui::kDefaultMediaMasks[i] : static_cast<uint32_t>(value) & ui::kAllowedMediaMasks[i];
    }
    for (const auto& record : pulse::json::ExtractStringArray(json, L"media_views"))
        media_views.LoadRecord(record);
}

} // namespace pulse::app
