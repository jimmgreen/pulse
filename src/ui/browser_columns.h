#pragma once

#include "../app/details_column_menu.h"
#include "../app/media_column_menu.h"
#include <functional>

namespace pulse::ui::browser {
namespace mc = app::media_menu;
using K = mc::K;
using I = mc::I;
using Renderer = mc::Renderer;

struct Shown {
    uint32_t mask = 0;
    std::vector<std::wstring> extensions;
    bool search = false;
};

inline Shown VisibleColumns(const MainRenderer::DetailsColumnLayout& columns, const PaneViewModel& pane) {
    Shown result;
    result.search = pane.is_search;
    for (int i = 0; i < columns.count; ++i) {
        const auto kind = columns.kinds[i];
        if (Renderer::IsExtensionColumn(kind)) {
            const auto ext = Renderer::ExtensionColumnIndex(kind);
            if (ext < pane.extension_columns.size()) result.extensions.push_back(pane.extension_columns[ext].key);
        } else if (static_cast<unsigned>(kind) < 32) {
            result.mask |= 1u << static_cast<uint32_t>(kind);
        }
    }
    return result;
}

// Callbacks are scoped to TrackColumns. Only the main window can persist a
// view, change its global scope, or manage extension providers.
struct ColumnHost {
    bool persistent = false;
    std::function<bool()> valid;
    std::function<int()> profile; // -1 unsupported, 0 ordinary, otherwise a media profile
    std::function<Shown()> visible;
    std::function<void()> repaint;
    std::function<void(uint32_t)> standard;
    std::function<void(app::MediaViews)> media;
    std::function<void(int)> reset_widths;
    std::function<mc::Rows(const std::vector<std::wstring>&)> extensions;
    std::function<bool(int)> toggle_extension;
    std::function<std::wstring()> ask_name;
};

inline void TrackColumns(FluentMenu& menu, POINT anchor, int clicked, const std::wstring& key,
                         const auto& prefs, const ColumnHost& host) {
    bool advanced = false;
    while (host.valid()) {
        const int requested = host.profile();
        const bool supported = requested >= 0 && !key.empty();
        const int profile = supported && requested <= ui::kMediaProfileCount ? requested : 0;
        const auto clicked_kind = clicked < 0 ? K::Name : static_cast<K>(clicked);
        int token = mc::Token(profile, clicked_kind);
        if (profile && token && !mc::Checked(mc::Resolve(prefs, key, profile), token)) token = 0;
        const auto order = [&] {
            return mc::FieldList(profile, mc::Resolve(prefs, key, profile), advanced);
        };
        auto fields = profile ? order() : std::vector<int>{};
        auto build = [&] {
            const auto shown = host.visible();
            mc::Rows rows;
            if (profile) {
                rows = mc::Build(prefs, key, profile, shown.mask, token, advanced, fields, host.persistent);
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
            if ((!profile || advanced) && host.extensions) {
                auto extra = host.extensions(shown.extensions);
                if (!extra.empty()) {
                    extra.back().separator_after = true;
                    rows.insert(rows.end() - 1, std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
                }
            }
            return rows;
        };
        auto refresh = [&] {
            host.repaint();
            return menu.ReplaceItems(build(), false);
        };
        auto store = [&](const ui::MediaLayout& view) {
            auto next = prefs.media_views;
            next.Set(key, profile, view);
            host.media(std::move(next));
        };
        bool reopen = false;
        if (advanced && profile) {
            menu.SetReorderHandler([&](int from, int to) {
                if (!host.valid()) return;
                auto view = mc::Resolve(prefs, key, profile);
                const auto src = std::find(fields.begin(), fields.end(), from);
                const auto dst = std::find(fields.begin(), fields.end(), to);
                if (src == fields.end() || dst == fields.end()) return;
                view.order = ui::MoveMediaField(view.order, from, to, src < dst);
                store(view);
                fields = order();
                if (!refresh()) { reopen = true; menu.DismissImmediately(); }
            });
        }
        menu.SetKeepOpenHandler([&](int cmd) {
            if (!host.valid()) return false;
            if (profile && host.persistent && cmd == mc::kScope) {
                auto next = prefs.media_views;
                next.ToggleScope(key, profile);
                host.media(std::move(next));
            } else if (profile && cmd >= mc::kField && cmd < mc::kField + ui::kMediaSlotBase + ui::kMediaSlots) {
                auto view = mc::Resolve(prefs, key, profile);
                mc::Toggle(view, cmd - mc::kField);
                store(view);
            } else if (profile && cmd >= mc::kPreset && cmd < mc::kPreset + 3) {
                store(mc::PresetLayout(profile, cmd - mc::kPreset));
                fields = order();
            } else if (!profile && app::ApplyDetailsColumnCommand(prefs.details_columns, cmd) != prefs.details_columns &&
                       cmd != app::kDetailsColumnsReset) {
                host.standard(app::ApplyDetailsColumnCommand(prefs.details_columns, cmd));
            } else if (host.toggle_extension && host.toggle_extension(cmd)) {
                // Extensions own their settings and validation.
            } else return false;
            if (!refresh()) { reopen = true; menu.DismissImmediately(); }
            return true;
        });
        const int cmd = menu.TrackPopup(anchor, build());
        menu.SetKeepOpenHandler({});
        menu.SetReorderHandler({});
        if (!host.valid()) return;
        if (reopen) continue;
        if (!cmd) return;
        if (profile && (cmd == mc::kAdvanced || cmd == mc::kBack)) {
            advanced = cmd == mc::kAdvanced;
            continue;
        }
        if (supported && ((cmd >= mc::kProfile && cmd <= mc::kHideHere) || cmd == mc::kMediaEnabled)) {
            auto next = prefs.media_views;
            if (cmd != mc::kMediaEnabled) next.Select(key, cmd == mc::kHideHere ? -1 : cmd - mc::kProfile);
            host.media(std::move(next));
            host.repaint();
            advanced = false;
            clicked = -1;
            continue;
        }
        if (cmd == mc::kHideColumn && token) {
            if (profile) {
                auto view = mc::Resolve(prefs, key, profile);
                if (mc::Checked(view, token)) mc::Toggle(view, token);
                store(view);
            } else host.standard(prefs.details_columns & ~(1u << token));
        } else if (profile && cmd == mc::kMediaReset) {
            host.reset_widths(profile);
            store({});
        } else if (profile && host.ask_name && cmd == mc::kSave) {
            const auto name = host.ask_name();
            if (!host.valid()) return;
            if (!name.empty()) {
                auto next = prefs.media_views;
                auto& saved = next.profiles[profile - 1].saved;
                std::wstring unique = name;
                for (int n = 2; saved.contains(unique); ++n) unique = name.substr(0, 58) + L" (" + std::to_wstring(n) + L")";
                saved[unique] = mc::Resolve(prefs, key, profile);
                host.media(std::move(next));
            }
            continue;
        } else if (profile && cmd >= mc::kRecall && cmd < mc::kDelete + static_cast<int>(mc::kViewLimit)) {
            auto next = prefs.media_views;
            if (!host.persistent && cmd >= mc::kDelete) return;
            auto& saved = next.profiles[profile - 1].saved;
            const auto pos = cmd - (cmd >= mc::kDelete ? mc::kDelete : mc::kRecall);
            if (static_cast<size_t>(pos) >= saved.size()) return;
            const auto it = std::next(saved.begin(), pos);
            if (cmd >= mc::kDelete) saved.erase(it);
            else next.Set(key, profile, it->second);
            host.media(std::move(next));
            if (cmd >= mc::kDelete) continue;
        } else if (!profile && cmd == app::kDetailsColumnsReset) {
            host.reset_widths(0);
            host.standard(ui::kDetailsColumnsDefault);
        }
        host.repaint();
        return;
    }
}

} // namespace pulse::ui::browser
