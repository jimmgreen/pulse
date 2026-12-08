// extension_status_items.cpp - The status bar's extension items: live ones from
// pulse.statusbar, declared ones (contributes.statusItems) until the package's
// runtime loads, ordered and filtered by the layout's "ext:<id>" entries.
#include "extension_status_items.h"

#include "app_state.h"
#include "status_items.h"
#include "extensions/icon_registry.h"
#include "extensions/manifest.h"
#include "extensions/runtime.h"
#include "extensions/native/session.h"
#include "../common/json_value.h"
#include "../common/localization.h"

#include <algorithm>
#include <utility>

namespace pulse {
namespace {

namespace sb = extensions::statusbar;

constexpr uint32_t kToneMuted = 1;  // PULSE_STATUS_TONE_MUTED: a place the runtime has not filled yet

std::wstring Localized(const extensions::ManifestLocalizedText& value) {
    const auto language = l10n::effective_language();
    if (language == l10n::Language::EnUS) return json::Wide(value.en.empty() ? value.zh : value.en);
    if (language == l10n::Language::ZhTW) {
        if (!value.tw.empty()) return json::Wide(value.tw);
        if (!value.zh.empty()) return l10n::HantText(json::Wide(value.zh));
        return json::Wide(value.en);
    }
    return json::Wide(value.zh.empty() ? value.en : value.zh);
}

std::wstring WideId(const std::string& id) { return std::wstring(id.begin(), id.end()); }  // ASCII ids

}  // namespace

std::vector<sb::View> OrderExtensionStatusItems(std::vector<sb::View> items, std::wstring_view spec) {
    const auto tokens = app::ExtensionStatusTokens(spec);
    if (tokens.empty()) return items;
    std::vector<sb::View> out;
    out.reserve(items.size());
    std::vector<bool> taken(items.size(), false);
    for (const auto& token : tokens) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (taken[i] || WideId(items[i].id) != token.id) continue;
            taken[i] = true;
            if (!token.hidden) out.push_back(items[i]);
        }
    }
    for (size_t i = 0; i < items.size(); ++i)
        if (!taken[i]) out.push_back(std::move(items[i]));
    return out;
}

std::vector<sb::View> ExtensionStatusItems(const AppState& s) {
    std::vector<sb::View> items = sb::Registry::Instance().Visible(sb::WindowKeyFromHandle(s.hwnd));
    for (size_t package = 0; package < extensions::PackageCount(); ++package) {
        const auto* manifest = extensions::PackageManifest(package);
        if (!manifest || manifest->status_items.empty() || !extensions::PackageEnabled(package)) continue;
        // A loaded runtime shows what it added (or chose not to).
        if (extensions::native::PackageSessionLoaded(s.hwnd, package)) continue;
        for (const auto& declared : manifest->status_items) {
            const bool added = std::any_of(items.begin(), items.end(), [&](const sb::View& item) {
                return item.package_id == manifest->id && item.id == declared.id;
            });
            if (added) continue;
            sb::View item;
            item.text = Localized(declared.text);
            item.tooltip = Localized(declared.tooltip);
            item.tone = kToneMuted;
            if (!declared.icon.empty()) {
                std::string_view icon = declared.icon;
                if (icon.starts_with("icon:")) icon.remove_prefix(5);
                if (const auto resolved = extensions::icons::GlobalRegistry().ResolveName(manifest->id, icon))
                    item.icon = *resolved;
            }
            item.package_id = manifest->id;
            item.id = declared.id;
            items.push_back(std::move(item));
        }
    }
    return OrderExtensionStatusItems(std::move(items), s.appPrefs.ui_status_items);
}

}  // namespace pulse
