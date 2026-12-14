// Included by settings_ui.cpp in namespace pulse, alongside the destination catalog.
namespace {
using app::discovery::Read;
using app::discovery::ValueText;
using ui::HubMode;
using ui::HubAction;

constexpr I kSuggestedPins[] = {
    I::SettingsLaunch, I::SettingsKeepRunning, I::SettingsShowHidden,
    I::SettingsConfirmDelete, I::GlobalSearchDoubleCtrl, I::PreviewTrigger
};
constexpr I kSceneOptions[][9] = {
    {I::SettingsShowHidden, I::SettingsShowProtected, I::SettingsClickOpen, I::SettingsHoverSelect,
     I::SettingsItemCheckboxes, I::SettingsBlankClickBack, I::SettingsFolderSort, I::SettingsRowHeight},
    {I::SettingsTabLayout, I::SettingsTabRows, I::SettingsVerticalTabs, I::SettingsCloseTabDoubleClick,
     I::SettingsOpenPulseIcon, I::SettingsExternalOpen, I::SettingsStartupOpen, I::SettingsNewTabOpen, I::SettingsArrangeGap},
    {I::SearchSwitch, I::GlobalSearch, I::GlobalSearchDoubleCtrl, I::GlobalSearchDoubleCtrlGap,
     I::GlobalSearchHotkey, I::SearchPinyin, I::ContentIndexManage, I::IndexLocation},
    {I::StartupDialogsTitle, I::DialogJumpBar, I::DialogJumpAuto, I::SettingsOpenFolders, I::SettingsExternalOpen},
    {I::SettingsDefaultManager, I::SettingsOpenFolders, I::SettingsWinE, I::SettingsThisPc,
     I::SettingsExternalOpen, I::StartupDialogsTitle},
    {I::SettingsRecentItems, I::JumpHistory, I::SettingsNetworkRecent, I::SettingsClearNetwork},
    {I::SettingsLaunch, I::SettingsStartInTray, I::SettingsKeepRunning, I::SettingsNotifyIcon},
    {I::LayoutRowCommands, I::UilToolbarLabels, I::LayoutRowSidebar, I::LayoutTglStatus, I::SettingsRowHeight},
    {I::PreviewTrigger, I::HoverDelay, I::CardSize, I::HoldPreviewTitle, I::PreviewSizeTitle, I::PreviewPacks},
    {I::SettingsConfirmDelete, I::SettingsShelfShake, I::SettingsShelfPosition, I::SettingsShelfAutoHide, I::SettingsTrayIcon}
};

const SettingDestination* LookupSetting(int id) {
    if (id > 0 && id <= 65535) {
        for (const auto& d : destinations)
            if (static_cast<int>(d.title) == id) return &d;
    }
    return nullptr;
}

std::vector<int> SuggestedPins() {
    std::vector<int> ids;
    for (I title : kSuggestedPins) ids.push_back(static_cast<int>(title));
    return ids;
}

std::vector<int> HomePins(const AppState& s) {
    const auto& prefs = s.appPrefs.settings_discovery;
    if (prefs.empty() || !prefs.front().starts_with(L"pins")) return SuggestedPins();
    std::vector<int> ids;
    std::wistringstream tokens(prefs.front().substr(4));
    int id;
    while (tokens >> id)
        if (LookupSetting(id) && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    return ids;
}

void SaveHomePins(AppState& s, const std::vector<int>& ids) {
    auto& prefs = s.appPrefs.settings_discovery;
    const auto old = prefs;
    if (prefs.empty()) prefs.emplace_back();
    prefs.front() = L"pins";
    for (int id : ids) prefs.front() += L" " + std::to_wstring(id);
    if (!s.appPrefs.SaveAsync()) {
        prefs = old;
        MessageBoxW(s.hwnd, l10n::Get(I::SettingsHubSaveFailed).c_str(), l10n::Get(I::Settings).c_str(), MB_OK | MB_ICONWARNING);
    }
}

struct PreferenceChange {
    int id = 0, before = 0, after = 0;
    std::time_t time = 0;
};
std::vector<PreferenceChange> RecentChanges(const AppState& s) {
    std::vector<PreferenceChange> result;
    const auto& rows = s.appPrefs.settings_discovery;
    for (size_t j = 1; j < rows.size() && j <= 30; ++j) {
        PreferenceChange item;
        std::wistringstream row(rows[j]);
        if (row >> item.id >> item.before >> item.after >> item.time && LookupSetting(item.id) &&
            item.before != item.after && item.time > 0 && item.time <= 32503680000LL)
            result.push_back(item);
    }
    return result;
}

std::wstring ChangeTime(std::time_t time) {
    const auto now = std::time(nullptr);
    if (time <= now && now - time < 60) return l10n::Get(I::SettingsHubJustNow);
    std::tm t{};
    wchar_t out[32]{};
    if (localtime_s(&t, &time) == 0) std::wcsftime(out, std::size(out), L"%m/%d %H:%M", &t);
    return out;
}

app::SettingsPlace CurrentPlace(AppState& s) {
    return {s.settings.page(), s.settingsDiscovery.scene, s.settingsSearchQuery, s.settingsSearchSelected, s.settings.scroll()};
}

void RememberPlace(AppState& s) {
    auto& state = s.settingsDiscovery;
    if (state.editing) return;
    if (state.back.size() >= 32) state.back.erase(state.back.begin());
    state.back.push_back(CurrentPlace(s));
    state.forward.clear();
}

void LeaveDiscovery(AppState& s) {
    app::EndPinnedSettingDrag(s, false);
    auto& state = s.settingsDiscovery;
    state.editing = false;
    state.scene = -1;
    state.draft.clear();
    s.settingsSearchTargetUntil = 0;
    if (s.hwndSettingsSearchEdit) {
        if (GetWindowTextLengthW(s.hwndSettingsSearchEdit)) SetWindowTextW(s.hwndSettingsSearchEdit, L"");
        if (GetFocus() == s.hwndSettingsSearchEdit) SetFocus(s.hwnd);
        ShowWindow(s.hwndSettingsSearchEdit, SW_HIDE);
    }
    s.settingsSearchQuery.clear();
    s.settingsSearchSelected = 0;
}

void ClampDiscovery(AppState& s, float y) {
    const auto vm = BuildVm(s, false);
    const float maximum = s.renderer.SettingsMaxScroll(vm, static_cast<float>(s.compositor.Width()),
                                                       static_cast<float>(s.compositor.Height()));
    s.settings.SetScroll(y, maximum);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void VisitPlace(AppState& s, const app::SettingsPlace& place, bool restore) {
    auto& state = s.settingsDiscovery;
    LeaveDiscovery(s);
    state.navigating = true;
    state.scene = place.scene;
    OpenSettingsTab(s, place.page);
    state.navigating = false;
    if (!place.query.empty()) {
        if (s.hwndSettingsSearchEdit) SetWindowTextW(s.hwndSettingsSearchEdit, place.query.c_str());
        s.settingsSearchQuery = place.query;
        s.settingsSearchSelected = place.selected;
    }
    if (restore || ui::SettingsHubPage(place.page)) ClampDiscovery(s, place.scroll);
}

std::wstring PlaceLabel(const app::SettingsPlace& place) {
    if (!place.query.empty()) return l10n::Get(I::SettingsHubSearchResults) + L" · " + place.query;
    if (place.scene >= 0) return l10n::Get(I::SettingsHubScenes);
    if (place.page == ui::kSettingsHome) return l10n::Get(I::SettingsHubHome);
    if (place.page == ui::kSettingsRecent) return l10n::Get(I::SettingsHubRecent);
    if (place.page == ui::kSettingsChanged) return l10n::Get(I::SettingsHubChanged);
    return DestinationCategory(place.page);
}

void FillDiscovery(AppState& s, ui::WindowViewModel& vm) {
    auto& hub = vm.settings_hub;
    hub = {};
    vm.settings_search_results.clear();
    const auto& state = s.settingsDiscovery;
    const bool filtering = !s.settingsSearchQuery.empty();
    if (!state.back.empty()) hub.back_label = PlaceLabel(state.back.back());
    hub.forward = !state.forward.empty();
    if (state.editing) hub.mode = HubMode::Edit;
    else if (filtering) hub.mode = HubMode::Results;
    else if (vm.settings_page == ui::kSettingsRecent) hub.mode = HubMode::Recent;
    else if (vm.settings_page == ui::kSettingsChanged) hub.mode = HubMode::Changed;
    else if (vm.settings_page == ui::kSettingsHome) {
        hub.scene = state.scene;
        hub.mode = state.scene == 10 ? HubMode::Scenes : state.scene < 0 ? HubMode::Home : HubMode::Scene;
    }
    const auto pins = state.editing ? state.draft : HomePins(s);
    auto pinned = [&](int id) { return std::find(pins.begin(), pins.end(), id) != pins.end(); };
    auto tile = [&](const SettingDestination& d) {
        ui::SettingTile item;
        item.id = static_cast<int>(d.title);
        item.pinned = pinned(item.id);
        item.label = l10n::Get(d.title);
        item.category = DestinationCategory(d.page);
        if (d.section != I{} && d.section != d.title && item.category != l10n::Get(d.section))
            item.category += L"  ›  " + l10n::Get(d.section);
        if (d.description != I{}) item.detail = SettingDescription(d.title);
        if (const auto v = Read(s, d.title)) {
            item.writable = v->writable;
            item.toggle = v->is_switch;
            item.checked = v->current != 0;
            item.value = ValueText(d.title, v->current);
            item.modified = v->resettable && v->current != v->baseline;
            item.can_restore = item.modified && item.writable;
            item.prerequisite = static_cast<int>(v->prerequisite);
            if (hub.mode == HubMode::Changed)
                item.detail = l10n::Get(I::SettingsHubDefault) + L" · " + ValueText(d.title, v->baseline);
            if (v->prerequisite != I{}) item.detail = l10n::Get(I::SettingsHubRequired) + L" · " + l10n::Get(v->prerequisite);
        }
        if (hub.mode == HubMode::Home) {
            I hint{};
            switch (d.title) {
            case I::SettingsLaunch: hint = I::SettingsHubStartupHint; break;
            case I::SettingsKeepRunning: hint = I::SettingsHubTrayQuick; break;
            case I::SettingsShowHidden: hint = I::SettingsHubHiddenQuick; break;
            case I::SettingsConfirmDelete: hint = I::SettingsHubDeleteQuick; break;
            case I::GlobalSearchDoubleCtrl: hint = I::SettingsHubCtrlHint; item.label = l10n::Get(I::SettingsHubHotkey); break;
            case I::PreviewTrigger: hint = I::SettingsHubPreviewQuick; break;
            default: break;
            }
            if (hint != I{} && !item.prerequisite) item.detail = l10n::Get(hint);
        }
        if (item.detail.empty()) item.detail = item.category;
        return item;
    };
    for (const auto& d : destinations) {
        const auto v = Read(s, d.title);
        if (!v || !v->resettable || v->current == v->baseline) continue;
        ++hub.changed;
        if (hub.mode == HubMode::Changed) hub.items.push_back(tile(d));
    }
    hub.undo_defaults = !state.undo_defaults.empty();
    if (hub.mode == HubMode::None || hub.mode == HubMode::Changed || hub.mode == HubMode::Scenes) return;
    if (filtering) {
        for (const auto& item : FilterSettings(s.settingsSearchQuery)) {
            if (item.command <= 0) continue;
            const auto& d = destinations[item.command-1];
            vm.settings_search_results.push_back({item.text, item.shortcut, d.page, item.command});
            hub.items.push_back(tile(d));
        }
        return;
    }
    if (hub.mode == HubMode::Scene && hub.scene >= 0 && hub.scene < 10) {
        for (I title : kSceneOptions[hub.scene])
            if (const auto* d = LookupSetting(static_cast<int>(title))) hub.items.push_back(tile(*d));
        return;
    }
    if (hub.mode == HubMode::Home || hub.mode == HubMode::Edit) {
        for (int id : pins) if (const auto* d = LookupSetting(id)) hub.items.push_back(tile(*d));
        hub.pinned_count = static_cast<int>(hub.items.size());
        if (hub.mode == HubMode::Edit) {
            if (s.settings.menu_drag_live() && s.settings.menu_drag_item() >= app::kPinnedSettingDragBase) {
                const int id = s.settings.menu_drag_item() - app::kPinnedSettingDragBase;
                const auto it = std::find(pins.begin(), pins.end(), id);
                if (it != pins.end()) {
                    hub.drag_held = static_cast<int>(it - pins.begin());
                    hub.drag_top = s.settings.menu_drag_pos() - s.settings.menu_drag_grab();
                }
            }
            for (const auto& d : destinations)
                if (!pinned(static_cast<int>(d.title))) hub.items.push_back(tile(d));
            return;
        }
    }
    for (const auto& c : RecentChanges(s)) {
        const auto* d = LookupSetting(c.id);
        const auto v = Read(s, d->title);
        if (!v) continue;
        auto item = tile(*d);
        item.before = ValueText(d->title, c.before);
        item.value = ValueText(d->title, c.after);
        item.timestamp = ChangeTime(c.time);
        item.can_restore = v->writable && v->resettable && c.after == v->current;
        hub.items.push_back(std::move(item));
        if (hub.mode == HubMode::Home && hub.items.size() >= pins.size() + 3) break;
    }
}
} // namespace

namespace app {
bool IsDiscoveryPinned(const AppState& s, int id) {
    const auto& state = s.settingsDiscovery;
    if (state.editing) return std::find(state.draft.begin(), state.draft.end(), id) != state.draft.end();
    const auto pins = HomePins(s);
    return std::find(pins.begin(), pins.end(), id) != pins.end();
}

std::vector<std::pair<int, int>> SettingsSnapshot(AppState& s) {
    std::vector<std::pair<int, int>> values;
    for (const auto& d : destinations) {
        const auto value = discovery::Read(s, d.title);
        if (value && value->resettable) values.emplace_back(static_cast<int>(d.title), value->current);
    }
    return values;
}

void ObserveSettingsChanges(AppState& s, const std::vector<std::pair<int, int>>& before) {
    auto& rows = s.appPrefs.settings_discovery;
    bool updated = false;
    for (const auto& [id, from] : before) {
        const auto v = discovery::Read(s, static_cast<I>(id));
        if (!v || !v->resettable || v->current == from) continue;
        if (rows.empty()) rows.emplace_back();
        const auto prefix = std::to_wstring(id) + L" ";
        std::erase_if(rows, [&](const auto& item) { return item.starts_with(prefix); });
        rows.insert(rows.begin()+1, prefix + std::to_wstring(from) + L" " +
            std::to_wstring(v->current) + L" " + std::to_wstring(std::time(nullptr)));
        if (rows.size() > 31) rows.resize(31);
        updated = true;
    }
    if (updated) {
        s.settingsDiscovery.undo_defaults.clear();
        s.appPrefs.SaveAsync();
    }
}

void ResetSettingsPlace(AppState& s) {
    LeaveDiscovery(s);
    s.settingsDiscovery.back.clear();
    s.settingsDiscovery.forward.clear();
}

void SelectSettingsPlace(AppState& s, int page) {
    if (page != s.settings.page() || !s.settingsSearchQuery.empty() || s.settingsDiscovery.scene >= 0)
        RememberPlace(s);
    SettingsPlace place;
    place.page = page;
    VisitPlace(s, place, false);
}

bool TravelSettings(AppState& s, bool forward) {
    auto& state = s.settingsDiscovery;
    auto& source = forward ? state.forward : state.back;
    auto& dest = forward ? state.back : state.forward;
    if (source.empty() || state.editing) return false;
    auto place = std::move(source.back());
    source.pop_back();
    dest.push_back(CurrentPlace(s));
    VisitPlace(s, place, true);
    return true;
}
} // namespace app

namespace {
bool HandleDiscovery(AppState& s, int key) {
    const auto op = ui::HubOperation(key);
    const int id = ui::HubId(key);
    auto& state = s.settingsDiscovery;
    using A = HubAction;
    switch (op) {
    case A::Find:
        if (const auto* d = LookupSetting(id)) {
            StartSettingsSearch(s);
            if (s.hwndSettingsSearchEdit) {
                SetWindowTextW(s.hwndSettingsSearchEdit, l10n::Get(d->title).c_str());
                SendMessageW(s.hwndSettingsSearchEdit, EM_SETSEL, 0, -1);
            }
        }
        return true;
    case A::Clear: return true;
    case A::Forward: case A::Back:
        app::TravelSettings(s, op == A::Forward);
        return true;
    case A::Recent:
        app::SelectSettingsPlace(s, ui::kSettingsRecent);
        return true;
    case A::Scene: case A::Scenes: {
        RememberPlace(s);
        app::SettingsPlace place;
        place.page = ui::kSettingsHome;
        place.scene = op == A::Scenes ? 10 : id;
        VisitPlace(s, place, true);
        return true;
    }
    case A::Customize:
        state.editing = true;
        state.pre_edit_scroll = s.settings.scroll();
        state.draft = HomePins(s);
        ClampDiscovery(s, 0);
        return true;
    case A::Done: case A::Cancel:
        if (state.editing) {
            if (op == A::Done) SaveHomePins(s, state.draft);
            LeaveDiscovery(s);
            ClampDiscovery(s, state.pre_edit_scroll);
        }
        return true;
    case A::Suggested:
        if (state.editing) {
            state.draft = SuggestedPins();
            if (s.hwndSettingsSearchEdit) SetWindowTextW(s.hwndSettingsSearchEdit, L"");
            ClampDiscovery(s, 0);
        }
        return true;
    case A::Pin: {
        if (!LookupSetting(id)) return true;
        auto ids = state.editing ? state.draft : HomePins(s);
        auto it = std::find(ids.begin(), ids.end(), id);
        if (it == ids.end()) ids.push_back(id);
        else ids.erase(it);
        if (state.editing) state.draft = std::move(ids);
        else SaveHomePins(s, ids);
        ClampDiscovery(s, s.settings.scroll());
        return true;
    }
    case A::Reveal:
        if (const auto* d = LookupSetting(id)) OpenSettingsDestination(s, d->title);
        return true;
    case A::ResetAll: case A::UndoAll: {
        if (op == A::ResetAll && MessageBoxW(s.hwnd, l10n::Get(I::SettingsHubResetConfirm).c_str(),
            l10n::Get(I::SettingsHubChanged).c_str(), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return true;
        const auto before = app::SettingsSnapshot(s);
        std::vector<std::pair<int, int>> undo;
        if (op == A::UndoAll) {
            const auto saved = std::move(state.undo_defaults);
            for (const auto& [title, value] : saved) {
                const auto entry = Read(s, static_cast<I>(title));
                if (entry && entry->current == entry->baseline) app::discovery::Apply(s, static_cast<I>(title), value);
            }
        } else {
            // Apply dependent settings before their parent switches.
            for (auto it = before.rbegin(); it != before.rend(); ++it) {
                const auto title = static_cast<I>(it->first);
                const auto entry = Read(s, title);
                if (entry && entry->resettable && entry->current != entry->baseline &&
                    app::discovery::Apply(s, title, entry->baseline)) undo.push_back(*it);
            }
            std::reverse(undo.begin(), undo.end());
        }
        app::ObserveSettingsChanges(s, before);
        state.undo_defaults = std::move(undo);
        ClampDiscovery(s, 0);
        return true;
    }
    case A::Control: case A::Restore: case A::Reset: case A::LightDark: {
        const auto title = op == A::LightDark ? I::SettingsTheme : static_cast<I>(id);
        const auto entry = Read(s, title);
        if (!entry || !entry->writable) return true;
        int value = entry->current;
        if (op == A::LightDark) value = s.darkMode ? 1 : 2;
        else if (op == A::Restore && entry->resettable) {
            for (const auto& c : RecentChanges(s)) {
                if (c.id == id && c.after == entry->current) { value = c.before; break; }
            }
        } else if (op == A::Reset && entry->resettable) value = entry->baseline;
        else if (op == A::Control && entry->is_switch) value = !value;
        else if (op == A::Control) {
            const auto choices = app::discovery::Choices(title);
            std::vector<ui::FluentMenuItem> menu;
            for (const auto& [number, text] : choices) {
                ui::FluentMenuItem option;
                option.command = static_cast<int>(menu.size()) + 1;
                option.text = text;
                option.checked = number == value;
                option.radio_group = true;
                menu.push_back(std::move(option));
            }
            const int command = Popup(s, std::move(menu));
            if (command <= 0 || command > static_cast<int>(choices.size())) return true;
            value = choices[command-1].first;
        }
        if (value != entry->current) {
            const auto before = app::SettingsSnapshot(s);
            app::discovery::Apply(s, title, value);
            app::ObserveSettingsChanges(s, before);
            ClampDiscovery(s, s.settings.scroll());
        }
        return true;
    }
    default: return false;
    }
}
} // namespace
