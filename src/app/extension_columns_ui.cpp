// extension_columns_ui.cpp - extension columns and icon badges (pulse.columns)
// in the file list. The providers live in extensions::columns::Registry; this
// file picks the ones a pane shows and hands the renderer lookups that never
// block (a miss is queued and the pane repaints when Revision() moves).
#include "extension_columns_ui.h"
#include "extension_decorators_ui.h"
#include "app_model.h"
#include "app_state.h"
#include "app_runtime.h"
#include "entry_group.h"
#include "entry_sort.h"
#include "extensions/column_registry.h"
#include "extensions/sidebar_registry.h"
#include "extensions/vfs_path.h"
#include "extensions/vfs_registry.h"
#include "../common/localization.h"
#include "../common/string_ids.h"
#include "../ui/fluent_menu.h"
#include "../ui/ui_renderer.h"
#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace pulse::app {
namespace {

namespace cols = extensions::columns;

std::mutex g_mutex;
std::vector<std::wstring> g_hidden;          // provider keys
std::map<std::wstring, float> g_widths;      // provider key -> DIP
bool g_widths_dirty = false;

uint64_t Ticks(const FILETIME& t) noexcept {
    return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

std::wstring Prefix(const std::wstring& folder) {
    return !folder.empty() && folder.back() == L'\\' ? folder : folder + L"\\";
}

// Local folders and mounted VFS folders: on a network share every read would
// cross the network, and non-VFS virtual views have no file paths.
bool Eligible(const std::wstring& path) {
    if (path.empty()) return false;
    if (extensions::vfs::IsVfsPath(path)) return extensions::vfs::ParseVfsPath(path).has_value();
    if (fs::IsVirtualPath(path) || fs::IsUncPath(path)) return false;
    return !path.starts_with(L"\\\\") || (path.starts_with(L"\\\\?\\") && !path.starts_with(L"\\\\?\\UNC\\"));
}

bool Hidden(const std::vector<std::wstring>& hidden, const std::wstring& key) {
    return std::find(hidden.begin(), hidden.end(), key) != hidden.end();
}

bool BuildItem(const std::wstring& prefix,
               const std::optional<extensions::vfs::ParsedVfsPath>& vfs_dir,
               const fs::DirEntry& e,
               cols::Item& item) {
    if (vfs_dir) {
        item.path = !e.full_path.empty() && extensions::vfs::IsVfsPath(e.full_path)
            ? e.full_path
            : extensions::vfs::JoinVfsChild(*vfs_dir, e.name);
        if (item.path.empty()) return false;
    } else {
        item.path = prefix + e.name;
    }
    item.is_dir = e.is_dir;
    item.size = e.is_dir ? 0 : e.size;
    item.mtime = Ticks(e.mtime);
    return true;
}

std::vector<cols::ProviderInfo> VisibleColumns() {
    const auto all = cols::Registry::Instance().List(cols::Kind::Column);
    std::vector<cols::ProviderInfo> out;
    out.reserve(ui::MainRenderer::kMaxExtensionColumns);
    std::lock_guard lock(g_mutex);
    for (const auto& info : all) {
        if (out.size() >= ui::MainRenderer::kMaxExtensionColumns) break;
        if (Hidden(g_hidden, info.Key())) continue;
        out.push_back(info);
    }
    return out;
}

uint64_t VisibleColumnHandle(size_t slot) {
    const auto visible = VisibleColumns();
    return slot < visible.size() ? visible[slot].handle : 0u;
}

// What one pane's lookups read: the listing and the providers it shows.
struct PaneColumns {
    fs::SnapshotPtr snapshot;
    std::wstring prefix;
    std::optional<extensions::vfs::ParsedVfsPath> vfs_dir;
    std::vector<uint64_t> columns;
    std::vector<uint64_t> badges;

    bool ItemAt(int source, cols::Item& item) const {
        if (!snapshot || source < 0 || static_cast<size_t>(source) >= snapshot->size()) return false;
        return BuildItem(prefix, vfs_dir, (*snapshot)[static_cast<size_t>(source)], item);
    }
};

void Decorate(const Tab& tab, ui::PaneViewModel& out) {
    if (tab.loading || !tab.snapshot || out.this_pc_columns || out.is_search || out.content_results ||
        !Eligible(tab.current_path))
        return;
    auto& registry = cols::Registry::Instance();
    const auto column_list = registry.List(cols::Kind::Column);
    const auto badge_list = registry.List(cols::Kind::Badge);
    auto state = std::make_shared<PaneColumns>();
    if (!column_list.empty() || !badge_list.empty()) {
        std::lock_guard lock(g_mutex);
        const bool details = tab.view_mode == ui::ViewMode::Details && !out.column_strip.Active();
        for (const auto& info : column_list) {
            if (!details || state->columns.size() >= ui::MainRenderer::kMaxExtensionColumns) break;
            const std::wstring key = info.Key();
            if (Hidden(g_hidden, key)) continue;
            ui::PaneViewModel::ExtensionColumnView view;
            view.key = key;
            view.title = info.title;
            const auto width = g_widths.find(key);
            view.width_dip = width != g_widths.end() && width->second >= 48.0f ? width->second : info.width_dip;
            view.align_end = info.align_end;
            out.extension_columns.push_back(std::move(view));
            state->columns.push_back(info.handle);
        }
        for (const auto& info : badge_list)
            if (!Hidden(g_hidden, info.Key())) state->badges.push_back(info.handle);
    }
    LegacyBadgeCollector legacy_collector;
    if (!state->badges.empty()) {
        auto badge_handles = state->badges;
        legacy_collector = [handles = std::move(badge_handles)](
                               const extensions::decorators::Item& item,
                               std::vector<ui::ExtensionBadgeView>& badges_out) {
            cols::Item citem;
            citem.path = item.path;
            citem.is_dir = item.is_dir;
            citem.size = item.size;
            citem.mtime = item.mtime;
            for (const uint64_t handle : handles) {
                cols::BadgeValue val;
                if (cols::Registry::Instance().Badge(handle, citem, val) == cols::Lookup::Ready &&
                    val.shown && val.icon != 0) {
                    ui::ExtensionBadgeView bv;
                    bv.icon = val.icon;
                    bv.tone = val.tone;
                    bv.corner_hint = ui::DecoratorCorner::TopRight;
                    badges_out.push_back(bv);
                }
            }
        };
    }
    out.extension_decoration = BuildSnapshotDecorationLookup(
        tab.current_path, tab.snapshot, std::move(legacy_collector));
    if (state->columns.empty() && state->badges.empty()) return;
    state->snapshot = tab.snapshot;
    state->vfs_dir = extensions::vfs::ParseVfsPath(tab.current_path);
    if (!state->vfs_dir) state->prefix = Prefix(tab.current_path);
    if (!state->columns.empty()) {
        out.extension_cell = [state](int source, size_t column, std::wstring& text, uint32_t& tone) {
            if (column >= state->columns.size()) return false;
            cols::Item item;
            if (!state->ItemAt(source, item)) return false;
            cols::CellValue value;
            if (cols::Registry::Instance().Cell(state->columns[column], item, value) != cols::Lookup::Ready)
                return false;
            text = std::move(value.text);
            tone = value.tone;
            return true;
        };
    }
    if (!state->badges.empty()) {
        out.extension_badge = [state](int source, uint32_t& icon, uint32_t& tone) {
            cols::Item item;
            if (!state->ItemAt(source, item)) return false;
            // The first provider (in registration order) with a badge wins;
            // every provider is still asked, so the order settles quickly.
            bool found = false;
            for (const uint64_t handle : state->badges) {
                cols::BadgeValue value;
                if (cols::Registry::Instance().Badge(handle, item, value) != cols::Lookup::Ready ||
                    !value.shown || found)
                    continue;
                icon = value.icon;
                tone = value.tone;
                found = true;
            }
            return found;
        };
    }
}

void SortKeys(const std::wstring& folder,
              const std::vector<fs::DirEntry>& entries,
              ui::SortColumn column,
              std::vector<ExtensionSortKey>& keys) {
    keys.clear();
    if (!ui::IsExtensionSortColumn(column) || !Eligible(folder) || entries.empty()) return;
    const uint64_t handle = VisibleColumnHandle(ui::ExtensionSortColumnIndex(column));
    if (handle == 0) return;
    const auto vfs_dir = extensions::vfs::ParseVfsPath(folder);
    const std::wstring prefix = vfs_dir ? std::wstring() : Prefix(folder);
    std::vector<cols::Item> items(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        (void)BuildItem(prefix, vfs_dir, entries[i], items[i]);
    }
    std::vector<std::optional<cols::CellValue>> cached;
    cols::Registry::Instance().ReadCachedCells(handle, items, cached);
    keys.assign(entries.size(), ExtensionSortKey{});
    for (size_t i = 0; i < entries.size() && i < cached.size(); ++i) {
        if (!cached[i]) continue;
        const cols::CellValue& cell = *cached[i];
        if (!cell.has_sort_number && cell.text.empty()) continue;
        ExtensionSortKey& key = keys[i];
        key.known = true;
        key.has_number = cell.has_sort_number;
        key.number = cell.sort_number;
        key.text = cell.text;
    }
}

bool LabelLess(const std::wstring& a, const std::wstring& b) {
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS,
                           a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()),
                           nullptr, nullptr, 0) == CSTR_LESS_THAN;
}

std::shared_ptr<const ExtensionGroupMap> ExtensionGroups(const std::wstring& folder, GroupBy g) {
    if (!IsExtensionGroup(g) || !Eligible(folder)) return nullptr;
    const uint64_t handle = VisibleColumnHandle(ExtensionGroupIndex(g));
    if (handle == 0) return nullptr;
    const auto vfs_dir = extensions::vfs::ParseVfsPath(folder);
    std::wstring folder_prefix;
    bool case_sensitive = false;
    if (vfs_dir) {
        folder_prefix = extensions::vfs::FormatVfsPath(vfs_dir->package_id, vfs_dir->mount_id,
                                                       vfs_dir->rel_path_utf8);
        if (folder_prefix.empty()) return nullptr;
        folder_prefix.push_back(L'/');
        case_sensitive = true;
    } else {
        folder_prefix = Prefix(folder);
    }
    struct Found {
        std::wstring name;
        uint64_t mtime = 0;
        uint64_t size = 0;
        int text_id = 0;
    };
    std::vector<Found> found;
    std::vector<std::wstring> texts;
    std::unordered_map<std::wstring, int> text_index;
    cols::Registry::Instance().ForEachCachedInFolder(
        handle, folder_prefix, case_sensitive,
        [&](std::wstring_view name, uint64_t mtime, uint64_t size, const cols::CellValue& cell) {
            const std::wstring& raw = !cell.group_label.empty() ? cell.group_label : cell.text;
            if (raw.empty()) return;
            std::wstring key = raw;
            for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
            const auto [it, inserted] =
                text_index.try_emplace(std::move(key), static_cast<int>(texts.size()));
            if (inserted) texts.push_back(raw);
            found.push_back({std::wstring(name), mtime, size, it->second});
        });
    auto map = std::make_shared<ExtensionGroupMap>();
    std::vector<int> order(texts.size());
    for (size_t i = 0; i < texts.size(); ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return LabelLess(texts[static_cast<size_t>(a)], texts[static_cast<size_t>(b)]);
    });
    std::vector<int> rank_of(texts.size(), 0);
    map->labels.reserve(order.size());
    for (const int id : order) {
        rank_of[static_cast<size_t>(id)] = static_cast<int>(map->labels.size());
        map->labels.push_back(texts[static_cast<size_t>(id)]);
    }
    map->by_name.reserve(found.size());
    for (Found& f : found) {
        map->by_name.emplace(std::move(f.name),
                             ExtensionGroupMap::Item{f.mtime, f.size, rank_of[static_cast<size_t>(f.text_id)]});
    }
    return map;
}

void AppendVfsSidebarItems(std::vector<ui::SidebarItem>& out) {
    for (const auto& mount : extensions::vfs::VfsRegistry::Instance().ListMounts()) {
        if (!mount.ShowInSidebar()) continue;
        const std::wstring uri = extensions::vfs::FormatVfsPath(mount.package_id, mount.mount_id);
        if (uri.empty()) continue;
        ui::SidebarItem item;
        item.label = mount.display_name;
        item.path = uri;
        item.icon_glyph = mount.icon_glyph.empty() ? L"\xE7F1" : mount.icon_glyph;
        item.fallback_text = L"VFS";
        item.icon_color = ui::HexColor(0x60A5FA);
        item.ellipsize = true;
        out.push_back(std::move(item));
    }
}

void AppendExtensionSidebarSections(uintptr_t window_key, std::vector<ui::SidebarGroup>& out) {
    const auto sections = extensions::sidebar::Registry::Instance().BuildSections(window_key);
    for (const auto& sec : sections) {
        ui::SidebarGroup group;
        group.id = sec.section_id;
        group.header = sec.title;
        group.rail_header = sec.rail_title;
        group.extension_icon_id = sec.icon_id;
        group.extension_icon_tone = sec.icon_tone;
        group.collapsed = sec.collapsed;
        group.items.reserve(sec.items.size());
        for (const auto& it : sec.items) {
            ui::SidebarItem item;
            item.extension_item_handle = it.handle;
            item.label = it.label;
            item.detail = it.detail;
            item.detail_hint = !it.detail.empty();
            item.badge = it.badge;
            item.extension_badge_tone = it.badge_tone;
            item.extension_icon_id = it.icon_id;
            item.extension_icon_tone = it.icon_tone;
            item.path = it.target_path;
            item.indent = it.indent;
            item.expandable = it.expandable;
            item.expanded = it.expanded;
            item.ellipsize = true;
            group.items.push_back(std::move(item));
        }
        out.push_back(std::move(group));
    }
}

void PrefetchTabColumn(const Tab& tab, uint64_t handle) {
    if (!handle || !tab.snapshot || !Eligible(tab.current_path)) return;
    const auto vfs_dir = extensions::vfs::ParseVfsPath(tab.current_path);
    const std::wstring prefix = vfs_dir ? std::wstring() : Prefix(tab.current_path);
    const size_t limit = (std::min)(tab.snapshot->size(), cols::kMaxQueued * 2);
    std::vector<cols::Item> items;
    items.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        cols::Item item;
        if (BuildItem(prefix, vfs_dir, (*tab.snapshot)[i], item)) items.push_back(std::move(item));
    }
    cols::Registry::Instance().PrefetchMissing(handle, items);
}

std::wstring PackageText(l10n::StringId id, const std::string& package_id) {
    std::wstring text = l10n::Get(id);
    std::wstring package;
    cols::Utf8ToWide(package_id, package);
    const size_t at = text.find(L"{name}");
    if (at != std::wstring::npos) text.replace(at, 6, package);
    return text;
}

std::vector<cols::ProviderInfo> AllProviders() {
    auto& registry = cols::Registry::Instance();
    auto all = registry.List(cols::Kind::Column);
    auto badges = registry.List(cols::Kind::Badge);
    all.insert(all.end(), badges.begin(), badges.end());
    return all;
}

} // namespace

void InstallExtensionColumns() {
    SetExtensionPaneDecorator(&Decorate);
    SetExtensionSortKeySource(&SortKeys);
    SetExtensionGroupSource(&ExtensionGroups);
    SetVfsSidebarAppender(&AppendVfsSidebarItems);
    SetExtensionSidebarAppender(&AppendExtensionSidebarSections);
    SetExtensionRevisionSource(&ExtensionColumnsRevision);
}

void SetExtensionColumnPrefs(const std::vector<std::wstring>& hidden, const std::vector<std::wstring>& widths) {
    std::lock_guard lock(g_mutex);
    g_hidden = hidden;
    g_widths.clear();
    for (const auto& line : widths) {
        const size_t bar = line.rfind(L'|');
        if (bar == std::wstring::npos || bar == 0) continue;
        const float dip = static_cast<float>(std::wcstod(line.c_str() + bar + 1, nullptr));
        if (dip >= 48.0f && dip <= 480.0f) g_widths[line.substr(0, bar)] = dip;
    }
    g_widths_dirty = false;
}

std::vector<std::wstring> ExtensionColumnWidthPrefs() {
    std::lock_guard lock(g_mutex);
    std::vector<std::wstring> out;
    for (const auto& [key, dip] : g_widths) out.push_back(key + L"|" + std::to_wstring(static_cast<int>(dip + 0.5f)));
    return out;
}

void SetExtensionColumnWidth(const std::wstring& key, float dip) {
    std::lock_guard lock(g_mutex);
    if (key.empty()) return;
    if (dip < 48.0f) g_widths.erase(key);
    else g_widths[key] = std::min(dip, 480.0f);
    g_widths_dirty = true;
}

uint64_t ExtensionColumnsRevision() { return cols::Registry::Instance().Revision(); }

uint64_t ExtensionVfsRevision() { return extensions::vfs::VfsRegistry::Instance().Revision(); }

std::vector<ui::FluentMenuItem> BuildExtensionColumnMenuRows(const std::vector<std::wstring>& hidden,
                                                             const std::vector<std::wstring>& shown_keys) {
    std::vector<ui::FluentMenuItem> rows;
    const auto providers = AllProviders();
    int index = 0;
    for (const auto& info : providers) {
        const std::wstring key = info.Key();
        ui::FluentMenuItem item;
        item.command = kExtensionColumnToggleBase + index++;
        item.text = info.title;
        item.detail = PackageText(info.kind == cols::Kind::Column ? l10n::StringId::ExtensionColumnFrom
                                                                  : l10n::StringId::ExtensionBadgeFrom,
                                  info.package_id);
        item.checked = !Hidden(hidden, key);
        if (item.checked) item.glyph = L"\xE73E";   // CheckMark: TrackPopup paints checks as glyphs
        if (item.checked && info.kind == cols::Kind::Column &&
            std::find(shown_keys.begin(), shown_keys.end(), key) == shown_keys.end()) {
            item.badge_text = l10n::Get(l10n::StringId::DetailsColumnNoRoom);
            item.tooltip = l10n::Get(l10n::StringId::DetailsColumnNoRoomTip);
        }
        rows.push_back(std::move(item));
    }
    return rows;
}

bool ApplyExtensionColumnCommand(std::vector<std::wstring>& hidden, int command) {
    const int index = command - kExtensionColumnToggleBase;
    if (index < 0 || index >= 100) return false;
    const auto providers = AllProviders();
    if (static_cast<size_t>(index) >= providers.size()) return false;
    const std::wstring key = providers[static_cast<size_t>(index)].Key();
    const auto it = std::find(hidden.begin(), hidden.end(), key);
    if (it == hidden.end()) {
        hidden.push_back(key);
        if (hidden.size() > 128) hidden.erase(hidden.begin());
    } else {
        hidden.erase(it);
    }
    return true;
}

} // namespace pulse::app

namespace pulse {

void SaveExtensionColumnWidths(AppState& s) {
    {
        std::lock_guard lock(app::g_mutex);
        if (!app::g_widths_dirty) return;
        app::g_widths_dirty = false;
    }
    s.settings.ExtensionColumns(s.appPrefs.extension_columns_hidden, app::ExtensionColumnWidthPrefs());
}

bool ResortForExtensionColumns(AppState& s) {
    constexpr size_t kLiveResortLimit = 20000;
    constexpr uint64_t kResortIntervalMs = 400;
    struct Tracker {
        uint64_t revision = 0;
        uint64_t resorted_at = 0;
    };
    static std::unordered_map<const app::Tab*, Tracker> trackers;
    if (trackers.size() > 256) trackers.clear();

    bool waiting = false;
    const uint64_t now = GetTickCount64();
    const uint64_t revision = app::ExtensionColumnsRevision();
    const bool busy = s.scrollAnimating || s.scrollbarDragging ||
        s.renameIndex >= 0 || s.listSelection.BandActive() || s.listSelection.PendingFile() ||
        (GetKeyState(VK_LBUTTON) & 0x8000) != 0 || (GetKeyState(VK_RBUTTON) & 0x8000) != 0;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab) return;
        const app::GroupBy group = app::GroupByFromInt(tab->EffectiveGroup());
        const bool sorted_ext = ui::IsExtensionSortColumn(tab->sort_column);
        const bool grouped_ext = app::IsExtensionGroup(group);
        if ((!sorted_ext && !grouped_ext) || !tab->snapshot || tab->loading ||
            tab->pending_generation != 0 || tab->content_results || tab->search_content_active ||
            tab->snapshot_path != tab->current_path || !tab->held_renames.empty() ||
            tab->snapshot->size() > kLiveResortLimit || !app::Eligible(tab->current_path))
            return;
        if (sorted_ext) {
            app::PrefetchTabColumn(*tab, app::VisibleColumnHandle(ui::ExtensionSortColumnIndex(tab->sort_column)));
        }
        if (grouped_ext) {
            app::PrefetchTabColumn(*tab, app::VisibleColumnHandle(app::ExtensionGroupIndex(group)));
        }
        Tracker& tr = trackers[tab];
        if (tr.revision == revision) return;
        if (busy || now - tr.resorted_at < kResortIntervalMs) {
            waiting = true;
            return;
        }
        tr.revision = revision;
        tr.resorted_at = now;
        auto sorted = std::make_shared<std::vector<fs::DirEntry>>(*tab->snapshot);
        {
            const app::ScopedEntryGrouping grouping(tab->EffectiveGroup(), tab->current_path);
            const app::ScopedFolderSortMode folder_mode(tab->EffectiveFolderSort());
            const app::ScopedExtensionSortFolder ext_folder(tab->current_path);
            app::SortEntries(*sorted, tab->sort_column, tab->sort_direction);
        }
        if (std::equal(sorted->begin(), sorted->end(), tab->snapshot->begin(), tab->snapshot->end(),
                       [](const fs::DirEntry& a, const fs::DirEntry& b) { return a.name == b.name; })) {
            if (grouped_ext && s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
            return;
        }
        const bool all = tab->all_selected;
        std::vector<std::wstring> names;
        std::wstring focus;
        if (!all) {
            const int count = static_cast<int>(tab->EntryCount());
            for (const int index : tab->SelectedIndices())
                if (index >= 0 && index < count) names.push_back(tab->EntryAt(static_cast<size_t>(index)).name);
            if (tab->selected_index >= 0 && tab->selected_index < count)
                focus = tab->EntryAt(static_cast<size_t>(tab->selected_index)).name;
        }
        tab->SetSnapshot(std::move(sorted));
        tab->order_held = false;
        if (!all) {
            if (names.empty()) tab->ClearSelection();
            else tab->RemapSelection(names, focus);
        }
        if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    });
    return waiting;
}

} // namespace pulse
