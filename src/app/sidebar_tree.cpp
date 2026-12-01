// sidebar_tree.cpp — Folder tree in the sidebar (see sidebar_tree.h).
//
// BuildWindowViewModel lays out the sidebar's own rows; this pass walks them
// afterwards and, under every open folder row, inserts its subfolders (and,
// recursively, theirs). Inserted rows carry tree_child, so the reorder
// gestures of the sections (quick-access pins, favorites, workspaces) keep
// seeing only their own rows.
//
// A folder is read the way the details view's inline tree reads one: the
// snapshot store first, else a worker refresh whose result lands in
// NoteSidebarTreeResult. Only the subfolder names are kept here.
#include "app_internal.h"
#include "sidebar_tree.h"
#include "selection_caps.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../ui/FluentTokens.h"
#include <algorithm>
#include <cwchar>

namespace pulse {

namespace {

using Folder = app::SidebarTreeFolder;
using FolderState = app::SidebarTreeFolder::State;

constexpr int kMaxDepth = 8;        // levels below a sidebar row
constexpr size_t kBatch = 100;      // subfolders shown at first and per "show more"

enum : uint8_t { kNoPlaceholder = 0, kLoading = 1, kFailed = 2, kMore = 3 };

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring Join(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L'\\' + name;
}

std::wstring FolderKey(const std::wstring& path) {
    std::wstring key = fs::NormalizePath(path);
    while (key.size() > 3 && (key.back() == L'\\' || key.back() == L'/')) key.pop_back();
    if (!key.empty()) CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    return key;
}

std::wstring OpenKey(int section, const std::wstring& path) {
    return std::to_wstring(section) + L"|" + FolderKey(path);
}

bool TreeSection(int section) {
    using Id = app::SidebarSectionId;
    switch (static_cast<Id>(section)) {
    case Id::Workspaces:
    case Id::QuickAccess:
    case Id::Drives:
    case Id::Networks:
    case Id::Cloud:
    case Id::Starred:
        return true;
    default:
        return false;
    }
}

// A drive, a local folder or a share: not This PC, a pulse: view, a shell
// namespace item or a bare \\server.
bool TreePath(const std::wstring& path) {
    if (path.size() < 3 || fs::IsVirtualPath(path)) return false;
    if (path.starts_with(L"shell:") || path.starts_with(L"::")) return false;
    if (app::IsUncServerRoot(path)) return false;
    if (path.starts_with(L"\\\\")) return true;  // \\?\C:\..., \\?\UNC\..., \\server\share
    return path[1] == L':';
}

// Rows the sidebar built that can open as a tree. Rows that already use the
// chevron (a workspace, the favorites root, a group) keep it; a workspace's
// numbered pane rows keep their own click.
bool TreeRoot(const ui::SidebarItem& item) {
    return !item.expandable && !item.tab_row && !item.is_tag && !item.workspace_empty &&
           item.workspace_index < 0 && item.workspace_child_number <= 0 && TreePath(item.path);
}

bool Visible(const AppState& s, DWORD attrs) {
    if ((attrs & FILE_ATTRIBUTE_HIDDEN) == 0) return true;
    if (!s.appPrefs.show_hidden_files) return false;
    if ((attrs & FILE_ATTRIBUTE_SYSTEM) != 0) return s.appPrefs.show_protected_os_files;
    return true;
}

size_t VisibleCount(const AppState& s, const Folder& f) {
    return static_cast<size_t>(std::count_if(f.children.begin(), f.children.end(),
        [&](const Folder::Child& c) { return Visible(s, c.attrs); }));
}

Folder& FolderFor(app::SidebarTree& t, const std::wstring& path) {
    Folder& f = t.folders[FolderKey(path)];
    if (f.path.empty()) f.path = fs::NormalizePath(path);
    return f;
}

void Absorb(Folder& f, const fs::SnapshotPtr& listing) {
    f.children.clear();
    f.source = listing;
    f.listed = true;
    if (!listing) return;
    for (const fs::DirEntry& e : *listing) {
        if (!e.is_dir || e.change_record_only || e.name.empty() || e.name == L"." || e.name == L"..") continue;
        f.children.push_back({Join(f.path, e.name), e.name, e.attrs});
    }
}

void Request(AppState& s, Folder& f) {
    uint64_t gen = 0;
    if (fs::SnapshotPtr fresh = s.core.store.GetOrStart(f.path, gen)) {
        Absorb(f, fresh);
        f.generation = 0;
        f.state = FolderState::Ready;
        return;
    }
    // Show the last listing while it is read again.
    if (fs::SnapshotPtr cached = s.core.store.Peek(f.path); cached && cached != f.source.lock())
        Absorb(f, cached);
    // A pane already loading this folder owns the refresh; issuing another
    // would supersede its generation.
    uint64_t shared = 0;
    ForEachPane(s, [&](app::Pane& pane) {
        const app::Tab* tab = pane.ActiveTab();
        if (shared == 0 && tab && tab->pending_generation != 0 && SamePath(tab->current_path, f.path))
            shared = tab->pending_generation;
    });
    f.generation = shared != 0 ? shared
                               : s.core.worker.Refresh(f.path, ui::SortColumn::Name, ui::SortDirection::Asc);
    f.state = FolderState::Loading;
}

ui::SidebarItem Placeholder(const ui::SidebarItem& parent, uint8_t kind, const std::wstring& key,
                            size_t remaining) {
    ui::SidebarItem row;
    row.tree_child = true;
    row.tree_placeholder = kind;
    row.tree_key = key;
    row.indent = parent.indent + 1;
    row.starred_child = parent.starred_child;
    row.ellipsize = true;
    switch (kind) {
    case kLoading:
        row.label = l10n::Get(l10n::StringId::LoadingEllipsis);
        break;
    case kFailed:
        row.label = l10n::Get(l10n::StringId::TreeReadFailed);
        row.icon_glyph = L"\xE783";  // error badge
        break;
    default: {
        wchar_t text[96]{};
        swprintf_s(text, l10n::Get(l10n::StringId::TreeShowMoreFormat).c_str(),
                   pulse::format::GroupedInt(static_cast<uint64_t>((std::min)(remaining, kBatch))).c_str());
        row.label = text;
        row.icon_glyph = L"\xE712";  // more
        break;
    }
    }
    return row;
}

struct Builder {
    AppState& s;
    app::SidebarTree& t;
    int section = -1;
    std::vector<ui::SidebarItem>& out;

    // Pushes `row` and, when it is open, everything under it.
    void Emit(ui::SidebarItem row, int depth) {
        const std::wstring key = OpenKey(section, row.path);
        const auto open = t.open.find(key);
        const auto known = t.folders.find(FolderKey(row.path));
        Folder* f = known != t.folders.end() ? &known->second : nullptr;
        // Read with no subfolders: a plain row, as in File Explorer.
        const bool leaf = f && f->listed && VisibleCount(s, *f) == 0;
        row.expandable = depth < kMaxDepth && !leaf;
        row.expanded = row.expandable && open != t.open.end();
        if (!row.expanded) {
            out.push_back(std::move(row));
            return;
        }
        const ui::SidebarItem parent = row;  // indent and block for the rows below
        out.push_back(std::move(row));
        if (!f) f = &FolderFor(t, parent.path);
        if (f->state == FolderState::Idle) {
            Request(s, *f);
        } else if (f->state == FolderState::Ready) {
            // A pane or a watch listed it since: take the newer listing.
            if (fs::SnapshotPtr fresh = s.core.store.Peek(f->path); fresh && fresh != f->source.lock())
                Absorb(*f, fresh);
        }
        if (!f->listed) {
            out.push_back(Placeholder(parent, f->state == FolderState::Failed ? kFailed : kLoading, key, 0));
            return;
        }
        const size_t limit = (std::max)(open->second, kBatch);
        size_t shown = 0, total = 0;
        // t.folders is node-based: folders the children add below do not move
        // this one, and only a child's own entry is ever re-read under it.
        for (const Folder::Child& c : f->children) {
            if (!Visible(s, c.attrs)) continue;
            ++total;
            if (shown >= limit) continue;
            ++shown;
            ui::SidebarItem child;
            child.tree_child = true;
            child.label = c.name;
            child.path = c.path;
            child.indent = parent.indent + 1;
            child.starred_child = parent.starred_child;
            child.ellipsize = true;
            child.icon_glyph = L"\xE8B7";
            child.fallback_text = L"Dir";
            child.icon_color = ui::HexColor(0xFBBF24);
            Emit(std::move(child), depth + 1);
        }
        if (shown < total) out.push_back(Placeholder(parent, kMore, key, total - shown));
    }
};

} // namespace

void ApplySidebarFolderTree(AppState& s, ui::WindowViewModel& vm) {
    app::SidebarTree& t = s.sidebarTree;
    for (auto& group : vm.sidebar) {
        // A folded section shows no rows, so it reads nothing either.
        if (!TreeSection(group.id) || group.hidden || (group.collapsed && !group.header.empty())) continue;
        if (!std::any_of(group.items.begin(), group.items.end(), TreeRoot)) continue;
        std::vector<ui::SidebarItem> rows;
        rows.reserve(group.items.size());
        Builder b{s, t, group.id, rows};
        for (auto& item : group.items) {
            if (TreeRoot(item)) b.Emit(std::move(item), 0);
            else rows.push_back(std::move(item));
        }
        group.items = std::move(rows);
    }
}

bool ToggleSidebarFolderTree(AppState& s, int section, const std::wstring& path) {
    if (!TreeSection(section) || !TreePath(path)) return false;
    app::SidebarTree& t = s.sidebarTree;
    const std::wstring key = OpenKey(section, path);
    if (t.open.erase(key) == 0) {
        t.open.emplace(key, kBatch);
        // Read again on every open; the store answers at once when its
        // listing is still fresh. A read still pending is superseded, so a
        // folder whose result never came does not stay "loading".
        FolderFor(t, path).state = FolderState::Idle;
    }
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

const ui::SidebarItem* SidebarTreeRow(const ui::WindowViewModel& vm, const ui::HitTestResult& hit) {
    if (hit.region != ui::HitTestResult::SidebarItem &&
        hit.region != ui::HitTestResult::SidebarItemExpand) return nullptr;
    const int group = app::SidebarSectionIndex(vm, hit.sidebar_section);
    if (group < 0 || hit.sidebar_item < 0) return nullptr;
    const auto& items = vm.sidebar[static_cast<size_t>(group)].items;
    if (hit.sidebar_item >= static_cast<int>(items.size())) return nullptr;
    const ui::SidebarItem& row = items[static_cast<size_t>(hit.sidebar_item)];
    return row.tree_child ? &row : nullptr;
}

bool PressSidebarTreePlaceholder(AppState& s, const ui::SidebarItem& row) {
    if (!row.tree_child || row.tree_placeholder == kNoPlaceholder) return false;
    if (row.tree_placeholder == kMore) {
        const auto open = s.sidebarTree.open.find(row.tree_key);
        if (open != s.sidebarTree.open.end()) open->second = (std::max)(open->second, kBatch) + kBatch;
        if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    }
    return true;  // loading / failed rows do nothing
}

void NoteSidebarTreeResult(AppState& s, const app::WorkResult& res, bool again) {
    if (res.cancelled || fs::IsVirtualPath(res.path)) return;
    app::SidebarTree& t = s.sidebarTree;
    if (t.folders.empty()) return;
    const auto it = t.folders.find(FolderKey(res.path));
    if (it == t.folders.end()) return;
    Folder& f = it->second;
    if (f.generation != 0) {
        if (res.generation < f.generation) return;
    } else if (res.error || !res.snapshot || res.snapshot == f.source.lock()) {
        return;  // someone else's read; only a newer listing is of use
    }
    f.generation = 0;
    if (res.error) {
        f.state = f.listed ? FolderState::Ready : FolderState::Failed;
    } else if (res.snapshot) {
        Absorb(f, res.snapshot);
        f.state = FolderState::Ready;
        if (again) {
            // Changed while it was read: the next open row reads it once more.
            s.core.store.MarkDirty(res.path);
            f.state = FolderState::Idle;
        }
    } else if (f.state == FolderState::Loading) {
        f.state = f.listed ? FolderState::Ready : FolderState::Idle;
    }
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace pulse
