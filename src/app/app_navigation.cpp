#include "thumbnail_rename.h"
#include "volume_removal_ui.h"
#include "../fs/drive_presence.h"
#include "extensions/vfs_path.h"
#include "extensions/vfs_registry.h"
#include "app_vfs_ops.h"
#include <filesystem>
#include "../ops/elevated_transfer_client.h"
#include "../ui/ui_renderer.h"
#include "media_props.h"
#include "pane_layout_controls.h"
#include "recycle_search.h"
#include "../common/delete_diagnostics.h"
#include <cstdio>
#include "explorer_initial_arm.h"
#include "explorer_takeover_probe.h"
#include "pane_transfer_target.h"
#include "workspace_path.h"
#include <thread>
#include "app_window_title.h"
// app_navigation.cpp — extracted from app_main.cpp.
#include "app_internal.h"
#include "app_wall_hint.h"
#include "tree_transfer_destination.h"
#include "extensions/native/search_adapter_host.h"
#include "extension_store_ui.h"
#include "window_factory.h"
#include "quick_access.h"
#include "bitlocker_unlock.h"
#include "selection_caps.h"
#include "tag_query.h"
#include "network_connect.h"
#include "app_network_page.h"
#include "ai_cleanup_scan.h"
#include "dup_finder.h"
#include "../fs/bitlocker_volume.h"
#include "../fs/device_path.h"
#include "../fs/drive_kind.h"
#include "../fs/device_source.h"
#include "../fs/wsl_path.h"
#include "../index/mounted_scope.h"
#include "device_registry.h"
#include "shell_window_sync.h"
#include "app_column_view.h"
#include "app_details_tree.h"
#include "listing_selection_restore.h"
#include "arrival_select.h"
#include "content_navigation.h"
#include "content_search_snapshot.h"
#include "global_search_result_state.h"
#include "../ui/lumatext_renderer.h"
#include "../ui/fluent_menu.h"
#include "../ui/drag_drop.h"
#include "../ui/file_operation_dialog.h"
#include "../ui/batch_rename_dialog.h"
#include "../ui/advanced_search_dialog.h"
#include "../ui/quick_preview_window.h"
#include "../ui/typography.h"
#include "../ui/preview_format_catalog.h"
#include "../ui/color_picker.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../common/path_utils.h"
#include "../common/diagnostics_exporter.h"
#include "../common/runtime_log.h"
#include "snapshot_patch.h"
#include "entry_group.h"
#include "cloud_roots.h"
#include <thread>
#include "reopen_closed.h"
#include "entry_order_hold.h"
#include "session.h"
#include "layout_pane_selection.h"
#include "../fs/fs_net_cache.h"
#include "context_menu.h"
#include "batch_rename.h"
#include "search_query.h"
#include "search_snapshot_hint.h"
#include "mapped_search_scope.h"
#include "search_refresh_log.h"
#include "link_resolve.h"
#include "content_pack_ui.h"
#include "git_pack.h"
#include "content_size_notice.h"
#include "startup_location.h"
#include "last_tab_close.h"
#include "folder_move_remap.h"
#include "resource.h"
#include "../ops/clipboard.h"
#include "../ipc/ctx_menu_util.h"
#include "startup_trace.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../common/command_line.h"
#include "../common/display_path.h"

using namespace pulse;

namespace pulse {
std::vector<std::wstring> CollectPanePaths(const AppState& s) {
    std::vector<std::wstring> out;
    if (!Root(s)) return out;
    std::vector<app::Pane*> vis;
    Root(s)->CollectPanes(vis);
    for (app::Pane* p : vis) {
        app::Tab* t = p ? p->ActiveTab() : nullptr;
        out.push_back(t ? t->current_path : L"");
    }
    return out;
}

std::vector<ui::ViewMode> CollectPaneViews(const AppState& s) {
    std::vector<ui::ViewMode> out;
    if (!Root(s)) return out;
    std::vector<app::Pane*> panes;
    Root(s)->CollectPanes(panes);
    out.reserve(panes.size());
    for (const app::Pane* pane : panes) {
        const app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
        out.push_back(tab ? tab->view_mode : ui::ViewMode::Details);
    }
    return out;
}

bool IsUncPath(const std::wstring& p) {
    return fs::IsUncPath(p);
}

void PumpUncProbe(AppState& s) {
    if (!s.hwnd) return;
    if (s.probe_scheduler.active_id != 0 || s.probeQueue.empty()) {
        KillTimer(s.hwnd, kTimerUncProbeRetry);
        return;
    }
    const std::wstring& next = s.probeQueue.front();
    const fs::UncProbeId probe_id = s.probe_scheduler.Begin(next);
    // The scheduler is shared; its result must not die with one window.
    if (!fs::StartUncProbe(ServiceWindow(s), WM_NET_PROBE, next, probe_id)) {
        s.probe_scheduler.Cancel(next, probe_id);
        SetTimer(s.hwnd, kTimerUncProbeRetry, 1000, nullptr);
        return;
    }
    KillTimer(s.hwnd, kTimerUncProbeRetry);
    s.probeUnc = next;
    s.probeQueue.erase(s.probeQueue.begin());
}

void RequestUncProbe(AppState& s, std::wstring unc) {
    // A probe of a WSL path starts the distribution (#360); its pin keeps no status.
    if (!fs::IsUncPath(unc) || fs::IsWslPath(unc) || !s.hwnd) return;
    unc = fs::NormalizePath(unc);
    if (s.probe_scheduler.active_id != 0 && s.probeUnc == unc) return;
    for (const auto& q : s.probeQueue) if (q == unc) return;
    s.probeQueue.push_back(std::move(unc));
    PumpUncProbe(s);
}

void ProbePinnedNetworks(AppState& s) {
    for (const auto& n : s.places.networks) RequestUncProbe(s, n.unc);
}

void WarmupUnc(AppState& s, const std::wstring& path) {
    // Background listings of WSL pins started the distribution at every launch
    // (#360); a WSL folder is listed only when a tab opens it.
    if (!fs::IsUncPath(path) || fs::IsWslPath(path)) return;
    RequestUncProbe(s, path);
    uint64_t gen = 0;
    if (s.store.GetOrStart(path, gen)) return;
    if (!s.store.Peek(path)) {
        uint64_t ts = 0;
        if (auto disk = fs::LoadNetSnapshot(path, &ts))
            s.store.Update(path, gen, disk);
    }
    s.worker.Refresh(path, ui::SortColumn::Name, ui::SortDirection::Asc);
}

std::wstring PinCandidate(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab) return L"";
    if (tab->SelectedCount() == 1 && tab->snapshot && tab->selected_index >= 0 &&
        tab->selected_index < static_cast<int>(tab->EntryCount()) &&
        tab->EntryAt(static_cast<size_t>(tab->selected_index)).is_dir) {
        return EntryFullPath(*tab, tab->selected_index);
    }
    if (fs::IsVirtualPath(tab->current_path)) return L"";
    return tab->current_path;
}

std::wstring ProjectSearchRoot(AppState& s) {
    if (const auto* lt = s.window_tabs.Active(); lt && !lt->workspace_root.empty() &&
        s.places.active_workspace >= 0 &&
        s.places.active_workspace < static_cast<int>(s.places.workspaces.size())) {
        return s.places.workspaces[static_cast<size_t>(s.places.active_workspace)].root;
    }
    app::Tab* tab = ActiveTab(s);
    if (!tab || fs::IsVirtualPath(tab->current_path)) return L"";
    if (app::GitPackReady()) {
        if (!tab->git_root.empty()) return tab->git_root;
        std::wstring git = app::FindGitRoot(tab->current_path);
        if (!git.empty()) return git;
    }
    return tab->current_path;
}

static void RestoreWorkspace(AppState& s, int index, bool new_tab) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size())) return;
    const std::wstring saved_root = s.places.workspaces[static_cast<size_t>(index)].root;
    app::Workspace w = s.places.workspaces[static_cast<size_t>(index)];
    w.root = app::ResolveWorkspaceFolderPath(w.root, s.places.workspaces);
    for (auto& path : w.pane_paths)
        path = app::ResolveWorkspaceFolderPath(path, s.places.workspaces);
    s.places.active_workspace = index;
    if (new_tab || s.window_tabs.items.empty()) NewTab(s, w.root.empty() ? L"C:\\" : w.root);
    if (auto* lt = s.window_tabs.Active()) lt->workspace_root = saved_root;
    ApplyLayoutPreset(s, static_cast<app::LayoutPreset>(std::clamp(w.layout, 0, 4)));
    if (w.pane_paths.empty()) {
        NavigateTo(s, w.root);
    } else {
        const auto visible = LiveLayout(s).VisiblePanes();
        for (size_t i = 0; i < visible.size() && i < w.pane_paths.size(); ++i) {
            const std::wstring& pth = w.pane_paths[i];
            app::Tab* t = visible[i]->ActiveTab();
            if (!t) {
                visible[i]->NewTab(pth);
                t = visible[i]->ActiveTab();
            }
            if (t && i < w.pane_views.size()) t->view_mode = w.pane_views[i];
            if (t) StartLoadingPath(s, *t, pth, PathLoadReason::RestoreSession);
        }
        RememberPath(s, w.root);
    }
    s.places.Save();
    for (const auto& n : s.places.networks) WarmupUnc(s, n.unc);
    for (const auto& pth : w.pane_paths) WarmupUnc(s, pth);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void OpenWorkspace(AppState& s, int index) {
    RestoreWorkspace(s, index, false);
}

void OpenWorkspaceNewTab(AppState& s, int index) {
    RestoreWorkspace(s, index, true);
}

void OpenWorkspaceNewWindow(AppState& s, int index) {
    if (index < 0 || index >= static_cast<int>(s.places.workspaces.size())) return;
    const HWND hwnd = OpenPulseWindow(s, WindowInit{s.places.workspaces[static_cast<size_t>(index)].root});
    if (!hwnd) return;
    auto* target = reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (target) RestoreWorkspace(*target, index, false);
}

void SaveCurrentWorkspace(AppState& s) {
    const auto paths = CollectPanePaths(s);
    if (paths.empty() || paths.front().empty() || fs::IsVirtualPath(paths.front())) return;
    const bool is_new = s.places.FindWorkspace(paths.front()) < 0;
    const int index = s.places.PinWorkspace(paths.front(), L"", static_cast<int>(WorkspaceLayoutOf(s)),
                                           paths, CollectPaneViews(s));
    if (auto* lt = s.window_tabs.Active(); lt && index >= 0 &&
        index < static_cast<int>(s.places.workspaces.size()))
        lt->workspace_root = s.places.workspaces[static_cast<size_t>(index)].root;
    s.sidebarCollapsedMask &= ~(1u << static_cast<unsigned>(app::SidebarSectionId::Workspaces));
    InvalidateRect(s.hwnd, nullptr, FALSE);
    if (is_new) RenameWorkspace(s, index);
}

static void SetQuerySearchTitle(app::Tab& tab, const std::wstring& rest, size_t count,
                         size_t loaded = static_cast<size_t>(-1)) {
    const std::wstring needle = app::SearchDisplayNeedle(rest);
    const std::wstring shown = needle.empty() ? l10n::Get(l10n::StringId::Search) : needle;
    wchar_t title[512]{};
    if (loaded != static_cast<size_t>(-1) && count > loaded) {
        swprintf_s(title, l10n::Get(l10n::StringId::SearchResultsPartialFormat).c_str(),
                   shown.c_str(), count, loaded);
    } else {
        swprintf_s(title, l10n::Get(l10n::StringId::SearchResultsFormat).c_str(),
                   shown.c_str(), count);
    }
    tab.virtual_title = title;
}

index::Query MakeSearchPageQuery(const app::Tab& tab, const std::wstring& rest,
                                        size_t offset) {
    const auto split = app::SplitSearchQueryText(rest);
    index::Query q;
    q.needle = app::ApplyContentSearchGuards(split.filename_needle, split);
    q.path_prefix = split.path_prefix;
    q.offset = offset;
    q.limit = index::kSearchUiPageSize;
    q.rank = tab.search_relevance;
    q.sort = index::ResultSort::Name;
    q.sort_desc = tab.sort_direction == ui::SortDirection::Desc;
    switch (tab.sort_column) {
    case ui::SortColumn::Size: q.sort = index::ResultSort::Size; break;
    case ui::SortColumn::Mtime: q.sort = index::ResultSort::Mtime; break;
    default: q.sort = index::ResultSort::Name; break;
    }
    if (tab.search_relevance) q.sort = index::ResultSort::Index;
    return q;
}

// #74: the local index never holds SMB paths, and the network index only
// answers for roots added in Settings whose crawl has finished. A name search
// scoped anywhere else on the network walks the folder live, like Explorer.
static app::LiveFolderSearchKind ClassifyLiveFolderSearchForApp(
    const AppState& s, const index::Query& query, const std::vector<index::NetworkRootInfo>& roots) {
    std::vector<index::VolumeInfo> volumes;
    std::vector<std::wstring> excluded;
    const bool scope_known = s.index.GetScope(volumes, excluded);
    return app::ClassifyLiveFolderSearch(
        s.index.Ready(), scope_known, volumes, excluded, roots,
        query.path_prefix, s.isolatedTest);
}

static void PostLiveNetworkProgress(HWND hwnd, const std::shared_ptr<LiveNetworkSearch>& live) {
    auto* holder = new std::shared_ptr<LiveNetworkSearch>(live);
    if (!PostMessageW(hwnd, WM_NETWORK_LIVE_SEARCH, 0, reinterpret_cast<LPARAM>(holder)))
        delete holder;
}

void DropLiveNetworkSearch(AppState& s, uint64_t session_id) {
    if (const auto live = s.liveNetworkSearches.Find(session_id))
        s.pendingIndexSearches.erase(live->latest_id.load());
    s.liveNetworkSearches.Drop(session_id);
}

static void StartLiveNetworkSearch(AppState& s, const index::Query& query, uint32_t id) {
    const std::wstring key = query.needle + L'\n' + query.path_prefix +
                             (query.folders_only ? L"\n1" : L"\n0") + L'\n' +
                             std::to_wstring(static_cast<uint32_t>(query.sort)) +
                             (query.sort_desc ? L"d" : L"a") + (query.rank ? L"r" : L"n");
    if (auto live = s.liveNetworkSearches.Find(query.session_id); live && index::CanReuseLiveNetworkWalk(live->query, query)) {
        // Same query and ordering (next page): answer from the walk so far; a
        // running walk keeps posting progress for the newest request.
        live->latest_id = id;
        PostLiveNetworkProgress(ServiceWindow(s), live);
        return;
    }
    DropLiveNetworkSearch(s, query.session_id);
    auto live = std::make_shared<LiveNetworkSearch>();
    live->query = query;
    live->session_id = query.session_id;
    live->key = key;
    live->folder = query.path_prefix;
    live->latest_id = id;
    s.liveNetworkSearches.Set(live);
    // To the host (M6f): the tab may move to another window, and the window
    // that started the walk may close; SearchResultWindow finds the tab.
    std::thread([hwnd = ServiceWindow(s), live, query] {
        index::LiveNetworkWalk(live->query, live->matches, live->mutex,
            [&live] { return live->cancel.load(); },
            [&] { PostLiveNetworkProgress(hwnd, live); });
        {
            std::lock_guard<std::mutex> lock(live->mutex);
            live->matches.finished = true;
            if (live->cancel.load()) live->matches.error = ERROR_CANCELLED;
        }
        if (!live->cancel.load()) PostLiveNetworkProgress(hwnd, live);
    }).detach();
}

void AcceptLiveNetworkProgress(AppState& s, const std::shared_ptr<LiveNetworkSearch>& live) {
    if (!s.liveNetworkSearches.Owns(live)) return;
    const uint32_t id = live->latest_id.load();
    const auto found = s.pendingIndexSearches.find(id);
    if (found == s.pendingIndexSearches.end() || found->second.network_ready ||
        found->second.query.session_id != live->session_id) return;
    const index::Query& asked = found->second.query;
    index::Query provider = asked;
    provider.offset = 0;
    provider.limit = (std::min)(index::kSearchPageCap,
        asked.offset > index::kSearchPageCap - (std::min)(asked.limit, index::kSearchPageCap)
            ? index::kSearchPageCap : asked.offset + asked.limit);
    index::SearchResult result;
    bool complete = false;
    {
        std::lock_guard<std::mutex> lock(live->mutex);
        result = index::SelectLiveNetworkHits(provider, live->matches);
        complete = live->matches.finished;
    }
    AcceptIndexProviderResult(s, id, std::move(result), true, complete);
}

static void ApplyLiveNetworkBanner(AppState& s, uint32_t id, const std::wstring& root,
                                   app::LiveFolderSearchKind kind, bool done, DWORD error) {
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->filename_live_generation != id) return;
        if (error) {
            tab->banner_title = l10n::Get(l10n::StringId::SearchIncomplete);
            wchar_t text[128]{};
            swprintf_s(text, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), error);
            tab->banner_message = text;
            tab->network_live_root.clear();
        } else if (kind == app::LiveFolderSearchKind::Local) {
            tab->banner_title = l10n::Get(l10n::StringId::LocalLiveTitle);
            tab->banner_message = l10n::Get(!done
                ? l10n::StringId::LocalLiveRunning
                : l10n::StringId::LocalLiveDone);
            tab->network_live_root.clear();
        } else {
            // Mapped drives normalize to their share; the button adds that share.
            auto share = index::mounted::Resolve(root);
            if (share.empty()) share = index::network_share::ResolveSharePath(root);
            const bool added = !share.empty() &&
                (tab->network_live_added_root == share ||
                 index::NetworkRootsCover(s.networkIndex.Roots(), share, false));
            const bool drive = share.empty() && !fs::IsUncPath(root);
            if (added) {
                tab->banner_title = l10n::Get(l10n::StringId::NetworkLiveAdded);
                tab->banner_message = l10n::Get(l10n::StringId::NetworkLiveAddedMessage);
                tab->network_live_root.clear();
            } else {
                tab->banner_title = l10n::Get(l10n::StringId::NetworkLiveTitle);
                tab->banner_message = l10n::Get(!done ? l10n::StringId::NetworkLiveRunning
                    : drive ? l10n::StringId::NetworkLiveDoneDrive : l10n::StringId::NetworkLiveDone);
                tab->network_live_root = share;
            }
        }
        InvalidateRect(s.hwnd, nullptr, FALSE);
    });
}

void AddLiveNetworkRoot(AppState& s, app::Tab& tab) {
    if (tab.network_live_root.empty()) return;
    std::wstring error;
    if (s.networkIndex.AddRoot(tab.network_live_root, &error)) {
        tab.network_live_added_root = tab.network_live_root;
        tab.network_live_root.clear();
        tab.banner_title = l10n::Get(l10n::StringId::NetworkLiveAdded);
        tab.banner_message = l10n::Get(l10n::StringId::NetworkLiveAddedMessage);
    } else {
        tab.banner_title = l10n::Get(l10n::StringId::NetworkLiveAddFailed);
        tab.banner_message = error.empty() ? tab.network_live_root : error;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void DeliverIndexSearchResult(AppState& s, uint32_t id, index::SearchResult&& result,
                              bool network_snapshot);

static void StartRecycleSearch(AppState& s, const index::Query& query, uint32_t id) {
    auto& pending = s.pendingIndexSearches.at(id);
    if (pending.recycle_cancel) *pending.recycle_cancel = true;
    pending.recycle_cancel = std::make_shared<std::atomic<bool>>(false);
    pending.recycle_ready = false;
    auto cancelled = pending.recycle_cancel;
    std::thread([hwnd = ServiceWindow(s), query, id, cancelled] {
        auto reply = std::make_unique<RecycleSearchReply>();
        reply->cancelled = cancelled;
        reply->result = app::SearchRecycleBin(query, [cancelled] { return cancelled->load(); });
        if (!cancelled->load() && PostMessageW(hwnd, WM_RECYCLE_SEARCH, id, reinterpret_cast<LPARAM>(reply.get()))) reply.release();
    }).detach();
}

void RefreshRecycleSearches(AppState& s) {
    for (auto& [id, pending] : s.pendingIndexSearches) {
        if (!pending.query.path_prefix.empty() && pending.query.path_prefix != app::MakeRecyclePath()) continue;
        StartRecycleSearch(s, pending.query, id);
    }
}

void DispatchIndexSearch(AppState& s, const index::Query& query, uint32_t id) {
    if (!s.appPrefs.search_enabled) {
        // Search off: no index client runs. Answer with an empty final result so
        // a palette, saved search or restored search tab does not wait forever.
        DeliverIndexSearchResult(s, id, index::SearchResult{}, false);
        return;
    }
    // Both providers return candidates from the beginning of their own ordering.
    // The UI then merges, globally sorts and applies the requested page offset.
    index::Query provider_query = query;
    if (!s.appPrefs.search_pinyin) provider_query.needle = L"nopinyin: " + provider_query.needle;
    provider_query.offset = 0;
    provider_query.limit = (std::min)(index::kSearchPageCap,
        query.offset > index::kSearchPageCap - (std::min)(query.limit, index::kSearchPageCap)
            ? index::kSearchPageCap : query.offset + query.limit);
    std::erase_if(s.pendingIndexSearches, [&](const auto& item) { if (item.second.query.session_id != query.session_id) return false; if (item.second.recycle_cancel) *item.second.recycle_cancel = true; return true; });
    AppState::PendingIndexSearch pending;
    pending.query = query;
    const auto roots = s.networkIndex.Roots();
    auto network_query = provider_query;
    network_query.path_prefix = app::NetworkProviderScope(query.path_prefix, roots);
    const auto live_kind = ClassifyLiveFolderSearchForApp(s, network_query, roots);
    const bool live_walk = live_kind != app::LiveFolderSearchKind::None;
    pending.live_walk_kind = live_kind;
    pending.network_snapshot = app::UsesNetworkSnapshot(roots, network_query, live_walk);
    pending.network_expected = live_walk || !roots.empty();
    pending.network_ready = !pending.network_expected;
    if (live_kind == app::LiveFolderSearchKind::Local) pending.local_ready = true;
    if (live_walk) pending.live_network_root = query.path_prefix;
    if (!s.appPrefs.search_pinyin) pending.query.needle = L"nopinyin: " + pending.query.needle;
    s.pendingIndexSearches.emplace(id, std::move(pending));
    StartRecycleSearch(s, provider_query, id);
    if (fs::IsRecycleViewPath(query.path_prefix)) {
        auto& recycle_only = s.pendingIndexSearches.at(id);
        recycle_only.local_ready = true;
        recycle_only.network_ready = true;
        recycle_only.network_expected = false;
        return;
    }
    if (live_kind != app::LiveFolderSearchKind::Local) {
        s.index.SearchAsync(provider_query, id);
    }
    if (live_walk) StartLiveNetworkSearch(s, provider_query, id);
    else {
        DropLiveNetworkSearch(s, query.session_id);
        s.networkIndex.SearchAsync(network_query, id);
    }
}

void RequestSearchPage(AppState& s, app::Tab& tab, const std::wstring& rest,
                              bool reset) {
    if (!tab.search_session_id) tab.search_session_id = ++s.nextIndexReq;
    const auto split = app::SplitSearchQueryText(rest);
    if (split.content.present() && (!reset || tab.search_content_empty)) {
        tab.loading = false;
        if (tab.search_content_empty) {
            tab.banner_title = l10n::Get(l10n::StringId::ContentIndexNoQuery);
            tab.banner_message.clear();
        }
        return;
    }
    if (split.content.present()) {
        // Only snapshots published for this query survive a replacement scan.
        // Virtual navigation can still carry the previous directory's snapshot.
        if (!tab.content_results) {
            tab.search_entries = std::make_shared<std::vector<fs::DirEntry>>();
            tab.search_snippets = std::make_shared<std::vector<std::wstring>>();
            const auto initial = app::PrepareContentSearchSnapshot(tab.snapshot,
                tab.snapshot_path, tab.current_path, tab.search_entries);
            tab.search_retaining_results = initial.retained;
            if (!initial.retained) tab.SetSnapshot(initial.snapshot);
        }
        StartIndexedContentSearch(s, tab, rest, tab.search_allow_scan);
        return;
    }
    const size_t offset = reset ? 0 : tab.search_next_offset;
    if (!reset && (tab.search_loading_more || offset >= tab.search_total ||
                   tab.search_awaiting_content || tab.search_content_active)) return;
    if (reset) {
        CancelContentSelection(s,tab);
    tab.content_results.reset();
    tab.content_selection_restore.reset();
    tab.content_count_final=false;
        tab.search_entries = std::make_shared<std::vector<fs::DirEntry>>();
        tab.search_snippets = std::make_shared<std::vector<std::wstring>>();
        if (!tab.snapshot || tab.snapshot->empty()) tab.search_total = 0;
        tab.search_next_offset = 0;
        tab.search_awaiting_content = split.content.present();
        tab.search_content_active = false;
        tab.SetSnapshot(tab.search_entries);
        tab.loading = true;
        tab.banner_title.clear();
        tab.banner_message.clear();
        tab.network_live_root.clear();
    } else {
        tab.search_loading_more = true;
    }
    const uint32_t id = ++s.nextIndexReq;
    tab.pending_generation = id;
    tab.filename_live_generation = id;
    tab.pending_search_offset = 0;
    if (s.appPrefs.search_pinyin && !s.index.PinyinReady() && index::QueryHasPinyin(index::ParseQuery(rest))) {
        tab.banner_title = l10n::Get(l10n::StringId::SearchPinyin);
        tab.banner_message = l10n::Get(l10n::StringId::PinyinPreparing);
    }
    auto query = MakeSearchPageQuery(tab, rest, 0);
    query.limit = (std::min)(index::kSearchPageCap, offset + query.limit);
    query.session_id = tab.search_session_id; query.subscribe = true;
    DispatchIndexSearch(s, query, id);
}

void ApplySearchHits(app::Tab& tab, const std::wstring& rest,
                            index::SearchResult&& result) {
    const auto identity = [](const fs::DirEntry& entry) -> std::wstring {
        return entry.recycle_path.empty() ? entry.full_path : entry.recycle_path;
    };
    // No request is pending for a live refresh (the index re-ran the
    // subscribed query); new pages and load-more set pending_generation.
    const bool live_refresh = tab.pending_generation == 0;
    const bool had_selection = tab.SelectedCount() > 0;
    std::vector<std::wstring> keep_paths;
    if (tab.SelectedCount() > 1) {
        for (int i : tab.SelectedIndices())
            if (i >= 0 && static_cast<size_t>(i) < tab.EntryCount())
                keep_paths.push_back(identity(tab.EntryAt(static_cast<size_t>(i))));
    }
    if (tab.selected_index >= 0 && static_cast<size_t>(tab.selected_index) < tab.EntryCount())
        tab.search_preserve_selection = identity(tab.EntryAt(static_cast<size_t>(tab.selected_index)));
    tab.search_retaining_results = false;
    const size_t offset = tab.pending_search_offset;
    if (!tab.search_entries || offset == 0) {
        tab.search_entries = std::make_shared<std::vector<fs::DirEntry>>();
    }
    auto& entries = *tab.search_entries;
    if (offset != entries.size()) {
        tab.search_loading_more = false;
        tab.pending_generation = 0;
        return;
    }
    entries.reserve(entries.size() + result.hits.size());
    for (auto& hit : result.hits) {
        fs::DirEntry e;
        e.full_path = std::move(hit.path);
        e.recycle_path = std::move(hit.recycle_path);
        e.name = std::move(hit.name);
        e.is_dir = hit.is_dir;
        e.size = hit.size;
        e.mtime.dwLowDateTime = static_cast<DWORD>(hit.mtime);
        e.mtime.dwHighDateTime = static_cast<DWORD>(hit.mtime >> 32);
        e.attrs = hit.is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        entries.push_back(std::move(e));
    }
    if (result.error) {
        tab.banner_title = l10n::Get(l10n::StringId::SearchIncomplete);
        wchar_t error[128]{};
        swprintf_s(error, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), result.error);
        tab.banner_message = error;
    } else if (tab.banner_title == l10n::Get(l10n::StringId::SearchIncomplete)) {
        tab.banner_title.clear(); tab.banner_message.clear();
    }
    tab.search_total = result.total;
    tab.search_next_offset = entries.size();
    if (tab.search_snippets && tab.search_snippets->size() < entries.size())
        tab.search_snippets->resize(entries.size());
    // Index pages arrive in relevance/sort order; grouping regroups them
    // stably. Inside-groups still puts folders first or last within each
    // date/name/location/tag group; whole-list keeps the original directory
    // group ahead of the field groups.
    if (const int group = tab.EffectiveGroup(); group != 0)
        app::StableGroupOrder(entries, tab.search_snippets ? tab.search_snippets.get() : nullptr,
                              app::GroupByFromInt(group), tab.sort_column, tab.sort_direction,
                              tab.EffectiveFolderSort(), app::DefaultFolderPlacementScope());
    if (tab.search_total > entries.size())
        SetQuerySearchTitle(tab, rest, tab.search_total, entries.size());
    else
        SetQuerySearchTitle(tab, rest, tab.search_total);
    tab.SetSnapshot(tab.search_entries);
    tab.loading = false;
    tab.search_loading_more = false;
    tab.pending_generation = 0;
    if (offset == 0 && tab.snapshot && tab.EntryCount() != 0 && !keep_paths.empty()) {
        const std::unordered_set<std::wstring> want(keep_paths.begin(), keep_paths.end());
        std::vector<int> keep;
        int focus = -1;
        for (size_t i = 0; i < tab.EntryCount(); ++i) {
            const auto& path = identity(tab.EntryAt(i));
            if (!want.contains(path)) continue;
            keep.push_back(static_cast<int>(i));
            if (path == tab.search_preserve_selection) focus = static_cast<int>(i);
        }
        if (!keep.empty()) {
            tab.SelectIndices(keep);
            if (focus >= 0 && tab.IsSelected(focus)) {
                tab.selected_index = focus;
                tab.selection_anchor = focus;
            }
            tab.search_preserve_selection.clear();
            return;
        }
    }
    if (live_refresh && !had_selection) {
        tab.search_preserve_selection.clear();
        return;
    }
    if (offset == 0 && tab.snapshot && tab.EntryCount() != 0) {
        int selected = 0;
        if (!tab.search_preserve_selection.empty()) {
            for (size_t i = 0; i < tab.EntryCount(); ++i)
                if (identity(tab.EntryAt(i)) == tab.search_preserve_selection) { selected = static_cast<int>(i); break; }
        }
        tab.SelectOnly(selected);
        tab.search_preserve_selection.clear();
    }
}

void RequestSavedSearch(AppState& s, app::Tab& tab, size_t saved_index) {
    if (tab.banner_title == l10n::Get(l10n::StringId::ContentSizeLimitTitle)) {
        tab.banner_title.clear();
        tab.banner_message.clear();
    }
    tab.search_content_stopped = false;
    tab.content_subscription_error = ERROR_SUCCESS;
    tab.content_subscription_failure = index::ContentSubscriptionFailure::None;
    tab.content_scan_error = ERROR_SUCCESS;
    if(!tab.search_session_id) tab.search_session_id=++s.nextIndexReq;
    const auto& saved = s.savedSearches.items();
    if (saved_index >= saved.size()) {
        tab.virtual_title = l10n::Get(l10n::StringId::SavedSearchUnavailable);
        tab.banner_title = l10n::Get(l10n::StringId::CannotOpenSavedSearch);
        tab.banner_message = l10n::Get(l10n::StringId::SavedSearchRemoved);
        tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
        return;
    }
    const app::SavedSearch& search = saved[saved_index];
    CancelContentSelection(s,tab);
    tab.content_results.reset();
    tab.content_selection_restore.reset();
    tab.content_count_final=false;
    tab.virtual_title = search.name + L"…";
    tab.view_mode = ui::ViewMode::Details;
    tab.search_entries = std::make_shared<std::vector<fs::DirEntry>>();
    tab.search_total = 0;
    tab.SetSnapshot(tab.search_entries);
    tab.loading = true;
    const uint64_t generation = ++s.nextIndexReq;
    tab.pending_generation = generation;
    if (search.mode == app::SavedSearchMode::Name) {
        index::Query query = MakeSearchPageQuery(tab, search.query, 0);
        query.session_id=tab.search_session_id;query.subscribe=true;tab.filename_live_generation=generation;
        query.path_prefix = search.root;
        DispatchIndexSearch(s, query, static_cast<uint32_t>(generation));
        return;
    }
    tab.search_snippets = std::make_shared<std::vector<std::wstring>>();
    tab.search_content_active = search.mode == app::SavedSearchMode::Content;
    tab.content_scanned_files=0; tab.content_total_files=0;
    index::ContentSearchRequest request;
    request.generation = generation;
    request.session_id=tab.search_session_id;
    request.mode = search.mode == app::SavedSearchMode::Duplicates
        ? index::ContentSearchMode::Duplicates : index::ContentSearchMode::Content;
    ConfigureContentSort(tab,request);
    request.paged_results = search.mode == app::SavedSearchMode::Content;
    request.task_scan = search.mode == app::SavedSearchMode::Content;
    if(search.mode == app::SavedSearchMode::Duplicates) request.maximum_hits = 10000;
    request.root = search.root;
    request.needle = search.query;
    request.indexed = search.mode == app::SavedSearchMode::Content;
    if (request.indexed && !search.root.empty()) {
        const auto config = s.contentSearch.GetConfig();
        const auto scope = app::NormalizeLiveScopeKey(search.root);
        const bool overlaps = std::any_of(config.roots.begin(), config.roots.end(), [&](const auto& root) {
            const auto path = app::NormalizeLiveScopeKey(root.path);
            return app::LiveScopePathUnder(scope, path) || app::LiveScopePathUnder(path, scope);
        });
        if (!overlaps) {
            std::vector<index::VolumeInfo> volumes;
            std::vector<std::wstring> excluded;
            const bool scope_known = s.index.GetScope(volumes, excluded);
            request.allow_uncovered_root = app::ShouldAllowUncoveredContentScope(
                s.index.Ready(), scope_known, volumes, excluded, search.root, s.isolatedTest);
        }
    }
    request.subscribe=request.indexed;tab.search_live_generation=request.subscribe ? generation : 0;
    request.recursive = search.recursive;
    s.contentSearch.SearchAsync(std::move(request));
}

void AppendContentHits(app::Tab& tab, std::vector<index::ContentHit> hits) {
    if (!tab.search_entries)
        tab.search_entries = std::make_shared<std::vector<fs::DirEntry>>();
    if (!tab.search_snippets)
        tab.search_snippets = std::make_shared<std::vector<std::wstring>>();
    auto& entries = *tab.search_entries;
    auto& snippets = *tab.search_snippets;
    entries.reserve(entries.size() + hits.size());
    snippets.reserve(snippets.size() + hits.size());
    for (auto& hit : hits) {
        fs::DirEntry entry;
        entry.full_path = std::move(hit.path);
        entry.name = std::move(hit.name);
        entry.size = hit.size;
        entry.mtime.dwLowDateTime = static_cast<DWORD>(hit.modified);
        entry.mtime.dwHighDateTime = static_cast<DWORD>(hit.modified >> 32);
        entry.attrs = FILE_ATTRIBUTE_NORMAL;
        std::wstring snippet = hit.snippet;
        if (hit.line) {
            snippet = L"L" + std::to_wstring(hit.line);
            if (!hit.snippet.empty()) snippet += L"  " + hit.snippet;
        }
        entries.push_back(std::move(entry));
        snippets.push_back(std::move(snippet));
    }
    tab.search_total = entries.size();
    tab.search_next_offset = entries.size();
    tab.SetSnapshot(tab.search_entries);
}

void ApplyContentSearchUpdate(AppState& s, index::ContentSearchUpdate update) {
    if (!update.progress.generation) return;
    app::Tab* target = nullptr;
    size_t saved_index = 0;
    std::wstring search_kind;
    ForEachPane(s, [&](app::Pane& pane) {
        if (target) return;
        app::Tab* tab = pane.ActiveTab();
        if (!tab || (tab->pending_generation != update.progress.generation &&
            tab->search_live_generation != update.progress.generation)) return;
        std::wstring kind, rest;
        if (!app::ParsePulsePath(tab->current_path, &kind, &rest)) return;
        if (kind != L"saved-search" && kind != L"search") return;
        if (kind == L"saved-search") {
            wchar_t* end = nullptr;
            const unsigned long long parsed = wcstoull(rest.c_str(), &end, 10);
            if (!end || *end != L'\0') return;
            saved_index = static_cast<size_t>(parsed);
        }
        target = tab;
        search_kind = kind;
    });
    if (!target) return;
    if (search_kind == L"saved-search" && saved_index >= s.savedSearches.items().size()) return;
    if (update.progress.subscription_error) {
        target->content_subscription_error = update.progress.subscription_error;
        target->content_subscription_failure = update.progress.subscription_failure;
        target->search_live_generation = 0;
        target->pending_generation = 0;
        target->search_content_active = false;
        target->loading = false;
        const auto scan_message = (target->content_scan_error || target->banner_title == l10n::Get(l10n::StringId::ContentSizeLimitTitle)) ? target->banner_title + L" · " + target->banner_message : std::wstring{};
        target->banner_title = l10n::Get(l10n::StringId::ContentUpdatesPaused);
        target->banner_message = l10n::Get(l10n::StringId::ContentUpdatesPausedDesc);
        if (!scan_message.empty()) target->banner_message += L" · " + scan_message;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    if (!update.progress.delta) {
        target->content_scanned_files=update.progress.scanned_files;
        target->content_total_files=update.progress.total_files;
        if (update.progress.done) target->content_scan_error = update.progress.error;
    }
    if(update.results) {
        const bool fresh=target->content_results!=update.results;
        if (fresh && target->content_results && target->selected_index >= 0 &&
            static_cast<size_t>(target->selected_index) < target->EntryCount())
            target->search_preserve_selection = target->EntryAt(static_cast<size_t>(target->selected_index)).full_path;
        target->content_results=update.results;
        if(!update.progress.delta)
            target->content_count_final=update.progress.done && update.progress.error==ERROR_SUCCESS && !update.progress.truncated && !update.progress.skipped_oversize_files;
        target->search_total=update.results->Count();
        target->search_retaining_results=false;
        target->loading=!update.progress.done && target->search_total==0;
        target->file_count=target->search_total;
        if(fresh) {
            if(target->content_sort_override) {
                index::ContentSearchRequest order;
                ConfigureContentSort(*target,order);
                target->content_results->SetSort(order.sort,order.sort_desc);
            }
            target->ClearSelection(); target->content_filter.clear(); target->content_selection_restore.reset();
            target->search_entries.reset(); target->search_snippets.reset();
            target->SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
        }
        if(fresh) target->content_revision=UINT64_MAX;
    } else if (!target->content_results && (!update.hits.empty() ||
               (update.progress.done && !update.progress.error && !update.progress.truncated))) {
        AppendContentHits(*target, std::move(update.hits));
        // These rows belong to the current request, so they are usable even
        // while later batches are still arriving.
        target->search_retaining_results = false;
        target->loading = false;
    }
    if (!target->content_results && !target->search_retaining_results && !target->search_preserve_selection.empty() && target->snapshot) {
        for (size_t i = 0; i < target->EntryCount(); ++i) {
            if (target->EntryAt(i).full_path == target->search_preserve_selection) {
                target->SelectOnly(static_cast<int>(i));
                target->search_preserve_selection.clear();
                break;
            }
        }
        if (update.progress.done) target->search_preserve_selection.clear();
    }
    wchar_t item_count[64]{};
    swprintf_s(item_count, l10n::Get(l10n::StringId::ItemsCountFormat).c_str(),
               static_cast<int>(target->search_total));
    std::wstring rest;
    app::ParsePulsePath(target->current_path, nullptr, &rest);
    if (!update.progress.done && target->search_total == 0) {
        const auto needle = search_kind == L"saved-search"
            ? s.savedSearches.items()[saved_index].name : app::SearchDisplayNeedle(rest);
        wchar_t title[512]{};
        swprintf_s(title, l10n::Get(l10n::StringId::ContentFoundFormat).c_str(), needle.c_str(), target->search_total);
        target->virtual_title = title;
    } else if (search_kind == L"saved-search") {
        target->virtual_title = s.savedSearches.items()[saved_index].name + L" · " + item_count;
    } else {
        SetQuerySearchTitle(*target, rest, target->search_total);
    }
    if (!update.progress.done) {
        wchar_t scanned[96]{};
        swprintf_s(scanned, l10n::Get(l10n::StringId::ScannedFilesFormat).c_str(),
                   static_cast<unsigned long long>(update.progress.scanned_files));
        target->virtual_title += scanned;
    } else {
        target->loading = false;
        target->search_retaining_results = false;
        target->search_content_active = false;
        target->pending_generation = 0;
        if (!update.progress.delta && !update.progress.error &&
            (target->banner_title == l10n::Get(l10n::StringId::SearchIncomplete) ||
             target->banner_title == l10n::Get(l10n::StringId::ContentSizeLimitTitle))) {
            target->banner_title.clear();target->banner_message.clear();
        }
        if (target->banner_title == l10n::Get(l10n::StringId::ContentIndexScanRunning)) {
            target->banner_title.clear(); target->banner_message.clear();
        }
        if (update.progress.truncated) {
            target->banner_title = l10n::Get(l10n::StringId::ResultLimitTitle);
            target->banner_message = l10n::Get(l10n::StringId::ResultLimitMessage);
        } else if (ContentPackBanner(update.progress.error, target->banner_title, target->banner_message)) {
            // Missing content pack: say so instead of an error code.
        } else if (update.progress.error != ERROR_SUCCESS &&
                   update.progress.error != ERROR_CANCELLED) {
            target->banner_title = l10n::Get(l10n::StringId::SearchIncomplete);
            wchar_t error[64]{};
            swprintf_s(error, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(),
                       update.progress.error);
            target->banner_message = error;
        }
        if (!update.progress.delta && update.progress.skipped_oversize_files &&
            update.progress.error != ERROR_CANCELLED) {
            auto notice = app::ContentSizeLimitNotice(update.progress.skipped_oversize_files);
            if (target->banner_title.empty()) {
                target->banner_title = l10n::Get(l10n::StringId::ContentSizeLimitTitle);
                target->banner_message = std::move(notice);
            } else {
                if (!target->banner_message.empty()) target->banner_message += L" · ";
                target->banner_message += notice;
            }
        }
        // A live delta is a refresh, not a new result list: never invent a
        // selection (and never pre-empt a pending path restore).
        if (!update.progress.delta && target->EntryCount() && target->selected_index < 0 &&
            target->search_preserve_selection.empty() && !target->content_selection_restore)
            target->SelectOnly(0);
    }
    if(target->content_results) RefreshContentResults(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void DeliverIndexSearchResult(AppState& s, uint32_t id,
                                      index::SearchResult&& result, bool network_snapshot) {
    if (extensions::native::SearchAdapterHostDeliver(id, std::move(result))) return;
    if (id != 0 && id == s.advancedCountId) {
        s.advancedCountId = 0;
        if (IsWindow(s.advancedCountHwnd))
            PostMessageW(s.advancedCountHwnd, ui::kAdvancedSearchCountMessage,
                         static_cast<WPARAM>(result.total), 0);
        return;
    }
    if (id == s.paletteSearchId) {
        s.paletteHits = std::move(result.hits);
        s.paletteTotal = result.total;
        s.paletteSearching = false;
        if (s.menu && s.menu->IsOpen()) s.menu->RequestFilterRefresh();
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    bool applied = false;
    ForEachPane(s, [&](app::Pane& pane) {
        if (applied) return;
        app::Tab* tab = pane.ActiveTab();
        if (!tab || (tab->pending_generation != id && tab->filename_live_generation != id)) return;
        std::wstring kind, rest;
        app::ParsePulsePath(tab->current_path, &kind, &rest);
        if (kind == L"search") {
            ApplySearchHits(*tab, rest, std::move(result));
        } else if (kind == L"saved-search") {
            wchar_t* end = nullptr;
            const unsigned long long index = wcstoull(rest.c_str(), &end, 10);
            if (!end || *end != L'\0' || index >= s.savedSearches.items().size()) return;
            ApplySearchHits(*tab, s.savedSearches.items()[static_cast<size_t>(index)].name,
                            std::move(result));
        } else {
            return;
        }
        if (network_snapshot && tab->banner_title.empty())
            tab->banner_message = l10n::Get(l10n::StringId::NetworkSearchSnapshot);
        applied = true;
        InvalidateRect(s.hwnd, nullptr, FALSE);
    });
}

// Both match what DeliverIndexSearchResult / ApplyContentSearchUpdate accept:
// index request ids and content generations are separate counters.
AppState& SearchResultWindow(AppState& s, uint32_t id) {
    if (id == 0) return s;
    return app::FindWindowSharingCore(s, [id](AppState& window) {
        if (window.advancedCountId == id || window.paletteSearchId == id) return true;
        bool waiting = false;
        ForEachPane(window, [&](app::Pane& pane) {
            const app::Tab* tab = pane.ActiveTab();
            waiting = waiting || (tab && (tab->pending_generation == id || tab->filename_live_generation == id));
        });
        return waiting;
    });
}

AppState& ContentSearchWindow(AppState& s, uint64_t generation) {
    if (generation == 0) return s;
    return app::FindWindowSharingCore(s, [generation](AppState& window) {
        bool waiting = false;
        ForEachPane(window, [&](app::Pane& pane) {
            const app::Tab* tab = pane.ActiveTab();
            std::wstring kind;
            waiting = waiting || (tab && (tab->pending_generation == generation ||
                tab->search_live_generation == generation) &&
                app::ParsePulsePath(tab->current_path, &kind, nullptr) &&
                (kind == L"search" || kind == L"saved-search"));
        });
        return waiting;
    });
}

void AcceptIndexProviderResult(AppState& s, uint32_t id,
                                      index::SearchResult&& result, bool network,
                                      bool network_final) {
    auto found = s.pendingIndexSearches.find(id);
    if (found == s.pendingIndexSearches.end()) return;
    auto& pending = found->second;
    if (!app::CountsProviderError(network, pending.network_expected)) {
        // No network root and no live walk: an agent that is starting or
        // unreachable has nothing to contribute and must not mark the local
        // results incomplete (1236). Its hits, if any, still merge.
        result.error = ERROR_SUCCESS;
    }
    if (network) {
        pending.network = std::move(result);
        pending.network_ready = network_final;
    } else {
        pending.local = std::move(result);
        pending.local_ready = true;
    }
    if (!pending.local_ready) return;
    auto candidates = pending.local;
    candidates.hits.insert(candidates.hits.end(), pending.recycle.hits.begin(), pending.recycle.hits.end());
    candidates.total += pending.recycle.total;
    if (!candidates.error) candidates.error = pending.recycle.error;
    index::SearchResult merged = index::MergeSearchResults(pending.query, candidates, pending.network);
    const std::wstring live_root = pending.live_network_root;
    const auto live_kind = pending.live_walk_kind;
    const bool network_done = pending.network_ready;
    const DWORD live_error = pending.network.error;
    const bool network_snapshot = pending.network_snapshot;
    if (!pending.query.subscribe && pending.network_ready && pending.recycle_ready) s.pendingIndexSearches.erase(found);
    DeliverIndexSearchResult(s, id, std::move(merged), network_snapshot);
    if (!live_root.empty()) ApplyLiveNetworkBanner(s, id, live_root, live_kind, network_done, live_error);
}

void MaybePrefetchSearchPage(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if(tab && tab->content_results) { RefreshContentResults(s); return; }
    if (!tab || tab->search_content_stopped || tab->loading || tab->search_loading_more ||
        tab->search_next_offset >= tab->search_total ||
        tab->search_awaiting_content || tab->search_content_active) return;
    std::wstring kind, rest;
    if (!app::ParsePulsePath(tab->current_path, &kind, &rest) ||
        (kind != L"search" && kind != L"saved-search")) return;
    const D2D1_RECT_F list = ListRect(s);
    const float view_h = std::max(0.0f, list.bottom - list.top);
    const float max_scroll = MaxScrollForActivePane(s);
    const float scroll_y = std::max(tab->scroll_y, s.scrollTargetY);
    if (scroll_y + view_h * 2.0f < max_scroll) return;
    if (kind == L"saved-search") {
        wchar_t* end = nullptr;
        const auto saved_index = wcstoull(rest.c_str(), &end, 10);
        if (!end || *end || saved_index >= s.savedSearches.items().size()) return;
        const auto& saved = s.savedSearches.items()[static_cast<size_t>(saved_index)];
        if (saved.mode != app::SavedSearchMode::Name) return;
        auto query = MakeSearchPageQuery(*tab, saved.query, 0);
        query.path_prefix = saved.root;
        query.limit = (std::min)(index::kSearchPageCap, tab->search_next_offset + index::kSearchUiPageSize);
        if (query.limit <= tab->search_next_offset) return;
        query.session_id = tab->search_session_id; query.subscribe = true;
        const auto id = ++s.nextIndexReq;
        tab->pending_generation = id; tab->filename_live_generation = id;
        tab->pending_search_offset = 0; tab->search_loading_more = true;
        DispatchIndexSearch(s, query, id);
    } else RequestSearchPage(s, *tab, rest, false);
}

// Every result of a name search at once (the assistant selects among all of
// them, P4d): one request for what scrolling has not loaded yet.
bool RequestAllSearchResults(AppState& s, app::Tab& tab) {
    if (tab.content_results || tab.search_content_stopped || tab.search_awaiting_content ||
        tab.search_content_active) return false;
    if (tab.loading || tab.search_loading_more || tab.pending_generation) return true;
    const size_t want = (std::min)(index::kSearchPageCap, tab.search_total);
    if (tab.search_next_offset >= want) return false;
    std::wstring kind, rest;
    if (!app::ParsePulsePath(tab.current_path, &kind, &rest)) return false;
    index::Query query;
    if (kind == L"saved-search") {
        wchar_t* end = nullptr;
        const auto saved_index = wcstoull(rest.c_str(), &end, 10);
        if (!end || *end || saved_index >= s.savedSearches.items().size()) return false;
        const auto& saved = s.savedSearches.items()[static_cast<size_t>(saved_index)];
        if (saved.mode != app::SavedSearchMode::Name) return false;
        query = MakeSearchPageQuery(tab, saved.query, 0);
        query.path_prefix = saved.root;
    } else if (kind == L"search") {
        query = MakeSearchPageQuery(tab, rest, 0);
    } else {
        return false;
    }
    query.limit = want;
    query.session_id = tab.search_session_id; query.subscribe = true;
    const auto id = ++s.nextIndexReq;
    tab.pending_generation = id; tab.filename_live_generation = id;
    tab.pending_search_offset = 0; tab.search_loading_more = true;
    DispatchIndexSearch(s, query, id);
    return true;
}

void CancelActiveContentSearch(AppState& s, app::Tab& tab) {
    s.addressLiveDue = 0;
    if (tab.search_session_id) s.contentSearch.Cancel(tab.search_session_id);
    tab.search_live_generation = 0;
    tab.filename_live_generation = 0;
    if(tab.search_content_active) tab.content_count_final=false;
    tab.search_content_active = false;
    tab.search_awaiting_content = false;
    tab.loading = false;
    tab.pending_generation = 0;
    MarkContentSearchStopped(tab);
    std::wstring kind, rest;
    if (app::ParsePulsePath(tab.current_path, &kind, &rest) && kind == L"search")
        SetQuerySearchTitle(tab, rest, tab.search_total);
    if(tab.content_results) {tab.content_revision=UINT64_MAX;RefreshContentResults(s);}
}

void CancelUnsharedDirectoryRequest(AppState& s, app::Tab& tab) {
    const uint64_t generation = tab.pending_generation;
    if (!generation) return;
    if (fs::IsVirtualPath(tab.current_path)) {
        std::wstring kind;
        app::ParsePulsePath(tab.current_path, &kind, nullptr);
        // Search and other virtual providers own separate generation spaces.
        // Only these views dispatch independent WorkerPool::LoadPaths jobs.
        if (app::IsTagViewKind(kind) || kind == L"starred" || kind == L"recent" || fs::IsDevicePath(tab.current_path))
            s.worker.CancelGeneration(generation);
        return;
    }
    bool shared = false;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            const auto& other = pane.view;
            if (&other != &tab && !fs::IsVirtualPath(other.current_path) &&
                other.pending_generation == generation) shared = true;
            for (const auto& column : other.column_strip.ancestors)
                if (column.generation == generation) shared = true;
            if (other.column_strip.child.generation == generation) shared = true;
        });
    });
    if (!shared) s.worker.CancelGeneration(generation);
}

// 细分 for a tag view: the six tags that narrow the results most usefully,
// and the folders holding most of them.
static void FillTagViewRefinements(AppState& s, const app::TagQuery& query,
                                   const std::vector<std::wstring>& paths, app::Tab& tab) {
    tab.tag_refine = app::TagQueryRefinements(s.places, query, paths, 6);
    tab.tag_locations = query.in.empty() ? app::TagQueryLocations(paths, 3)
                                         : std::vector<std::pair<std::wstring, int>>{};
}

// Phones: what a pulse:device: location is called (tab, window title). The
// device name for its root, and for the storage of a one-storage phone,
// which stands in for the device; otherwise the last segment.
static std::wstring DeviceViewTitle(const std::wstring& path) {
    const auto where = fs::ParseDevicePath(path);
    if (!where) return path;
    std::wstring name;
    bool skips = false;
    if (!app::DeviceRegistry::Instance().Describe(where->device, &name, &skips) || name.empty())
        name = l10n::Get(l10n::StringId::DeviceKindPhone).c_str();
    if (!where->parts.empty()) return where->parts.back();
    if (where->IsStorageRoot() && !skips) return where->storage;
    return name;
}

// Where Up goes from a phone folder: the parent folder, the device (several
// storages) or This PC (the device root, or a one-storage phone's storage).
static std::wstring DeviceUpTarget(const std::wstring& path) {
    auto where = fs::ParseDevicePath(path);
    if (!where || where->IsDeviceRoot()) return L"";
    if (!where->parts.empty()) {
        where->parts.pop_back();
        return fs::FormatDevicePath(*where);
    }
    bool skips = false;
    app::DeviceRegistry::Instance().Describe(where->device, nullptr, &skips);
    if (skips) return L"";
    where->storage.clear();
    return fs::FormatDevicePath(*where);
}

static std::wstring VfsViewTitle(const pulse::extensions::vfs::ParsedVfsPath& parsed) {
    if (!parsed.segments.empty()) return parsed.segments.back();
    pulse::extensions::vfs::VfsMountInfo info;
    if (pulse::extensions::vfs::VfsRegistry::Instance().DescribeMount(
            parsed.package_id, parsed.mount_id, info) &&
        !info.display_name.empty()) {
        return info.display_name;
    }
    std::wstring wide_mount;
    if (pulse::extensions::vfs::Utf8ToWideStrict(parsed.mount_id, wide_mount) && !wide_mount.empty()) {
        return wide_mount;
    }
    return L"VFS";
}

static std::wstring SanitizeVfsTempLeaf(std::wstring_view name) {
    std::wstring out;
    out.reserve(name.size());
    for (const wchar_t ch : name) {
        if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    if (out.empty() || out == L"." || out == L"..") return L"item";
    return out;
}

static void OpenVfsFileAsync(AppState& s, const std::wstring& vfs_path, const std::wstring& leaf_name) {
    static std::atomic<uint64_t> next_vfs_temp_seq{1};
    const uint64_t seq = next_vfs_temp_seq.fetch_add(1, std::memory_order_relaxed);
    const HWND owner_hwnd = s.hwnd;
    ops::OpsManager* ops = &s.ops;
    const std::wstring safe_leaf = SanitizeVfsTempLeaf(leaf_name);

    s.worker.EnqueueIo([owner_hwnd, ops, vfs_path, safe_leaf, seq] {
        wchar_t temp_buf[MAX_PATH + 2]{};
        const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
        if (n == 0 || n >= std::size(temp_buf)) return;
        std::filesystem::path dir(std::wstring_view(temp_buf, n));
        dir /= L"Pulse";
        dir /= L"vfs_cache";
        dir /= std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(seq);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) return;
        const std::wstring dest = (dir / safe_leaf).wstring();
        const PulseStatus st = pulse::extensions::vfs::VfsRegistry::Instance().ExtractFile(
            vfs_path,
            dest,
            [owner_hwnd]() noexcept { return IsWindow(owner_hwnd) == FALSE; });
        if (st == PULSE_OK && IsWindow(owner_hwnd)) {
            // Saved in the app that opens it: written back into the archive
            // (7z / zip / tar; a read-only archive is not watched).
            VfsWatchOpenedFile(owner_hwnd, vfs_path, dest);
            ops->OpenWith(dest, false);
        }
    });
}

static bool IsDeviceBannerTitle(const std::wstring& title) {
    using I = l10n::StringId;
    return !title.empty() && (title == l10n::Get(I::DeviceDisconnectedTitle) ||
                              title == l10n::Get(I::DeviceWaitingTitle) ||
                              title == l10n::Get(I::DeviceNoResponseTitle) ||
                              title == l10n::Get(I::CannotOpen));
}

void RefreshDeviceViews(AppState& s) {
    // After the phone list changed: views of a phone that came, went or was
    // unlocked load again (a waiting banner turns into the folder, an open
    // folder into 手机未连接); a device root shows the current storages.
    UpdateDeviceFolderWatch(s); // drop a registration whose connection invalidated its Shell IDs
    auto& registry = app::DeviceRegistry::Instance();
    const auto devices = registry.Devices();
    std::vector<std::wstring> paths;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!IsDeviceTab(tab)) return;
        const auto where = fs::ParseDevicePath(tab->current_path);
        if (!where) return;
        const bool present = std::any_of(devices.begin(), devices.end(), [&](const fs::DeviceInfo& d) {
            return d.key == where->device && !d.locked;
        });
        const bool waiting = IsDeviceBannerTitle(tab->banner_title);
        // A topology change can invalidate the Shell ID without changing the
        // readable path. Relist it to obtain a fresh ID, including pending tabs.
        if (!where->IsDeviceRoot() && !waiting && present &&
            !registry.FolderShellId(tab->current_path).empty()) return;
        if (std::find(paths.begin(), paths.end(), tab->current_path) == paths.end())
            paths.push_back(tab->current_path);
    });
    for (const auto& path : paths) RefreshPath(s, path, RefreshReason::ShellNotification);
}

void LoadVirtualView(AppState& s, app::Tab& tab, const std::wstring& path, PathLoadReason reason) {
    if (path.starts_with(app::kWorkspacePathPrefix)) {
        StartLoadingPath(s, tab, app::ResolveWorkspaceFolderPath(path, s.places.workspaces), reason);
        return;
    }
    app::media::Cancel(&tab);
    tab.media_snapshot.reset();
    tab.media_state.reset();
    tab.media_resort_revision = 0;
    CancelUnsharedDirectoryRequest(s, tab);
    if (tab.explorer_handoff) ExplorerTakeoverProbeNavigation(s, &tab, "navigation-reset");
    tab.explorer_handoff.reset();
    if (_wcsicmp(tab.current_path.c_str(), path.c_str()) != 0)
        tab.create_rename_intents.clear();
    tab.current_path = path;
    tab.loading = false;
    tab.pending_generation = 0;
    tab.virtual_title.clear();
    tab.virtual_type_column.clear();
    tab.tag_refine.clear();
    tab.tag_locations.clear();
    SyncVisibleWatches(s);

    std::wstring kind, rest;
    app::ParsePulsePath(path, &kind, &rest);
    if (kind == L"changes") {
        LoadChangeView(s, tab, rest);
        return;
    }
    if (kind == L"ai-list") {
        // The assistant's 查看 on a cleanup category: its files with their
        // reasons; the ones still checked on the card open selected.
        std::wstring title;
        std::vector<app::ai::AiListRow> rows;
        auto entries = std::make_shared<std::vector<fs::DirEntry>>();
        std::vector<int> picked;
        bool grouped = false;
        if (app::ai::GetAiList(static_cast<uint32_t>(wcstoul(rest.c_str(), nullptr, 10)), title, rows)) {
            for (const auto& row : rows) {
                // Moved to the Recycle Bin (or elsewhere) since the scan.
                if (GetFileAttributesW(row.path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                fs::DirEntry e;
                e.full_path = row.path;
                const auto slash = row.path.find_last_of(L"\\/");
                e.name = row.path.substr(slash == std::wstring::npos ? 0 : slash + 1);
                e.size = row.dir ? 0 : row.bytes;
                e.mtime = row.mtime;
                e.is_dir = row.dir;
                e.attrs = row.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                e.change_type_text = row.reason;
                if (row.group) {
                    // Duplicates: one header per group (GroupBy::AiDup).
                    e.net_group = row.group;
                    e.change_old_path = row.group_label;
                    grouped = true;
                }
                if (row.on) picked.push_back(static_cast<int>(entries->size()));
                entries->push_back(std::move(e));
            }
        }
        tab.virtual_title = title.empty() ? l10n::Get(l10n::StringId::AiClListTitle) : title;
        tab.virtual_type_column = app::ai::AiListColumn(static_cast<uint32_t>(wcstoul(rest.c_str(), nullptr, 10)));
        tab.view_mode = ui::ViewMode::Details;
        tab.group_by = grouped ? static_cast<int>(app::GroupBy::AiDup) : 0;
        tab.ClearSelection();
        tab.SetSnapshot(entries);
        tab.scroll_y = 0;
        if (!picked.empty()) tab.SelectIndices(picked);
        return;
    }
    if (kind == L"networks") {
        RequestNetworkLocations(s);
        RequestLanDiscovery(s, false);  // reuses a recent answer for this network
        FillNetworkLocationsView(s, tab);
        return;
    }
    if (kind == L"tag") {
        const app::TagId tag_id = s.places.ResolveTagRef(rest);
        const int ti = s.places.FindTagIndex(tag_id);
        if (ti >= 0 && ti < static_cast<int>(s.places.tags.size())) {
            const auto& tag = s.places.tags[static_cast<size_t>(ti)];
            tab.current_path = app::MakeTagPath(tag.id);
            tab.virtual_title = tag.name;
            tab.loading = true;
            tab.SetSnapshot(nullptr);
            app::TagQuery query;
            query.all.push_back(tag.id);
            FillTagViewRefinements(s, query, tag.paths, tab);
            tab.pending_generation = s.worker.LoadPaths(
                tab.current_path, tag.paths, tab.sort_column, tab.sort_direction, false, {}, tab.EffectiveGroup(),
                tab.EffectiveFolderSort());
            return;
        }
        tab.virtual_title = l10n::Get(l10n::StringId::TagDeleted).c_str();
    } else if (kind == L"tags") {
        // The combined view: every term, a folder, or (empty) every tagged item.
        app::TagQuery query = app::ParseTagQuery(rest);
        app::PruneTagQuery(s.places, query);
        tab.current_path = app::MakeTagQueryPath(query);
        tab.virtual_title = app::TagQueryTitle(s.places, query);
        if (tab.virtual_title.empty()) tab.virtual_title = l10n::Get(l10n::StringId::TagViewAllTagged);
        tab.loading = true;
        tab.SetSnapshot(nullptr);
        std::vector<std::wstring> paths = app::TagQueryPaths(s.places, query);
        FillTagViewRefinements(s, query, paths, tab);
        tab.pending_generation = s.worker.LoadPaths(
            tab.current_path, std::move(paths), tab.sort_column, tab.sort_direction, false, {}, tab.EffectiveGroup(),
            tab.EffectiveFolderSort());
        return;
    } else if (kind == L"search") {
        wchar_t title[512]{};
        swprintf_s(title, l10n::Get(l10n::StringId::SearchLoadingFormat).c_str(),
                   rest.c_str());
        tab.virtual_title = title;
        tab.view_mode = ui::ViewMode::Details;
        if (reason == PathLoadReason::RestoreSession && app::SplitSearchQueryText(rest).content.present()) {
            tab.search_input_content = true;
            tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
            SetQuerySearchTitle(tab, rest, 0);
            MarkContentSearchStopped(tab);
            return;
        }
        RequestSearchPage(s, tab, rest, true);
        return;
    } else if (kind == L"saved-search") {
        wchar_t* end = nullptr;
        const unsigned long long index = wcstoull(rest.c_str(), &end, 10);
        if (end && *end == L'\0' && index < s.savedSearches.items().size() &&
            s.savedSearches.items()[static_cast<size_t>(index)].mode == app::SavedSearchMode::Tags) {
            // A smart view opens as its combined tag view.
            const std::wstring query = s.savedSearches.items()[static_cast<size_t>(index)].query;
            LoadVirtualView(s, tab, query, reason);
            return;
        }
        if (end && *end == L'\0') {
            const auto& saved = s.savedSearches.items();
            if (reason == PathLoadReason::RestoreSession && index < saved.size() &&
                saved[static_cast<size_t>(index)].mode == app::SavedSearchMode::Content) {
                tab.virtual_title = saved[static_cast<size_t>(index)].name;
                tab.view_mode = ui::ViewMode::Details;
                tab.search_input_content = true;
                tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
                MarkContentSearchStopped(tab);
                return;
            }
            RequestSavedSearch(s, tab, static_cast<size_t>(index));
        } else {
            tab.virtual_title = l10n::Get(l10n::StringId::SavedSearchUnavailable);
            tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
        }
        return;
    } else if (kind == L"starred") {
        tab.virtual_title = l10n::Get(l10n::StringId::StarredItems);
        if (tab.snapshot && tab.snapshot_path == path)
            app::CapturePendingListingSelection(tab);
        else
            tab.SetSnapshot(nullptr);
        tab.loading = true;
        tab.view_mode = ui::ViewMode::Details;
        tab.pending_generation = s.worker.LoadPaths(
            path, s.places.StarredPaths(), tab.sort_column, tab.sort_direction, false, {},
            tab.EffectiveGroup(), tab.EffectiveFolderSort());
        return;
    } else if (kind == L"recent") {
        tab.virtual_title = l10n::Get(l10n::StringId::Recent);
        tab.view_mode = ui::ViewMode::Details;
        const bool same_view = tab.snapshot && _wcsicmp(tab.snapshot_path.c_str(), path.c_str()) == 0;
        if (same_view) {
            app::CapturePendingListingSelection(tab);
        } else {
            if (ActiveTab(s) == &tab && s.renameIndex >= 0) HideRenameOverlay(s, false);
            tab.SetSnapshot(nullptr);
        }
        tab.loading = !same_view;
        const auto filter = static_cast<app::RecentFilter>(
            std::clamp(tab.recent_filter, 0, 2));
        const auto recent = s.places.RecentItems(filter);
        std::vector<std::wstring> paths;
        std::vector<uint64_t> opened;
        paths.reserve(recent.size());
        opened.reserve(recent.size());
        for (const auto& item : recent) {
            paths.push_back(item.path);
            opened.push_back(item.opened_at);
        }
        tab.pending_generation = s.worker.LoadPaths(
            path, std::move(paths), tab.sort_column, tab.sort_direction, true,
            std::move(opened));
        return;
    } else if (kind == L"device") {
        // A phone folder: listed on the device thread (WorkerPool -> DeviceRegistry).
        // Keep the existing snapshot across same-folder refreshes (such as the
        // delayed SHChangeNotify after New Folder) so inline rename stays intact.
        tab.virtual_title = DeviceViewTitle(path);
        const bool same_view = tab.snapshot && tab.banner_title.empty() &&
            _wcsicmp(tab.snapshot_path.c_str(), path.c_str()) == 0;
        if (same_view) {
            app::CapturePendingListingSelection(tab);
        } else {
            if (ActiveTab(s) == &tab && s.renameIndex >= 0) HideRenameOverlay(s, false);
            tab.SetSnapshot(nullptr);
            tab.banner_title.clear();
            tab.banner_message.clear();
        }
        tab.loading = !same_view;
        tab.pending_generation = s.worker.Refresh(
            path, tab.sort_column, tab.sort_direction, tab.EffectiveGroup(), nullptr, tab.EffectiveFolderSort());
        return;
    } else if (kind == L"vfs") {
        const auto parsed = pulse::extensions::vfs::ParseVfsPath(path);
        if (!parsed) {
            if (ActiveTab(s) == &tab && s.renameIndex >= 0) HideRenameOverlay(s, false);
            tab.virtual_title = L"VFS";
            tab.loading = false;
            tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
            tab.banner_title = l10n::Get(l10n::StringId::CannotOpen);
            tab.banner_message = l10n::Get(l10n::StringId::DirectoryUnavailable);
            return;
        }
        tab.virtual_title = VfsViewTitle(*parsed);
        const bool same_view = tab.snapshot && tab.banner_title.empty() &&
            _wcsicmp(tab.snapshot_path.c_str(), path.c_str()) == 0;
        if (same_view) {
            app::CapturePendingListingSelection(tab);
        } else {
            if (ActiveTab(s) == &tab && s.renameIndex >= 0) HideRenameOverlay(s, false);
            tab.SetSnapshot(nullptr);
            tab.banner_title.clear();
            tab.banner_message.clear();
        }
        tab.loading = !same_view;
        tab.pending_generation = s.worker.Refresh(
            path,
            tab.sort_column,
            tab.sort_direction,
            tab.EffectiveGroup(),
            nullptr,
            tab.EffectiveFolderSort(),
            [parsed = *parsed, path](std::vector<fs::DirEntry>& out,
                                      const std::function<bool()>& cancelled) -> HRESULT {
                std::vector<pulse::extensions::vfs::VfsEntryData> vfs_rows;
                const PulseStatus st = pulse::extensions::vfs::VfsRegistry::Instance().ListDirectory(
                    path, vfs_rows, cancelled);
                if (cancelled && cancelled()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
                if (st != PULSE_OK) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
                out.reserve(vfs_rows.size());
                for (auto& src : vfs_rows) {
                    const std::wstring child_uri =
                        pulse::extensions::vfs::JoinVfsChild(parsed, src.name);
                    if (child_uri.empty()) continue;
                    fs::DirEntry dst;
                    dst.name = std::move(src.name);
                    dst.full_path = child_uri;
                    dst.is_dir = (src.flags & PULSE_VFS_ENTRY_DIRECTORY) != 0u;
                    dst.size = dst.is_dir ? 0u : src.size_bytes;
                    dst.attrs = dst.is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                    if (src.flags & PULSE_VFS_ENTRY_READONLY) dst.attrs |= FILE_ATTRIBUTE_READONLY;
                    if (src.flags & PULSE_VFS_ENTRY_HIDDEN) dst.attrs |= FILE_ATTRIBUTE_HIDDEN;
                    dst.mtime = pulse::extensions::vfs::UnixMsToFileTime(src.modified_unix_ms);
                    out.push_back(std::move(dst));
                }
                return S_OK;
            });
        return;
    } else if (kind == L"recycle") {
        tab.virtual_title = l10n::Get(l10n::StringId::RecycleBin);
        tab.view_mode = ui::ViewMode::Details;
        const bool same_view = tab.snapshot && _wcsicmp(tab.snapshot_path.c_str(), path.c_str()) == 0;
        if (!same_view) {
            if (ActiveTab(s) == &tab && s.renameIndex >= 0) HideRenameOverlay(s, false);
            // Entering the Recycle Bin: the most recently deleted first, folders
            // and files in one order (an entry's mtime is its deletion time).
            // A sort chosen here holds while the tab stays (refreshes).
            tab.sort_column = ui::SortColumn::Mtime;
            tab.sort_direction = ui::SortDirection::Desc;
            tab.folder_sort = static_cast<int>(app::FolderSortMode::Mixed);
            tab.SetSnapshot(nullptr);
        } else {
            app::CapturePendingListingSelection(tab);
        }
        tab.loading = !same_view;
        tab.banner_title = l10n::Get(l10n::StringId::RecycleBin);
        tab.banner_message = RecycleOccupancyText(s.recycle_info);
        tab.pending_generation = s.worker.Refresh(
            path, tab.sort_column, tab.sort_direction, tab.EffectiveGroup(), nullptr, tab.EffectiveFolderSort());
        return;
    } else if (kind == L"settings") {
        tab.virtual_title = l10n::Get(l10n::StringId::Settings);
        tab.loading = false;
        tab.SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
        s.settings.SelectPage(app::SettingsController::PageFromName(rest));
        return;
    }
    auto entries = std::make_shared<std::vector<fs::DirEntry>>();
    tab.SetSnapshot(std::move(entries));
    if (tab.snapshot && tab.EntryCount() != 0) tab.SelectOnly(0);
}

int FolderGroupFor(const AppState& s, const std::wstring& path) {
    return static_cast<int>(s.appPrefs.folder_groups.Resolve(path));
}

// A Size sort orders folders by the totals known so far (#58); the UI timer
// re-sorts as more arrive (ResortForFolderSizes).
static std::shared_ptr<const app::FolderSizeLookup> SortFolderSizes(
    AppState& s, app::Tab& tab, const std::wstring& path) {
    if (tab.sort_column != ui::SortColumn::Size || path.empty() || fs::IsVirtualPath(path))
        return nullptr;
    auto sizes = std::make_shared<const app::FolderSizeLookup>(s.folderSizes.KnownChildren(path));
    tab.folder_size_signature = app::FolderSizeSignature(*sizes);
    tab.folder_size_resorted_at = GetTickCount64();
    return sizes;
}

// Reject a failed conversion before changing history, the current folder or
// worker state. Empty is otherwise a legitimate request to show This PC.
static bool NormalizeNavigationTarget(AppState& s, app::Tab& tab,
                                      const std::wstring& path, std::wstring& normalized) {
    normalized = fs::NormalizePath(path);
    if (path.empty() || !normalized.empty()) return true;
    tab.banner_title = l10n::Get(l10n::StringId::CannotOpen);
    tab.banner_message = l10n::Get(l10n::StringId::DirectoryUnavailable);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return false;
}

// A cached This PC listing (including one queued before DBT_DEVICEREMOVECOMPLETE)
// must not reintroduce a removed drive. Keep devices and shell launchers intact.
static fs::SnapshotPtr WithoutRemovedDriveRows(fs::SnapshotPtr rows, DWORD mask) {
    if (!mask || !rows) return rows;
    const auto removed = [mask](const fs::DirEntry& item) {
        return (fs::DriveLetterBit(item.full_path) & mask) != 0;
    };
    if (std::none_of(rows->begin(), rows->end(), removed)) return rows;
    auto filtered = std::make_shared<std::vector<fs::DirEntry>>();
    filtered->reserve(rows->size());
    std::remove_copy_if(rows->begin(), rows->end(), std::back_inserter(*filtered), removed);
    return filtered;
}

void StartLoadingPath(AppState& s, app::Tab& tab, const std::wstring& path, PathLoadReason reason) {
    pulse::app::startup_trace::Mark("listing_requested");
    std::wstring normalized;
    if (!NormalizeNavigationTarget(s, tab, path, normalized)) return;
    if (normalized.starts_with(app::kWorkspacePathPrefix))
        normalized = fs::NormalizePath(app::ResolveWorkspaceFolderPath(std::move(normalized), s.places.workspaces));
    // Tab history may already have assigned current_path; compare the stored
    // origin instead so navigating away and back cannot revive an old request.
    (void)app::PendingCreateRenameIntent(tab.create_rename_intents, normalized, tab.view_generation);
    app::media::Cancel(&tab);
    tab.media_snapshot.reset();
    tab.media_state.reset();
    tab.media_resort_revision = 0;
    CancelUnsharedDirectoryRequest(s, tab);
    if (tab.explorer_handoff) ExplorerTakeoverProbeNavigation(s, &tab, "navigation-reset");
    tab.explorer_handoff.reset();
    SyncTagGroups(s);
    DropLiveNetworkSearch(s, tab.search_session_id);
    s.index.CancelSession(tab.search_session_id);
    std::erase_if(s.pendingIndexSearches,[&](const auto& item){return item.second.query.session_id==tab.search_session_id;});
    tab.filename_live_generation=0;
    tab.search_retaining_results = false;
    tab.current_path = normalized;
    tab.group_by = FolderGroupFor(s, normalized);
    if (const auto git = s.gitRoots.find(normalized); git != s.gitRoots.end() && app::GitPackReady())
        tab.git_root = git->second;
    else
        tab.git_root.clear();
    tab.loading = true;
    tab.ClearSelection();
    tab.pending_selected_name.clear();
    tab.pending_preview_rename.clear();
    tab.pending_external_reveal_name.clear();
    tab.pending_selected_names.clear();
    tab.pending_selection_revision = UINT64_MAX;
    tab.pending_ensure_selection_visible = false;
    tab.pending_generation = 0;
    tab.applied_generation = 0;
    tab.folder_permission = {};
    tab.scroll_y = 0.0f;
    CancelContentSelection(s,tab);
    tab.content_results.reset();
    tab.content_selection_restore.reset();
    tab.content_count_final=false;
    tab.search_entries.reset();
    tab.search_total = 0;
    tab.search_next_offset = 0;
    tab.pending_search_offset = 0;
    std::wstring target_kind;
    const auto previous_content = tab.search_live_generation;
    const bool handing_off = previous_content && reason != PathLoadReason::History &&
        reason != PathLoadReason::RestoreSession && app::ParsePulsePath(normalized, &target_kind, nullptr) &&
        target_kind == L"search";
    if (tab.search_session_id && !handing_off) s.contentSearch.Cancel(tab.search_session_id);
    tab.search_live_generation = 0;
    tab.search_loading_more = false;
    tab.content_subscription_error = ERROR_SUCCESS;
    tab.content_subscription_failure = index::ContentSubscriptionFailure::None;
    tab.content_scan_error = ERROR_SUCCESS;
    tab.search_awaiting_content = false;
    tab.search_content_active = false;
    tab.search_content_stopped = false;
    tab.search_snippets.reset();
    if (reason == PathLoadReason::History && app::RestoreContentNavigation(tab)) {
        s.scrollTargetY = tab.scroll_y;
        s.scrollAnimating = false;
        SyncVisibleWatches(s);
        return;
    }
    if (fs::IsVirtualPath(normalized)) {
        LoadVirtualView(s, tab, normalized, reason);
        // SearchAsync cancels the old generation as it installs the new one.
        // If this navigation didn't submit one (empty, name-only, missing pack),
        // the previous subscription still needs to be cancelled now.
        if (handing_off) s.contentSearch.CancelIfCurrent(tab.search_session_id, previous_content);
        return;
    }
    tab.virtual_title.clear();
    tab.banner_title.clear();
    tab.banner_message.clear();
    tab.auto_view_pending = false;
    if (!s.shot.active) {
        const auto saved = s.appPrefs.folder_views.Find(normalized);
        const auto mode = saved.value_or(reason == PathLoadReason::RestoreSession
            ? tab.view_mode : s.appPrefs.folder_views.Default());
        const bool auto_wall = s.appPrefs.photo_wall_auto;
        tab.auto_view_pending = !saved && !app::FolderPrefKey(normalized).empty() &&
            (auto_wall || (reason != PathLoadReason::RestoreSession &&
                           mode != ui::ViewMode::LargeIcons && mode != ui::ViewMode::ExtraLargeIcons));
        // Migrate older sessions/workspaces so returning later keeps their mode.
        if (!saved && !auto_wall && reason == PathLoadReason::RestoreSession)
            s.appPrefs.folder_views.Set(normalized, mode);
        const bool icons = ui::IsZoomIconMode(mode);
        const float icon_dip = icons
            ? s.appPrefs.folder_views.FindIconDip(normalized).value_or(0.0f) : 0.0f;
        const bool wall = s.appPrefs.folder_views.FindWall(normalized);
        if (tab.view_mode != mode || (icons && (tab.icon_dip != icon_dip || tab.wall != wall))) {
            tab.view_mode = mode;
            ++tab.view_generation;
        }
        tab.icon_dip = icon_dip;
        tab.wall = wall;
        if (icons) {
            tab.last_icon_mode = mode;
            tab.last_icon_dip = icon_dip;
        } else if (const auto last = s.appPrefs.folder_views.FindLastIcon(normalized)) {
            // Details / List here: the icons button returns to this folder's
            // (else the last) icon size, also after a restart.
            tab.last_icon_mode = last->mode;
            tab.last_icon_dip = last->dip;
        }
        tab.scroll_x = 0.0f;
        // Sort order is remembered per folder (#26); sessions never stored it,
        // so there is nothing to migrate. Set before the load request below.
        const app::FolderSort sort = s.appPrefs.folder_sorts.Find(normalized)
            .value_or(s.appPrefs.folder_sorts.Default());
        tab.sort_column = sort.column;
        tab.sort_direction = sort.direction;
        tab.folder_sort = s.appPrefs.folder_sorts.FindFolderMode(normalized).value_or(-1);
    }
    tab.net_readonly = false;
    tab.cache_unix = 0;
    // Opening a folder shows it in sort order again (#13).
    tab.refresh_keeps_order = false;
    tab.order_held = false;
    tab.held_renames.clear();
    const bool focused = s.pane && s.pane->ActiveTab() == &tab;
    if (tab.snapshot_path != normalized) {
        if (focused && s.renameIndex >= 0) HideRenameOverlay(s, false);
        tab.SetSnapshot(nullptr);
        tab.applied_generation = 0;
    }
    if (focused) {
        s.scrollTargetY = 0.0f;
        s.scrollAnimating = false;
    }

    uint64_t shared_generation = 0;
    fs::SnapshotPtr shared_snapshot;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            if (shared_generation != 0) return;
            const app::Tab* other = pane.ActiveTab();
            if (!other || other == &tab || other->current_path != normalized ||
                other->pending_generation == 0 || other->folder_permission.InFlight(other->pending_generation) ||
                other->sort_column != tab.sort_column ||
                other->sort_direction != tab.sort_direction ||
                other->EffectiveGroup() != tab.EffectiveGroup() ||
                other->EffectiveFolderSort() != tab.EffectiveFolderSort()) {
                return;
            }
            shared_generation = other->pending_generation;
            if (!other->folder_permission.authorized_snapshot) shared_snapshot = other->snapshot;
        });
    });

    uint64_t gen = 0;
    fs::SnapshotPtr snap;
    if (shared_generation != 0) {
        snap = shared_snapshot ? shared_snapshot : s.store.Peek(normalized);
    } else {
        snap = s.store.GetOrStart(normalized, gen);
        (void)gen;
        if (!snap) snap = s.store.Peek(normalized);
    }
    uint64_t disk_ts = 0;
    const bool from_net = !snap && fs::IsUncPath(normalized);
    if (from_net)
        snap = fs::LoadNetSnapshot(normalized, &disk_ts);

    if (normalized.empty()) snap = WithoutRemovedDriveRows(std::move(snap), fs::RemovedDriveLetters());
    if (snap) {
        tab.SetSnapshot(snap);
        tab.loading = false;
        if (tab.snapshot && tab.EntryCount() != 0) tab.FocusFirstEntry();
        if (from_net) {
            tab.cache_unix = disk_ts;
            tab.banner_title = l10n::Get(l10n::StringId::Cache);
            tab.banner_message = disk_ts
                ? fs::FormatCacheAge(disk_ts) + L" · " +
                    l10n::Get(l10n::StringId::Refreshing)
                : l10n::Get(l10n::StringId::Refreshing);
        }
    }
    // Watch first: the listing waits for the watch to arm, so the watch's
    // first report needs no second listing.
    SyncVisibleWatches(s);
    tab.pending_generation = shared_generation != 0
        ? shared_generation
        : s.worker.Refresh(normalized, tab.sort_column, tab.sort_direction, tab.EffectiveGroup(),
                           SortFolderSizes(s, tab, normalized), tab.EffectiveFolderSort());
    if (reason == PathLoadReason::History) tab.folder_permission.interactive = tab.pending_generation;
    if (fs::IsUncPath(normalized)) RequestUncProbe(s, normalized);
    else if (!normalized.empty() && !fs::IsVirtualPath(normalized) &&
             fs::TryBeginSeekPenaltyProbe(normalized)) {
        const wchar_t letter = fs::DriveLetterOf(normalized);
        if (letter) {
            std::wstring probe_root = {letter, L':', L'\\'};
            s.worker.EnqueueIo([root = std::move(probe_root)] {
                fs::ProbeSeekPenalty(root);
            });
        }
    }
}

// Data layer of a worker result (multi-window M3b): the snapshot store and Git
// roots are process-wide, so they change once per result, before any window
// applies it. Returns whether the folder changed again while it was listed.
struct ListingRefresh { bool again = false, arm_only = false; unsigned evidence = 0; };
static void RefreshPathImpl(AppState& s, const std::wstring& path, RefreshReason reason, bool initial_arm);
static bool TransferableArm(const app::Tab& tab, bool arm_only) {
    const auto* lease = tab.explorer_handoff.get();
    return lease && lease->handoff && app::CanTransferExplorerInitialArm(arm_only,
        lease->handoff->state == app::HandoffState::Pending, lease->listing_complete, lease->initial_arm_transferred,
        tab.current_path == lease->path,
        (tab.pending_generation ? tab.pending_generation : tab.applied_generation) == lease->generation,
        tab.selection_revision == lease->initial_selection_revision, GetTickCount64(), lease->handoff->deadline_tick);
}
static void TraceArmEligibility(AppState& s, app::Tab& tab, const char* phase, uint64_t result_generation,
                                bool arm_only, unsigned evidence) {
    const auto* lease = tab.explorer_handoff.get();
    if (!lease || !lease->handoff) return;
    const auto now = GetTickCount64();
    const unsigned gates = (arm_only ? 1u : 0u) | (lease->handoff->state == app::HandoffState::Pending ? 2u : 0u) |
        (!lease->listing_complete ? 4u : 0u) | (!lease->initial_arm_transferred ? 8u : 0u) |
        (tab.current_path == lease->path ? 16u : 0u) |
        ((tab.pending_generation ? tab.pending_generation : tab.applied_generation) == lease->generation ? 32u : 0u) |
        (tab.selection_revision == lease->initial_selection_revision ? 64u : 0u) | (now < lease->handoff->deadline_tick ? 128u : 0u);
    char reason[256]{};
    std::snprintf(reason, sizeof(reason), "%s initial_revision=%llu current_revision=%llu resgen=%llu arm_only=%u arm_dirty_bits=%u",
        phase, static_cast<unsigned long long>(lease->initial_selection_revision),
        static_cast<unsigned long long>(tab.selection_revision), static_cast<unsigned long long>(result_generation),
        arm_only ? 1u : 0u, evidence);
    ExplorerTakeoverProbeNavigation(s, &tab, reason, gates);
}
static ListingRefresh ApplyWorkerResultData(AppCore& core, const app::WorkResult& res) {
    if (res.error || res.authorized_listing) return {};
    ListingRefresh refresh;
    if (res.snapshot && !fs::IsVirtualPath(res.path)) {
        // Also again when a watch armed after this listing had begun.
        const bool arm_missed = core.store.TakeArmMissed(res.path, res.listed_at);
        const bool dirty = core.store.IsDirty(res.path);
        refresh.again = dirty || arm_missed;
        refresh.arm_only = app::ExplorerArmOnlyRefresh(arm_missed, dirty);
        refresh.evidence = (arm_missed ? 1u : 0u) | (dirty ? 2u : 0u);
        core.store.Update(res.path, res.generation, res.snapshot, res.identity, res.listed_at);
    }
    // A listing can outlive the optional pack. Never resurrect a removed
    // project row, or keep an empty entry for every folder ever visited.
    if (!res.git_root.empty() && app::GitPackReady()) core.gitRoots[res.path] = res.git_root;
    else core.gitRoots.erase(res.path);
    return refresh;
}

// #58-7b: a folder with no saved view that is mostly pictures opens in Large
// icons. Not saved: choosing any view there is what the folder remembers.
static void ApplyPictureFolderView(AppState& s, app::Tab& tab, const std::vector<fs::DirEntry>& entries) {
    if (s.appPrefs.folder_views.Find(tab.current_path)) return;  // chosen while it loaded
    if (s.appPrefs.photo_wall_auto && IsPhotoWallFolder(entries)) {
        if (!ui::IsZoomIconMode(tab.view_mode)) {
            tab.view_mode = tab.last_icon_mode = ui::ViewMode::LargeIcons;
            tab.icon_dip = tab.last_icon_dip = 0.0f;
        }
        tab.wall = true;
        ++tab.view_generation;
        return;
    }
    if (tab.view_mode == ui::ViewMode::LargeIcons || tab.view_mode == ui::ViewMode::ExtraLargeIcons) return;
    size_t files = 0, pictures = 0;
    for (const auto& entry : entries) {
        if (entry.is_dir) continue;
        ++files;
        if (app::IsPictureName(entry.name)) ++pictures;
        if (files >= 2000) break;  // a sample is enough
    }
    if (!app::MostlyPictures(files, pictures)) return;
    tab.view_mode = ui::ViewMode::LargeIcons;
    tab.icon_dip = 0.0f;
    tab.last_icon_mode = ui::ViewMode::LargeIcons;
    tab.last_icon_dip = 0.0f;
    ++tab.view_generation;
}

static void ShowConnectingBanner(app::Tab& tab) {
    tab.banner_title = l10n::Get(l10n::StringId::Connecting).c_str();
    tab.banner_message = l10n::Get(l10n::StringId::IfTheServerAsksYouToSignInEnterTheUserNameAndPasswordInTheWi).c_str();
}

static void RequestAuthorizedFolder(AppState& s, app::Tab& tab, ops::FolderAuthorization mode) {
    const auto folder = tab.current_path;
    tab.loading = !tab.snapshot;
    tab.banner_title.clear();
    tab.banner_message.clear();
    tab.pending_generation = s.worker.Refresh(folder, tab.sort_column, tab.sort_direction, tab.EffectiveGroup(),
        SortFolderSizes(s, tab, folder), tab.EffectiveFolderSort(), [folder, owner = s.hwnd, mode](auto& entries, const auto& stale) {
            std::vector<WIN32_FIND_DATAW> rows;
            const auto hr = ops::ListWithElevatedHelper(folder, owner, rows, [&] {
                return stale() || (mode == ops::FolderAuthorization::AllowPrompt && GetForegroundWindow() != owner);
            }, mode);
            if (FAILED(hr)) return hr;
            entries.reserve(rows.size());
            for (const auto& row : rows) {
                fs::DirEntry item;
                item.name = row.cFileName;
                item.attrs = row.dwFileAttributes;
                item.is_dir = (item.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                item.is_reparse = (item.attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                item.reparse_tag = item.is_reparse ? row.dwReserved0 : 0;
                item.cloud_recall = (item.attrs & FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS) != 0;
                item.size = (uint64_t(row.nFileSizeHigh) << 32) | row.nFileSizeLow;
                item.ctime = row.ftCreationTime; item.mtime = row.ftLastWriteTime; item.atime = row.ftLastAccessTime;
                entries.push_back(std::move(item));
            }
            return S_OK;
        });
    tab.folder_permission.authorizing = tab.pending_generation;
}
// Restore only the submitted editor's selection, using the worker's full
// destination rather than a guessed leaf. A user click/navigation wins; a
// watcher-only reindex may advance the selection revision without cancelling it.
static bool RestoreInlineRenameSelection(app::Tab& tab, uint64_t before, bool complete_listing) {
    auto& intent = tab.inline_rename_selection;
    if (!intent.task) return false;
    intent.Carry(tab.view_generation, before, tab.selection_revision);
    if (intent.destination.empty()) return false;
    const auto* entries = tab.TreeEntries();
    if (!entries && !tab.content_results) entries = tab.snapshot.get();
    const auto index = intent.Find(entries ? entries->size() : tab.EntryCount(),
        [&](size_t i, std::wstring_view leaf) {
            return entries ? path::EqualInsensitive((*entries)[i].name, leaf)
                           : path::EqualInsensitive(tab.EntryAt(i).name, leaf);
        },
        [&](size_t i) { return EntryFullPath(tab, static_cast<int>(i)); },
        [&](size_t i) { return tab.EntryVisible(static_cast<int>(i)); });
    if (index >= 0) {
        tab.SelectOnly(index);
        intent = {};
        return true;
    }
    if (complete_listing) intent = {}; // removed again, or hidden by the current view
    return false;
}

static bool ApplyWorkerResultToWindow(AppState& s, app::WorkResult& res, bool again, bool arm_only, unsigned evidence) {
    if (Panes(s).empty()) return false;
    NoteColumnStripResult(s, res);
    NoteDetailsTreeResult(s, res, again);
    if (res.error) {
        bool awaited = false;
        ForEachPane(s, [&](app::Pane& pane) {
            app::Tab* tab = pane.ActiveTab();
            if (!tab || tab->current_path != res.path) return;
            if (tab->pending_generation != res.generation) return;
            awaited = true;
            tab->loading = false;
            tab->pending_generation = 0;
            tab->net_readonly = fs::IsUncPath(res.path);
            if (tab->explorer_handoff) ExplorerTakeoverProbeNavigation(s, tab, "listing-failed", static_cast<unsigned>(res.generation));
            CompleteExplorerNavigation(*tab, res.generation, false);
            tab->banner_title = l10n::Get(tab->net_readonly
                ? l10n::StringId::Offline : l10n::StringId::CannotOpen);
            tab->banner_message = tab->snapshot
                ? l10n::Get(l10n::StringId::CachedReadOnly)
                : l10n::Get(l10n::StringId::DirectoryUnavailable);
            if (res.device_error) {
                // A phone folder that could not be listed: say what to do.
                using I = l10n::StringId;
                I title = I::CannotOpen, message = I::DeviceFolderFailed;
                switch (static_cast<fs::DeviceError>(res.device_error)) {
                case fs::DeviceError::Disconnected: title = I::DeviceDisconnectedTitle; message = I::DeviceDisconnectedMessage; break;
                case fs::DeviceError::Locked: title = I::DeviceWaitingTitle; message = I::DeviceWaitingMessage; break;
                case fs::DeviceError::TimedOut: title = I::DeviceNoResponseTitle; message = I::DeviceNoResponseMessage; break;
                case fs::DeviceError::NotFound: message = I::DeviceFolderGone; break;
                default: break;
                }
                tab->net_readonly = false;
                tab->banner_title = l10n::Get(title);
                tab->banner_message = l10n::Get(message);
                if (!tab->snapshot) tab->SetSnapshot(std::make_shared<std::vector<fs::DirEntry>>());
                if (&pane == s.pane && s.renameIndex >= 0 &&
                    s.renameIndex >= static_cast<int>(tab->EntryCount()))
                    HideRenameOverlay(s, false);
            } else if (res.bitlocker_locked) {
                tab->banner_title = l10n::Get(l10n::StringId::DriveLockedTitle);
                tab->banner_message = l10n::Get(l10n::StringId::DriveLockedMessage);
            } else if (res.authorized_listing) {
                tab->banner_title = l10n::Get(l10n::StringId::LocalFolderPermissionTitle);
                if (res.listing_error == ERROR_CANCELLED || res.listing_error == ERROR_ELEVATION_REQUIRED)
                    tab->banner_message = l10n::Get(l10n::StringId::OpAuthNotGrantedShort);
            } else if ((res.listing_error == ERROR_ACCESS_DENIED || res.listing_error == ERROR_PRIVILEGE_NOT_HELD) &&
                       !tab->net_readonly && !fs::IsVirtualPath(res.path) && !fs::IsDevicePath(res.path)) {
                tab->banner_title = l10n::Get(l10n::StringId::LocalFolderPermissionTitle);
                const auto action = tab->folder_permission.OnDenied(res.generation,
                    &pane == s.pane && GetForegroundWindow() == s.hwnd, tab->snapshot && tab->snapshot_path == res.path);
                using Action = app::FolderPermission::Action;
                if (action != Action::ShowBanner)
                    RequestAuthorizedFolder(s, *tab, action == Action::PromptIfNeeded
                        ? ops::FolderAuthorization::AllowPrompt : ops::FolderAuthorization::ExistingSessionOnly);
            } else if (tab->net_readonly && app::NetworkConnectPending(res.path)) {
                // A second listing failed while the logon runs; ApplyNetworkConnect says how it went.
                ShowConnectingBanner(*tab);
            }
        });
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return awaited;
    }
    bool any = false;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->current_path != res.path) return;
        if (tab->pending_generation != res.generation) return;
        if (tab->applied_generation != 0 && res.generation < tab->applied_generation) return;
        any = true;

        TraceArmEligibility(s, *tab, "arm-window-before-selection", res.generation, arm_only, evidence);
        const bool reconcile_lease = TransferableArm(*tab, arm_only);
        const bool focusedTab = (&pane == s.pane);
            const auto before_selection = tab->selection_revision;
            auto selection_restore = app::TakeListingSelection(*tab, res.path);
            auto& pendingNames = selection_restore.names;
            auto& pendingFocus = selection_restore.focus;
            const bool ensurePendingVisible = selection_restore.ensure_visible && !selection_restore.user_changed;
            std::wstring renameTarget;
            const bool hasCreateRename = app::PendingCreateRenameIntent(tab->create_rename_intents,
                tab->current_path, tab->view_generation).has_value();
            const auto previewRenameTarget = std::exchange(tab->pending_preview_rename, {});
            const bool previewRename = focusedTab && !previewRenameTarget.empty();
            if (focusedTab) {
                renameTarget = previewRename ? previewRenameTarget : std::wstring{};
                if (renameTarget.empty() && s.renameIndex >= 0 && tab->snapshot &&
                    s.renameIndex < static_cast<int>(tab->EntryCount())) {
                    renameTarget = tab->EntryAt(s.renameIndex).name;
                }
            }
            std::wstring virtual_kind;
            if (res.snapshot && app::ParsePulsePath(
                    tab->current_path, &virtual_kind, nullptr) &&
                (virtual_kind == L"starred" || virtual_kind == L"recent")) {
                for (const auto& entry : *res.snapshot) {
                    if (entry.full_path.empty() || entry.attrs == 0) continue;
                    const auto item_kind = entry.is_dir
                        ? app::PlaceItemKind::Folder : app::PlaceItemKind::File;
                    if (virtual_kind == L"starred")
                        s.places.SetStarredKind(entry.full_path, item_kind);
                    else
                        s.places.SetRecentKind(entry.full_path, item_kind);
                }
            }
            // Background and explicit refreshes both use the worker's sorted order.
            // Selection follows names rather than retaining obsolete row positions.
            if (res.snapshot && !tab->held_renames.empty())
                app::FollowHeldRenames(tab->held_renames, *res.snapshot, pendingNames, pendingFocus);
            fs::SnapshotPtr listing = res.snapshot;
            const bool keep_order = tab->refresh_keeps_order && res.snapshot && tab->snapshot &&
                tab->snapshot_path == res.path && !fs::IsVirtualPath(res.path);
            if (keep_order && !tab->held_renames.empty()) {
                std::vector<fs::DirNotifyEvent> renames;
                for (const auto& rename : tab->held_renames) {
                    fs::DirNotifyEvent event; event.action = FILE_ACTION_RENAMED_NEW_NAME;
                    event.old_name = rename.old_name; event.name = rename.new_name;
                    renames.push_back(std::move(event));
                }
                app::TransferRenamedThumbnails(res.path, *tab->snapshot, *listing, renames,
                    [&](const std::wstring& from, const std::wstring& to, uint64_t modified, uint64_t size) {
                        s.renderer.RenameImageThumbnail(from, to, modified, size);
                    });
            }
            tab->order_held = false;
            tab->refresh_keeps_order = false;
            if (keep_order) app::PruneHeldRenames(tab->held_renames, *res.snapshot);
            else tab->held_renames.clear();
            tab->SetSnapshot(listing);
            if (focusedTab) UpdateDeviceFolderWatch(s);
            const int loaded_group = tab->EffectiveGroup();
            if (std::exchange(tab->auto_view_pending, false) && res.snapshot)
                ApplyPictureFolderView(s, *tab, *res.snapshot);
            if (!res.git_root.empty() && app::GitPackReady()) tab->git_root = res.git_root;
            else tab->git_root.clear();
            tab->loading = false;
            tab->pending_generation = 0;
            tab->applied_generation = res.generation;
            tab->folder_permission.authorized_snapshot = res.authorized_listing;
            if (tab->wall && loaded_group != tab->EffectiveGroup()) {
                // A wall has no group headers. Request its normal sort once,
                // just as a manual switch does, without reapplying the default.
                tab->pending_generation = s.worker.Refresh(tab->current_path, tab->sort_column,
                    tab->sort_direction, tab->EffectiveGroup(), SortFolderSizes(s, *tab, tab->current_path),
                    tab->EffectiveFolderSort());
            }
            tab->net_readonly = false;
            tab->banner_title.clear();
            tab->banner_message.clear();
            tab->cache_unix = 0;
            if (virtual_kind == L"recycle" || fs::IsRecycleViewPath(res.path)) {
                if (res.recycle_info.valid) ApplyQueriedRecycleInfo(s, res.recycle_info);
                else RequestRecycleOccupancy(s);
                ApplyRecycleOccupancy(s);
            }

            std::optional<app::CreateRenameSelection> createRename;
            if (hasCreateRename && focusedTab && !previewRename && s.renameIndex < 0 && tab->snapshot) {
                for (size_t i = 0; i < tab->EntryCount(); ++i) {
                    const auto& entry = tab->EntryAt(i);
                    const app::CreateRenameEntry candidate{entry.name, entry.full_path};
                    createRename = app::SelectCreateRenameIntent(tab->create_rename_intents,
                        tab->current_path, tab->view_generation, {&candidate, 1}, focusedTab, false);
                    if (createRename) {
                        createRename->entry_index = i;
                        break;
                    }
                }
            }
            const bool createdRename = createRename.has_value();
            bool startedRename = false;
            if (focusedTab && s.renameIndex >= 0 && !tab->snapshot) {
                HideRenameOverlay(s, false);
            }
            if (focusedTab && (createdRename || !renameTarget.empty()) && tab->snapshot) {
                for (int i = 0; i < static_cast<int>(tab->EntryCount()); ++i) {
                    const auto& entry = tab->EntryAt(i);
                    if (createdRename ? createRename->entry_index != static_cast<size_t>(i)
                                      : entry.name != renameTarget) continue;
                    tab->SelectOnly(i);
                    EnsureRowVisible(s, *tab, i);
                    if (s.renameIndex >= 0) {
                        s.renameIndex = i;
                        LayoutRenameOverlay(s);
                    } else if (focusedTab) {
                        ShowRenameOverlay(s);
                    }
                    startedRename = s.renameIndex == i;
                    if (createdRename && startedRename)
                        app::ConsumeCreateRenameIntent(tab->create_rename_intents, createRename->task_id);
                    break;
                }
                if (!startedRename) {
                    if (s.renameIndex >= 0) HideRenameOverlay(s, false);
                }
            }
            bool followed_inline = false;
            if (startedRename) tab->inline_rename_selection = {};
            if (!startedRename) {
                app::RestoreListingSelection(*tab, selection_restore, &pane, &s.places);
                followed_inline = RestoreInlineRenameSelection(*tab, before_selection, true);
                ApplyArrivalSelection(s, pane, *tab, focusedTab);
            }
            if ((followed_inline || ensurePendingVisible) && tab->selected_index >= 0) {
                CenterResultInPane(s, pane, *tab, tab->selected_index);
            }
            if (tab->explorer_handoff) ExplorerTakeoverProbeNavigation(s, tab, "listing-record-before", static_cast<unsigned>(res.generation));
            if (reconcile_lease && !res.cancelled && res.snapshot) {
                auto selected = ApplyExplorerListingSelection(*tab);
                auto expected = tab->explorer_handoff->names;
                std::sort(selected.begin(), selected.end()); std::sort(expected.begin(), expected.end());
                if (selected == expected) {
                    tab->explorer_handoff->initial_selection_revision = tab->selection_revision;
                    ExplorerTakeoverProbeNavigation(s, tab, "initial-arm-skip-old-listing");
                } else tab->explorer_handoff.reset();
            } else CompleteExplorerNavigation(*tab, res.generation, !res.cancelled && res.snapshot != nullptr);
            if (tab->explorer_handoff) ExplorerTakeoverProbeNavigation(s, tab, "listing-record-after", again ? 1u : 0u);
    });
    if (!any) return false;
    if (res.snapshot && !res.cancelled && !res.error && !res.authorized_listing)
        diagnostics::deletion::Snapshot(res.path, *res.snapshot, res.generation, 1,
            reinterpret_cast<uintptr_t>(s.hwnd));
    SyncQuickPreview(s);

    s.timing.enum_ms = res.enum_ms;
    s.timing.sort_ms = res.sort_ms;
    s.timing.sort_done_ms = res.enum_ms + res.sort_ms;
    pulse::app::startup_trace::Mark("listing_applied");
    diagnostics::runtime::Event("navigation_snapshot_applied", {{"generation", res.generation},
        {"entries", res.snapshot ? res.snapshot->size() : 0},
        {"directory_id", diagnostics::deletion::Id(diagnostics::deletion::Key(res.path))},
        {"window", reinterpret_cast<uintptr_t>(s.hwnd)},
        {"enum_us", static_cast<uint64_t>(res.enum_ms * 1000.0)},
        {"sort_us", static_cast<uint64_t>(res.sort_ms * 1000.0)}});

    if (s.shot.active) InvalidateRect(s.hwnd, nullptr, FALSE);
    return false;
}

void ApplyWorkerResult(AppState& s, app::WorkResult& res) {
    if (s.store.IsRemovedVolumeResult(res.path, res.generation)) return;
    if (fs::DriveLetterBit(res.path) & fs::RemovedDriveLetters()) {
        // A reconnect may lag the UI event. Do not cache old files or launch
        // an unlock prompt if somebody follows an old bookmark meanwhile.
        res.snapshot.reset();
        res.bitlocker_locked = false;
        res.error = true;
        res.listing_error = ERROR_NOT_READY;
    }
    // A listing may be on screen in any window: update the shared data once,
    // then let every window that shares the core pick it up.
    bool has_panes = false;
    app::ForEachWindowSharingCore(s, [&](AppState& window) { has_panes = has_panes || !Panes(window).empty(); });
    if (!has_panes) return;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            auto* tab = pane.ActiveTab();
            if (tab && tab->explorer_handoff && tab->current_path == res.path && tab->pending_generation == res.generation)
                TraceArmEligibility(window, *tab, "arm-before-shared-data", res.generation, false, 0);
        });
    });
    if (res.path.empty())
        res.snapshot = WithoutRemovedDriveRows(std::move(res.snapshot), fs::RemovedDriveLetters());
    const auto refresh = ApplyWorkerResultData(s.core, res);
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            auto* tab = pane.ActiveTab();
            if (tab && tab->explorer_handoff && tab->current_path == res.path && tab->pending_generation == res.generation)
                TraceArmEligibility(window, *tab, "arm-after-shared-data", res.generation, refresh.arm_only, refresh.evidence);
        });
    });
    AppState* awaiting = nullptr;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        if (ApplyWorkerResultToWindow(window, res, refresh.again, refresh.arm_only, refresh.evidence) && !awaiting) awaiting = &window;
    });
    // Rebind only after every subscriber consumed this result.
    if (refresh.again) RefreshPathImpl(s, res.path, RefreshReason::Background, refresh.arm_only);
    // 最近访问 on the network page: a share some window actually shows.
    if (!res.error && fs::IsUncPath(res.path)) {
        bool shown = false;
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ForEachPane(window, [&](app::Pane& pane) {
                const app::Tab* tab = pane.ActiveTab();
                shown = shown || (tab && tab->current_path == res.path);
            });
        });
        if (shown) RecordNetworkVisit(s, res.path);
    }
    // As File Explorer does for a locked drive: ask for the password, then open
    // it (ApplyBitLockerUnlock). One prompt, owned by the window that waits for
    // the drive (or the caller when none does); the result goes to the host and
    // reaches every window. One wait per drive at a time.
    if (res.error && res.bitlocker_locked) {
        app::StartBitLockerUnlock((awaiting ? awaiting : &s)->hwnd, ServiceWindow(s), WM_BITLOCKER_UNLOCK,
                                  res.path);
    }
    // Likewise for a share that refused the listing: log on as Explorer does
    // (saved credentials first, the system credential prompt when the server
    // asks), then reload (ApplyNetworkConnect). Only for a listing a window
    // waits for, so a background refresh never pops up a prompt.
    if (res.error && !res.bitlocker_locked && awaiting && fs::IsUncPath(res.path) &&
        app::StartNetworkConnect(awaiting->hwnd, ServiceWindow(s), WM_NETWORK_CONNECT, res.path)) {
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ForEachPane(window, [&](app::Pane& pane) {
                app::Tab* tab = pane.ActiveTab();
                if (!tab || tab->current_path != res.path || tab->loading) return;
                ShowConnectingBanner(*tab);
            });
            InvalidateRect(window.hwnd, nullptr, FALSE);
        });
    }
}

void ProcessPendingResults(AppState& s) {
    std::queue<app::WorkResult> batch;
    {
        std::lock_guard<std::mutex> lock(s.resultMutex);
        batch = std::move(s.results);
        s.results = {};
    }
    if (batch.empty()) return;
    while (!batch.empty()) {
        ApplyWorkerResult(s, batch.front());
        batch.pop();
    }
    // A new snapshot detaches the expanded-folder rows until the tree is
    // rebuilt; a scroll clamp before the next paint would measure the list
    // without them and pull a view scrolled into expanded children back up
    // (a share without a working watch is re-listed every second).
    app::ForEachWindowSharingCore(s, [](AppState& window) { SyncDetailsTrees(window); });
}

void CaptureListingSelection(app::Tab& tab) {
    app::CapturePendingListingSelection(tab);
}

bool PathHasPendingRefresh(AppState& s, const std::wstring& path) {
    bool pending = false;
    ForEachPane(s, [&](app::Pane& pane) {
        const app::Tab* tab = pane.ActiveTab();
        if (tab && tab->current_path == path && tab->pending_generation != 0)
            pending = true;
    });
    return pending;
}

void RefreshPath(AppState& s, const std::wstring& path, RefreshReason reason) {
    RefreshPathImpl(s, path, reason, false);
}
static void RefreshPathImpl(AppState& s, const std::wstring& path, RefreshReason reason, bool initial_arm) {
    const std::wstring normalized = fs::NormalizePath(path);
    if (!path.empty() && normalized.empty()) return;
    std::vector<app::Tab*> tabs;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (tab && tab->current_path == normalized) tabs.push_back(tab);
    });
    if (tabs.empty() && fs::IsVirtualPath(normalized)) return;
    if (fs::IsVirtualPath(normalized) && !fs::IsRecycleViewPath(normalized)) {
        for (app::Tab* tab : tabs) {
            if (tab->search_content_stopped && reason != RefreshReason::Explicit) continue;
            // The subscribed session consumes changes since its initial snapshot,
            // including changes committed while its first scan is still running.
            const bool retain = reason != RefreshReason::Explicit &&
                (tab->search_live_generation != 0 || tab->content_subscription_error != ERROR_SUCCESS);
            if (tab->search_live_generation || tab->search_content_active || tab->content_results)
                LogSearchRefresh(reason, retain, tab->search_session_id,
                    tab->search_live_generation ? tab->search_live_generation : tab->pending_generation,
                    tab->search_content_active);
            if (retain) RefreshContentResults(s);
            else LoadVirtualView(s, *tab, normalized);
        }
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    // Worker generations are shared by all windows. Rebind every subscriber
    // before replacing a request, otherwise the cancelled generation strands
    // the window that requested it first.
    struct Subscriber {
        AppState* window;
        app::Tab* tab;
        bool interactive;
    };
    std::vector<Subscriber> subscribers;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ForEachPane(window, [&](app::Pane& pane) {
            auto* tab = pane.ActiveTab();
            if (!tab || tab->current_path != normalized) return;
            // A watcher or another pane must not displace a pending authorization.
            const auto& permission = tab->folder_permission;
            if (permission.InFlight(tab->pending_generation)) return;
            // A replacement ordinary listing inherits only this tab's outstanding
            // user request. Skipping this subscriber would strand a shared generation.
            subscribers.push_back({&window, tab, tab->pending_generation != 0 &&
                permission.interactive == tab->pending_generation});
        });
    });
    tabs.clear();
    for (const auto& subscriber : subscribers) tabs.push_back(subscriber.tab);
    for (const auto& [owner, tab, interactive] : subscribers) {
        AppState& window = *owner;
        char phase[64]{};
        std::snprintf(phase, sizeof(phase), "arm-refresh-entry initial_arm=%u reason=%u",
            initial_arm ? 1u : 0u, static_cast<unsigned>(reason));
        TraceArmEligibility(window, *tab, phase, tab->pending_generation ? tab->pending_generation : tab->applied_generation,
            initial_arm && reason == RefreshReason::Background, (initial_arm ? 1u : 0u) | (s.store.IsDirty(normalized) ? 2u : 0u));
        const bool transfer = TransferableArm(*tab, initial_arm && reason == RefreshReason::Background);
        const bool committed_refresh = tab->explorer_handoff &&
            tab->explorer_handoff->RetainCommittedRefresh(tab->current_path, reason == RefreshReason::Background);
        if (tab->explorer_handoff) ExplorerTakeoverProbeNavigation(window, tab, committed_refresh ? "committed-refresh-transfer" :
            transfer ? "initial-arm-transfer" : "refresh-reset", static_cast<unsigned>(reason));
        if (!transfer && !committed_refresh) tab->explorer_handoff.reset();
        else if (committed_refresh) tab->explorer_handoff->listing_complete = false;
        // Background refreshes retain rename reconciliation, not stale row order.
        // An in-flight explicit load still owns its selection/rename lifecycle.
        if (reason == RefreshReason::Explicit) tab->refresh_keeps_order = false;
        else if (tab->pending_generation == 0) tab->refresh_keeps_order = true;
        const bool reveal = reason == RefreshReason::Explicit && tab->order_held;
        CaptureListingSelection(*tab);
        if (tab->explorer_handoff) {
            tab->pending_selected_names = tab->explorer_handoff->names;
            tab->pending_selected_name = tab->pending_selected_names.empty() ? L"" : tab->pending_selected_names.front();
            tab->pending_selection_revision = tab->selection_revision;
            tab->pending_ensure_selection_visible = !tab->pending_selected_names.empty();
        }
        // The selection usually moved when the held rows re-sort; follow it.
        if (reveal && tab->SelectedCount() > 0) tab->pending_ensure_selection_visible = true;
        tab->loading = !tab->snapshot;
        tab->pending_generation = 0;
    }
    for (const auto& [owner, tab, interactive] : subscribers) {
        AppState& window = *owner;
        if (tab->pending_generation != 0) continue;
        for (app::Tab* other : tabs) {
            if (other == tab || other->pending_generation == 0) continue;
            if (other->sort_column == tab->sort_column &&
                other->sort_direction == tab->sort_direction &&
                other->EffectiveGroup() == tab->EffectiveGroup() &&
                other->EffectiveFolderSort() == tab->EffectiveFolderSort()) {
                tab->pending_generation = other->pending_generation;
                break;
            }
        }
        if (tab->pending_generation == 0) {
            // The new pass covers what was marked dirty so far. Without this the
            // mark that queued it survived, and its result queued one more full
            // enumeration (three per folder open with the watch's first report).
            s.store.BeginRefresh(normalized);
            try {
                tab->pending_generation = s.worker.Refresh(
                    normalized, tab->sort_column, tab->sort_direction, tab->EffectiveGroup(),
                    SortFolderSizes(window, *tab, normalized), tab->EffectiveFolderSort());
            } catch (...) { tab->explorer_handoff.reset(); throw; }
        }
        tab->folder_permission.interactive = interactive ? tab->pending_generation : 0;
        if (tab->explorer_handoff) {
            if (!tab->pending_generation) tab->explorer_handoff.reset();
            else {
                tab->explorer_handoff->generation = tab->pending_generation;
                tab->explorer_handoff->initial_arm_transferred = true;
                ExplorerTakeoverProbeNavigation(window, tab, "initial-arm-rebound");
            }
        }
    }
}

void RevalidateVisibleFolders(AppState& s) {
    std::vector<std::wstring> paths = VisibleFolderPaths(s);
    // A hidden phone tab might have missed both a Shell notification and the
    // result of a listing started before the tab switch. Recheck on activation.
    ForEachPane(s, [&](app::Pane& pane) {
        if (const app::Tab* tab = pane.ActiveTab(); IsDeviceTab(tab))
            paths.push_back(tab->current_path);
    });
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    for (const std::wstring& path : paths) {
        app::Tab* empty = nullptr;
        for (auto& pane : Panes(s)) {
            app::Tab* tab = pane->ActiveTab();
            if (!tab || tab->current_path != path) continue;
            if (!tab->snapshot && !tab->loading) {
                empty = tab;
                break;
            }
        }
        if (empty) StartLoadingPath(s, *empty, path);
        else RefreshPath(s, path);
    }
}

void FollowMovedFolder(AppState& s, const std::wstring& from, const std::wstring& to) {
    const app::FolderMove move(fs::NormalizePath(from), fs::NormalizePath(to));
    if (!move.Valid()) return;
    bool moved_any = false;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        std::vector<std::wstring> moved;
        ForEachPane(window, [&](app::Pane& pane) {
            app::Tab& tab = pane.view;
            move.RemapHistory(tab.back_stack);
            move.RemapHistory(tab.forward_stack);
            const auto path = move.Remap(tab.current_path);
            if (!path || *path == tab.current_path) return;
            // Rows name entries relative to the folder, so they stay valid;
            // a listing still on its way was read from the old path.
            tab.current_path = *path;
            tab.pending_generation = 0;
            moved.push_back(*path);
        });
        if (moved.empty()) return;
        moved_any = true;
        std::sort(moved.begin(), moved.end());
        moved.erase(std::unique(moved.begin(), moved.end()), moved.end());
        for (const std::wstring& path : moved) RefreshPath(window, path);
        SyncTaskbarWindowTitle(window);
        InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    if (moved_any) SyncVisibleWatches(s);
}

void HandleRemovedVolumeTabs(AppState& s, DWORD removed_mask) {
    if (!removed_mask) return;
    s.store.DiscardVolumeSnapshots(removed_mask, s.worker.LastIssuedGeneration());
    bool changed = false;
    ForEachPane(s, [&](app::Pane& pane) {
        auto& tab = pane.view;
        if ((fs::DriveLetterBit(tab.current_path) & removed_mask) != 0) {
            if (&tab == ActiveTab(s)) {
                CancelFileClick(s);
                s.detailsPreview.Close();
                if (s.renameIndex >= 0) HideRenameOverlay(s, false);
                if (s.addressEditing) {
                    s.addressLiveDue = s.addressHistoryDue = 0;
                    HideAddressEditor(s, false);
                }
            }
            // Forced relocation is not a Back destination. Leave history alone;
            // bump the view identity for delayed editor, notify and reveal work.
            ++tab.view_generation;
            tab.filter_text.clear();
            tab.virtual_header_note.clear();
            tab.tree.reset();
            tab.column_strip = {};
            tab.SetSnapshot(nullptr);
            StartLoadingPath(s, tab, L"");
            changed = true;
        }
        if (!tab.current_path.empty()) return;
        auto kept = WithoutRemovedDriveRows(tab.snapshot, removed_mask);
        if (kept == tab.snapshot) return;
        // A vanished row must not transfer selection to the drive below it.
        std::vector<int> selected;
        int focus = -1, next = 0;
        for (size_t i = 0; i < tab.snapshot->size(); ++i) {
            if (fs::DriveLetterBit((*tab.snapshot)[i].full_path) & removed_mask) continue;
            if (tab.IsSelected(static_cast<int>(i))) {
                selected.push_back(next);
                if (tab.selected_index == static_cast<int>(i)) focus = next;
            }
            ++next;
        }
        tab.SetSnapshot(std::move(kept));
        tab.SelectIndices(selected);
        if (focus >= 0) tab.selected_index = tab.selection_anchor = focus;
        changed = true;
    });
    if (changed) {
        SyncTaskbarWindowTitle(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
}

void ApplyBitLockerUnlock(AppState& s, const std::wstring& root, bool unlocked) {
    std::vector<std::wstring> paths;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab) return;
        if (tab->current_path.empty()) {  // This PC: the drive's lock label
            if (unlocked) paths.push_back(tab->current_path);
            return;
        }
        if (_wcsicmp(fs::DriveRootOf(tab->current_path).c_str(), root.c_str()) != 0) return;
        if (unlocked) paths.push_back(tab->current_path);
        else if (tab->banner_title == l10n::Get(l10n::StringId::DriveLockedTitle))
            tab->banner_message = l10n::Get(l10n::StringId::DriveLockedCancelled);
    });
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    for (const std::wstring& path : paths) {
        app::Tab* idle = nullptr;
        ForEachPane(s, [&](app::Pane& pane) {
            app::Tab* tab = pane.ActiveTab();
            if (!idle && tab && tab->current_path == path && !tab->loading) idle = tab;
        });
        if (idle) StartLoadingPath(s, *idle, path);
        else RefreshPath(s, path, RefreshReason::Explicit);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ApplyNetworkConnect(AppState& s, const std::wstring& share, DWORD error) {
    std::vector<std::wstring> paths;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->loading || !tab->net_readonly) return;
        if (_wcsicmp(app::UncShareRoot(tab->current_path).c_str(), share.c_str()) != 0) return;
        if (error == NO_ERROR) {
            paths.push_back(tab->current_path);
            return;
        }
        // The listing failed before the logon; keep its banner, say why.
        tab->banner_title = l10n::Get(app::NetworkConnectUnreachable(error)
            ? l10n::StringId::Offline : l10n::StringId::CannotOpen);
        const std::wstring why = app::NetworkConnectErrorText(error);
        tab->banner_message = !why.empty() ? why
            : tab->snapshot ? l10n::Get(l10n::StringId::CachedReadOnly)
            : l10n::Get(l10n::StringId::NotSignedInToThisShare).c_str();
    });
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    for (const std::wstring& path : paths) {
        app::Tab* idle = nullptr;
        ForEachPane(s, [&](app::Pane& pane) {
            app::Tab* tab = pane.ActiveTab();
            if (!idle && tab && tab->current_path == path && !tab->loading) idle = tab;
        });
        if (idle) StartLoadingPath(s, *idle, path);
        else RefreshPath(s, path, RefreshReason::Explicit);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void RefreshActiveTab(AppState& s, RefreshReason reason) {
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    // F5 or a finished file operation must see the share as it is now (#74).
    if (reason == RefreshReason::Explicit || reason == RefreshReason::OperationCompleted)
        DropLiveNetworkSearch(s, tab->search_session_id);
    // F5 on the network page looks for LAN devices again.
    if (reason == RefreshReason::Explicit && tab->current_path == kNetworkLocationsPath)
        RequestLanDiscovery(s, true);
    RefreshPath(s, tab->current_path, reason);
}

void RefreshFolderFromUser(AppState& s) {
    auto* tab = ActiveTab(s);
    if (!tab || tab->folder_permission.InFlight(tab->pending_generation)) return;
    RefreshActiveTab(s);
    tab->folder_permission.interactive = tab->pending_generation;
}

void QueueSnapshotValidation(AppState& s, app::Tab& tab) {
    if (tab.loading || tab.current_path.empty() ||
        fs::IsVirtualPath(tab.current_path) || fs::IsUncPath(tab.current_path) ||
        tab.pending_generation != 0) {
        return;
    }
    if (s.store.IsDirty(tab.current_path) || app::PendingCreateRenameIntent(
        tab.create_rename_intents, tab.current_path, tab.view_generation))
        RefreshPath(s, tab.current_path);
}

// Applies a run of change events for one folder to every visible tab showing
// it, copying each snapshot once. Returns false when a full enumeration should
// run instead: an unsupported event, no visible tab, or more patch work than a
// background re-enumeration costs.
static void EnqueueNotifyPreparation(AppState& s, std::function<void()> job) {
    // The process host outlives the worker; no window/AppState object crosses
    // threads. Wake only on completion so a slow provider leaves idle pacing alone.
    s.worker.EnqueueIo([notify = ServiceWindow(s), job = std::move(job)] {
        job();
        PostMessageW(notify, WM_UI_KICK, 0, 0);
    });
}

static bool ApplyNotifiesToVisible(AppState& s, const std::wstring& path,
                                   const std::vector<fs::DirNotifyEvent>& events,
                                   const app::PreparedDirNotifyBatch* prepared = nullptr) {
    if (events.empty()) return true;
    if (!prepared && (s.core.notify_async.Pending(path) ||
        std::any_of(events.begin(), events.end(), [](const auto& event) {
            return event.action != FILE_ACTION_REMOVED;
        }))) {
        app::DirNotifyAsync::Guards guards;
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ForEachPane(window, [&](app::Pane& pane) {
                const auto* tab = pane.ActiveTab();
                if (tab && tab->current_path == path && tab->snapshot)
                    guards.push_back({tab, tab->view_generation, tab->snapshot});
            });
        });
        if (guards.empty()) return false;
        return s.core.notify_async.Queue(path, events, s.core.notify_async_round, std::move(guards),
            [&](std::function<void()> job) { EnqueueNotifyPreparation(s, std::move(job)); });
    }
    // Large bursts use the listing worker; smaller batches replay prepared
    // metadata (or pure removals) without probing the filesystem here.
    constexpr size_t kMaxIncrementalEvents = 512;
    if (events.size() > kMaxIncrementalEvents) return false;
    bool any = false;
    bool need_full = false;
    fs::SnapshotPtr store_snap;
    ForEachPane(s, [&](app::Pane& pane) {
        if (need_full) return;
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab->current_path != path || !tab->snapshot) return;
        // Incremental EntryLess has no media keys or recursive folder totals.
        // Let the listing worker use those caches instead of merging incompatible orders.
        const auto is_folder = [](const auto& entry) {
            return entry.is_dir || (!entry.link_target.empty() && entry.link_target_is_dir);
        };
        const bool size_uses_folder_totals = tab->sort_column == ui::SortColumn::Size &&
            (std::any_of(tab->snapshot->begin(), tab->snapshot->end(), is_folder) ||
             (prepared && std::any_of(prepared->metadata.begin(), prepared->metadata.end(),
                 [&](const auto& item) { return item.second && is_folder(*item.second); })));
        if (tab->sort_column >= ui::SortColumn::MediaTaken ||
            app::IsMediaGroup(app::GroupByFromInt(tab->EffectiveGroup())) ||
            app::IsExtensionGroup(app::GroupByFromInt(tab->EffectiveGroup())) || size_uses_folder_totals) {
            need_full = true;
            return;
        }
        // Only slow aggregate UI phases are recorded; Event enqueues to the
        // runtime writer and does not perform file I/O on this thread.
        const size_t notify_entry_count = tab->snapshot->size();
        const auto log_notify_phase = [&](uint64_t phase, ULONGLONG started) {
            const auto elapsed = GetTickCount64() - started;
            if (elapsed >= 50)
                diagnostics::runtime::Event("dir_notify_ui_slow", {{"phase", phase},
                    {"elapsed_ms", elapsed}, {"entries", notify_entry_count},
                    {"events", events.size()}, {"prepared", prepared != nullptr}});
        };
        const auto notify_copy_started = GetTickCount64();
        auto copy = std::make_shared<std::vector<fs::DirEntry>>(*tab->snapshot);
        log_notify_phase(1, notify_copy_started);
        const auto notify_patch_started = GetTickCount64();
        const app::ScopedEntryGrouping grouping(tab->EffectiveGroup(), tab->current_path);
        const app::ScopedFolderSortMode folder_mode(tab->EffectiveFolderSort());
        const auto patch = prepared
            ? app::ApplyPreparedDirNotifyBatch(*copy, *prepared, tab->sort_column, tab->sort_direction)
            : app::ApplyDirNotifyBatch(*copy, path, events, tab->sort_column, tab->sort_direction);
        log_notify_phase(2, notify_patch_started);
        if (patch == app::NotifyPatch::NeedFullEnum) {
            need_full = true;
            return;
        }
        std::vector<std::wstring> names;
        std::wstring focus;
        if (tab->SelectedCount() > 0) {
            for (int index : tab->SelectedIndices()) {
                if (index >= 0 && index < static_cast<int>(tab->EntryCount()))
                    names.push_back(tab->EntryAt(static_cast<size_t>(index)).name);
            }
            if (tab->selected_index >= 0 &&
                tab->selected_index < static_cast<int>(tab->EntryCount())) {
                focus = tab->EntryAt(static_cast<size_t>(tab->selected_index)).name;
            }
        }
        app::FollowNotifyRenames(events, *copy, names, focus);
        // Child rows of an expanded tree index past the end of the snapshot.
        const bool focus_in_snapshot = tab->selected_index >= 0 &&
            static_cast<size_t>(tab->selected_index) < tab->snapshot->size();
        app::ListingSelectionRestore selection_restore{
            std::move(names), std::move(focus), false, false,
            focus_in_snapshot ? tab->snapshot : nullptr, focus_in_snapshot ? tab->selected_index : -1};
        app::TransferRenamedThumbnails(path, *tab->snapshot, *copy, events,
            [&](const std::wstring& from, const std::wstring& to, uint64_t modified, uint64_t size) {
                s.renderer.RenameImageThumbnail(from, to, modified, size);
            });
        const auto before_selection = tab->selection_revision;
        const auto notify_snapshot_started = GetTickCount64();
        tab->SetSnapshot(std::move(copy));
        log_notify_phase(3, notify_snapshot_started);
        tab->order_held = false;
        if (!selection_restore.names.empty()) app::RestoreListingSelection(*tab, selection_restore, &pane, &s.places);
        else if (tab->snapshot && tab->EntryCount() != 0 && tab->selected_index < 0)
            tab->FocusFirstEntry();
        RestoreInlineRenameSelection(*tab, before_selection, false);
        ApplyArrivalSelection(s, pane, *tab, &pane == s.pane);
        if (!store_snap) store_snap = tab->snapshot;
        any = true;
    });
    if (need_full) return false;
    if (store_snap) s.store.Put(path, store_snap);
    if (any) SyncQuickPreview(s);
    return any;
}

bool ApplyNotifyToVisible(AppState& s, const std::wstring& path,
                                 const fs::DirNotifyEvent& event) {
    return ApplyNotifiesToVisible(s, path, std::vector<fs::DirNotifyEvent>{ event });
}

void DropSizePatches(AppState& s, const std::wstring& path) {
    s.size_patches.erase(
        std::remove_if(s.size_patches.begin(), s.size_patches.end(),
                       [&](const AppState::CoalescedSizePatch& patch) {
                           return patch.path == path;
                       }),
        s.size_patches.end());
}

void QueueSizePatch(AppState& s, const std::wstring& path, const std::wstring& name,
                           ULONGLONG due) {
    for (auto& patch : s.size_patches) {
        if (patch.path == path && _wcsicmp(patch.name.c_str(), name.c_str()) == 0) {
            patch.due = due;
            patch.name = name;
            return;
        }
    }
    s.size_patches.push_back({path, name, due});
}

// Batch form of QueueSizePatch: a bulk write queues thousands of MODIFIED
// names, and the one-by-one scan above is quadratic in that case.
static void QueueSizePatches(AppState& s, const std::wstring& path,
                             const std::vector<std::wstring>& names, ULONGLONG due) {
    constexpr size_t kLinearLimit = 8;
    if (names.size() <= kLinearLimit) {
        for (const auto& name : names) QueueSizePatch(s, path, name, due);
        return;
    }
    const auto fold = [](const std::wstring& name) {
        std::wstring key(name);
        for (auto& c : key) c = static_cast<wchar_t>(std::towlower(c));
        return key;
    };
    std::unordered_map<std::wstring, size_t> index;
    index.reserve(s.size_patches.size() + names.size());
    for (size_t i = 0; i < s.size_patches.size(); ++i) {
        if (s.size_patches[i].path == path) index.emplace(fold(s.size_patches[i].name), i);
    }
    for (const auto& name : names) {
        std::wstring key = fold(name);
        const auto found = index.find(key);
        if (found != index.end()) {
            auto& patch = s.size_patches[found->second];
            patch.due = due;
            patch.name = name;
        } else {
            index.emplace(std::move(key), s.size_patches.size());
            s.size_patches.push_back({path, name, due});
        }
    }
}

template <typename T>
static T& GroupFor(std::vector<std::pair<std::wstring, T>>& groups, const std::wstring& key) {
    for (auto& group : groups) {
        if (group.first == key) return group.second;
    }
    groups.emplace_back(key, T{});
    return groups.back().second;
}

static bool WindowShowsFolder(AppState& s, const std::wstring& path) {
    bool shows = false;
    ForEachPane(s, [&](app::Pane& pane) {
        const app::Tab* tab = pane.ActiveTab();
        if (tab && tab->current_path == path) shows = true;
    });
    return shows;
}

// One window's share of a drain: the events go to the folders it shows (a
// folder may be shown in several windows; multi-window M6e). `shown`
// A share whose listing failed (or that went offline) has no rows to keep
// fresh. Polling it each second re-ran the listing and the logon: the banner
// and the empty-folder art flickered, and a closed sign-in prompt came back.
// F5, navigating or switching tabs opens it again.
static bool ShowsUnavailableShare(AppState& s, const std::wstring& path) {
    bool unavailable = false;
    ForEachPane(s, [&](app::Pane& pane) {
        const app::Tab* tab = pane.ActiveTab();
        if (tab && tab->current_path == path && (tab->net_readonly || !tab->snapshot)) unavailable = true;
    });
    return unavailable;
}

// collects the folders some window showed; DrainDirNotifies handles the rest
// once.
static void ApplyDirNotifiesToWindow(AppState& s, const std::vector<AppState::DirNotifyBatch>& batch,
                                     const std::vector<AppState::CoalescedSizePatch>& due, bool poll_unc,
                                     ULONGLONG now, std::vector<std::wstring>& shown) {
    bool changed = false;
    std::vector<std::wstring> tree_changes;
    for (const auto& item : batch) {
        if (item.overflow || std::any_of(item.events.begin(), item.events.end(),
                [](const auto& event) { return event.action != FILE_ACTION_MODIFIED; }))
            tree_changes.push_back(fs::NormalizePath(item.path));
    }
    for (const auto& patch : due) tree_changes.push_back(patch.path);
    std::sort(tree_changes.begin(), tree_changes.end());
    tree_changes.erase(std::unique(tree_changes.begin(), tree_changes.end()), tree_changes.end());
    for (const auto& path : tree_changes) {
        if (NoteDetailsTreeChange(s, path)) {
            shown.push_back(path);
            changed = true;
        }
    }
    // The watcher queues one batch per notification buffer; during a slow bulk
    // copy that is one or two events each, so thousands can pile up behind a
    // single tick. Group the whole drain per folder and patch each folder once.
    std::vector<std::pair<std::wstring, std::vector<fs::DirNotifyEvent>>> structural_by_path;
    std::vector<std::pair<std::wstring, std::vector<std::wstring>>> modified_by_path;
    std::vector<std::wstring> relisted;  // listings queued by this drain
    for (const auto& item : batch) {
        const std::wstring path = fs::NormalizePath(item.path);
        if (item.overflow) {
            ForEachPane(s, [&](app::Pane& pane) {
                auto* tab = pane.ActiveTab();
                if (tab && tab->explorer_handoff && tab->current_path == path)
                    ExplorerTakeoverProbeNavigation(s, tab, "watch-overflow", fs::ArmedAt(item.overflow, item.events) ? 1u : 0u);
            });
            // A newly armed watch reports one overflow for what it may have
            // missed while opening; a listing begun after its arm holds it all.
            const uint64_t armed_at = fs::ArmedAt(item.overflow, item.events);
            const auto trace_arm_branch = [&](const char* branch, bool arm_only) {
                ForEachPane(s, [&](app::Pane& pane) {
                    auto* tab = pane.ActiveTab();
                    if (tab && tab->explorer_handoff && tab->current_path == path)
                        TraceArmEligibility(s, *tab, branch, tab->pending_generation, arm_only,
                            (armed_at ? 1u : 0u) | (s.store.IsDirty(path) ? 2u : 0u));
                });
            };
            if (WindowShowsFolder(s, path)) {
                shown.push_back(path);
                if (armed_at != 0 && s.store.ListedSince(path, armed_at)) {
                    trace_arm_branch("watch-arm-already-listed", false);
                    // Nothing missed.
                } else if (armed_at != 0 && PathHasPendingRefresh(s, path)) {
                    // The running listing decides when it lands (TakeArmMissed).
                    trace_arm_branch("watch-arm-note-pending", !s.store.IsDirty(path));
                    s.store.NoteArm(path, armed_at);
                } else {
                    const bool arm_only = armed_at != 0 && !s.store.IsDirty(path);
                    trace_arm_branch("watch-arm-direct-refresh", arm_only);
                    DropSizePatches(s, path);
                    s.store.MarkDirty(path);
                    // A scan already in flight finishes and is shown first; the
                    // dirty mark then runs one more pass instead of discarding its work.
                    if (!PathHasPendingRefresh(s, path)) {
                        RefreshPathImpl(s, path, RefreshReason::Background, arm_only);
                        relisted.push_back(path);
                    }
                    changed = true;
                }
            }
            // The refresh re-enumerates; this drain's earlier events are moot.
            GroupFor(structural_by_path, path).clear();
            GroupFor(modified_by_path, path).clear();
            continue;
        }
        if (std::find(relisted.begin(), relisted.end(), path) != relisted.end()) {
            shown.push_back(path);  // reported before that listing was queued
            continue;
        }
        if (PathHasPendingRefresh(s, path)) {
            shown.push_back(path);
            // Only the validated fixture scope may reveal notification names.
            const auto scope = ExplorerTakeoverProbeScope(s);
            const bool trace_fixture = scope && fs::NormalizePath(scope->folder) == path;
            const auto trace_pending = [&](bool after) {
                if (!trace_fixture) return;
                ForEachPane(s, [&](app::Pane& pane) {
                    auto* tab = pane.ActiveTab();
                    if (!tab || !tab->explorer_handoff || tab->current_path != path) return;
                    char summary[128]{};
                    std::snprintf(summary, sizeof(summary), "pending-notify-dirty-%s count=%zu overflow=%u",
                        after ? "after" : "before", item.events.size(), item.overflow ? 1u : 0u);
                    ExplorerTakeoverProbeNavigation(s, tab, summary, s.store.IsDirty(path) ? 1u : 0u);
                    if (after) return;
                    const size_t limit = (std::min)(item.events.size(), size_t{8});
                    for (size_t i = 0; i < limit; ++i) {
                        const auto& event = item.events[i];
                        char name[768]{};
                        const int units = static_cast<int>((std::min)(event.name.size(), size_t{128}));
                        const int count = units ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                            event.name.data(), units, name, static_cast<int>(sizeof(name) - 1), nullptr, nullptr) : 0;
                        if (count > 0) for (int n = 0; n < count; ++n)
                            if (static_cast<unsigned char>(name[n]) < 32) name[n] = '?';
                        char reason[960]{};
                        std::snprintf(reason, sizeof(reason), "pending-notify-event index=%zu action=%lu arm=%llu name=%s truncated=%u",
                            i, event.action, static_cast<unsigned long long>(event.armed_at),
                            count > 0 ? name : "<empty-or-invalid>", event.name.size() > 128 ? 1u : 0u);
                        ExplorerTakeoverProbeNavigation(s, tab, reason, event.action);
                    }
                });
            };
            trace_pending(false);
            s.store.MarkDirty(path);
            trace_pending(true);
            continue;
        }
        auto& structural = GroupFor(structural_by_path, path);
        auto& modified = GroupFor(modified_by_path, path);
        for (const auto& event : item.events) {
            if (event.action == FILE_ACTION_MODIFIED) modified.push_back(event.name);
            else structural.push_back(event);
        }
    }
    for (const auto& [folder, names] : modified_by_path)
        QueueSizePatches(s, folder, names, now + 100);
    for (const auto& [folder, events] : structural_by_path) {
        if (events.empty() || !WindowShowsFolder(s, folder)) continue;
        shown.push_back(folder);
        if (!ApplyNotifiesToVisible(s, folder, events)) {
            DropSizePatches(s, folder);
            s.store.MarkDirty(folder);
            RefreshPath(s, folder);
        }
        changed = true;
    }

    // One snapshot copy per folder, not per modified file.
    std::vector<std::pair<std::wstring, std::vector<fs::DirNotifyEvent>>> due_by_path;
    for (const auto& patch : due) {
        if (!WindowShowsFolder(s, patch.path)) continue;
        shown.push_back(patch.path);
        if (PathHasPendingRefresh(s, patch.path)) {
            s.store.MarkDirty(patch.path);
            continue;
        }
        fs::DirNotifyEvent event;
        event.action = FILE_ACTION_MODIFIED;
        event.name = patch.name;
        size_t group = 0;
        while (group < due_by_path.size() && due_by_path[group].first != patch.path) ++group;
        if (group == due_by_path.size())
            due_by_path.emplace_back(patch.path, std::vector<fs::DirNotifyEvent>{});
        due_by_path[group].second.push_back(std::move(event));
    }
    for (const auto& [patch_path, events] : due_by_path) {
        if (!ApplyNotifiesToVisible(s, patch_path, events)) {
            s.store.MarkDirty(patch_path);
            RefreshPath(s, patch_path);
        }
        changed = true;
    }

    if (poll_unc) {
        for (const auto& path : VisibleFolderPaths(s)) {
            if (!fs::IsUncPath(path)) continue;
            if (s.watches.Armed(path) || PathHasPendingRefresh(s, path) || ShowsUnavailableShare(s, path)) continue;
            NoteDetailsTreeChange(s, path, true);
            RefreshPath(s, path);
            changed = true;
        }
    }
    if (changed && s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool DrainDirNotifies(AppState& s) {
    ++s.core.notify_async_round;
    const auto completed = s.core.notify_async.TakeReady(
        [&](std::function<void()> job) { EnqueueNotifyPreparation(s, std::move(job)); });
    for (const auto& result : completed) {
        bool visible = false;
        bool stale = result.fallback;
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ForEachPane(window, [&](app::Pane& pane) {
                const auto* tab = pane.ActiveTab();
                if (!tab || tab->current_path != result.path) return;
                visible = true;
                if (tab->pending_generation || std::none_of(result.guards.begin(), result.guards.end(),
                    [&](const auto& guard) { return guard.Matches(tab, tab->view_generation, tab->snapshot); }))
                    stale = true;
            });
        });
        if (!visible) { s.store.MarkDirty(result.path); continue; }
        if (!result.fallback) s.core.new_picture_probes.Observe(result.path, result.prepared, GetTickCount64());
        if (!stale) {
            app::ForEachWindowSharingCore(s, [&](AppState& window) {
                if (!WindowShowsFolder(window, result.path)) return;
                if (!ApplyNotifiesToVisible(window, result.path, result.prepared.events, &result.prepared)) stale = true;
                if (window.hwnd) InvalidateRect(window.hwnd, nullptr, FALSE);
            });
        }
        if (stale) {
            // A new listing/navigation owns its snapshot. Retain its generation;
            // the dirty mark requests another pass when an in-flight scan lands.
            s.store.MarkDirty(result.path);
            bool pending = false;
            app::ForEachWindowSharingCore(s, [&](AppState& window) {
                pending = pending || PathHasPendingRefresh(window, result.path);
            });
            if (!pending) RefreshPath(s, result.path);
        }
    }
    // The watches, their queue and the size patches are shared by every
    // window: take them once and hand them to each window.
    std::vector<AppState::DirNotifyBatch> incoming;
    {
        std::lock_guard<std::mutex> lock(s.notify_mu);
        incoming.swap(s.notify_queue);
    }
    const ULONGLONG now = GetTickCount64();
    // A folder that keeps changing (a bulk delete reports item by item) is
    // patched at most once per pace window instead of once per item.
    std::vector<AppState::DirNotifyBatch> batch;
    s.core.notify_pacer.Take(incoming, now, batch);
    const bool holding = s.core.notify_pacer.Holding();
    std::vector<AppState::CoalescedSizePatch> due;
    std::vector<AppState::CoalescedSizePatch> keep;
    due.reserve(s.size_patches.size());
    keep.reserve(s.size_patches.size());
    for (auto& patch : s.size_patches) {
        if (patch.due <= now) due.push_back(std::move(patch));
        else keep.push_back(std::move(patch));
    }
    s.size_patches = std::move(keep);
    s.core.new_picture_probes.Tick(now, [&](const auto& path, const auto& name) {
        due.push_back({path, name, now});
    });
    const bool poll_unc = now - s.last_unc_poll >= 1000;
    if (poll_unc) s.last_unc_poll = now;
    std::vector<std::wstring> shown;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        ApplyDirNotifiesToWindow(window, batch, due, poll_unc, now, shown);
    });
    // Folders no window shows (a background tab's cached listing) are only
    // marked stale, once.
    const auto was_shown = [&](const std::wstring& path) {
        return std::find(shown.begin(), shown.end(), path) != shown.end();
    };
    for (const auto& item : batch) {
        const std::wstring path = fs::NormalizePath(item.path);
        if (was_shown(path)) continue;
        if (item.overflow || std::any_of(item.events.begin(), item.events.end(), [](const fs::DirNotifyEvent& event) {
                return event.action != FILE_ACTION_MODIFIED;
            })) {
            DropSizePatches(s, path);
            s.store.MarkDirty(path);
        }
    }
    for (const auto& patch : due)
        if (!was_shown(patch.path)) s.store.MarkDirty(patch.path);
    return holding || !completed.empty();
}

void RestoreNavigationReturnSelection(AppState& s, app::Tab& tab,
                                             const std::wstring& childName) {
    if (childName.empty()) return;
    tab.pending_selected_name = childName;
    tab.pending_selected_names = { childName };
    tab.pending_selection_revision = tab.selection_revision;
    tab.pending_ensure_selection_visible = true;
    tab.pending_selection_revision = tab.selection_revision;

    if (!tab.snapshot) return;
    for (int i = 0; i < static_cast<int>(tab.EntryCount()); ++i) {
        const fs::DirEntry& entry = tab.EntryAt(static_cast<size_t>(i));
        if (!entry.is_dir || _wcsicmp(entry.name.c_str(), childName.c_str()) != 0) continue;
        tab.SelectOnly(i);
        tab.pending_selection_revision = tab.selection_revision;
        if (ActiveTab(s) == &tab) {
            EnsureRowVisible(s, tab, i);
            s.scrollTargetY = tab.scroll_y;
            s.scrollAnimating = false;
        }
        return;
    }
}

void NavigateTo(AppState& s, const std::wstring& path) {
    s.detailsPreview.Close();
    CancelFileClick(s);
    if (path.starts_with(app::kWorkspacePathPrefix)) {
        if (const auto index=app::WorkspacePathIndex(path,s.places.workspaces.size()))
            OpenWorkspace(s,static_cast<int>(*index));
        return;
    }
    if (OpenSystemNetworkShortcut(s, path)) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::wstring normalized;
    if (!NormalizeNavigationTarget(s, *tab, path, normalized)) return;
    if (normalized != tab->current_path && !fs::IsVirtualPath(normalized) && tab->content_results) {
        s.addressLiveDue = s.addressHistoryDue = 0;
        if (s.addressSearching) HideAddressEditor(s, false);
        if (tab->search_content_active) CancelActiveContentSearch(s, *tab);
        app::RememberContentNavigation(*tab);
    }
    const std::wstring returnedChild =
        app::NavigationReturnChildName(tab->current_path, normalized);
    tab->NavigateTo(normalized);
    // A phone or VFS folder is transient to the connected device / plugin mount.
    const bool ephemeral_virtual =
        fs::IsDevicePath(normalized) || pulse::extensions::vfs::IsVfsPath(normalized);
    if (!ephemeral_virtual) RecordSearchHistory(s, normalized);
    StartLoadingPath(s, *tab, normalized);
    tab->folder_permission.interactive = tab->pending_generation;
    SyncTaskbarWindowTitle(s);
    RestoreNavigationReturnSelection(s, *tab, returnedChild);
    RememberPath(s, normalized);
    if (!ephemeral_virtual) RecordRecentOpen(s, normalized, app::PlaceItemKind::Folder);
    s.timing.first_frame_recorded = false;
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void FocusPane(AppState& s, app::Pane* p) {
    if (!p || p == s.pane) return;
    CancelFileClick(s);
    if (s.addressSearching) HideAddressEditor(s, false);
    if (s.renameIndex >= 0) HideRenameOverlay(s, false);
    if (s.filterEditing) HideFilterEditor(s, true);
    for (auto& pane : Panes(s)) pane->focused = (pane.get() == p);
    s.pane = p;
    if (auto* layout = s.window_tabs.Active(); layout && ZoomedPane(*layout)) {
        for (size_t i = 0; i < layout->panes.size(); ++i)
            if (layout->panes[i].get() == p) layout->zoomed_pane_index = static_cast<int>(i);
    }
    SyncTaskbarWindowTitle(s);
    RememberLayoutFocus(s);
    app::Tab* tab = p->ActiveTab();
    if (tab) {
        s.scrollTargetY = tab->scroll_y;
        s.scrollAnimating = false;
        SyncVisibleWatches(s);
        QueueSnapshotValidation(s, *tab);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ApplyLayoutPreset(AppState& s, app::LayoutPreset preset) {
    if (IsSettingsTab(ActiveTab(s)) && preset != app::LayoutPreset::Single)
        return;
    DismissPaneLayoutControls(s);
    RestorePaneZoom(s);
    const size_t n = app::LayoutPresetCount(preset);
    std::wstring clone = L"C:\\";
    ui::ViewMode cloneView = ui::ViewMode::Details;
    ui::DetailsColumnWidths cloneColumns{};
    std::array<float, 4> cloneSearchColumns{};
    // New panes clone the focused folder, This PC included: its path is empty,
    // and it used to fall back to C:\ (#68).
    if (s.pane && s.pane->ActiveTab())
        clone = s.pane->ActiveTab()->current_path;
    if (s.pane && s.pane->ActiveTab()) {
        cloneView = s.pane->ActiveTab()->view_mode;
        cloneColumns = s.pane->ActiveTab()->details_column_dividers;
        cloneSearchColumns = s.pane->ActiveTab()->search_column_dividers;
    }
    while (Panes(s).size() < n) {
        auto p = std::make_unique<app::Pane>();
        p->focused = false;
        p->NewTab(clone);
        app::Tab* tab = p->ActiveTab();
        if (tab) {
            tab->view_mode = cloneView;
            tab->details_column_dividers = cloneColumns;
            tab->search_column_dividers = cloneSearchColumns;
        }
        Panes(s).push_back(std::move(p));
        if (tab) StartLoadingPath(s, *tab, clone);
    }
    // Presets retain the original pane order; hidden panes remain owned for restoration.
    const auto used = app::SelectLayoutPanes(Panes(s), nullptr, n);
    Root(s) = app::MakePresetTree(preset, used);
    LayoutOf(s) = preset;
    if (n != 2) {
        if (app::LayoutTab* lt = s.window_tabs.Active()) {
            lt->compare = false;
            lt->compare_diff_only = false;
        }
    }
    bool focusOk = false;
    for (app::Pane* p : used) if (p == s.pane) focusOk = true;
    if (!focusOk && !used.empty()) FocusPane(s, used[0]);
    if (s.targetPane) {
        bool targetOk = false;
        for (app::Pane* p : used) if (p == s.targetPane) targetOk = true;
        if (!targetOk) {
            s.targetPane = nullptr;
            for (auto& p : Panes(s)) p->target = false;
        }
    }
    RememberLayoutFocus(s);
    SyncVisibleWatches(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void SwapSplitPanes(AppState& s) {
    app::SplitContainer* root = Root(s).get();
    if (!root || root->is_leaf || !root->first || !root->second ||
        !root->first->is_leaf || !root->second->is_leaf) return;
    app::Pane* a = root->first->pane;
    app::Pane* b = root->second->pane;
    if (!a || !b || a == b) return;
    std::swap(root->first->pane, root->second->pane);
    // Ownership order decides the order when the layout changes later and on
    // restore, so it follows the tree.
    auto& owned = Panes(s);
    const auto find = [&owned](const app::Pane* pane) {
        return std::find_if(owned.begin(), owned.end(),
                            [pane](const std::unique_ptr<app::Pane>& p) { return p.get() == pane; });
    };
    const auto ia = find(a);
    const auto ib = find(b);
    if (ia != owned.end() && ib != owned.end()) std::iter_swap(ia, ib);
    // Compare inputs are recorded per side; swapping keeps the last pass valid.
    if (app::LayoutTab* lt = s.window_tabs.Active())
        std::swap(lt->compare_snap_a, lt->compare_snap_b);
    s.hoverPaneIndex = -1;
    s.dropPaneIndex = -1;
    RememberLayoutFocus(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// Two-pane folder compare
// ---------------------------------------------------------------------------
namespace {
bool CompareFolderPath(const app::Tab* tab) {
    return tab && tab->snapshot && !tab->content_results && !tab->current_path.empty() &&
           !fs::IsVirtualPath(tab->current_path);
}

std::vector<app::Pane*> VisiblePanes(AppState& s) {
    std::vector<app::Pane*> visible;
    if (Root(s)) Root(s)->CollectPanes(visible);
    return visible;
}

void ClearCompare(app::Tab& tab) {
    if (!tab.compare_marks && !tab.compare_diff_only) return;
    tab.compare_marks.reset();
    tab.compare_counts = {};
    tab.compare_diff_only = false;
    tab.view_compare_map.reset();
    tab.view_compare_base.reset();
    tab.view_compare_marks.reset();
}
} // namespace

bool FolderCompareAvailable(AppState& s) {
    const auto visible = VisiblePanes(s);
    return visible.size() == 2 && visible[0] && visible[1];
}

// Called at the start of every view-model build: cheap unless one of the two
// listings (or the hidden-file visibility) changed since the last pass.
void UpdateFolderCompare(AppState& s) {
    app::LayoutTab* lt = s.window_tabs.Active();
    if (!lt) return;
    const auto visible = VisiblePanes(s);
    app::Tab* a = nullptr;
    app::Tab* b = nullptr;
    bool active = lt->compare && visible.size() == 2 && visible[0] && visible[1];
    if (active) {
        a = visible[0]->ActiveTab();
        b = visible[1]->ActiveTab();
        active = CompareFolderPath(a) && CompareFolderPath(b);
    }
    for (auto& pane : lt->panes) {
        app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
        if (tab && (!active || (tab != a && tab != b))) ClearCompare(*tab);
    }
    if (!active) {
        lt->compare_snap_a.reset();
        lt->compare_snap_b.reset();
        lt->compare_visibility = -1;
        return;
    }
    a->compare_diff_only = lt->compare_diff_only;
    b->compare_diff_only = lt->compare_diff_only;
    const int visibility = (a->show_hidden_files ? 1 : 0) | (a->show_protected_os_files ? 2 : 0) |
                           (b->show_hidden_files ? 4 : 0) | (b->show_protected_os_files ? 8 : 0);
    if (a->compare_marks && b->compare_marks && lt->compare_snap_a == a->snapshot &&
        lt->compare_snap_b == b->snapshot && lt->compare_visibility == visibility)
        return;
    app::FolderCompareResult result = app::CompareFolderTabs(*a, *b);
    a->compare_marks = std::move(result.marks_a);
    b->compare_marks = std::move(result.marks_b);
    a->compare_counts = result.counts_a;
    b->compare_counts = result.counts_b;
    lt->compare_snap_a = a->snapshot;
    lt->compare_snap_b = b->snapshot;
    lt->compare_visibility = visibility;
}

static void ResetCompareScroll(AppState& s) {
    for (app::Pane* pane : VisiblePanes(s)) {
        if (app::Tab* tab = pane ? pane->ActiveTab() : nullptr) tab->scroll_y = 0.0f;
    }
    s.scrollTargetY = 0.0f;
    s.scrollAnimating = false;
}

void SetFolderCompare(AppState& s, bool on) {
    app::LayoutTab* lt = s.window_tabs.Active();
    if (!lt) return;
    if (on && !FolderCompareAvailable(s)) return;
    if (lt->compare_diff_only) ResetCompareScroll(s);
    lt->compare = on;
    lt->compare_diff_only = false;
    lt->compare_visibility = -1;
    UpdateFolderCompare(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ToggleCompareDiffOnly(AppState& s) {
    app::LayoutTab* lt = s.window_tabs.Active();
    if (!lt || !lt->compare) return;
    lt->compare_diff_only = !lt->compare_diff_only;
    ResetCompareScroll(s);
    UpdateFolderCompare(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Exactly two selected real folders -> their paths (else empty).
std::vector<std::wstring> SideBySideFolders(const app::Tab& tab) {
    std::vector<std::wstring> out;
    if (!tab.snapshot || tab.SelectedCount() != 2) return out;
    for (int index : tab.SelectedIndices()) {
        if (index < 0 || index >= static_cast<int>(tab.EntryCount())) return {};
        const fs::DirEntry& entry = tab.EntryAt(static_cast<size_t>(index));
        if (!entry.is_dir || entry.change_record_only || !entry.recycle_path.empty()) return {};
        std::wstring path = EntryFullPath(tab, index);
        if (path.empty() || fs::IsVirtualPath(path)) return {};
        out.push_back(std::move(path));
    }
    if (out.size() != 2) out.clear();
    return out;
}

// 并排对比: split left | right, A on the left, B on the right, compare on.
void OpenFoldersSideBySide(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || IsSettingsTab(tab)) return;
    const std::vector<std::wstring> folders = SideBySideFolders(*tab);
    if (folders.size() != 2) return;
    ApplyLayoutPreset(s, app::LayoutPreset::TwoVertical);
    const auto visible = VisiblePanes(s);
    if (visible.size() != 2 || !visible[0] || !visible[1]) return;
    FocusPane(s, visible[1]);
    NavigateTo(s, folders[1]);
    FocusPane(s, visible[0]);
    NavigateTo(s, folders[0]);
    if (app::LayoutTab* lt = s.window_tabs.Active()) {
        lt->compare = true;
        lt->compare_diff_only = false;
        lt->compare_visibility = -1;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void TransferToTarget(AppState& s, bool move) {
    if(DeferContentSelection(s,[=](AppState& v){TransferToTarget(v,move);})) return;
    app::Tab* src = ActiveTab(s);
    if (!src) return;
    const auto visible = VisiblePanes(s);
    app::Pane* target = app::ResolveTransferTarget(visible, s.pane, s.targetPane);
    if (!target || target == s.pane) return;
    const app::SelectionCaps caps = app::ComputeSelectionCaps(*src, &s.places);
    if (!(move ? caps.cut : caps.copy)) return;
    app::Tab* dst = target->ActiveTab();
    if (!dst || dst->current_path.empty()) return;
    // A phone on either side: Explorer's engine, as a Pulse task.
    if (IsDeviceTab(src) || IsDeviceTab(dst)) {
        uint64_t task = 0;
        std::vector<std::wstring> items = IsDeviceTab(src) ? SelectedShellIds(*src) : SelectedFullPaths(*src);
        if (!items.empty() && SubmitDeviceTransfer(s, std::move(items), dst->current_path, move, &task) &&
            !IsDeviceTab(dst))
            ArmArrivalSelection(s, target, task, 0);
        return;
    }
    if (fs::IsVirtualPath(dst->current_path) || dst->net_readonly ||
        app::IsUncServerRoot(dst->current_path)) return;
    std::vector<std::wstring> paths = SelectedFullPaths(*src, true);
    if (paths.empty()) return;
    const auto destinations = TreeTransferDestinationsForTab(*dst);
    bool moved = false;
    if (SubmitTreeTransfer(s, paths, destinations, move, target, &moved) && moved)
        s.cutPaths.clear();

}

std::vector<std::wstring> WindowTransferFolders(AppState& s) {
    std::vector<std::wstring> folders;
    const app::Tab* source = ActiveTab(s);
    const std::wstring here = source ? source->current_path : std::wstring{};
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        if (&window == &s) return;
        std::vector<const app::Tab*> shown{ActiveTab(window)};  // its focused pane first, then the others
        for (app::Pane* pane : VisiblePanes(window)) shown.push_back(pane ? pane->ActiveTab() : nullptr);
        for (const app::Tab* tab : shown) {
            if (folders.size() >= app::kMaxWindowTransferTargets) return;
            // A writable phone folder takes items too (SubmitDeviceTransfer).
            const bool phone = IsDeviceTab(tab) && app::DeviceRegistry::Instance().FolderWritable(tab->current_path);
            if (!tab || tab->current_path.empty() || (fs::IsVirtualPath(tab->current_path) && !phone) ||
                tab->net_readonly || app::IsUncServerRoot(tab->current_path)) continue;
            const auto same = [&](const std::wstring& path) { return _wcsicmp(path.c_str(), tab->current_path.c_str()) == 0; };
            if (same(here) || std::any_of(folders.begin(), folders.end(), same)) continue;
            folders.push_back(tab->current_path);
        }
    });
    return folders;
}

std::vector<std::wstring> PaneTransferFolders(AppState& s) {
    std::vector<std::wstring> folders;
    const app::Tab* source = ActiveTab(s);
    const std::wstring here = source ? source->current_path : std::wstring{};
    const auto visible = VisiblePanes(s);
    std::vector<app::Pane*> order;
    if (app::Pane* target = app::ResolveTransferTarget(visible, s.pane, s.targetPane)) order.push_back(target);
    for (app::Pane* pane : visible)
        if (pane && pane != s.pane && std::find(order.begin(), order.end(), pane) == order.end()) order.push_back(pane);
    for (app::Pane* pane : order) {
        if (folders.size() >= app::kMaxWindowTransferTargets) break;
        const app::Tab* tab = pane->ActiveTab();
        if (!tab || tab->current_path.empty()) continue;
        const bool phone = IsDeviceTab(tab) && app::DeviceRegistry::Instance().FolderWritable(tab->current_path);
        if ((fs::IsVirtualPath(tab->current_path) && !phone) || tab->net_readonly ||
            app::IsUncServerRoot(tab->current_path)) continue;
        const auto same = [&](const std::wstring& path) { return _wcsicmp(path.c_str(), tab->current_path.c_str()) == 0; };
        if (same(here) || std::any_of(folders.begin(), folders.end(), same)) continue;
        folders.push_back(tab->current_path);
    }
    return folders;
}

app::Pane* OtherPaneForOpen(AppState& s) {
    const auto visible = VisiblePanes(s);
    if (visible.size() < 2 || !s.pane) return nullptr;
    if (app::Pane* target = app::ResolveTransferTarget(visible, s.pane, s.targetPane)) return target;
    const auto it = std::find(visible.begin(), visible.end(), s.pane);
    if (it == visible.end()) return nullptr;
    return std::next(it) == visible.end() ? visible.front() : *std::next(it);
}

bool OpenInOtherPane(AppState& s, const std::wstring& path) {
    app::Pane* other = OtherPaneForOpen(s);
    if (!other || path.empty()) return false;
    FocusPane(s, other);
    NavigateTo(s, path);
    return true;
}

void TransferSelectionToFolder(AppState& s, const std::wstring& folder, bool move) {
    if (DeferContentSelection(s, [=](AppState& v) { TransferSelectionToFolder(v, folder, move); })) return;
    app::Tab* src = ActiveTab(s);
    if (!src || folder.empty()) return;
    const app::SelectionCaps caps = app::ComputeSelectionCaps(*src, &s.places);
    if (!(move ? caps.cut : caps.copy)) return;
    // A phone on either side: Explorer's engine, as a Pulse task.
    if (IsDeviceTab(src) || fs::IsDevicePath(folder)) {
        std::vector<std::wstring> items = IsDeviceTab(src) ? SelectedShellIds(*src) : SelectedFullPaths(*src);
        if (!items.empty()) SubmitDeviceTransfer(s, std::move(items), folder, move);
        return;
    }
    if (fs::IsVirtualPath(folder) || app::IsUncServerRoot(folder)) return;
    std::vector<std::wstring> paths = SelectedFullPaths(*src, true);
    if (paths.empty()) return;
    ops::OpRequest req;
    req.type = move ? ops::OpType::Move : ops::OpType::Copy;
    req.dest_dir = folder;
    req.sources = std::move(paths);
    if (move) s.cutPaths.clear();
    uint64_t task = 0;
    if (!SubmitWithConflictResolution(s, std::move(req), &task)) return;
    // #58-13: select them where they land, in the window that shows the folder.
    const std::wstring target = fs::NormalizePath(folder);
    bool armed = false;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        for (app::Pane* pane : VisiblePanes(window)) {
            const app::Tab* shown = pane ? pane->ActiveTab() : nullptr;
            if (armed || !shown || _wcsicmp(fs::NormalizePath(shown->current_path).c_str(), target.c_str()) != 0)
                continue;
            ArmArrivalSelection(window, pane, task, 0);
            armed = true;
        }
    });
}

void CycleFocus(AppState& s) {
    if (!Root(s)) return;
    std::vector<app::Pane*> vis;
    Root(s)->CollectPanes(vis);
    if (vis.size() < 2) return;
    int i = 0;
    for (; i < static_cast<int>(vis.size()); ++i) if (vis[static_cast<size_t>(i)] == s.pane) break;
    FocusPane(s, vis[static_cast<size_t>((i + 1) % static_cast<int>(vis.size()))]);
}

void MarkTargetPane(AppState& s) {
    if (!s.pane) return;
    s.targetPane = s.pane;
    for (auto& p : Panes(s)) p->target = (p.get() == s.pane);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
void SortBy(AppState& s, ui::SortColumn col) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const auto direction = tab->sort_column == col && tab->sort_direction == ui::SortDirection::Asc
        ? ui::SortDirection::Desc : ui::SortDirection::Asc;
    SetSort(s, col, direction);
}
void SetSort(AppState& s, ui::SortColumn col, ui::SortDirection direction) {
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::wstring kind;
    if (app::ParsePulsePath(tab->current_path, &kind, nullptr) &&
        kind == L"recent") {
        return;
    }
    const bool was_relevance = tab->search_relevance;
    tab->search_relevance = false;
    if (!was_relevance && tab->sort_column == col && tab->sort_direction == direction) return;
    tab->sort_column = col;
    tab->sort_direction = direction;
    // Real folders remember the choice; virtual views are rejected by the key
    // and search result orders never become a folder preference.
    if (!tab->content_results && !tab->search_content_active &&
        s.appPrefs.folder_sorts.Set(tab->current_path, { col, direction }))
        s.appPrefs.Save();
    if(tab->content_results) {
        if(tab->selected_index>=0 && static_cast<size_t>(tab->selected_index)<tab->EntryCount())
            tab->search_preserve_selection=tab->EntryAt(static_cast<size_t>(tab->selected_index)).full_path;
        tab->ClearSelection();
        index::ContentSearchRequest order;
        ConfigureContentSort(*tab,order);
        tab->content_sort_override=true;
        tab->content_results->SetSort(order.sort,order.sort_desc);
        RefreshContentResults(s);
    } else if (tab->search_content_active) {
        // Apply the chosen order when the first result store arrives.
        tab->content_sort_override = true;
    } else RefreshActiveTab(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
void SetFolderSort(AppState& s, int mode) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || mode < 0 || mode > 2) return;
    std::wstring kind;
    if (app::ParsePulsePath(tab->current_path, &kind, nullptr) &&
        kind == L"recent") {
        return;
    }
    const app::FolderSortMode before = tab->EffectiveFolderSort();
    tab->folder_sort = mode;
    // Only this folder: other folders keep their own choice or the settings
    // default. Virtual views are rejected by the key and keep it on the tab.
    if (!tab->content_results && !tab->search_content_active &&
        s.appPrefs.folder_sorts.SetFolderMode(tab->current_path, mode))
        s.appPrefs.Save();
    // Content search results take their order from the index.
    if (tab->EffectiveFolderSort() != before && !tab->content_results && !tab->search_content_active)
        RefreshActiveTab(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
void SetGroupBy(AppState& s, int group_by) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || tab->content_results) return;
    std::wstring kind;
    const bool pulse_view = app::ParsePulsePath(tab->current_path, &kind, nullptr);
    const bool recent = pulse_view && kind == L"recent";
    // Search results and tag views span folders: they group by Location.
    // The recycle bin groups by deleted date (mtime) or original folder.
    const bool multi = pulse_view && (kind == L"search" || kind == L"saved-search" ||
                                      app::IsTagViewKind(kind) || kind == L"recycle");
    const bool vfs_folder = pulse::extensions::vfs::IsVfsPath(tab->current_path);
    if (!recent && !multi && !vfs_folder && (tab->current_path.empty() || fs::IsVirtualPath(tab->current_path))) return;
    const app::GroupBy by = app::GroupByFromInt(group_by);
    // Tag groups need one parent folder; Recent keeps its opened-time order.
    if ((recent || multi) && (by == app::GroupBy::Tag || app::IsMediaGroup(by) || app::IsExtensionGroup(by))) return;
    if (vfs_folder && (by == app::GroupBy::Tag || app::IsMediaGroup(by))) return;
    if (!multi && by == app::GroupBy::Location) return;
    SyncTagGroups(s);
    if (s.appPrefs.folder_groups.Set(tab->current_path, by)) s.appPrefs.Save();
    group_by = static_cast<int>(by);
    // Icon grids draw groups too; only List and a photo wall cannot, so those
    // switch to Details.
    if (group_by != 0 && (!ui::ShowsGroups(tab->view_mode) ||
                          (tab->wall && ui::IsZoomIconMode(tab->view_mode))))
        SetViewMode(s, ui::ViewMode::Details);
    const int old_group = tab->EffectiveGroup();
    tab->group_by = group_by;
    if (tab->EffectiveGroup() == old_group) {
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    tab->scroll_y = 0.0f;
    s.scrollTargetY = 0.0f;
    s.scrollAnimating = false;
    // Recent keeps its opened-time order (already date-contiguous); folders re-sort.
    if (!recent) RefreshActiveTab(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// 网盘程序入口 (This PC): a launcher that names a folder opens it here; the
// others start their program the way Explorer does (shell:::{CLSID}). Test
// instances only log the request (no real shell actions in tests).
static void OpenThisPcLauncher(AppState& s, const fs::DirEntry& e) {
    const std::wstring_view prefix = app::kThisPcLauncherPrefix;
    if (!std::wstring_view(e.full_path).starts_with(prefix)) return;
    if (const std::wstring folder = app::ThisPcLauncherFolder(e.full_path); !folder.empty()) {
        NavigateTo(s, folder);
        return;
    }
    wchar_t data[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", data, ARRAYSIZE(data));
    if (n > 0 && n < ARRAYSIZE(data)) {
        const std::wstring log = std::wstring(data) + L"\\launched.txt";
        FILE* f = nullptr;
        if (_wfopen_s(&f, log.c_str(), L"a, ccs=UTF-8") == 0 && f) {
            fwprintf(f, L"%ls\n", e.full_path.c_str());
            fclose(f);
        }
        return;
    }
    // Off the UI thread: the shell may take a moment to start the program.
    std::thread([owner = s.hwnd, file = e.full_path] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_NOASYNC;
        info.hwnd = owner;
        info.lpFile = file.c_str();
        info.nShow = SW_SHOWNORMAL;
        ShellExecuteExW(&info);
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

void OpenSelected(AppState& s, bool folder_in_new_window) {
    if(DeferContentSelection(s,[=](AppState& v){OpenSelected(v, folder_in_new_window);})) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot) return;
    const auto recycle = app::RecycleSelectionOf(*tab);
    if (recycle == app::RecycleSelection::All) { RestoreSelected(s); return; }
    if (recycle == app::RecycleSelection::Mixed) return;
    const auto indices = tab->SelectedIndices();
    if (indices.empty()) return;
    const auto open_folder = [&](const std::wstring& path) {
        if (folder_in_new_window) OpenPulseWindow(s, WindowInit{path});
        else NavigateTo(s, path);
    };
    if (indices.size() == 1) {
        const fs::DirEntry& e = tab->EntryAt(static_cast<size_t>(indices[0]));
        if (e.change_record_only) return;
        if (e.pc_launcher) {
            OpenThisPcLauncher(s, e);
            return;
        }
        if (e.pc_device & fs::kPcDevicePlaceholder) {
            ShowDeviceHelp(s);  // "no phone connected": how to make it show up
            return;
        }
        if (e.pc_device) {
            // A phone: its storages, or straight into the only one.
            const auto where = fs::ParseDevicePath(e.full_path);
            std::wstring target = e.full_path;
            for (const auto& device : app::DeviceRegistry::Instance().Devices())
                if (where && device.key == where->device && !device.locked) target = fs::DeviceOpenTarget(device);
            NavigateTo(s, target);
            return;
        }
        // Phone files open the way Explorer opens them (its default verb
        // copies the file to a temporary folder first); folders browse.
        if (!e.is_dir && fs::IsDevicePath(e.full_path)) {
            if (!e.shell_id.empty()) RunDeviceVerb(s, {e.shell_id}, L"");
            return;
        }
        // A folder shortcut browses its folder here. A file shortcut opens as
        // itself, as in Explorer: its arguments, start-in folder, run-as and
        // Windows Installer's install-on-demand only apply that way.
        if (!e.link_target.empty() && e.link_target_is_dir) {
            open_folder(e.link_target);
            return;
        }
        std::wstring full = EntryFullPath(*tab, indices[0]);
        if (e.is_dir) open_folder(full);
        else if (pulse::extensions::vfs::IsVfsPath(full)) {
            OpenVfsFileAsync(s, full, e.name);
        } else if (e.link_target.empty() && IsExtensionPackageFilePath(full) && OpenExtensionPackageInStore(s, full)) {
            RecordRecentOpen(s, full, app::PlaceItemKind::File);
        } else {
            s.ops.OpenWith(full);
            RecordRecentOpen(s, full, app::PlaceItemKind::File);
        }
        return;
    }
    std::vector<std::wstring> device_files;
    size_t vfs_open_count = 0;
    for (int index : indices) {
        const fs::DirEntry& e = tab->EntryAt(static_cast<size_t>(index));
        if (!e.is_dir && !e.pc_device && fs::IsDevicePath(e.full_path)) {
            if (!e.shell_id.empty()) device_files.push_back(e.shell_id);
            continue;  // opened together below, as Explorer opens a selection
        }
        if (e.change_record_only || e.pc_launcher || e.pc_device || fs::IsDevicePath(e.full_path))
            continue;  // like folders: one at a time
        if (e.is_dir || (!e.link_target.empty() && e.link_target_is_dir)) continue;
        std::wstring full = EntryFullPath(*tab, index);
        if (!full.empty()) {
            if (pulse::extensions::vfs::IsVfsPath(full)) {
                if (vfs_open_count < 8) {
                    OpenVfsFileAsync(s, full, e.name);
                    ++vfs_open_count;
                }
            } else {
                s.ops.OpenWith(full);
                RecordRecentOpen(s, full, app::PlaceItemKind::File);
            }
        }
    }
    if (!device_files.empty()) RunDeviceVerb(s, std::move(device_files), L"");
}

void OpenPath(AppState& s, const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        NavigateTo(s, path);
    } else if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
               IsExtensionPackageFilePath(path) &&
               OpenExtensionPackageInStore(s, path)) {
        RecordRecentOpen(s, path, app::PlaceItemKind::File);
    } else {
        s.ops.OpenWith(path);
        RecordRecentOpen(s, path, app::PlaceItemKind::File);
    }
}

bool HandlePaneBannerPress(AppState& s, const ui::HitTestResult& hit) {
    if (hit.region != ui::HitTestResult::PaneBannerButton) return false;
    using A = ui::PaneBannerAction;
    switch (static_cast<A>(hit.index)) {
    case A::ExpandRelated:
    case A::CollapseRelated: {
        auto* tab = ActiveTab(s);
        if (!tab || !tab->content_results || !tab->content_results->RelatedCount()) break;
        tab->ClearSelection();
        tab->scroll_y = 0;
        tab->content_results->ShowRelated(static_cast<A>(hit.index) == A::ExpandRelated,
            app::ContentFilter(tab->filter_text, s.places));
        break;
    }
    case A::Retry: {
        const auto* tab = ActiveTab(s);
        if (tab && tab->banner_title == l10n::Get(l10n::StringId::LocalFolderPermissionTitle))
            RefreshFolderFromUser(s);
        else
            RefreshActiveTab(s);
        break;
    }
    case A::Reconnect:
    case A::Unlock:
    case A::Refresh:
        RefreshActiveTab(s);
        break;
    case A::GoUp:
        GoUp(s);
        break;
    case A::OpenNativeFolder: {
        const auto* tab = ActiveTab(s);
        if (!tab || tab->banner_title != l10n::Get(l10n::StringId::LocalFolderPermissionTitle)) break;
        OpenNativePermissionFolder(s, tab->current_path);
        break;
    }
    case A::LanRescan:
        RequestLanDiscovery(s, true);
        break;
    case A::NetworkSettings: {
        HINSTANCE opened = ShellExecuteW(s.hwnd, L"open", L"ms-settings:network-advancedsettings",
            nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(opened) <= 32) {
            opened = ShellExecuteW(s.hwnd, L"open", L"control.exe",
                L"/name Microsoft.NetworkAndSharingCenter", nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(opened) <= 32)
                ShellExecuteW(s.hwnd, L"open", L"ms-settings:network-status",
                    nullptr, nullptr, SW_SHOWNORMAL);
        }
        break;
    }
    case A::DupRecycle:
    case A::DupRule:
    case A::DupCancel:
        app::dup::BannerPress(s, static_cast<A>(hit.index));
        break;
    case A::Dismiss:
        if (app::Tab* tab = ActiveTab(s)) {
            tab->banner_title.clear();
            tab->banner_message.clear();
            tab->tag_ads_notice = {};
        }
        break;
    default:
        break;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

void GoUp(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    if (IsRecycleTab(tab)) {
        NavigateTo(s, L"");
        return;
    }
    if (fs::IsDevicePath(tab->current_path)) {
        NavigateTo(s, DeviceUpTarget(tab->current_path));
        return;
    }
    if (pulse::extensions::vfs::IsVfsPath(tab->current_path)) {
        if (const auto up = pulse::extensions::vfs::ParentVfsPath(tab->current_path)) {
            NavigateTo(s, *up);
        } else if (tab->CanGoBack()) {
            GoBack(s);
        }
        return;
    }
    if (fs::IsVirtualPath(tab->current_path)) {
        if (tab->CanGoBack()) GoBack(s);
        return;
    }
    // This PC is the top: nothing is above it. ParentPath throws for the empty
    // path (and for one that does not normalize), which ended the process when
    // Up, Alt+Up or a blank double-click reached here from This PC (#146).
    if (tab->current_path.empty()) return;
    // ParentPath answers in normalized form; compare like with like so an
    // unnormalized C:\ is still seen as a root (#68).
    const std::wstring current = fs::NormalizePath(tab->current_path);
    if (current.empty()) return;
    const std::wstring up = fs::ParentPath(current);
    if (_wcsicmp(up.c_str(), current.c_str()) != 0) NavigateTo(s, up);
    else if (!current.empty()) NavigateTo(s, L""); // drive root -> This PC
}

void GoBack(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->CanGoBack()) return;
    s.addressLiveDue = s.addressHistoryDue = 0;
    if (s.addressSearching) HideAddressEditor(s, false);
    if (tab->search_content_active) CancelActiveContentSearch(s, *tab);
    app::RememberContentNavigation(*tab);
    const std::wstring from = tab->current_path;
    std::wstring path = tab->GoBack();
    StartLoadingPath(s, *tab, path, PathLoadReason::History);
    RecordRecentOpen(s, path, app::PlaceItemKind::Folder);
    RestoreNavigationReturnSelection(
        s, *tab, app::NavigationReturnChildName(from, path));
    s.timing.first_frame_recorded = false;
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void GoForward(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->CanGoForward()) return;
    s.addressLiveDue = s.addressHistoryDue = 0;
    if (s.addressSearching) HideAddressEditor(s, false);
    if (tab->search_content_active) CancelActiveContentSearch(s, *tab);
    app::RememberContentNavigation(*tab);
    std::wstring path = tab->GoForward();
    StartLoadingPath(s, *tab, path, PathLoadReason::History);
    RecordRecentOpen(s, path, app::PlaceItemKind::Folder);
    s.timing.first_frame_recorded = false;
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool IsSettingsTab(const app::Tab* tab) {
    if (!tab) return false;
    std::wstring kind;
    return app::ParsePulsePath(tab->current_path, &kind, nullptr) && kind == L"settings";
}

std::wstring NewTabPath(const AppState& s) {
    const app::Tab* tab = s.pane ? s.pane->ActiveTab() : nullptr;
    std::wstring current;
    if (!tab || IsSettingsTab(tab) || tab->current_path.empty()) {
        const auto recent = s.places.RecentFolderPaths(1);
        current = recent.empty() ? L"C:\\" : recent.front();
    } else {
        current = tab->current_path;
    }
    return app::NewTabLocation(s.appPrefs, current);
}

void OpenNewTab(AppState& s) {
    OpenTabAt(s, NewTabPath(s));
}

void OpenTabAt(AppState& s, const std::wstring& path) {
    if (!path.empty()) {
        NewTab(s, path);
        return;
    }
    // Preserve the explicit virtual location before binding/loading the tab.
    RememberLayoutFocus(s);
    s.window_tabs.NewTabAtLocation(s.window_tabs.items.size(), path);
    BindCurrentLayout(s);
    if (app::Tab* tab = ActiveTab(s)) StartLoadingPath(s, *tab, std::wstring());
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void NewTab(AppState& s, const std::wstring& path) {
    if (OpenSystemNetworkShortcut(s, path)) return;
    RememberLayoutFocus(s);
    s.window_tabs.NewTab(path.empty() ? L"C:\\" : path);
    BindCurrentLayout(s);
    if (app::Tab* tab = ActiveTab(s)) {
        StartLoadingPath(s, *tab, tab->current_path);
        RecordRecentOpen(s, tab->current_path, app::PlaceItemKind::Folder);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

namespace {
constexpr ULONGLONG kTabFlashMs = 900;

// Window-tab index whose pane currently shows `path`, or -1.
int FindFolderTab(AppState& s, const std::wstring& path, app::Pane** pane_out) {
    // The external Recycle Bin verb opens a single canonical view. Preserve
    // the existing behavior for other virtual locations and This PC.
    if (s.window_tabs.items.empty() || path.empty() ||
        (fs::IsVirtualPath(path) && !fs::IsRecycleViewPath(path))) return -1;
    const std::wstring normalized = fs::NormalizePath(path);
    for (size_t i = 0; i < s.window_tabs.items.size(); ++i) {
        app::LayoutTab& layout = *s.window_tabs.items[i];
        for (auto* pane : layout.VisiblePanes()) {
            const app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
            if (!tab || tab->current_path.empty()) continue;
            const std::wstring tab_path = fs::NormalizePath(tab->current_path);
            if (_wcsicmp(tab_path.c_str(), normalized.c_str()) != 0) continue;
            if (pane_out) *pane_out = pane;
            return static_cast<int>(i);
        }
    }
    return -1;
}

void FlashTab(AppState& s, size_t index) {
    if (index >= s.window_tabs.items.size()) return;
    s.tabFlashKey = s.window_tabs.items[index].get();
    s.tabFlashAt = GetTickCount64();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
} // namespace

bool SyncTagGroups(AppState& s) {
    const uint64_t revision = s.places.TagRevision();
    if (s.tagGroupsRevision == revision && app::CurrentTagCatalog()) return false;
    s.tagGroupsRevision = revision;
    auto snapshot = std::make_shared<app::TagCatalogSnapshot>();
    snapshot->revision = revision;
    std::unordered_map<std::wstring, int> primary;
    for (size_t i = 0; i < s.places.tags.size(); ++i) {
        const app::ColorTag& tag = s.places.tags[i];
        snapshot->tags.push_back({tag.name, tag.rgb});
        for (const auto& path : tag.paths) {
            if (path.empty() || fs::IsVirtualPath(path)) continue;
            std::wstring key = fs::NormalizePath(path);
            for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
            primary.try_emplace(std::move(key), static_cast<int>(i));  // first tag wins
        }
    }
    snapshot->paths.assign(primary.begin(), primary.end());
    app::PublishTagCatalog(std::move(snapshot));
    return true;
}

float TabFlashAmount(const AppState& s, const app::LayoutTab* key) {
    if (!key || key != s.tabFlashKey) return 0.0f;
    const ULONGLONG elapsed = GetTickCount64() - s.tabFlashAt;
    if (elapsed >= kTabFlashMs) return 0.0f;
    // Two soft pulses.
    const float x = std::sin(3.14159265f * static_cast<float>(elapsed) / (kTabFlashMs / 2.0f));
    return x * x;
}

bool TickTabFlash(AppState& s) {
    if (!s.tabFlashKey) return false;
    if (GetTickCount64() - s.tabFlashAt >= kTabFlashMs) s.tabFlashKey = nullptr;
    return true;  // one more frame clears the overlay
}

void OpenFolderTab(AppState& s, const std::wstring& path) {
    if (!ActivateExistingFolderTab(s, path)) NewTab(s, path);
}

void SelectNameInTab(AppState& s, app::Tab& tab, const std::wstring& name, bool direct_reveal) {
    tab.pending_external_reveal_name = direct_reveal ? name : std::wstring{};
    tab.pending_selected_names = {name};
    tab.pending_selected_name = name;
    tab.pending_selection_revision = tab.selection_revision;
    tab.pending_ensure_selection_visible = true;
    tab.pending_selection_revision = tab.selection_revision;
    if (!tab.snapshot || (direct_reveal && tab.snapshot_path != tab.current_path)) return;
    const auto& entries = *tab.snapshot;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (_wcsicmp(entries[i].name.c_str(), name.c_str()) != 0 ||
            !tab.EntryVisible(static_cast<int>(i))) continue;
        tab.SelectOnly(static_cast<int>(i));
        tab.pending_selection_revision = tab.selection_revision;
        if (direct_reveal && !tab.pending_generation) tab.pending_external_reveal_name.clear();
        EnsureRowVisible(s, tab, static_cast<int>(i));
        return;
    }
    // A warm tab may not yet include a newly created target. Start one
    // listing if no request is already outstanding; the explicit one-shot
    // survives changes of generation but not a deliberate user selection.
    if (direct_reveal && !tab.pending_generation && !tab.current_path.empty() &&
        !fs::IsVirtualPath(tab.current_path)) RefreshPath(s, tab.current_path, RefreshReason::FileChange);
}

void NewBackgroundTab(AppState& s, const std::wstring& path) {
    if (OpenSystemNetworkShortcut(s, path)) return;
    const app::LayoutTab* opener = s.window_tabs.Active();
    if (path.empty() || !opener) {
        NewTab(s, path);
        return;
    }
    // Already open: point at it without stealing focus.
    if (const int existing = FindFolderTab(s, path, nullptr); existing >= 0) {
        FlashTab(s, static_cast<size_t>(existing));
        return;
    }
    if (s.backgroundTabOpener != opener) {
        s.backgroundTabOpener = opener;
        s.backgroundTabRun = 0;
    }
    RememberLayoutFocus(s);
    app::LayoutTab& added = s.window_tabs.NewTabAt(s.window_tabs.active + 1 + s.backgroundTabRun, path);
    ++s.backgroundTabRun;
    // Stay on the opener; NewTabAt activated the new tab.
    for (size_t i = 0; i < s.window_tabs.items.size(); ++i) {
        if (s.window_tabs.items[i].get() == opener) {
            s.window_tabs.active = i;
            break;
        }
    }
    if (app::Tab* tab = added.ActiveFolder()) {
        StartLoadingPath(s, *tab, tab->current_path);
        RecordRecentOpen(s, tab->current_path, app::PlaceItemKind::Folder);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// A page restored to where it was left: the window may have grown since, so
// the offset is kept inside the page.
static void ClampSettingsScroll(AppState& s) {
    if (s.settings.scroll() <= 0.0f || !IsSettingsTab(ActiveTab(s))) return;
    const auto vm = BuildVm(s, false);
    const float w = static_cast<float>(s.compositor.Width());
    const float h = static_cast<float>(s.compositor.Height());
    if (w <= 0.0f || h <= 0.0f) return;
    s.settings.SetScroll(s.settings.scroll(), s.renderer.SettingsMaxScroll(vm, w, h));
}

void OpenSettingsTab(AppState& s, int page) {
    if (!s.settingsDiscovery.navigating) app::ResetSettingsPlace(s);
    if (!IsSettingsTab(ActiveTab(s))) s.settings.set_return_tab(s.window_tabs.Active());
    s.settings.SelectPage(page);
    const std::wstring path = app::MakeSettingsPath(
        app::SettingsController::PageName(s.settings.page()));
    if (page == 1) s.index.RefreshVolumesAsync();
    if (page == 5) ui::DetectPreviewCodecs(true, s.hwnd);
    for (size_t i = 0; i < s.window_tabs.items.size(); ++i) {
        app::LayoutTab& layout = *s.window_tabs.items[i];
        bool found = false;
        for (auto& pane : layout.panes) {
            if (IsSettingsTab(pane->ActiveTab())) { found = true; break; }
        }
        if (!found) continue;
        SwitchTab(s, i);
        ApplyLayoutPreset(s, app::LayoutPreset::Single);
        if (app::Tab* tab = ActiveTab(s)) {
            tab->current_path = path;
            tab->virtual_title = l10n::Get(l10n::StringId::Settings);
        }
        s.settings.SelectPage(page);
        if (page == 1) s.index.RefreshVolumesAsync();
    if (page == 5) ui::DetectPreviewCodecs(true, s.hwnd);
        ClampSettingsScroll(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    NewTab(s, path);
    ApplyLayoutPreset(s, app::LayoutPreset::Single);
    if (app::Tab* tab = ActiveTab(s))
        tab->virtual_title = l10n::Get(l10n::StringId::Settings);
    ClampSettingsScroll(s);
}
void CloseSettings(AppState& s) {
    if (!IsSettingsTab(ActiveTab(s))) return;
    const size_t active = s.window_tabs.active;
    const size_t count = s.window_tabs.items.size();
    size_t target = count;
    for (size_t i = 0; i < count; ++i)
        if (i != active && s.window_tabs.items[i].get() == s.settings.return_tab()) target = i;
    if (target == count) target = active > 0 ? active - 1 : active + 1;
    s.settings.set_return_tab(nullptr);
    // BindCurrentLayout drops the settings tab once another tab is active.
    if (target < count) SwitchTab(s, target);
    else NewTab(s, NewTabPath(s));  // settings was the only tab
}

void CloseLayoutTab(AppState& s, size_t idx) {
    if (idx >= s.window_tabs.items.size()) return;
    if (const auto& transaction = s.window_tabs.items[idx]->explorer_transaction) {
        transaction->handoff->Cancel();
        const auto phase = transaction->handoff->state.load();
        if (phase == app::HandoffState::Closing || phase == app::HandoffState::Closed) return;
    }
    if (app::LastTabClosesWindow(s.window_tabs.items.size(), s.window_tabs.items[idx]->pinned,
                                 s.appPrefs.close_window_with_last_tab)) {
        PostMessageW(s.hwnd, WM_CLOSE, 0, 0);
        return;
    }
    RememberLayoutFocus(s);
    if (s.window_tabs.items.size() > 1 && !s.window_tabs.items[idx]->pinned) {
        RememberClosingTabs(s, {idx});  // Ctrl+Shift+T brings it back (M7f)
        for (const auto& pane : s.window_tabs.items[idx]->panes)
            DropLiveNetworkSearch(s, pane->view.search_session_id);
    }
    s.window_tabs.CloseTab(idx);
    BindCurrentLayout(s);
    RevalidateVisibleFolders(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void CloseActiveTab(AppState& s) {
    CloseLayoutTab(s, s.window_tabs.active);
}

void SwitchTab(AppState& s, size_t idx) {
    if (idx >= s.window_tabs.items.size()) return;
    DismissPaneLayoutControls(s);
    if (auto& transaction = s.window_tabs.items[idx]->explorer_transaction) {
        transaction->handoff->Cancel();
        const auto phase = transaction->handoff->state.load();
        if (phase == app::HandoffState::Closing || phase == app::HandoffState::Closed) return;
        transaction->user_interacted = true;
    }
    CancelFileClick(s);
    if (s.addressSearching) HideAddressEditor(s, false);
    RememberLayoutFocus(s);
    // MRU records activation, even when several switches precede the next paint.
    app::ObserveTabMru(s.tabMru, s.window_tabs);
    s.window_tabs.SwitchTab(idx);
    app::ObserveTabMru(s.tabMru, s.window_tabs);
    BindCurrentLayout(s);
    RevalidateVisibleFolders(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool ActivateExistingFolderTab(AppState& s, const std::wstring& path) {
    app::Pane* pane = nullptr;
    const int index = FindFolderTab(s, path, &pane);
    if (index < 0) return false;
    SwitchTab(s, static_cast<size_t>(index));
    FocusPane(s, pane);
    RecordRecentOpen(s, fs::NormalizePath(path), app::PlaceItemKind::Folder);
    FlashTab(s, static_cast<size_t>(index));
    return true;
}

bool ShowsFolder(AppState& s, const std::wstring& path) { return FindFolderTab(s, path, nullptr) >= 0; }

} // namespace pulse
