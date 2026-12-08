#pragma once
// extension_status_items.h - The extension items a window's status bar shows,
// in the layout's order (AppPrefs::ui_status_items, "ext:<id>"): the
// pulse.statusbar items packages added and, for an enabled package whose native
// runtime has not loaded, its declared contributes.statusItems as quiet
// placeholders, so a layout's places are taken before any DLL loads.
#include "extensions/statusbar_registry.h"

#include <string_view>
#include <vector>

namespace pulse {
struct AppState;

// `items` in the spec's order: ids listed as "ext:<id>" first, in list order,
// then the others as they come; "-ext:<id>" leaves an item out.
std::vector<extensions::statusbar::View> OrderExtensionStatusItems(std::vector<extensions::statusbar::View> items,
                                                                   std::wstring_view spec);
// What the window's status bar draws, index for index (its hit tests index into it).
std::vector<extensions::statusbar::View> ExtensionStatusItems(const AppState& s);

}  // namespace pulse
