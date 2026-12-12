// Details header and View > Choose columns share the same pane-scoped popup.
#include "details_column_menu.h"
#include "app_internal.h"
#include "app_commands.h"
#include "app_hosted_edit.h"
#include "extension_columns_ui.h"
#include "media_columns_ui.h"
#include "app_runtime.h"
#include "media_column_menu.h"
#include "folder_view_prefs.h"

namespace pulse {
namespace {
namespace mc = app::media_menu;
using I = l10n::StringId;
using K = mc::K;
using Renderer = mc::Renderer;

struct Shown {
    uint32_t mask = 0;
    std::vector<std::wstring> extensions;
    bool search = false;
};

Shown VisibleColumns(AppState& s, int index) {
    Shown result;
    const auto vm = BuildVm(s, false);
    if (index < 0 || index >= static_cast<int>(vm.pane_slots.size())) return result;
    const auto& slot = vm.pane_slots[index];
    const auto columns = s.renderer.DetailsColumns(s.renderer.PaneBodyBounds(slot.pane, slot.rect), slot.pane);
    result.search = slot.pane.is_search;
    for (int i = 0; i < columns.count; ++i) {
        const auto kind = columns.kinds[i];
        if (Renderer::IsExtensionColumn(kind)) {
            const auto ext = Renderer::ExtensionColumnIndex(kind);
            if (ext < slot.pane.extension_columns.size()) result.extensions.push_back(slot.pane.extension_columns[ext].key);
        } else {
            result.mask |= 1u << static_cast<uint32_t>(kind);
        }
    }
    return result;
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
    bool advanced = false;
    while (valid()) {
        const auto& prefs = s.appPrefs;
        const bool supported = !key.empty() && app::SupportsMediaColumns(*tab);
        const int profile = supported ? app::MediaFolderKindFor(*tab) : 0;
        const auto clicked_kind = clicked < 0 ? K::Name : static_cast<K>(clicked);
        int token = mc::Token(profile, clicked_kind);
        if (profile && token && !mc::Checked(mc::Resolve(prefs, key, profile), token)) token = 0;
        const auto order = [&] {
            return mc::FieldList(profile, mc::Resolve(prefs, key, profile), advanced);
        };
        auto fields = profile ? order() : std::vector<int>{};
        auto build = [&] {
            const auto shown = VisibleColumns(s, index);
            mc::Rows rows;
            if (profile) {
                rows = mc::Build(prefs, key, profile, shown.mask, token, advanced, fields);
            } else {
                rows = app::BuildDetailsColumnMenu(prefs.details_columns, shown.mask, shown.search);
                rows.back().enabled |= prefs.details_column_order != ui::kDetailsColumnOrderDefault;
                if (token && (prefs.details_columns & (1u << token))) {
                    auto hide = mc::Item(mc::kHideColumn, I::ColumnHideHere, L"\xED1A");
                    hide.shortcut = mc::Label(0, token);
                    hide.separator_after = true;
                    rows.insert(rows.begin(), std::move(hide));
                }
                if (supported) {
                    auto type = mc::Profiles(0, prefs.media_views.Override(key), prefs.media_columns);
                    type.separator_after = true;
                    rows.insert(rows.end() - 1, std::move(type));
                }
            }
            if (!profile || advanced) {
                auto extra = app::BuildExtensionColumnMenuRows(prefs.extension_columns_hidden, shown.extensions);
                if (!extra.empty()) {
                    extra.back().separator_after = true;
                    rows.insert(rows.end() - 1, std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
                }
            }
            return rows;
        };
        auto refresh = [&] {
            RepaintColumns(s);
            return s.menu->ReplaceItems(build(), false);
        };
        auto store = [&](const ui::MediaLayout& view) {
            auto next = prefs.media_views;
            next.Set(key, profile, view);
            s.settings.MediaColumns(true, next);
        };
        bool reopen = false;
        if (advanced && profile) {
            s.menu->SetReorderHandler([&](int from, int to) {
                if (!valid()) return;
                auto view = mc::Resolve(prefs, key, profile);
                const auto src = std::find(fields.begin(), fields.end(), from);
                const auto dst = std::find(fields.begin(), fields.end(), to);
                if (src == fields.end() || dst == fields.end()) return;
                view.order = ui::MoveMediaField(view.order, from, to, src < dst);
                store(view);
                fields = order();
                if (!refresh()) { reopen = true; s.menu->DismissImmediately(); }
            });
        }
        s.menu->SetKeepOpenHandler([&](int cmd) {
            if (!valid()) return false;
            if (profile && cmd == mc::kScope) {
                auto next = prefs.media_views;
                next.ToggleScope(key, profile);
                s.settings.MediaColumns(true, next);
            } else if (profile && cmd >= mc::kField && cmd < mc::kField + ui::kMediaSlotBase + ui::kMediaSlots) {
                auto view = mc::Resolve(prefs, key, profile);
                mc::Toggle(view, cmd - mc::kField);
                store(view);
            } else if (profile && cmd >= mc::kPreset && cmd < mc::kPreset + 3) {
                store(mc::PresetLayout(profile, cmd - mc::kPreset));
                fields = order();
            } else if (!profile && app::ApplyDetailsColumnCommand(prefs.details_columns, cmd) != prefs.details_columns &&
                       cmd != app::kDetailsColumnsReset) {
                s.settings.DetailsColumns(app::ApplyDetailsColumnCommand(prefs.details_columns, cmd));
            } else if (cmd >= app::kExtensionColumnToggleBase && cmd < mc::kProfile) {
                auto hidden = prefs.extension_columns_hidden;
                if (!app::ApplyExtensionColumnCommand(hidden, cmd)) return false;
                s.settings.ExtensionColumns(hidden, prefs.extension_column_widths);
            } else return false;
            if (!refresh()) { reopen = true; s.menu->DismissImmediately(); }
            return true;
        });
        const int cmd = s.menu->TrackPopup(anchor, build());
        s.menu->SetKeepOpenHandler({});
        s.menu->SetReorderHandler({});
        if (!valid()) return;
        if (reopen) continue;
        if (!cmd) return;
        if (profile && (cmd == mc::kAdvanced || cmd == mc::kBack)) {
            advanced = cmd == mc::kAdvanced;
            continue;
        }
        if (supported && ((cmd >= mc::kProfile && cmd <= mc::kHideHere) || cmd == mc::kMediaEnabled)) {
            auto next = prefs.media_views;
            if (cmd != mc::kMediaEnabled) next.Select(key, cmd == mc::kHideHere ? -1 : cmd - mc::kProfile);
            s.settings.MediaColumns(true, next);
            RepaintColumns(s);
            advanced = false;
            clicked = -1;
            continue;
        }
        if (cmd == mc::kHideColumn && token) {
            if (profile) {
                auto view = mc::Resolve(prefs, key, profile);
                if (mc::Checked(view, token)) mc::Toggle(view, token);
                store(view);
            } else s.settings.DetailsColumns(prefs.details_columns & ~(1u << token));
        } else if (profile && cmd == mc::kMediaReset) {
            tab->media_column_widths[profile - 1] = {};
            store({});
        } else if (profile && cmd == mc::kSave) {
            const auto name = AskViewName(*s.menu, anchor);
            if (!valid()) return;
            if (!name.empty()) {
                auto next = prefs.media_views;
                auto& saved = next.profiles[profile - 1].saved;
                std::wstring unique = name;
                for (int n = 2; saved.contains(unique); ++n) unique = name.substr(0, 58) + L" (" + std::to_wstring(n) + L")";
                saved[unique] = mc::Resolve(prefs, key, profile);
                s.settings.MediaColumns(true, next);
            }
            continue;
        } else if (profile && cmd >= mc::kRecall && cmd < mc::kDelete + static_cast<int>(mc::kViewLimit)) {
            auto next = prefs.media_views;
            auto& saved = next.profiles[profile - 1].saved;
            const auto pos = cmd - (cmd >= mc::kDelete ? mc::kDelete : mc::kRecall);
            if (static_cast<size_t>(pos) >= saved.size()) return;
            const auto it = std::next(saved.begin(), pos);
            if (cmd >= mc::kDelete) saved.erase(it);
            else next.Set(key, profile, it->second);
            s.settings.MediaColumns(true, next);
            if (cmd >= mc::kDelete) continue;
        } else if (!profile && cmd == app::kDetailsColumnsReset) {
            s.settings.DetailsColumnOrder(ui::kDetailsColumnOrderDefault);
            s.settings.DetailsColumns(ui::kDetailsColumnsDefault);
        }
        RepaintColumns(s);
        return;
    }
}

} // namespace pulse
