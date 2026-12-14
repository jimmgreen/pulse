#pragma once
#include "app_internal.h"
#include "app_runtime.h"
#include "global_search_controller.h"
#include "picker_places_catalog.h"
#include "picker_tray_consume.h"
#include "quick_access.h"
#include "sidebar_tag_drag.h"
#include "tag_manager.h"
#include "tag_library.h"
#include "context_menu.h"
#include "app_commands.h"
#include "../common/picker_places_snapshot.h"

namespace pulse {
inline LRESULT HandlePickerConsumeTray(AppState& s, const COPYDATASTRUCT* data) {
    picker_places::TrayConsumeRequest request;
    if (!picker_places::DecodeConsumeTray(data, request)) return 0;
    if (request.source != s.core.host.Hwnd()) return 0;
    const auto result = app::ApplyPickerTrayConsume(s.tray, request, GetCurrentProcessId(), s.core.host.Hwnd());
    if (result.removed) {
        std::unordered_set<uint64_t> retained, consumed;
        if (const auto* shelf = s.tray.FindShelf(request.shelf_id))
            for (const auto& batch : shelf->batches)
                for (const auto& item : batch.items) retained.insert(item.id);
        for (const auto& item : request.items) if (!retained.contains(item.item_id)) consumed.insert(item.item_id);
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            auto& checked = window.trayView.checked;
            checked.erase(std::remove_if(checked.begin(), checked.end(), [&](uint64_t id) {
                return consumed.contains(id);
            }), checked.end());
            InvalidateRect(window.hwnd, nullptr, FALSE);
        });
        // Existing shelf/session timers persist the shared model and refresh the shelf.
        // Publication queues immutable metadata; this dispatch performs no file I/O.
        PublishPickerPlaces(s, true);
    }
    return picker_places::EncodeConsumeTrayResult(result);
}
inline LRESULT HandlePickerStageTray(AppState& s, const COPYDATASTRUCT* data) {
    picker_places::TrayStageRequest request;
    if (!picker_places::DecodeStageTray(data, request)) return 0;
    if (request.publisher_pid != GetCurrentProcessId() || request.source != s.core.host.Hwnd()) return 0;
    std::vector<app::TrayItem> items;
    items.reserve(request.paths.size());
    for (const auto& path : request.paths) {
        app::TrayItem item;
        item.path = path;
        item.content_kind = 0;
        item.owned_snippet = false;
        items.push_back(std::move(item));
    }
    const size_t added = s.tray.CollectRichToShelf(request.shelf_id, items, false, nullptr, true);
    if (added > 0) {
        app::ForEachWindowSharingCore(s, [](AppState& window) {
            InvalidateRect(window.hwnd, nullptr, FALSE);
        });
        PublishPickerPlaces(s, true);
    }
    return static_cast<LRESULT>(added);
}
// A modal manager must start after the cross-window request has returned.
// A window-owned one-shot also goes away if the chosen Pulse window closes.
inline constexpr UINT_PTR kPickerEditQuickTimer = 0x50514544;
inline constexpr UINT_PTR kPickerManageTagsTimer = 0x50544147;
inline constexpr UINT_PTR kPickerImportTagsTimer = 0x5054494D;
inline constexpr UINT_PTR kPickerExportTagsTimer = 0x50544558;
inline thread_local bool picker_editor_active = false;
inline void CALLBACK OpenPickerSidebarEditor(HWND hwnd, UINT, UINT_PTR timer, DWORD) {
    KillTimer(hwnd, timer);
    auto* window = GetAppState(hwnd);
    if (picker_editor_active || !window || window->hwnd != hwnd) return;
    POINT point{};
    GetCursorPos(&point);
    picker_editor_active = true;
    try {
        switch (timer) {
        case kPickerEditQuickTimer: ShowQuickAccessEditor(*window, point); break;
        case kPickerManageTagsTimer: ShowTagManager(*window, point); break;
        case kPickerImportTagsTimer: ImportTagLibrary(*window); break;
        case kPickerExportTagsTimer: ExportTagLibrary(*window); break;
        }
        if (IsWindow(hwnd) && GetAppState(hwnd) == window) PublishPickerPlaces(*window, true);
    } catch (...) { MessageBeep(MB_ICONWARNING); }
    picker_editor_active = false;
}
inline bool ApplyPickerSidebarAction(AppState& s, const picker_places::ManagePlacesRequest& request) {
    using Action = picker_places::ManagePlacesAction;
    const auto& paths = request.paths;
    const auto& id = request.group;
    const auto& name = request.name;
    switch (request.action) {
    case Action::PinQuickAccess:
    case Action::UnpinQuickAccess:
        return HandleQuickAccessCommand(s, request.action == Action::PinQuickAccess
            ? app::CmdPinQuickAccess : app::CmdUnpinQuickAccess, paths);
    case Action::QuickBefore:
    case Action::QuickAfter:
        return MoveQuickAccessRelative(s, paths[0], paths[1], request.action == Action::QuickAfter);
    case Action::FavoriteBefore:
    case Action::FavoriteAfter: {
        const auto* from = s.places.FindStarred(paths[0]);
        const auto* to = s.places.FindStarred(paths[1]);
        if (!from || !to || from == to || from->kind != to->kind || from->group != to->group) return false;
        const auto* base = s.places.starred_items.data();
        const size_t source = static_cast<size_t>(from - base);
        const size_t anchor = static_cast<size_t>(to - base);
        const size_t target = anchor + (request.action == Action::FavoriteAfter ? 1u : 0u) - (source < anchor ? 1u : 0u);
        return source == target || s.places.MoveStarredItem(source, target);
    }
    case Action::PinNetwork:
        return s.places.PinNetwork(paths.front(), {}) >= 0;
    case Action::RenameNetwork:
        return s.places.RenameNetwork(paths.front(), picker_places::TrimGroupName(name));
    case Action::UnpinNetwork:
        return s.places.UnpinNetwork(paths.front());
    case Action::TagsByGroup:
    case Action::TagsByFavorite:
    case Action::TagsOnlyFavorites:
        s.places.SetTagSidebarMode(request.action == Action::TagsByGroup ? app::TagSidebarMode::AllByGroup :
            request.action == Action::TagsOnlyFavorites ? app::TagSidebarMode::FavoritesOnly : app::TagSidebarMode::FavoritesAndGroups);
        return true;
    case Action::TagBefore:
    case Action::TagAfter:
        return MoveSidebarTagRelative(s, id, name, request.action == Action::TagAfter);
    case Action::TagItems:
        if (!s.places.FindTag(id)) return false;
        // A repeated drag must never toggle an already assigned tag off.
        return s.places.GetSelectionState(id, paths) == app::TagSelectionState::All ||
            ToggleTagForSelection(s, id, paths);
    case Action::FavoriteTag:
    case Action::UnfavoriteTag:
        return s.places.SetTagFavorite(id, request.action == Action::FavoriteTag);
    case Action::RenameTag: {
        if (!s.places.RenameTag(id, name)) return false;
        QueueTagAds(s, BuildTagAdsUpdates(s.places, s.places.PathsForTag(id)));
        return true;
    }
    case Action::MoveTag:
        return (name.empty() || s.places.FindTagGroup(name)) && s.places.SetTagGroup(id, name);
    case Action::RenameTagGroup:
        return s.places.RenameTagGroup(id, name);
    case Action::CreateTag: {
        const auto& palette = TagColorPalette(s);
        return !palette.empty() && !s.places.CreateTag(name, palette[s.places.tags.size() % palette.size()]).empty();
    }
    case Action::CreateTagGroup:
        return !s.places.CreateTagGroup(name).empty();
    default: return false;
    }
}
inline bool HandlePickerManagePlaces(AppState& s, const COPYDATASTRUCT* data) {
    picker_places::ManagePlacesRequest request;
    if (!picker_places::DecodeManagePlaces(data, request) || s.places.load_failed) return false;
    using Action = picker_places::ManagePlacesAction;
    auto* recent = s.core.windows.MostRecent();
    AppState& window = recent ? *recent : s;
    UINT_PTR editor = 0;
    switch (request.action) {
    case Action::EditQuickAccess: editor = kPickerEditQuickTimer; break;
    case Action::ManageTags: editor = kPickerManageTagsTimer; break;
    case Action::ImportTags: editor = kPickerImportTagsTimer; break;
    case Action::ExportTags: editor = kPickerExportTagsTimer; break;
    default: break;
    }
    if (editor) {
        if (picker_editor_active || !window.hwnd || GetAppState(window.hwnd) != &window) return false;
        return SetTimer(window.hwnd, editor, USER_TIMER_MINIMUM, OpenPickerSidebarEditor) != 0;
    }
    bool accepted = false;
    {
        app::PlacesCatalog::ScopedAsyncSave save(s.places);
        if (request.action <= Action::DeleteGroup) {
            accepted = app::ApplyPickerStarredManagement(s.places, request);
        } else if (request.action >= Action::PinQuickAccess) {
            // Use the same active window whose sidebar was published to the picker.
            accepted = ApplyPickerSidebarAction(window, request);
        } else {
            const auto& root = request.paths[0];
            const int index = s.places.FindWorkspace(root);
            switch (request.action) {
            case Action::PinWorkspace:
                if (index >= 0) accepted = true;
                else {
                    const int active = s.places.active_workspace;
                    accepted = s.places.PinWorkspace(root, picker_places::TrimGroupName(request.name), 0, {root}) >= 0;
                    s.places.active_workspace = active;
                }
                break;
            case Action::UnpinWorkspace:
                accepted = index < 0 || s.places.UnpinWorkspace(index);
                break;
            case Action::RenameWorkspace:
                if (index >= 0) {
                    s.places.workspaces[static_cast<size_t>(index)].name = picker_places::TrimGroupName(request.name);
                    accepted = s.places.Save();
                }
                break;
            case Action::MoveWorkspaceUp:
            case Action::MoveWorkspaceDown:
                if (index >= 0) {
                    const int target = index + (request.action == Action::MoveWorkspaceUp ? -1 : 1);
                    if (target >= 0 && target < static_cast<int>(s.places.workspaces.size())) MoveWorkspace(s, index, target);
                    accepted = true;
                }
                break;
            default: break;
            }
        }
    }
    if (accepted) {
        RefreshStarredViews(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        PublishPickerPlaces(s, true);
    }
    return accepted;
}
inline bool HandlePickerAddStarred(AppState& s, const COPYDATASTRUCT* data) {
    if (data && data->dwData == picker_places::kManagePlacesMessage) return HandlePickerManagePlaces(s, data);
    if (s.places.load_failed) return false;
    std::vector<picker_places::AddStarredRequest> requests;
    if (data && data->dwData == picker_places::kAddStarredBatchMessage) {
        if (!picker_places::DecodeAddStarredBatch(data, requests)) return false;
    } else {
        picker_places::AddStarredRequest request;
        if (!picker_places::DecodeAddStarred(data, request)) return false;
        requests.push_back(std::move(request));
    }
    for (const auto& request : requests) {
        if (!request.group.empty() && !s.places.FindStarredGroup(request.group)) return false;
        const auto* existing = s.places.FindStarred(request.path);
        if (existing && !request.group.empty() && existing->kind == app::PlaceItemKind::File) return false;
    }
    {
        app::PlacesCatalog::ScopedAsyncSave save(s.places);
        for (const auto& request : requests) {
            const auto* existing = s.places.FindStarred(request.path);
            // Retries add idempotently; never toggle an existing favorite off.
            if (!existing && !ToggleStarred(s, request.path, static_cast<app::PlaceItemKind>(request.kind))) return false;
            if (!request.group.empty() && s.places.SetStarredItemGroup(request.path, request.group)) {
                RefreshStarredViews(s);
                InvalidateRect(s.hwnd, nullptr, FALSE);
            }
        }
    }
    PublishPickerPlaces(s, true);
    return true;
}
}
