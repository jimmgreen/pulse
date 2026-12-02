// sidebar_tree.cpp — Folder tree in the sidebar (see sidebar_tree.h).
//
// BuildWindowViewModel lays out the sidebar's own rows; this pass walks them
// afterwards and, under every open folder row, inserts its subfolders (and,
// recursively, theirs). Inserted rows carry tree_child, so the reorder
// gestures of the sections (quick-access pins, favorites, workspaces) keep
// seeing only their own rows.
//
// A folder is read the way the details view's inline tree reads one, except
// that the snapshot store is only looked at: a listing the store already
// holds is used as it is, else a worker refresh whose result lands in
// NoteSidebarTreeResult and stays out of the store. Only the subfolder names
// are kept here, and only for open rows: collapsing one drops what was read
// below it.
//
// This pass runs on every BuildVm (paint, hit tests), so the per-frame work
// is lookups only: each subfolder links straight to its own entry, the
// visible counts are kept per folder, and sidebar row paths keep their
// normalized key.
#include "app_internal.h"
#include "sidebar_tree.h"
#include "selection_caps.h"
#include "window_registry.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../ui/FluentTokens.h"
#include <algorithm>
#include <cwchar>
#include <iterator>

namespace pulse {

namespace {

using Folder = app::SidebarTreeFolder;
using FolderState = app::SidebarTreeFolder::State;
using FolderMap = std::unordered_map<std::wstring, Folder>;

constexpr int kMaxDepth = 8;               // levels below a sidebar row
constexpr size_t kBatch = 100;             // subfolders shown at first and per "show more"
constexpr uint64_t kRevalidateMs = 30000;  // activation re-check: at most this often, per folder
constexpr size_t kRowKeyLimit = 512;       // memo of sidebar row keys
constexpr size_t kReadLimit = 256;         // tree reads whose result has not come

enum : uint8_t { kNoPlaceholder = 0, kLoading = 1, kFailed = 2, kMore = 3 };

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool IsSeparator(wchar_t c) { return c == L'\\' || c == L'/'; }

std::wstring Join(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (IsSeparator(dir.back())) return dir + name;
    return dir + L'\\' + name;
}

std::wstring FolderKey(const std::wstring& path) {
    std::wstring key = fs::NormalizePath(path);
    while (key.size() > 3 && IsSeparator(key.back())) key.pop_back();
    if (!key.empty()) CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    return key;
}

// `path` without its last component ("" when it has none).
std::wstring ParentOf(const std::wstring& path) {
    size_t end = path.size();
    while (end > 0 && IsSeparator(path[end - 1])) --end;
    if (end == 0) return {};
    const size_t slash = path.find_last_of(L"\\/", end - 1);
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash + 1);
}

std::wstring LeafOf(const std::wstring& path) {
    size_t end = path.size();
    while (end > 0 && IsSeparator(path[end - 1])) --end;
    const size_t slash = end == 0 ? std::wstring::npos : path.find_last_of(L"\\/", end - 1);
    return slash == std::wstring::npos ? path.substr(0, end) : path.substr(slash + 1, end - slash - 1);
}

// `k` is `key` or a folder below it.
bool Under(const std::wstring& k, const std::wstring& key) {
    if (key.empty() || k.size() < key.size() || k.compare(0, key.size(), key) != 0) return false;
    return k.size() == key.size() || IsSeparator(key.back()) || IsSeparator(k[key.size()]);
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
// numbered pane rows keep their own click; a starred file (built with the
// "File" fallback, app_model.cpp) is no folder.
bool TreeRoot(const ui::SidebarItem& item) {
    return !item.expandable && !item.tab_row && !item.is_tag && !item.workspace_empty &&
           item.fallback_text != L"File" &&
           item.workspace_index < 0 && item.workspace_child_number <= 0 && TreePath(item.path);
}

bool Visible(const AppState& s, DWORD attrs) {
    if ((attrs & FILE_ATTRIBUTE_HIDDEN) == 0) return true;
    if (!s.appPrefs.show_hidden_files) return false;
    if ((attrs & FILE_ATTRIBUTE_SYSTEM) != 0) return s.appPrefs.show_protected_os_files;
    return true;
}

size_t VisibleCount(const AppState& s, const Folder& f) {
    size_t n = f.plain;
    if (s.appPrefs.show_hidden_files) {
        n += f.hidden;
        if (s.appPrefs.show_protected_os_files) n += f.hidden_system;
    }
    return n;
}

size_t* OpenLimit(Folder& f, int section) {
    for (auto& [open_section, limit] : f.open)
        if (open_section == section) return &limit;
    return nullptr;
}

Folder::Child* ChildNamed(Folder& parent, const std::wstring& name) {
    for (Folder::Child& c : parent.children)
        if (SamePath(c.name, name)) return &c;
    return nullptr;
}

// The entry for `path` (key `key`), linked under its parent's entry if that
// has one.
Folder& Ensure(app::SidebarTree& t, const std::wstring& path, const std::wstring& key) {
    auto [it, added] = t.folders.try_emplace(key);
    Folder& f = it->second;
    if (!added) return f;
    f.path = fs::NormalizePath(path);
    const std::wstring parent = ParentOf(f.path);
    if (!parent.empty()) {
        f.parent_key = FolderKey(parent);
        if (f.parent_key == key) f.parent_key.clear();
    }
    if (!f.parent_key.empty()) {
        const auto p = t.folders.find(f.parent_key);
        if (p != t.folders.end())
            if (Folder::Child* c = ChildNamed(p->second, LeafOf(f.path))) c->node = &f;
    }
    return f;
}

// Drops an entry and the parent's link to it. Entries below keep their own;
// the parent relinks them when it is read again (Absorb).
FolderMap::iterator Erase(app::SidebarTree& t, FolderMap::iterator it) {
    Folder& f = it->second;
    if (!f.parent_key.empty()) {
        const auto p = t.folders.find(f.parent_key);
        if (p != t.folders.end()) {
            for (Folder::Child& c : p->second.children) {
                if (c.node == &f) {
                    c.node = nullptr;
                    break;
                }
            }
        }
    }
    return t.folders.erase(it);
}

void Absorb(app::SidebarTree& t, Folder& f, const fs::SnapshotPtr& listing) {
    f.children.clear();
    f.plain = f.hidden = f.hidden_system = 0;
    f.source = listing;
    f.listed = true;
    f.read_at = GetTickCount64();
    if (!listing) return;
    for (const fs::DirEntry& e : *listing) {
        if (!e.is_dir || e.change_record_only || e.name.empty() || e.name == L"." || e.name == L"..") continue;
        if ((e.attrs & FILE_ATTRIBUTE_HIDDEN) == 0) ++f.plain;
        else if ((e.attrs & FILE_ATTRIBUTE_SYSTEM) != 0) ++f.hidden_system;
        else ++f.hidden;
        f.children.push_back({e.name, e.attrs, nullptr});
    }
    f.children.shrink_to_fit();
    // Relink the subfolders that have entries of their own (the opened ones).
    const std::wstring key = FolderKey(f.path);
    for (auto& [other_key, other] : t.folders) {
        if (&other == &f || other.parent_key != key) continue;
        if (Folder::Child* c = ChildNamed(f, LeafOf(other.path))) c->node = &other;
    }
}

void Request(AppState& s, Folder& f) {
    // Look only: GetOrStart adds an entry to the store when it has none, and
    // the store keeps few, so every folder opened here would push out one a
    // pane comes back to.
    if (fs::SnapshotPtr cached = s.core.store.Peek(f.path)) {
        if (cached != f.source.lock()) Absorb(s.sidebarTree, f, cached);
        if (!s.core.store.IsDirty(f.path)) {
            f.generation = 0;
            f.state = FolderState::Ready;
            return;
        }
    }
    // A pane already loading this folder owns the refresh; issuing another
    // would supersede its generation.
    uint64_t shared = 0;
    ForEachPane(s, [&](app::Pane& pane) {
        const app::Tab* tab = pane.ActiveTab();
        if (shared == 0 && tab && tab->pending_generation != 0 && SamePath(tab->current_path, f.path))
            shared = tab->pending_generation;
    });
    if (shared != 0) {
        f.generation = shared;
    } else {
        f.generation = s.core.worker.Refresh(f.path, ui::SortColumn::Name, ui::SortDirection::Asc);
        auto& reads = s.core.sidebarTreeReads;
        if (reads.size() >= kReadLimit) reads.clear();  // results that never came
        reads.insert(f.generation);
    }
    f.state = FolderState::Loading;
}

ui::SidebarItem Placeholder(int indent, bool starred, uint8_t kind, std::wstring key, size_t remaining) {
    ui::SidebarItem row;
    row.tree_child = true;
    row.tree_placeholder = kind;
    row.tree_key = std::move(key);
    row.indent = indent + 1;
    row.starred_child = starred;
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

// "section|folder key": the open row a placeholder belongs to.
std::wstring PlaceholderKey(int section, const Folder& f) {
    return std::to_wstring(section) + L"|" + FolderKey(f.path);
}

// The entry of a sidebar row's own folder, if it has one.
Folder* RowFolder(app::SidebarTree& t, const std::wstring& path) {
    auto k = t.row_keys.find(path);
    if (k == t.row_keys.end()) {
        if (t.row_keys.size() >= kRowKeyLimit) t.row_keys.clear();
        k = t.row_keys.emplace(path, FolderKey(path)).first;
    }
    const auto it = t.folders.find(k->second);
    return it == t.folders.end() ? nullptr : &it->second;
}

struct Builder {
    AppState& s;
    int section = -1;
    std::vector<ui::SidebarItem>& out;

    // Pushes `row` and, when it is open, everything under it. `f` is the
    // row's folder entry (null: never opened). Nothing here adds or removes
    // entries, so `f` and the links below it stay valid throughout.
    void Emit(ui::SidebarItem row, Folder* f, int depth) {
        // Read with no subfolders: a plain row, as in File Explorer.
        const bool leaf = f && f->listed && VisibleCount(s, *f) == 0;
        row.expandable = depth < kMaxDepth && !leaf;
        const size_t* open = row.expandable && f ? OpenLimit(*f, section) : nullptr;
        row.expanded = open != nullptr;
        if (!row.expanded) {
            out.push_back(std::move(row));
            return;
        }
        const int indent = row.indent;
        const bool starred = row.starred_child;
        out.push_back(std::move(row));
        if (f->state == FolderState::Idle) Request(s, *f);
        if (!f->listed) {
            out.push_back(Placeholder(indent, starred, f->state == FolderState::Failed ? kFailed : kLoading,
                                      PlaceholderKey(section, *f), 0));
            return;
        }
        const size_t limit = (std::max)(*open, kBatch);
        const size_t total = VisibleCount(s, *f);
        size_t shown = 0;
        for (Folder::Child& c : f->children) {
            if (shown >= limit) break;
            if (!Visible(s, c.attrs)) continue;
            ++shown;
            ui::SidebarItem child;
            child.tree_child = true;
            child.label = c.name;
            child.path = Join(f->path, c.name);
            child.indent = indent + 1;
            child.starred_child = starred;
            child.ellipsize = true;
            child.icon_glyph = L"\xE8B7";
            child.fallback_text = L"Dir";
            child.icon_color = ui::HexColor(0xFBBF24);
            Emit(std::move(child), c.node, depth + 1);
        }
        if (shown < total) out.push_back(Placeholder(indent, starred, kMore, PlaceholderKey(section, *f), total - shown));
    }
};

// Closes `section`'s rows of `key` and below, then drops the entries no row
// keeps open any more, with the subfolders they held.
void Collapse(app::SidebarTree& t, const std::wstring& key, int section) {
    for (auto& [k, f] : t.folders) {
        if (!Under(k, key)) continue;
        std::erase_if(f.open, [&](const auto& o) { return o.first == section; });
    }
    for (auto it = t.folders.begin(); it != t.folders.end();) {
        if (Under(it->first, key) && it->second.open.empty()) it = Erase(t, it);
        else ++it;
    }
}

void Invalidate(AppState& s) {
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace

void ApplySidebarFolderTree(AppState& s, ui::WindowViewModel& vm) {
    app::SidebarTree& t = s.sidebarTree;
    std::vector<Folder*> roots;
    for (auto& group : vm.sidebar) {
        // A folded section shows no rows, so it reads nothing either.
        if (!TreeSection(group.id) || group.hidden || (group.collapsed && !group.header.empty())) continue;
        // Nothing open in this section (the usual case): mark the rows and
        // leave them where they are.
        roots.assign(group.items.size(), nullptr);
        bool any = false;
        for (size_t i = 0; i < group.items.size(); ++i) {
            if (!TreeRoot(group.items[i])) continue;
            if (!t.folders.empty()) roots[i] = RowFolder(t, group.items[i].path);
            if (roots[i]) any = true;
            else group.items[i].expandable = true;
        }
        if (!any) continue;
        std::vector<ui::SidebarItem> rows;
        rows.reserve(group.items.size());
        Builder b{s, group.id, rows};
        for (size_t i = 0; i < group.items.size(); ++i) {
            if (roots[i]) b.Emit(std::move(group.items[i]), roots[i], 0);
            else rows.push_back(std::move(group.items[i]));
        }
        group.items = std::move(rows);
    }
}

bool ToggleSidebarFolderTree(AppState& s, int section, const std::wstring& path) {
    if (!TreeSection(section) || !TreePath(path)) return false;
    app::SidebarTree& t = s.sidebarTree;
    const std::wstring key = FolderKey(path);
    Folder& f = Ensure(t, path, key);
    if (OpenLimit(f, section)) {
        Collapse(t, key, section);
    } else {
        f.open.emplace_back(section, kBatch);
        // Read again on every open; the store answers at once when it holds
        // a clean listing. A read still pending is superseded, so a folder
        // whose result never came does not stay "loading".
        f.state = FolderState::Idle;
    }
    Invalidate(s);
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
        const size_t bar = row.tree_key.find(L'|');
        if (bar != std::wstring::npos) {
            const int section = _wtoi(row.tree_key.substr(0, bar).c_str());
            const auto it = s.sidebarTree.folders.find(row.tree_key.substr(bar + 1));
            if (it != s.sidebarTree.folders.end()) {
                if (size_t* limit = OpenLimit(it->second, section)) *limit = (std::max)(*limit, kBatch) + kBatch;
            }
        }
        Invalidate(s);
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
        Absorb(t, f, res.snapshot);
        // Changed while it was read (a pane's read; the pane reads it again
        // and RefreshPath tells this tree): the next frame looks once more.
        f.state = again ? FolderState::Idle : FolderState::Ready;
    } else if (f.state == FolderState::Loading) {
        f.state = f.listed ? FolderState::Ready : FolderState::Idle;
    }
    Invalidate(s);
}

bool TakeSidebarTreeRead(AppCore& core, uint64_t generation) {
    return generation != 0 && core.sidebarTreeReads.erase(generation) != 0;
}

void NoteSidebarTreeListing(AppState& s, const std::wstring& path, const fs::SnapshotPtr& listing) {
    if (!listing || fs::IsVirtualPath(path)) return;
    std::wstring key;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        app::SidebarTree& t = window.sidebarTree;
        if (t.folders.empty()) return;
        if (key.empty()) key = FolderKey(path);
        const auto it = t.folders.find(key);
        if (it == t.folders.end() || listing == it->second.source.lock()) return;
        Folder& f = it->second;
        Absorb(t, f, listing);
        if (f.state != FolderState::Loading) f.state = FolderState::Ready;
        Invalidate(window);
    });
}

void NoteSidebarTreeStale(AppState& s, const std::wstring& path) {
    if (path.empty() || fs::IsVirtualPath(path)) return;
    std::wstring key;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        app::SidebarTree& t = window.sidebarTree;
        if (t.folders.empty()) return;
        if (key.empty()) key = FolderKey(path);
        const auto it = t.folders.find(key);
        if (it == t.folders.end()) return;
        Folder& f = it->second;
        if (f.state != FolderState::Ready && f.state != FolderState::Failed) return;
        f.state = FolderState::Idle;
        Invalidate(window);
    });
}

void RevalidateSidebarFolderTree(AppState& s) {
    app::SidebarTree& t = s.sidebarTree;
    if (t.folders.empty()) return;
    const uint64_t now = GetTickCount64();
    if (now - t.revalidated_at < kRevalidateMs) return;
    t.revalidated_at = now;
    bool any = false;
    for (auto& [key, f] : t.folders) {
        // Shares are left to reopen and RefreshPath: no traffic on every Alt+Tab.
        if (f.state != FolderState::Ready || f.open.empty() || fs::IsUncPath(f.path) ||
            now - f.read_at < kRevalidateMs) continue;
        f.state = FolderState::Idle;
        any = true;
    }
    if (any) Invalidate(s);
}

} // namespace pulse
