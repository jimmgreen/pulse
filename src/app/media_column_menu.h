#pragma once
#include "browser_column_prefs.h"
#include "../ui/ui_renderer.h"
#include "../ui/fluent_menu.h"
#include "../common/localization.h"

namespace pulse::app::media_menu {
using Renderer = ui::MainRenderer;
using K = Renderer::ColumnKind;
using I = l10n::StringId;
using Row = ui::FluentMenuItem;
using Rows = std::vector<Row>;

inline constexpr int kProfile = 34300, kHideHere = 34305, kMediaReset = 34306, kMediaEnabled = 34307;
inline constexpr int kHideColumn = 34308, kAdvanced = 34309, kBack = 34310;
inline constexpr int kScope = 34311, kSave = 34312, kPreset = 34313;
inline constexpr int kField = 34320, kRecall = 34400, kDelete = 34500;
inline constexpr size_t kViewLimit = 64;

inline Row Item(int cmd, I label, const wchar_t* glyph = L"") {
    Row r;
    r.command = cmd;
    r.text = l10n::Get(label);
    r.glyph = glyph;
    return r;
}

inline Row Profiles(int profile, int manual, bool enabled) {
    if (!enabled) return Item(kMediaEnabled, I::MediaColumnsTitle);
    constexpr I labels[] = {I::MediaHeader, I::Images, I::Music, I::Videos, I::MediaModels};
    auto root = Item(0, labels[profile], L"\xE8B7");
    root.shortcut = l10n::Get(manual < 0 ? I::MediaNone : manual ? I::MediaUseHere : I::MediaAutomatic);
    for (int i = 0; i <= ui::kMediaProfileCount; ++i) {
        auto r = Item(kProfile + i, i ? labels[i] : I::MediaAutomatic);
        r.checked = i == manual;
        if (r.checked) r.glyph = L"\xE73E";
        if (i && !manual && i == profile) r.badge_text = l10n::Get(I::TextRenderAuto);
        root.children.push_back(std::move(r));
    }
    root.children.push_back(Item(kHideHere, I::MediaNone, manual < 0 ? L"\xE73E" : L""));
    root.children.back().checked = manual < 0;
    return root;
}

inline int Token(int profile, K kind) {
    if (ui::IsOrderableDetailsColumn(static_cast<uint32_t>(kind))) return static_cast<int>(kind);
    const int slot = Renderer::MediaColumnSlot(kind, profile);
    return slot < 0 ? 0 : ui::kMediaSlotBase + slot;
}

inline K Kind(int profile, int token) {
    if (ui::IsOrderableDetailsColumn(static_cast<uint32_t>(token))) return static_cast<K>(token);
    const auto fields = Renderer::MediaFields(profile);
    const auto slot = static_cast<size_t>(token - ui::kMediaSlotBase);
    return slot < fields.size() ? fields[slot].kind : K::Name;
}

inline std::wstring Label(int profile, int token) {
    constexpr I standard[] = {I::ColumnModified, I::ColumnType, I::ColumnSize,
                              I::ColumnCreated, I::ColumnAccessed, I::ColumnStatus};
    if (token >= 2 && token <= 7) return l10n::Get(standard[token - 2]);
    return Renderer::MediaColumnLabel(Kind(profile, token), static_cast<uint8_t>(profile));
}

inline ui::MediaLayout Resolve(const auto& prefs, const std::wstring& key, int profile) {
    auto view = prefs.media_views.Get(key, profile);
    if (view.standard == ui::kDefaultMediaSelection) view.standard = prefs.details_columns;
    view.order = ui::CompleteMediaOrder(view.order, prefs.details_column_order);
    return view;
}

inline bool Checked(const ui::MediaLayout& view, int id) {
    return id < ui::kMediaSlotBase ? (view.standard & (1u << id)) != 0
        : (view.fields & (1u << (id - ui::kMediaSlotBase))) != 0;
}

inline void Toggle(ui::MediaLayout& view, int token) {
    if (token >= ui::kMediaSlotBase && token < ui::kMediaSlotBase + ui::kMediaSlots)
        view.fields ^= 1u << (token - ui::kMediaSlotBase);
    else if (token >= 2 && token <= 7) view.standard ^= 1u << token;
}

// Each mask uses the profile's stable field slots, in MediaFields order.
struct Preset { I label; uint32_t fields; };
inline constexpr Preset kPresets[4][3] = {
    {{I::BrPresetCommon, 7}, {I::ColumnPhotoGear, 20}, {I::ColumnPhotoShot, 11}},
    {{I::BrPresetCommon, 15}, {I::ColumnAudioQuality, 904}, {I::ColumnMediaAlbum, 119}},
    {{I::BrPresetCommon, 7}, {I::ColumnVideoQuality, 30}, {I::ColumnVideoAudio, 193}},
    {{I::BrPresetCommon, 3}, {I::ColumnModelGeometry, 3}, {I::ColumnModelFiles, 0}}
};

inline ui::MediaLayout PresetLayout(int profile, int index) {
    ui::MediaLayout view;
    view.fields = kPresets[profile - 1][index].fields;
    view.standard = index == 0 ? ui::kDetailsColumnsDefault : ui::kDetailsColumnSize;
    if (profile == 4 && index == 1) view.standard = 0;
    if (profile == 4 && index == 2) view.standard = ui::kDetailsColumnsDefault | ui::kDetailsColumnCreated;
    // Prefer the selected metadata before ordinary columns.
    size_t i = 0;
    for (size_t slot = 0; slot < Renderer::MediaFields(profile).size(); ++slot)
        view.order[i++] = static_cast<uint8_t>(ui::kMediaSlotBase + slot);
    view.order = ui::CompleteMediaOrder(view.order, ui::kDetailsColumnOrderDefault);
    return view;
}

inline Row Presets(int profile, const ui::MediaLayout& view) {
    Row r;
    for (int i = 0; i < 3; ++i) {
        auto& sw = r.quick_swatches.emplace_back();
        sw.command = kPreset + i;
        sw.button_style = ui::SwatchButtonStyle::Segment;
        sw.label = l10n::Get(kPresets[profile - 1][i].label);
        const auto choice = PresetLayout(profile, i);
        sw.checked = view.fields == choice.fields && view.standard == choice.standard;
    }
    return r;
}

// Freeze row identities during multi-select. A check must not move the
// pointer to a different field when the list underneath gains a column.
inline std::vector<int> FieldList(int profile, const ui::MediaLayout& view, bool advanced) {
    std::vector<int> list;
    for (bool checked : {true, false}) {
        for (const auto id : view.order) {
            if (Kind(profile, id) == K::Name || Checked(view, id) != checked) continue;
            if (!advanced && id == 7) continue; // Cloud status remains available under Customize.
            if (!advanced && !checked && id < ui::kMediaSlotBase) continue;
            list.push_back(id);
            if (!advanced && list.size() >= 8) return list;
        }
    }
    return list;
}

inline Row Field(int profile, int token, const ui::MediaLayout& view, uint32_t visible, bool advanced) {
    Row r;
    r.command = kField + token;
    r.text = Label(profile, token);
    r.checked = Checked(view, token);
    if (r.checked) r.glyph = L"\xE73E";
    const auto kind = Kind(profile, token);
    if (r.checked && !(visible & (1u << static_cast<uint32_t>(kind)))) {
        r.badge_text = l10n::Get(kind == K::Status ? I::DetailsColumnCloudOnly : I::DetailsColumnNoRoom);
        if (kind != K::Status) r.tooltip = l10n::Get(I::DetailsColumnNoRoomTip);
    }
    if (advanced) {
        r.drag_command = token;
        r.shortcut = L"\x22EE\x22EE";
        if (r.tooltip.empty()) r.tooltip = l10n::Get(I::ColumnDragTip);
    }
    return r;
}

inline void SavedRows(Rows& rows, const MediaViews::Profile& group, bool writable = true) {
    if (group.saved.empty()) return;
    Row recall = Item(0, I::ColumnViews, L"\xE8A4");
    Row remove = Item(0, I::ColumnDeleteView, L"\xE74D");
    int i = 0;
    for (const auto& [name, view] : group.saved) {
        Row r;
        r.text = name;
        r.command = kRecall + i;
        recall.children.push_back(r);
        r.command = kDelete + i++;
        remove.children.push_back(std::move(r));
        if (i >= static_cast<int>(kViewLimit)) break;
    }
    rows.push_back(std::move(recall));
    if (writable) rows.push_back(std::move(remove));
}

inline Rows Build(const auto& prefs, const std::wstring& key, int profile, uint32_t visible,
                  int clicked, bool advanced, const std::vector<int>& fields, bool writable = true) {
    Rows rows;
    const auto view = Resolve(prefs, key, profile);
    const auto& group = prefs.media_views.profiles[profile - 1];
    if (advanced) {
        rows.push_back(Item(kBack, I::ColumnBack, L"\xE72B"));
        rows.back().separator_after = true;
    } else if (clicked) {
        auto hide = Item(kHideColumn, I::ColumnHideHere, L"\xED1A");
        hide.shortcut = Label(profile, clicked);
        hide.enabled = Checked(view, clicked);
        hide.separator_after = true;
        rows.push_back(std::move(hide));
    }
    rows.push_back(Profiles(profile, prefs.media_views.Override(key), true));
    if (!advanced) rows.push_back(Presets(profile, view));
    for (const auto token : fields) rows.push_back(Field(profile, token, view, visible, advanced));
    rows.back().separator_after = true;
    if (advanced) {
        if (writable) {
            auto scope = Item(kScope, I::ColumnLayoutScope, group.shared ? L"\xE73E" : L"");
            scope.checked = group.shared;
            rows.push_back(std::move(scope));
            rows.push_back(Item(kSave, I::TagSaveView, L"\xE74E"));
            rows.back().enabled = group.saved.size() < kViewLimit;
        }
        SavedRows(rows, group, writable);
    } else {
        rows.push_back(Item(kAdvanced, I::ColumnCustomize, L"\xE713"));
    }
    rows.push_back(Item(kMediaReset, I::ColumnRestore, L"\xE777"));
    return rows;
}
} // namespace pulse::app::media_menu
