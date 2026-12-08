#include "sidebar_toggle_menu.h"

#include "app_commands.h"
#include "../common/localization.h"
#include "../ui/fluent_menu.h"
#include "../ui/layout_panel.h"

#include <vector>

namespace pulse {

void ShowSidebarToggleMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    constexpr int kFixed = 35401, kFloat = 35402, kHidden = 35403, kBrand = 35404,
                  kVerticalTabs = 35405;
    const int mode = s.appPrefs.ui_sidebar_mode;
    std::vector<ui::FluentMenuItem> items;
    const auto add_seg = [&](int command, int value, l10n::StringId id) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(id);
        item.checked = mode == value;
        // TrackPopup paints a checked row only when the check arrives as a glyph.
        if (item.checked) item.glyph = L"\xE73E";
        items.push_back(std::move(item));
    };
    add_seg(kFixed, 0, l10n::StringId::SidebarMenuDocked);
    add_seg(kFloat, 1, l10n::StringId::SidebarMenuFloating);
    add_seg(kHidden, 2, l10n::StringId::SidebarMenuHidden);
    items.back().separator_after = true;
    ui::FluentMenuItem brand;
    brand.command = kBrand;
    brand.text = l10n::Get(l10n::StringId::SettingsTitleBrand);
    brand.checked = s.appPrefs.show_title_brand;
    if (brand.checked) brand.glyph = L"\xE73E";
    items.push_back(std::move(brand));
    ui::FluentMenuItem tabs;
    tabs.command = kVerticalTabs;
    tabs.text = l10n::Get(l10n::StringId::SettingsVerticalTabs);
    tabs.checked = s.appPrefs.vertical_tabs;
    if (tabs.checked) tabs.glyph = L"\xE73E";
    items.push_back(std::move(tabs));

    const int command = s.menu->TrackPopup(screen_pt, std::move(items));
    switch (command) {
    case kFixed: SetLayoutSegment(s, ui::LayoutPanelSegment::Sidebar, 0); break;
    case kFloat: SetLayoutSegment(s, ui::LayoutPanelSegment::Sidebar, 1); break;
    case kHidden: SetLayoutSegment(s, ui::LayoutPanelSegment::Sidebar, 2); break;
    case kBrand:
        s.appPrefs.show_title_brand = !s.appPrefs.show_title_brand;
        CommitUiLayout(s, app::SettingsEffect::None);
        break;
    case kVerticalTabs:
        s.appPrefs.vertical_tabs = !s.appPrefs.vertical_tabs;
        CommitUiLayout(s, app::SettingsEffect::None);
        break;
    default: return;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace pulse
