// Details header and View > Choose columns share the same pane-scoped popup.
#include "details_column_menu.h"
#include "app_internal.h"
#include "app_commands.h"
#include "app_hosted_edit.h"
#include "extension_columns_ui.h"
#include "media_columns_ui.h"
#include "app_runtime.h"
#include "media_column_menu.h"
#include "../ui/browser_columns.h"
#include "folder_view_prefs.h"

namespace pulse {
namespace {
namespace mc = app::media_menu;
using I = l10n::StringId;
using ui::browser::Shown;

Shown VisibleColumns(AppState& s, int index) {
    Shown result;
    const auto vm = BuildVm(s, false);
    if (index < 0 || index >= static_cast<int>(vm.pane_slots.size())) return result;
    const auto& slot = vm.pane_slots[index];
    const auto columns = s.renderer.DetailsColumns(s.renderer.PaneBodyBounds(slot.pane, slot.rect), slot.pane);
    return ui::browser::VisibleColumns(columns, slot.pane);
}

std::wstring AskViewName(ui::FluentMenu& menu, POINT anchor) {
    auto make = [](const std::wstring& text) {
        auto save = mc::Item(mc::kSave, I::Save, L"\xE74E");
        save.enabled = text.find_first_not_of(L" \t\r\n") != std::wstring::npos && text.size() <= 64;
        return mc::Rows{std::move(save)};
    };
    menu.SetFilterPlaceholder(l10n::Get(I::ColumnViewName));
    const int command = menu.TrackPopup(anchor, make({}), make);
    if (command != mc::kSave && !menu.LastFilterCommitted()) return {};
    auto name = menu.LastFilterQuery();
    const auto first = name.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos || name.size() > 64) return {};
    return name.substr(first, name.find_last_not_of(L" \t\r\n") - first + 1);
}

void RepaintColumns(AppState& s) {
    if (s.renameIndex >= 0) LayoutRenameOverlay(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace

void ShowPaneColumns(AppState& s, POINT anchor, int index, int clicked) {
    if (index < 0 || !EnsureMenu(s)) return;
    auto* pane = PaneAtSlot(s, index);
    auto* tab = pane ? pane->ActiveTab() : nullptr;
    if (!tab || tab->view_mode != ui::ViewMode::Details) return;
    const auto path = tab->current_path;
    const auto key = app::FolderPrefKey(path);
    const auto valid = [&] {
        auto* now = PaneAtSlot(s, index);
        return now && now->ActiveTab() == tab && tab->current_path == path &&
               tab->view_mode == ui::ViewMode::Details;
    };
    ui::browser::ColumnHost host;
    host.persistent = true;
    host.valid = valid;
    host.profile = [&] { return app::SupportsMediaColumns(*tab) ? app::MediaFolderKindFor(*tab) : -1; };
    host.visible = [&] { return VisibleColumns(s, index); };
    host.repaint = [&] { RepaintColumns(s); };
    host.standard = [&](uint32_t mask) { s.settings.DetailsColumns(mask); };
    host.media = [&](const app::MediaViews& next) { s.settings.MediaColumns(true, next); };
    host.reset_widths = [&](int profile) {
        if (profile) tab->media_column_widths[profile - 1] = {};
        else s.settings.DetailsColumnOrder(ui::kDetailsColumnOrderDefault);
    };
    host.extensions = [&](const auto& shown) {
        return app::BuildExtensionColumnMenuRows(s.appPrefs.extension_columns_hidden, shown);
    };
    host.toggle_extension = [&](int cmd) {
        if (cmd < app::kExtensionColumnToggleBase || cmd >= mc::kProfile) return false;
        auto hidden = s.appPrefs.extension_columns_hidden;
        if (!app::ApplyExtensionColumnCommand(hidden, cmd)) return false;
        s.settings.ExtensionColumns(hidden, s.appPrefs.extension_column_widths);
        return true;
    };
    host.ask_name = [&] { return AskViewName(*s.menu, anchor); };
    ui::browser::TrackColumns(*s.menu, anchor, clicked, key, s.appPrefs, host);
}

} // namespace pulse
