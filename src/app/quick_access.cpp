#include "quick_access.h"
#include "workspace_sidebar.h"
#include "context_menu.h"
#include "app_commands.h"
#include "app_navigation.h"
#include "app_network_locations.h"
#include "app_network_page.h"
#include "../common/localization.h"
#include "../ui/quick_access_editor.h"
#include "../ui/ui_renderer.h"
#include <algorithm>
#include <unordered_map>
#include "app_hosted_edit.h"
#include "../ui/color_picker.h"
#include "../ops/clipboard.h"
#include "app_sidebar_refresh.h"
#include "../ui/confirm_dialog.h"
#include "../common/shell_libraries.h"

namespace pulse {
namespace {

// Local command of the quick-access menus; outside the MenuCmd range.
constexpr int kEditQuickAccessCommand = 0x7E00;

std::wstring QuickAccessKeyPath(const AppState& s, const std::wstring& key) {
    const int builtin = app::BuiltinQuickAccessFromKey(key);
    if (builtin < 0) return key;
    for (const auto& entry : s.sidebar.quick_access) {
        if (entry.builtin == builtin) return entry.path;
    }
    return {};
}

ui::QuickAccessEditorRow PinEditorRow(const std::wstring& path) {
    ui::QuickAccessEditorRow row;
    row.key = path;
    row.label = app::TabTitle(path);
    row.detail = shell_libraries::StripLongPrefix(path);
    row.glyph = L"\xE8B7";
    row.color = ui::HexColor(0xFBBF24);
    return row;
}

std::vector<ui::QuickAccessEditorRow> QuickAccessEditorRows(const AppState& s) {
    const auto builtin_keys = app::BuiltinQuickAccessDefaultKeys(s.sidebar.quick_access);
    std::vector<ui::QuickAccessEditorRow> rows;
    for (const auto& key : app::QuickAccessDisplayKeys(s.sidebar.quick_access, &s.places,
                                                      s.sidebarQuickAccessHiddenMask, true)) {
        const int builtin = app::BuiltinQuickAccessFromKey(key);
        if (builtin < 0) {
            rows.push_back(PinEditorRow(key));
            continue;
        }
        const auto entry = std::find_if(s.sidebar.quick_access.begin(), s.sidebar.quick_access.end(),
            [&](const auto& candidate) { return candidate.builtin == builtin; });
        if (entry == s.sidebar.quick_access.end()) continue;
        ui::QuickAccessEditorRow row;
        row.key = key;
        row.label = entry->label;
        row.glyph = entry->glyph;
        row.color = entry->color;
        row.builtin = true;
        row.visible = ((s.sidebarQuickAccessHiddenMask >> builtin) & 1u) == 0;
        row.default_visible = ((app::kDefaultQuickAccessHiddenMask >> builtin) & 1u) == 0;
        row.default_index = static_cast<int>(
            std::find(builtin_keys.begin(), builtin_keys.end(), key) - builtin_keys.begin());
        rows.push_back(std::move(row));
    }
    return rows;
}

void ApplyQuickAccessEditorRows(AppState& s, const std::vector<ui::QuickAccessEditorRow>& rows) {
    std::vector<std::wstring> keys;
    keys.reserve(rows.size());
    uint32_t mask = s.sidebarQuickAccessHiddenMask;
    for (const auto& row : rows) {
        keys.push_back(row.key);
        const int builtin = app::BuiltinQuickAccessFromKey(row.key);
        if (builtin < 0) continue;
        if (row.visible) mask &= ~(1u << builtin);
        else mask |= 1u << builtin;
    }
    s.sidebarQuickAccessHiddenMask = mask;
    s.places.SetQuickAccessLayout(keys, app::BuiltinQuickAccessDefaultKeys(s.sidebar.quick_access));
}

ui::FluentMenuItem EditQuickAccessMenuItem() {
    ui::FluentMenuItem item;
    item.command = kEditQuickAccessCommand;
    item.text = l10n::Get(l10n::StringId::QuickAccessEdit);
    item.glyph = L"\xE70F";
    return item;
}

} // namespace

void ShowQuickAccessEditor(AppState& s, POINT point) {
    ui::QuickAccessEditorText text;
    text.title = l10n::Get(l10n::StringId::QuickAccessEditTitle);
    text.hint = l10n::Get(l10n::StringId::QuickAccessEditHint);
    text.reset = l10n::Get(l10n::StringId::RestoreDefaults);
    text.add_folder = l10n::Get(l10n::StringId::QuickAccessEditAddFolder);
    text.done = l10n::Get(l10n::StringId::QuickAccessEditDone);
    std::vector<ui::QuickAccessEditorRow> rows = QuickAccessEditorRows(s);
    for (;;) {
        const auto result = ui::QuickAccessEditorPopup::Edit(s.hwnd, &s.compositor, s.scale,
                                                             point, s.darkMode, s.accentColor, text, rows);
        if (result == ui::QuickAccessEditorResult::Cancelled) return;
        if (result == ui::QuickAccessEditorResult::Applied) break;
        // 添加文件夹…: pick, add the row, and reopen with the edits so far.
        std::wstring picked;
        if (PickFolder(s, picked, l10n::Get(l10n::StringId::QuickAccessChooseFolder).c_str(), L"quick_access") &&
            !picked.empty() && !fs::IsVirtualPath(picked)) {
            const std::wstring path = fs::NormalizePath(picked);
            const bool listed = std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
                return !row.builtin && _wcsicmp(row.key.c_str(), path.c_str()) == 0;
            });
            if (!path.empty() && !listed) rows.push_back(PinEditorRow(path));
        }
    }
    ApplyQuickAccessEditorRows(s, rows);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

std::vector<std::wstring> QuickAccessGroupRowKeys(const AppState& s, const ui::SidebarGroup& group) {
    // The group lists the display keys in order, with the project row mixed
    // in; walk both and match by path.
    const auto keys = app::QuickAccessDisplayKeys(s.sidebar.quick_access, &s.places,
                                                  s.sidebarQuickAccessHiddenMask, false);
    std::vector<std::wstring> out(group.items.size());
    size_t next = 0;
    for (size_t i = 0; i < group.items.size() && next < keys.size(); ++i) {
        if (group.items[i].indent > 0) continue;  // a library's folder rows (库)
        if (_wcsicmp(group.items[i].path.c_str(), QuickAccessKeyPath(s, keys[next]).c_str()) != 0)
            continue;
        out[i] = keys[next++];
    }
    return out;
}

std::wstring QuickAccessRowKey(const AppState& s, const ui::WindowViewModel& vm,
                               int section, int item) {
    if (section != static_cast<int>(app::SidebarSectionId::QuickAccess) || item < 0) return {};
    const int group = app::SidebarSectionIndex(vm, section);
    if (group < 0) return {};
    const auto keys = QuickAccessGroupRowKeys(s, vm.sidebar[static_cast<size_t>(group)]);
    return static_cast<size_t>(item) < keys.size() ? keys[static_cast<size_t>(item)] : std::wstring{};
}

void CommitQuickAccessDrag(AppState& s, const std::wstring& key, size_t gap) {
    const auto all = app::QuickAccessDisplayKeys(s.sidebar.quick_access, &s.places,
                                                 s.sidebarQuickAccessHiddenMask, true);
    const auto visible = app::QuickAccessDisplayKeys(s.sidebar.quick_access, &s.places,
                                                     s.sidebarQuickAccessHiddenMask, false);
    s.places.SetQuickAccessLayout(app::MoveQuickAccessKey(all, visible, key, gap),
                                  app::BuiltinQuickAccessDefaultKeys(s.sidebar.quick_access));
}

bool MoveQuickAccessRelative(AppState& s, const std::wstring& source,
                             const std::wstring& anchor, bool after) {
    const auto visible = app::QuickAccessDisplayKeys(s.sidebar.quick_access, &s.places,
                                                    s.sidebarQuickAccessHiddenMask, false);
    const auto find = [&](const std::wstring& path) {
        return std::find_if(visible.begin(), visible.end(), [&](const auto& key) {
            // Picker display paths omit the extended prefix stored by PlacesCatalog.
            return shell_libraries::SamePath(QuickAccessKeyPath(s, key), path);
        });
    };
    const auto from = find(source), to = find(anchor);
    if (from == visible.end() || to == visible.end() || from == to) return false;
    CommitQuickAccessDrag(s, *from, static_cast<size_t>(to - visible.begin()) + (after ? 1u : 0u));
    return true;
}
namespace {
bool ShortcutDropRow(const ui::HitTestResult& hit) {
    return hit.region == ui::HitTestResult::SidebarItem ||
           hit.region == ui::HitTestResult::SidebarItemExpand;
}

bool FavoritesBarDropArea(const ui::HitTestResult& hit) {
    return hit.region == ui::HitTestResult::FavoritesBarItem ||
           hit.region == ui::HitTestResult::FavoritesBarChevron ||
           hit.region == ui::HitTestResult::FavoritesBarMore;
}

uint32_t BuiltinFolderMask(const AppState& s, const std::wstring& path) {
    if (path.empty()) return 0;
    const auto normalized = fs::NormalizePath(path);
    uint32_t mask = 0;
    for (const auto& entry : s.sidebar.quick_access) {
        if (app::IsBuiltinQuickAccessFolder(entry.builtin) && !entry.path.empty() &&
            _wcsicmp(fs::NormalizePath(entry.path).c_str(), normalized.c_str()) == 0)
            mask |= 1u << entry.builtin;
    }
    return mask;
}

bool QuickAccessPinned(const AppState& s, const std::wstring& path) {
    return s.places.IsQuickAccessPinned(path) ||
           (BuiltinFolderMask(s, path) & ~s.sidebarQuickAccessHiddenMask) != 0;
}

bool CanPinDraggedFavorite(const AppState& s, const std::wstring& path) {
    return !QuickAccessPinned(s, path);
}

struct ShortcutCrossDrop {
    bool matched = false;
    bool allowed = false;
    std::wstring group;
};

ShortcutCrossDrop ResolveShortcutCrossDrop(const AppState& s, ShortcutDragSource source,
                                           const std::wstring& path, const ui::HitTestResult& hit) {
    using R = ui::HitTestResult;
    const bool real_path = !path.empty() && !fs::IsVirtualPath(path);
    if (source != ShortcutDragSource::QuickAccess) {
        const bool matched = IsQuickAccessDropArea(hit);
        return {matched, matched && real_path && source == ShortcutDragSource::FavoriteFolder &&
                         CanPinDraggedFavorite(s, path), {}};
    }
    const bool sidebar = hit.sidebar_section == static_cast<int>(app::SidebarSectionId::Starred) &&
                         (ShortcutDropRow(hit) || hit.region == R::SidebarHeader);
    const bool matched = sidebar || FavoritesBarDropArea(hit);
    if (!matched || !real_path || s.places.IsStarred(path)) return {matched, false, {}};
    std::wstring group = app::StarredGroupIdFromPath(hit.path);
    if (group.empty() && !hit.path.empty()) {
        if (const auto* member = s.places.FindStarred(hit.path)) group = member->group;
    }
    if (!group.empty() && !s.places.FindStarredGroup(group)) return {true, false, {}};
    return {true, true, std::move(group)};
}
} // namespace

bool IsQuickAccessDropArea(const ui::HitTestResult& hit) {
    using R = ui::HitTestResult;
    return hit.sidebar_section == static_cast<int>(app::SidebarSectionId::QuickAccess) &&
           (ShortcutDropRow(hit) || hit.region == R::SidebarHeader || hit.region == R::SidebarHeaderAction);
}

void ClearShortcutCrossDropHint(AppState& s) {
    s.dropSidebar = s.dropFavorite = -1;
    s.dropBadge.clear();
    s.dropBadgeMove = false;
}

bool PreviewShortcutCrossDrop(AppState& s, ShortcutDragSource source, const std::wstring& path,
                              const ui::HitTestResult& hit, POINT client) {
    ClearShortcutCrossDropHint(s);
    const auto target = ResolveShortcutCrossDrop(s, source, path, hit);
    if (!target.allowed) return target.matched;
    if (ShortcutDropRow(hit)) s.dropSidebar = hit.index;
    if (FavoritesBarDropArea(hit) && hit.region != ui::HitTestResult::FavoritesBarMore)
        s.dropFavorite = hit.index;
    s.dropBadgeX = static_cast<float>(client.x);
    s.dropBadgeY = static_cast<float>(client.y);
    if (source != ShortcutDragSource::QuickAccess) {
        s.dropBadge = l10n::Get(l10n::StringId::PinQuickAccess);
    } else if (const auto* group = s.places.FindStarredGroup(target.group)) {
        wchar_t label[256]{};
        swprintf_s(label, l10n::Get(l10n::StringId::FavoritesBarDropGroupFormat).c_str(), group->name.c_str());
        s.dropBadge = label;
    } else {
        s.dropBadge = l10n::Get(l10n::StringId::FavoritesBarDropAdd);
    }
    return true;
}

bool CommitShortcutCrossDrop(AppState& s, ShortcutDragSource source, const std::wstring& path,
                             const ui::HitTestResult& hit) {
    const auto target = ResolveShortcutCrossDrop(s, source, path, hit);
    if (!target.allowed) return target.matched;
    // Collection actions only change path records; never launch a file drop.
    if (source != ShortcutDragSource::QuickAccess) {
        s.places.SetQuickAccessPinned({path}, true);
    } else if (s.places.ToggleStarred(path, app::PlaceItemKind::Folder)) {
        if (!target.group.empty()) s.places.SetStarredItemGroup(path, target.group);
        RefreshStarredViews(s);
    }
    return true;
}

ui::HitTestResult HitShortcutCrossDrop(AppState& s, POINT client) {
    const auto vm = BuildVm(s, false);
    const auto rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                 static_cast<float>(s.compositor.Height()));
    return s.renderer.HitTest(vm, rect, static_cast<float>(client.x), static_cast<float>(client.y));
}

std::vector<std::wstring> QuickAccessTargets(const app::Tab* tab, bool background) {
    if (!tab || IsRecycleTab(tab)) return {};
    if (background) {
        if (tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return {};
        return {tab->current_path};
    }
    if (!tab->snapshot) return {};
    std::vector<std::wstring> paths;
    for (int index : tab->SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount() ||
            !tab->EntryAt(static_cast<size_t>(index)).is_dir) return {};
        auto path = EntryFullPath(*tab, index);
        if (path.empty() || fs::IsVirtualPath(path)) return {};
        paths.push_back(std::move(path));
    }
    return paths;
}

void AppendQuickAccessCommand(AppState& s, std::vector<ui::FluentMenuItem>& items,
                              const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    const bool all_pinned = std::all_of(paths.begin(), paths.end(),
        [&](const auto& path) { return QuickAccessPinned(s, path); });
    const std::wstring key = L"pulse:quick-access";
    if (s.ctxMenuPrefs.RecordSeen(key, l10n::Get(l10n::StringId::PinQuickAccess),
                                false, ipc::CtxMenuCategory::Software, false))
        s.ctxMenuPrefs.Save();
    const auto pref = s.ctxMenuPrefs.item_enabled.find(key);
    if (pref != s.ctxMenuPrefs.item_enabled.end() && !pref->second) return;
    ui::FluentMenuItem item;
    item.command = all_pinned ? app::CmdUnpinQuickAccess : app::CmdPinQuickAccess;
    item.text = l10n::Get(all_pinned ? l10n::StringId::UnpinQuickAccess
                                    : l10n::StringId::PinQuickAccess);
    item.glyph = L"\xE718";
    auto at = std::find_if(items.begin(), items.end(), [](const auto& value) {
        return value.command == app::CmdPinWorkspace;
    });
    items.insert(at, std::move(item));
}

bool HandleQuickAccessCommand(AppState& s, int command,
                              const std::vector<std::wstring>& paths) {
    if (command != app::CmdPinQuickAccess && command != app::CmdUnpinQuickAccess) return false;
    const bool pin = command == app::CmdPinQuickAccess;
    std::vector<std::wstring> custom, duplicates;
    for (const auto& path : paths) {
        const auto mask = BuiltinFolderMask(s, path);
        if (!mask) {
            custom.push_back(path);
        } else {
            if (pin) s.sidebarQuickAccessHiddenMask &= ~mask;
            else s.sidebarQuickAccessHiddenMask |= mask;
            if (s.places.IsQuickAccessPinned(path)) duplicates.push_back(path);
        }
    }
    if (!duplicates.empty()) s.places.SetQuickAccessPinned(duplicates, false);
    if (!custom.empty()) s.places.SetQuickAccessPinned(custom, pin);
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

void ShowQuickAccessMenu(AppState& s, const std::wstring& path, POINT point) {
    if (!EnsureMenu(s)) return;
    ui::FluentMenuItem open;
    open.command = app::CmdOpen;
    open.text = l10n::Get(l10n::StringId::Open);
    open.glyph = L"\xE8B7";
    // #58-2: a plain click navigates the focused pane; a new tab is one
    // gesture away, and the menu says which.
    ui::FluentMenuItem new_tab;
    new_tab.command = app::CmdOpenInNewTab;
    new_tab.text = l10n::Get(l10n::StringId::OpenNewTab);
    new_tab.shortcut = l10n::Get(l10n::StringId::QuickAccessNewTabHint);
    new_tab.glyph = L"\xE8A7";
    ui::FluentMenuItem remove;
    remove.command = app::CmdUnpinQuickAccess;
    remove.text = l10n::Get(l10n::StringId::UnpinQuickAccess);
    remove.glyph = L"\xE77A";
    remove.separator_after = true;
    std::vector<ui::FluentMenuItem> items{open, new_tab, remove, EditQuickAccessMenuItem()};
    app::ApplyBuiltinMenuPrefs(items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Item);
    const int command = s.menu->TrackPopup(point, std::move(items));
    if (command == app::CmdOpen) NavigateTo(s, path);
    else if (command == app::CmdOpenInNewTab) OpenFolderTab(s, path);
    else if (command == kEditQuickAccessCommand) ShowQuickAccessEditor(s, point);
    else HandleQuickAccessCommand(s, command, {path});
}

// ---------------------------------------------------------------------------
// 位置 and 管理库 of the built-in folder links (Explorer's 位置 tab and 库属性)
// ---------------------------------------------------------------------------
namespace {

constexpr int kLocationChangeCommand = 0x7E40;
constexpr int kLocationRestoreCommand = 0x7E41;
constexpr int kLibraryManageCommand = 0x7E42;
constexpr int kLocationInfoCommand = 0x7E43;

const app::SidebarEntry* BuiltinEntry(const AppState& s, int builtin) {
    for (const auto& entry : s.sidebar.quick_access)
        if (entry.builtin == builtin) return &entry;
    return nullptr;
}

std::wstring FormatWith(l10n::StringId id, const std::wstring& arg) {
    wchar_t buffer[1024]{};
    swprintf_s(buffer, l10n::Get(id).c_str(), arg.c_str());
    return buffer;
}

bool IsDriveRoot(const std::wstring& path) {
    return path.size() <= 3 && path.size() >= 2 && path[1] == L':';
}

bool IsInside(const std::wstring& path, const std::wstring& folder) {
    if (folder.empty() || path.size() <= folder.size()) return false;
    const bool slash = folder.back() == L'\\';
    return _wcsnicmp(path.c_str(), folder.c_str(), folder.size()) == 0 &&
           (slash || path[folder.size()] == L'\\');
}

void ShowShellFailure(AppState& s, l10n::StringId title, HRESULT hr, const std::wstring& shell_message) {
    std::wstring message = shell_message;
    if (message.empty()) {
        wchar_t* raw = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, static_cast<DWORD>(hr), 0, reinterpret_cast<wchar_t*>(&raw), 0, nullptr);
        if (raw) {
            message = raw;
            LocalFree(raw);
        }
        while (!message.empty() && iswspace(message.back())) message.pop_back();
        if (message.empty()) {
            wchar_t code[32]{};
            swprintf_s(code, L"0x%08X", static_cast<unsigned>(hr));
            message = code;
        }
    }
    ui::ConfirmDialogSpec spec;
    spec.title = l10n::Get(title);
    spec.message = message;
    spec.confirm_text = l10n::Get(l10n::StringId::ConfirmDefault);
    spec.single_button = true;
    spec.tone = ui::ConfirmTone::Warning;
    ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor);
}

// Asks whether the files come along (移动文件 / 仅更改位置 / 取消), then has
// the Shell repoint the known folder; the sidebar re-reads it afterwards.
void RelocateKnownFolder(AppState& s, int builtin, std::wstring target, bool restoring) {
    const GUID* id = app::BuiltinQuickAccessKnownFolderId(builtin);
    const app::SidebarEntry* entry = BuiltinEntry(s, builtin);
    if (!id || !entry) return;
    target = fs::NormalizePath(target);
    const std::wstring current = entry->path;
    if (target.empty() || shell_libraries::SamePath(current, target)) return;
    if (IsInside(target, current)) {
        ShowShellFailure(s, l10n::StringId::FolderLocationFailed, E_INVALIDARG,
                         l10n::Get(l10n::StringId::FolderLocationInsideOld));
        return;
    }
    const std::wstring name = entry->label;
    ui::ConfirmDialogSpec spec;
    spec.title = FormatWith(restoring ? l10n::StringId::FolderLocationRestoreTitleFormat
                                      : l10n::StringId::FolderLocationMoveTitleFormat, name);
    spec.message = l10n::Get(l10n::StringId::FolderLocationMoveMessage);
    spec.items = {shell_libraries::StripLongPrefix(current),
                  L"\x2192  " + shell_libraries::StripLongPrefix(target)};
    spec.item_glyphs = {L"\xE8B7", L"\xE8DE"};
    if (IsDriveRoot(shell_libraries::StripLongPrefix(target))) spec.note = l10n::Get(l10n::StringId::FolderLocationRootNote);
    spec.confirm_text = l10n::Get(l10n::StringId::FolderLocationMoveFiles);
    spec.secondary_text = l10n::Get(l10n::StringId::FolderLocationOnlyPath);
    spec.cancel_text = l10n::Get(l10n::StringId::Cancel);
    spec.tone = ui::ConfirmTone::Question;
    const ui::ConfirmChoice choice = ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor);
    if (choice == ui::ConfirmChoice::Cancel) return;
    RunSidebarFolderEdit(s,
        [owner = s.hwnd, builtin, id, target, current, choice](std::wstring& error) {
            // A refresh or another application may have changed the source while
            // the user was deciding. Never move files from an unconfirmed path.
            if (!shell_libraries::SamePath(current, app::ResolveBuiltinQuickAccessFolder(builtin)))
                return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
            return shell_libraries::Relocate(owner, *id, target, choice == ui::ConfirmChoice::Confirm, &error);
        },
        [](AppState& state, HRESULT hr, const std::wstring& error) {
            if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
                ShowShellFailure(state, l10n::StringId::FolderLocationFailed, hr, error);
        });
}

// 管理库…: the library's folders in the quick-access editor panel. The first
// row is the save location; 恢复默认 leaves just the folder itself.
void ShowLibraryEditor(AppState& s, int builtin, POINT point) {
    const GUID* library_id = app::BuiltinQuickAccessLibraryId(builtin);
    const app::SidebarEntry* entry = BuiltinEntry(s, builtin);
    if (!library_id || !entry || entry->library_folders.empty()) return;
    const std::wstring name = entry->label;
    const auto original = entry->library_folders;
    std::vector<ui::QuickAccessEditorRow> rows;
    for (const auto& folder : original) rows.push_back(PinEditorRow(folder));
    ui::QuickAccessEditorText text;
    text.title = FormatWith(l10n::StringId::LibraryManageTitleFormat, name);
    text.hint = l10n::Get(l10n::StringId::LibraryManageHint);
    text.reset = l10n::Get(l10n::StringId::RestoreDefaults);
    text.add_folder = l10n::Get(l10n::StringId::QuickAccessEditAddFolder);
    text.done = l10n::Get(l10n::StringId::QuickAccessEditDone);
    text.lead_badge = l10n::Get(l10n::StringId::LibrarySaveLocation);
    if (!entry->path.empty()) text.reset_rows.push_back(PinEditorRow(entry->path));
    for (;;) {
        const auto result = ui::QuickAccessEditorPopup::Edit(s.hwnd, &s.compositor, s.scale,
                                                             point, s.darkMode, s.accentColor, text, rows);
        if (result == ui::QuickAccessEditorResult::Cancelled) return;
        if (result == ui::QuickAccessEditorResult::Applied) break;
        std::wstring picked;
        if (PickFolder(s, picked, l10n::Get(l10n::StringId::LibraryChooseFolder).c_str(), L"library") &&
            !picked.empty() && !fs::IsVirtualPath(picked)) {
            const std::wstring path = fs::NormalizePath(picked);
            const bool listed = std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
                return _wcsicmp(row.key.c_str(), path.c_str()) == 0;
            });
            if (!path.empty() && !listed) rows.push_back(PinEditorRow(path));
        }
    }
    std::vector<std::wstring> folders;
    for (const auto& row : rows) folders.push_back(row.key);
    // An empty library would leave the row with nothing to open; keep it.
    if (folders.empty() || folders == original) return;
    RunSidebarFolderEdit(s,
        [library_id, original, folders](std::wstring&) {
            return shell_libraries::Save(*library_id, original, folders);
        },
        [builtin, expand = folders.size() > 1](AppState& state, HRESULT hr, const std::wstring& error) {
            if (FAILED(hr)) {
                ShowShellFailure(state, l10n::StringId::LibrarySaveFailed, hr, error);
                return;
            }
            if (expand) state.places.library_expanded_mask |= 1u << builtin;
            else state.places.library_expanded_mask &= ~(1u << builtin);
        });
}

} // namespace

void AppendKnownFolderMenu(const AppState& s, std::vector<ui::FluentMenuItem>& items, int builtin) {
    const GUID* id = app::BuiltinQuickAccessKnownFolderId(builtin);
    const app::SidebarEntry* entry = BuiltinEntry(s, builtin);
    if (!id || !entry || entry->path.empty()) return;
    if (!items.empty()) items.back().separator_after = true;
    ui::FluentMenuItem location;
    location.text = l10n::Get(l10n::StringId::FolderLocationMenu);
    location.glyph = L"\xE81D";
    ui::FluentMenuItem where;
    where.command = kLocationInfoCommand;
    where.text = shell_libraries::StripLongPrefix(entry->path);
    where.glyph = L"\xE8B7";
    where.enabled = false;
    where.secondary = true;
    where.separator_after = true;
    ui::FluentMenuItem change;
    change.command = kLocationChangeCommand;
    change.text = l10n::Get(l10n::StringId::FolderLocationChange);
    change.glyph = L"\xE8DE";
    ui::FluentMenuItem restore;
    restore.command = kLocationRestoreCommand;
    restore.text = l10n::Get(l10n::StringId::FolderLocationRestore);
    restore.glyph = L"\xE777";
    const auto& default_path = entry->default_location;
    restore.enabled = !default_path.empty() && !shell_libraries::SamePath(default_path, entry->path);
    location.children = {where, change, restore};
    items.push_back(std::move(location));
    if (!entry->library_folders.empty()) {
        ui::FluentMenuItem manage;
        manage.command = kLibraryManageCommand;
        manage.text = l10n::Get(l10n::StringId::LibraryManage);
        manage.glyph = L"\xE8F1";
        items.push_back(std::move(manage));
    }
    items.back().separator_after = true;
}

bool HandleKnownFolderMenuCommand(AppState& s, int command, int builtin, POINT point) {
    if (!app::BuiltinQuickAccessKnownFolderId(builtin)) return false;
    if (command == kLocationChangeCommand) {
        const app::SidebarEntry* entry = BuiltinEntry(s, builtin);
        if (!entry) return true;
        const std::wstring title = FormatWith(l10n::StringId::FolderLocationChooseFormat, entry->label);
        std::wstring picked;
        if (PickFolder(s, picked, title.c_str(), L"folder_location") && !picked.empty() &&
            !fs::IsVirtualPath(picked))
            RelocateKnownFolder(s, builtin, picked, false);
        return true;
    }
    if (command == kLocationRestoreCommand) {
        if (const auto* entry = BuiltinEntry(s, builtin); entry && !entry->default_location.empty())
            RelocateKnownFolder(s, builtin, entry->default_location, true);
        return true;
    }
    if (command == kLibraryManageCommand) {
        ShowLibraryEditor(s, builtin, point);
        return true;
    }
    return command == kLocationInfoCommand;
}

void ShowQuickAccessAddMenu(AppState& s, POINT point) {
    if (!EnsureMenu(s)) return;
    constexpr int kAddCurrent = 1, kChoose = 2, kFilesHint = 3;
    const app::Tab* tab = ActiveTab(s);
    std::wstring here;
    if (tab && !IsRecycleTab(tab) && !tab->current_path.empty() &&
        !fs::IsVirtualPath(tab->current_path))
        here = tab->current_path;
    ui::FluentMenuItem current;
    current.command = kAddCurrent;
    current.text = l10n::Get(l10n::StringId::QuickAccessAddCurrent);
    current.glyph = L"\xE8B7";
    current.enabled = !here.empty() && !QuickAccessPinned(s, here);
    if (!here.empty()) {
        const size_t slash = here.find_last_of(L"\\/", here.size() >= 2 ? here.size() - 2 : 0);
        current.shortcut = here.size() > 3 && slash != std::wstring::npos
            ? here.substr(slash + 1) : here;
        while (current.shortcut.size() > 1 &&
               (current.shortcut.back() == L'\\' || current.shortcut.back() == L'/'))
            current.shortcut.pop_back();
    }
    ui::FluentMenuItem choose;
    choose.command = kChoose;
    choose.text = l10n::Get(l10n::StringId::QuickAccessChooseFolder);
    choose.glyph = L"\xED25";
    ui::FluentMenuItem edit = EditQuickAccessMenuItem();
    edit.separator_after = true;
    // Files belong in Starred; say so where people look for it.
    ui::FluentMenuItem hint;
    hint.command = kFilesHint;
    hint.text = l10n::Get(l10n::StringId::QuickAccessFilesHint);
    hint.glyph = L"\xE734";
    hint.enabled = false;
    hint.secondary = true;
    const int command = s.menu->TrackPopup(point, {current, choose, edit, hint});
    if (command == kEditQuickAccessCommand) {
        ShowQuickAccessEditor(s, point);
        return;
    }
    if (command == kAddCurrent && !here.empty()) {
        HandleQuickAccessCommand(s, app::CmdPinQuickAccess, {here});
    } else if (command == kChoose) {
        std::wstring picked;
        if (!PickFolder(s, picked,
                        l10n::Get(l10n::StringId::QuickAccessChooseFolder).c_str(), L"quick_access") ||
            picked.empty())
            return;
        HandleQuickAccessCommand(s, app::CmdPinQuickAccess, {picked});
    } else {
        return;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void MoveWorkspace(AppState& s, int index, int to_index) {
    auto& items = s.places.workspaces;
    const int count = static_cast<int>(items.size());
    if (index < 0 || index >= count || to_index < 0 || to_index >= count || index == to_index) return;
    auto value = std::move(items[static_cast<size_t>(index)]);
    items.erase(items.begin() + index);
    items.insert(items.begin() + to_index, std::move(value));
    int& active = s.places.active_workspace;
    if (active == index) active = to_index;
    else if (index < active && active <= to_index) --active;
    else if (to_index <= active && active < index) ++active;
    s.places.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void UpdateWorkspaceFromCurrent(AppState& s, int index) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size())) return;
    s.places.UpdateWorkspaceSnapshot(index, static_cast<int>(WorkspaceLayoutOf(s)),
                                    CollectPanePaths(s), CollectPaneViews(s));
    s.places.active_workspace = index;
    if (auto* lt = s.window_tabs.Active())
        lt->workspace_root = s.places.workspaces[static_cast<size_t>(index)].root;
    s.places.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

namespace {
struct RemovedWorkspace { app::Workspace value; int index; bool active; };
std::unordered_map<HWND, RemovedWorkspace> removed_workspaces;
}

void RenameWorkspace(AppState& s, int index) {
    ShowWorkspaceRenameOverlay(s, index);
}

void ClearWorkspaceActions(AppState& s) {
    removed_workspaces.erase(s.hwnd);
    s.workspaceRenameRoot.clear();
    s.workspaceRenameIgnoreKillFocus = true;
    if (s.hwndWorkspaceRenameEdit) DestroyWindow(s.hwndWorkspaceRenameEdit);
    s.hwndWorkspaceRenameEdit = nullptr;
}

void RemoveWorkspaceWithUndo(AppState& s, int index) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size())) return;
    auto value = s.places.workspaces[static_cast<size_t>(index)];
    removed_workspaces.insert_or_assign(s.hwnd, RemovedWorkspace{value, index, s.places.active_workspace == index});
    s.places.UnpinWorkspace(index);
    s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo,
        l10n::Get(l10n::StringId::WorkspaceRemoved), value.name,
        {{l10n::Get(l10n::StringId::Undo), kUndoWorkspaceRemovalMessage, 0}});
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void UndoWorkspaceRemoval(AppState& s) {
    auto found = removed_workspaces.find(s.hwnd);
    if (found == removed_workspaces.end()) return;
    auto removed = std::move(found->second);
    removed_workspaces.erase(found);
    if (s.places.FindWorkspace(removed.value.root) >= 0) return;
    const int at = std::min(removed.index, static_cast<int>(s.places.workspaces.size()));
    s.places.workspaces.insert(s.places.workspaces.begin() + at, std::move(removed.value));
    if (s.places.active_workspace >= at) ++s.places.active_workspace;
    if (removed.active) s.places.active_workspace = at;
    s.places.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

std::vector<ui::FluentMenuItem> BuildWorkspaceMenuItems(AppState& s, int index) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size())) return {};
    using I = l10n::StringId;
    std::vector<ui::FluentMenuItem> items;
    auto add = [&](int command, I text, bool enabled = true) {
        ui::FluentMenuItem item;
        item.command = command; item.text = l10n::Get(text); item.enabled = enabled;
        items.push_back(std::move(item));
    };
    add(1, I::Open); add(2, I::OpenNewTab); add(3, I::WorkspaceOpenNewWindow);
    add(4, I::WorkspaceUpdateLayout); add(5, I::Rename); add(6, I::WorkspaceColor);
    add(7, I::WorkspaceMoveUp, index > 0);
    add(8, I::WorkspaceMoveDown, index + 1 < static_cast<int>(s.places.workspaces.size()));
    add(9, I::CopyPath); add(10, I::UnpinWorkspace);
    const wchar_t* glyphs[] = {L"\xE8B7", L"\xE8A7", L"\xE78B", L"\xE72C", L"\xE8AC",
                               L"", L"\xE74A", L"\xE74B", L"\xE8C8", L"\xE77A"};
    for (size_t i = 0; i < items.size(); ++i) items[i].glyph = glyphs[i];
    for (size_t i : {size_t{2}, size_t{5}, size_t{7}, size_t{8}}) items[i].separator_after = true;
    items[4].shortcut = L"F2";
    items[9].shortcut = L"Delete";
    items[5].command = 0;
    items[5].text.clear();
    const auto palette = TagColorPalette(s);
    for (size_t i : {size_t{0}, size_t{1}, size_t{3}, size_t{2}, size_t{5}, size_t{4}, size_t{6}}) {
        if (i >= palette.size()) continue;
        ui::FluentMenuSwatch swatch;
        swatch.command = 100 + static_cast<int>(i);
        swatch.checked = palette[i] == s.places.workspaces[static_cast<size_t>(index)].color_rgb;
        swatch.color = ui::HexColor(palette[i]);
        items[5].quick_swatches.push_back(std::move(swatch));
    }
    ui::FluentMenuSwatch custom;
    custom.command = 6;
    custom.custom_color = true;
    items[5].quick_swatches.push_back(std::move(custom));
    return items;
}

void ShowWorkspaceMenu(AppState& s, int index, POINT point) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size()) || !EnsureMenu(s)) return;
    const auto items = BuildWorkspaceMenuItems(s, index);
    const auto palette = TagColorPalette(s);
    const auto root = s.places.workspaces[static_cast<size_t>(index)].root;
    const int command = s.menu->TrackPopup(point, items);
    index = s.places.FindWorkspace(root);
    if (index < 0) return;
    if (command >= 100 && command < 100 + static_cast<int>(palette.size())) {
        s.places.workspaces[static_cast<size_t>(index)].color_rgb = palette[static_cast<size_t>(command - 100)];
        s.places.Save();
    }
    switch (command) {
    case 1: OpenWorkspace(s, index); break;
    case 2: OpenWorkspaceNewTab(s, index); break;
    case 3: OpenWorkspaceNewWindow(s, index); break;
    case 4: UpdateWorkspaceFromCurrent(s, index); break;
    case 5: RenameWorkspace(s, index); break;
    case 6: {
        uint32_t rgb = s.places.workspaces[static_cast<size_t>(index)].color_rgb;
        if (ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(), s.scale, point, rgb, s.darkMode, rgb)) {
            index = s.places.FindWorkspace(root);
            if (index >= 0) { s.places.workspaces[static_cast<size_t>(index)].color_rgb = rgb; s.places.Save(); }
        }
        break;
    }
    case 7: MoveWorkspace(s, index, index - 1); break;
    case 8: MoveWorkspace(s, index, index + 1); break;
    case 9: ops::WriteClipboardText(root); break;
    case 10: RemoveWorkspaceWithUndo(s, index); break;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

std::vector<ui::FluentMenuItem> BuildWorkspacePaneMenuItems(const AppState& s, int workspace, int pane) {
    if (workspace < 0 || workspace >= static_cast<int>(s.places.workspaces.size())) return {};
    const auto& saved = s.places.workspaces[static_cast<size_t>(workspace)];
    const int pane_count = saved.pane_paths.empty() ? 1 : static_cast<int>(saved.pane_paths.size());
    if (pane < 0 || pane >= pane_count) return {};
    std::vector<ui::FluentMenuItem> items;
    for (auto [command, text] : {std::pair{1, l10n::StringId::Open},
                                 std::pair{2, l10n::StringId::OpenNewTab},
                                 std::pair{3, l10n::StringId::CopyPath}}) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(text);
        items.push_back(std::move(item));
    }
    for (auto [command, text] : {std::pair{4, l10n::StringId::WorkspaceMoveUp},
                                 std::pair{5, l10n::StringId::WorkspaceMoveDown}}) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(text);
        item.enabled = command == 4 ? pane > 0 : pane + 1 < pane_count;
        items.push_back(std::move(item));
    }
    items[0].glyph = L"\xE8B7";
    items[1].glyph = L"\xE8A7";
    items[2].glyph = L"\xE8C8";
    items[3].glyph = L"\xE74A";
    items[4].glyph = L"\xE74B";
    return items;
}

void ShowWorkspacePaneMenu(AppState& s, int workspace, int pane, POINT point) {
    const auto items = BuildWorkspacePaneMenuItems(s, workspace, pane);
    if (items.empty() || !EnsureMenu(s)) return;
    const auto& saved = s.places.workspaces[static_cast<size_t>(workspace)];
    const std::wstring root = saved.root;
    const std::wstring path = saved.pane_paths.empty() ? saved.root : saved.pane_paths[static_cast<size_t>(pane)];
    const int command = s.menu->TrackPopup(point, items);
    if (command == 1) ActivateWorkspacePane(s, workspace, pane);
    else if (command == 2) OpenFolderTab(s, path);
    else if (command == 3) ops::WriteClipboardText(path);
    else if (command == 4 || command == 5) {
        workspace = s.places.FindWorkspace(root);
        if (workspace >= 0 && pane < static_cast<int>(s.places.workspaces[static_cast<size_t>(workspace)].pane_paths.size()) &&
            s.places.workspaces[static_cast<size_t>(workspace)].pane_paths[static_cast<size_t>(pane)] == path)
            MoveWorkspacePane(s, workspace, pane, pane + (command == 4 ? -1 : 1));
    }
}

bool ShowNetworkPlaceMenu(AppState& s, const std::wstring& path, POINT point) {
    using Menu = app::NetworkSidebarMenu;
    const auto kind = SidebarNetworkPlaceMenu(s, path);
    if (kind == Menu::None) return false;
    if (!EnsureMenu(s)) return true;

    // Imported rows represent Windows shortcuts. Their target is not ours to
    // rename or delete. The scan already verified the folder managed by Windows.
    constexpr int kManageWindowsLocations = 0x7E01;
    const auto local_folder = kind == Menu::WindowsLocation ? SystemNetworkLocationsFolder(s) : std::wstring{};
    std::vector<ui::FluentMenuItem> items;
    auto append = [&](int id, l10n::StringId label, const wchar_t* glyph) {
        ui::FluentMenuItem item;
        item.command = id;
        item.text = l10n::Get(label);
        item.glyph = glyph;
        items.push_back(std::move(item));
    };
    append(app::CmdOpen, l10n::StringId::Open, L"\xE8B7");
    if (kind == Menu::PulsePin) {
        append(app::CmdRenameNetwork, l10n::StringId::Rename, L"\xE8AC");
        append(app::CmdUnpinQuickAccess, l10n::StringId::Unpin, L"\xE77A");
    } else if (!local_folder.empty()) {
        append(kManageWindowsLocations, l10n::StringId::NetworkManageWindowsPlaces, L"\xE8B7");
    }

    const int command = s.menu->TrackPopup(point, items);
    if (command == app::CmdOpen) {
        NavigateTo(s, path);
    } else if (command == kManageWindowsLocations && !local_folder.empty() &&
               SidebarNetworkPlaceMenu(s, path) == Menu::WindowsLocation &&
               SystemNetworkLocationsFolder(s) == local_folder) {
        // The modal menu pumps messages; a refresh may have retired this source.
        NavigateTo(s, local_folder);
    } else if (kind == Menu::PulsePin && command == app::CmdRenameNetwork) {
        RenameNetworkPin(s, path);
    } else if (kind == Menu::PulsePin && command == app::CmdUnpinQuickAccess && s.places.UnpinNetwork(path)) {
        // The Network view lists the pins too.
        ForEachPane(s, [&](app::Pane& pane) {
            if (auto* tab = pane.ActiveTab(); tab && tab->current_path == kNetworkLocationsPath)
                FillNetworkLocationsView(s, *tab);
        });
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
    return true;
}
}
