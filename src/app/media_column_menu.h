#pragma once
#include "app_model.h"
#include "app_prefs.h"
#include "../ui/ui_renderer.h"
#include "../ui/fluent_menu.h"
#include "../common/localization.h"

namespace pulse::app::media_menu {
using Renderer = ui::MainRenderer;
using I = l10n::StringId;
inline constexpr int kProfile = 34300; // automatic + profiles 1..4
inline constexpr int kHideHere = 34305;
inline constexpr int kMediaReset = 34306;
inline constexpr int kMediaEnabled = 34307;
inline constexpr int kField = 34310;

inline ui::FluentMenuItem Build(const app::AppPrefs& prefs, int current, int manual, uint32_t visible) {
    ui::FluentMenuItem menu;
    menu.text = l10n::Get(I::MediaHeader);
    menu.separator_after = true;
    auto add = [&](int command, std::wstring label, bool checked) -> ui::FluentMenuItem& {
        auto& item = menu.children.emplace_back();
        item.command = command;
        item.text = std::move(label);
        item.checked = checked;
        if (checked) item.glyph = L"\xE73E";
        return item;
    };
    if (!prefs.media_columns) {
        add(kMediaEnabled, l10n::Get(I::MediaColumnsTitle), false);
        return menu;
    }
    constexpr I labels[] = {I::TextRenderAuto, I::Images, I::Music, I::Videos, I::MediaModels};
    if (current) menu.text += L" · " + l10n::Get(labels[current]);
    add(kProfile, l10n::Get(I::MediaAutomatic), manual == 0);
    for (int i = 1; i <= ui::kMediaProfileCount; ++i) {
        auto& row = add(kProfile + i, l10n::Get(labels[i]), manual == i);
        row.tooltip = l10n::Get(I::MediaUseHere);
        if (!manual && current == i) row.badge_text = l10n::Get(I::TextRenderAuto);
    }
    add(kHideHere, l10n::Get(I::MediaNone), manual < 0);
    if (!current) return menu;
    menu.children.back().separator_after = true;
    const auto fields = Renderer::MediaFields(current);
    const auto mask = prefs.media_masks[current - 1];
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto kind = fields[i].kind;
        auto& item = add(kField + static_cast<int>(i),
            Renderer::MediaColumnLabel(kind, static_cast<uint8_t>(current)), (mask & (1u << i)) != 0);
        if (item.checked && !(visible & (1u << static_cast<uint32_t>(kind)))) {
            item.badge_text = l10n::Get(I::DetailsColumnNoRoom);
            item.tooltip = l10n::Get(I::DetailsColumnNoRoomTip);
        }
    }
    menu.children.back().separator_after = true;
    add(kMediaReset, l10n::Get(I::MediaReset), false).enabled = mask != ui::kDefaultMediaMasks[current - 1];
    return menu;
}

inline bool Apply(app::Tab& tab, ui::MediaMasks& masks, int current, int command) {
    if (command == kMediaEnabled) return true;
    if (command >= kProfile && command <= kHideHere) {
        tab.media_override = command == kHideHere ? -1 : command - kProfile;
        tab.media_override_path = tab.current_path;
    } else if (current && (command == kMediaReset ||
               (command >= kField && command < kField + static_cast<int>(Renderer::MediaFields(current).size())))) {
        auto& mask = masks[current - 1];
        mask = command == kMediaReset ? ui::kDefaultMediaMasks[current - 1] : mask ^ (1u << (command - kField));
        if (command == kMediaReset) tab.media_column_widths[current - 1] = {};
    } else return false;
    return true;
}
} // namespace pulse::app::media_menu
