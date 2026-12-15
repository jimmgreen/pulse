// app_model.h — Split tree, Pane, Tab, staging tray models.
#pragma once
#include "../fs/fs_enum.h"
#include "../fs/fs_recycle.h"
#include "../fs/fs_snapshot.h"
#include "../ui/ui_view_model.h"
#include "places.h"
#include "tag_ads_sync.h"
#include "column_view_model.h"
#include "explorer_handoff.h"
#include "explorer_open_transaction.h"
#include "entry_order_hold.h"
#include "entry_sort.h"
#include "folder_permission.h"
#include "create_rename_intent.h"
#include "inline_rename_selection.h"
#include "pane_header_animation.h"
#include "details_tree.h"
#include "../index/content_result_store.h"
#include <map>
#include <unordered_map>
#include <memory>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <stack>
#include <optional>
#include <set>
#include <cstdint>
#include <unordered_set>

namespace pulse { struct ContentSizeSummary; struct ContentSelectionRestore; }
namespace pulse::app {
struct ContentNavigationState;
struct MediaColumnsState;

// When navigating from a descendant to one of its ancestors, returns the
// immediate child of the destination that the user just left. Empty means the
// destination is not an ancestor (or either path is virtual).
std::wstring NavigationReturnChildName(const std::wstring& from_path,
                                       const std::wstring& destination_path);

struct Tab {
    std::unique_ptr<ExplorerNavigationLease> explorer_handoff;
    std::wstring current_path;
    std::stack<std::wstring> back_stack;
    std::stack<std::wstring> forward_stack;
    // Search origins belong to history entries, not to query strings.
    std::stack<std::optional<std::wstring>> back_search_origins;
    std::stack<std::optional<std::wstring>> forward_search_origins;

    int selected_index = -1;
    int selection_anchor = -1;
    // Keyboard focus that is not the selection (Ctrl+arrows, a Ctrl-click
    // that deselects). It lapses as soon as the selection changes elsewhere.
    int caret_index = -1;
    uint64_t caret_revision = UINT64_MAX;
    bool all_selected = false;
    std::unordered_set<int> selected;
    float scroll_y = 0.0f;
    float scroll_x = 0.0f;
    // 滚动到最后一项之后: where a drag passing over this pane found the list
    // (-1 = untouched) and in which folder. Moving on without dropping here
    // glides it back (TickDropScrollReturn); a drop here keeps the place.
    float drop_scroll_home = -1.0f;
    std::wstring drop_scroll_home_path;
    bool drop_scroll_returning = false;
    ui::ViewMode view_mode = ui::ViewMode::Details;
    // Icon size the header's icon button and the first Ctrl+wheel step out of
    // Details return to (session only; ui::IsZoomIconMode values).
    ui::ViewMode last_icon_mode = ui::ViewMode::MediumIcons;
    // Continuous icon size in DIP (ui::ZoomIconDip); 0 = the mode's preset.
    float icon_dip = 0.0f;
    float last_icon_dip = 0.0f;  // goes with last_icon_mode
    // #58-7b: this folder has no saved view; once its listing lands, Large
    // icons replace the default if it is mostly pictures (not saved).
    bool auto_view_pending = false;
    // Icon views shown as a photo wall (the header's wall button), kept per
    // folder; stays set in other views so returning to the icons brings it back.
    bool wall = false;
    uint64_t view_generation = 1;
    std::vector<CreateRenameIntent> create_rename_intents;
    InlineRenameSelection inline_rename_selection;
    ui::SortColumn sort_column = ui::SortColumn::Name;
    ui::SortDirection sort_direction = ui::SortDirection::Asc;
    // "Group by" (app::GroupBy value) for current_path. Views that draw group
    // headers (ui::ShowsGroups: all but List, and not a photo wall) sort by
    // EffectiveGroup(); the others keep the plain order.
    int group_by = 0;
    int EffectiveGroup() const {
        // This PC always groups its rows (磁盘 / 设备 / 网盘程序入口), as
        // Explorer does; 7 = app::GroupBy::ThisPc.
        if (current_path.empty()) return ui::ShowsGroups(view_mode) ? 7 : 0;
        // The network page likewise (已固定 / 网络驱动器 / 局域网设备 / 最近访问);
        // 8 = app::GroupBy::Network, pulse:networks = kNetworkLocationsPath.
        if (current_path == L"pulse:networks") return ui::ShowsGroups(view_mode) ? 8 : 0;
        const bool walled = wall && ui::IsZoomIconMode(view_mode);
        return ui::ShowsGroups(view_mode) && !walled ? group_by : 0;
    }
    // Where folders sit next to files (app::FolderSortMode) when chosen for
    // current_path, remembered per folder like the sort column; -1 follows
    // Settings > Folders first. Virtual views keep the tab's choice.
    int folder_sort = -1;
    FolderSortMode EffectiveFolderSort() const {
        return folder_sort >= 0 ? FolderSortModeFromInt(folder_sort) : DefaultFolderSortMode();
    }
    // Collapsed group keys per folder (session only).
    std::map<std::wstring, std::set<std::wstring>> collapsed_groups;
    uint64_t group_collapse_rev = 0;
    ui::DetailsColumnWidths details_column_dividers{};
    std::array<ui::MediaWidths, ui::kMediaProfileCount> media_column_widths{};
    std::array<float, 4> search_column_dividers{};
    std::wstring filter_text;
    bool show_hidden_files = false;
    // Column (Miller) view toggle and user-dragged widths in DIP
    // (slot 0 = child column, slot k = k-th ancestor; see ColumnStripWidthDip).
    bool column_layout = false;
    std::vector<float> column_widths_dip;
    bool show_protected_os_files = false;
    std::wstring virtual_title; // tag/search views; empty for real folders
    std::wstring virtual_type_column; // the assistant's lists: the 类型 column's name (empty: 原因)
    // The network page's status bar summary (counts, LAN discovery state);
    // only read while current_path is pulse:networks.
    std::wstring virtual_status;
    // A short note after the pane header title (network page: the current
    // network's name and category); cleared with virtual_title.
    std::wstring virtual_header_note;
    std::wstring banner_title;
    std::wstring banner_message;
    TagAdsNoticeState tag_ads_notice;
    std::wstring network_live_root;        // #74: banner offers adding this share to the network index
    std::wstring network_live_added_root;  // #74: share added from the banner, crawl pending
    bool net_readonly = false;
    uint64_t cache_unix = 0;
    int recent_filter = 0; // RecentFilter; transient per tab.
    // Tag views: the 细分 suggestions, counted when the view loads.
    std::vector<std::pair<std::wstring, int>> tag_refine;     // tag id, items
    std::vector<std::pair<std::wstring, int>> tag_locations;  // folder, items
    int change_days = 7;
    uint32_t change_kind = UINT32_MAX;
    uint64_t change_cursor = 0;
    uint32_t change_request = 0;
    std::wstring change_empty_text, change_status_text;

    // Transient UI state.
    bool loading = false;
    uint64_t pending_generation = 0;
    FolderPermission folder_permission;
    uint64_t applied_generation = 0;
    fs::SnapshotPtr snapshot;
    std::wstring snapshot_path;
    size_t directory_count = 0;
    size_t file_count = 0;
    std::wstring pending_selected_name;
    std::wstring pending_preview_rename;
    std::wstring pending_external_reveal_name; // One-shot request, not a snapshot of the current selection.
    std::vector<std::wstring> pending_selected_names;
    // Identity capture belongs to a refresh; explicit name intents remain separate.
    uint64_t pending_selection_key_revision = UINT64_MAX;
    std::vector<std::wstring> pending_selection_keys;
    std::vector<std::wstring> pending_selection_key_names;
    std::wstring pending_selection_focus_key;
    std::wstring pending_selection_key_focus_name;
    uint64_t pending_selection_revision = UINT64_MAX;
    bool pending_ensure_selection_visible = false;
    // Background refresh bookkeeping for rename/selection reconciliation.
    // Both notifications and full refreshes now obey the active sort order.
    bool refresh_keeps_order = false;      // retain pending rename reconciliation
    bool order_held = false;               // legacy explicit-refresh reveal marker
    std::vector<EntryRename> held_renames; // Pulse renames not yet seen by a refresh
    // Size order (#58): fingerprint of the folder totals the rows were sorted
    // with, and when they last moved for new totals (GetTickCount64).
    uint64_t folder_size_signature = 0;
    uint64_t folder_size_resorted_at = 0;
    // 媒体文件夹专用列 (media_columns_ui.cpp): what they were worked out for,
    // and the reader revision the last live re-sort saw.
    mutable fs::SnapshotPtr media_snapshot;
    mutable std::shared_ptr<const MediaColumnsState> media_state;
    uint64_t media_resort_revision = 0;
    uint64_t media_resorted_at = 0;
    ColumnStripState column_strip; // listings shown beside the list in column view
    std::wstring git_root;
    std::shared_ptr<std::vector<fs::DirEntry>> search_entries;
    std::shared_ptr<index::ContentResultStore> content_results;
    std::vector<std::shared_ptr<ContentNavigationState>> content_navigation;
    uint64_t content_revision = 0;
    bool content_count_final = false;
    DWORD content_scan_error = ERROR_SUCCESS;
    DWORD content_subscription_error = ERROR_SUCCESS;
    index::ContentSubscriptionFailure content_subscription_failure = index::ContentSubscriptionFailure::None;
    bool content_sort_override = false;
    uint64_t content_scanned_files = 0;
    uint64_t content_total_files = 0;
    std::shared_ptr<ContentSelectionRestore> content_selection_restore;
    uint64_t selection_revision = 0;
    std::shared_ptr<ContentSizeSummary> content_size_summary;
    // Cached file-size summary of a snapshot selection (see SelectionSizeSummary).
    struct SelectionSizeCache {
        uint64_t revision = UINT64_MAX;
        const void* snapshot = nullptr;
        size_t entry_count = 0;
        int selected_count = -1;
        uint64_t bytes = 0;
        int files = 0;
        int folders = 0;
    };
    mutable SelectionSizeCache selection_size_cache;
    std::wstring content_filter;
    // Explicit bulk actions resolve off-page selections asynchronously. These
    // rows are pinned only for the duration of the action, not for browsing.
    std::map<size_t,index::ContentResultStore::Row> content_action_rows;
    bool content_action_ready = false;
    size_t content_action_count = 0;
    size_t EntryCount() const { if(content_action_ready && all_selected) return content_action_count; if(const auto* combined=TreeEntries()) return combined->size(); return content_results ? content_results->Count() : snapshot ? snapshot->size() : 0; }
    // Inline folder expansion in the details view (app_details_tree.cpp).
    std::shared_ptr<DetailsTree> tree;
    // Snapshot rows followed by expanded children and placeholders while the
    // tree was built for the current snapshot; null otherwise.
    const std::vector<fs::DirEntry>* TreeEntries() const {
        return tree && tree->combined && tree->base == snapshot && snapshot && !content_results
            ? tree->combined.get() : nullptr;
    }
    // Moves the selection on child rows into the tree stash (by path) before
    // the rows they index go away.
    void StashTreeSelection();
    fs::DirEntry EntryAt(size_t index) const;
    size_t search_total = 0;
    size_t search_next_offset = 0;
    size_t pending_search_offset = 0;
    bool search_loading_more = false;
    bool search_awaiting_content = false;
    bool search_content_active = false;
    bool search_content_stopped = false;
    uint64_t search_index_revision = 0;
    uint64_t search_session_id = 0;
    uint64_t search_live_generation = 0;
    uint64_t filename_live_generation = 0;
    std::shared_ptr<std::vector<std::wstring>> search_snippets;
    std::wstring search_input_path;
    std::wstring search_input_text;
    std::wstring search_input_root;
    bool search_input_current = false;
    bool search_input_content = false;
    bool search_content_empty = false;
    bool search_relevance = true;
    bool search_allow_scan = false;
    std::wstring search_preserve_selection;
    // Focused content row identity, captured while row indices still match
    // content_revision; live deltas re-sort the store and are remapped by it.
    std::wstring content_focus_path;
    uint64_t content_focus_selection = UINT64_MAX;
    uint64_t content_focus_revision = UINT64_MAX;
    uint64_t content_order_revision = 0;
    std::vector<std::wstring> content_selected_paths;
    void RememberContentSelection();
    std::wstring search_origin_path;
    bool search_origin_valid = false;
    bool search_retaining_results = false;

    // Expensive snapshot-derived presentation data. These caches are mutable
    // because building a read-only view model must not turn an O(visible rows)
    // paint into an O(all search results) operation on every frame.
    mutable fs::SnapshotPtr view_cache_snapshot;
    mutable const PlacesCatalog* view_cache_places = nullptr;
    mutable uint64_t view_cache_places_revision = 0;
    mutable std::wstring view_cache_filter_text;
    mutable std::shared_ptr<const ui::PaneViewModel::FilterMap> view_filter_map;
    mutable std::shared_ptr<const ui::PaneViewModel::TagDots> view_tag_dots;
    mutable std::shared_ptr<ui::RowPresentationCache> view_row_cache;
    // Group spans over view rows; rebuilt when any input below changes.
    mutable std::shared_ptr<const ui::ListGroups> view_groups;
    mutable fs::SnapshotPtr view_groups_snapshot;
    mutable std::shared_ptr<const ui::PaneViewModel::FilterMap> view_groups_filter;
    mutable int view_groups_by = 0;
    mutable int view_groups_sort = -1;
    mutable uint64_t view_groups_day = 0;
    mutable uint64_t view_groups_rev = UINT64_MAX;

    // Folder compare (set by UpdateFolderCompare while two panes compare).
    // compare_counts is indexed by ui::CompareMark.
    std::shared_ptr<const std::vector<uint8_t>> compare_marks;
    std::array<int, 5> compare_counts{};
    bool compare_diff_only = false;
    mutable std::shared_ptr<const ui::PaneViewModel::FilterMap> view_compare_base;
    mutable std::shared_ptr<const std::vector<uint8_t>> view_compare_marks;
    mutable std::shared_ptr<const ui::PaneViewModel::FilterMap> view_compare_map;

    void ClearSelection();
    bool EntryVisible(int index) const;
    // A hidden entry needs "show hidden"; an entry that is hidden *and* system is
    // also a protected operating system file and needs its own option, the way
    // File Explorer gates desktop.ini and friends behind a second checkbox.
    bool AllowsAttributes(DWORD attrs) const;
    bool ShowsEveryEntry() const { return show_hidden_files && show_protected_os_files; }
    void SetShowHiddenFiles(bool show);
    void SetShowProtectedOsFiles(bool show);
    int CountBound() const;
    void MaterializeSelection();
    void SelectOnly(int index);
    void ToggleSelect(int index);
    void SelectRange(int from, int to, const ui::PaneViewModel* view = nullptr);
    void SelectAll();
    void SelectIndices(const std::vector<int>& indices);
    void InvertIndices(const std::vector<int>& universe);
    void MoveFocus(int index, bool extend, const ui::PaneViewModel* view = nullptr);
    // Ctrl+Shift: adds anchor..index to the selection instead of replacing it.
    void AddRange(int from, int to, const ui::PaneViewModel* view = nullptr);
    void SetCaret(int index) { caret_index = index; caret_revision = selection_revision; }
    bool HasCaret() const {
        return caret_revision == selection_revision && caret_index >= 0 && caret_index < CountBound();
    }
    // The row keyboard navigation starts from.
    int FocusIndex() const { return HasCaret() ? caret_index : selected_index; }
    bool IsSelected(int index) const;
    bool InheritsTreeSelection(int index) const;
    int SelectedCount() const;
    std::vector<int> SelectedIndices() const;
    // Sum of selected file sizes (folders counted, not sized). Cached per
    // selection revision + snapshot so the status bar stays O(1) per paint.
    // Not for content_results tabs (use ContentSelectionSize).
    void SelectionSizeSummary(uint64_t* bytes, int* files, int* folders) const;
    void RemapSelection(const std::vector<std::wstring>& names, const std::wstring& focus_name,
                        bool select_first_if_missing = true);
    // A freshly opened folder focuses its first row without selecting it (as
    // in File Explorer): copy, cut, delete and rename need a real selection.
    // The hint lasts until the selection changes.
    void FocusFirstEntry();
    bool HasFocusHint() const {
        return focus_hint_revision == selection_revision && selected_index < 0 && CountBound() > 0;
    }
    uint64_t focus_hint_revision = UINT64_MAX;

    // Navigation helpers.
    void NavigateTo(const std::wstring& path);
    bool CanGoBack() const { return !back_stack.empty(); }
    bool CanGoForward() const { return !forward_stack.empty(); }
    std::wstring GoBack();
    std::wstring GoForward();
    std::wstring GoUp();
    void SetSnapshot(fs::SnapshotPtr value);
};

bool NameMatchesPattern(std::wstring_view name, std::wstring_view needle);
void CollectFilterMatches(const Tab& tab, const PlacesCatalog* places, std::vector<int>& out);
index::ContentResultStore::Filter ContentFilter(const std::wstring& text, const PlacesCatalog& places);

// A browser-style tab group: named, colored; window tabs join via LayoutTab::tab_group.
struct TabGroup {
    int id = 0;
    std::wstring name;
    uint32_t color_rgb = 0;
    bool collapsed = false; // header shows only the chip; member tabs hide
};

// Move a contiguous run of len items at pos one slot left (dir<0) or right
// (dir>0). Returns the new run position (unchanged when out of range).
int MoveTabRun(std::vector<int>& order, int pos, int len, int dir);

// Collapsed-group chip drag geometry, in px: chips are px-positioned on the
// strip, unlike tabs which animate in slot units.

// Visual width of a collapsed group's drag block: the chip plus the gap the
// strip layout reserves after every chip.
float CollapsedChipBlockW(float chip_w, float chip_gap);

// True when the floating block ([block_left, block_left+block_w) px) has
// crossed the neighbor's (animated) center while moving in dir (<0 left,
// >0 right). Mirrors the expanded-run crossing rule.
bool ChipBlockCrossed(float block_left, float block_w, float neighbor_center, int dir);

// Track start (px) for a strip unit displaced by a block move: it currently
// sits at old_rest + cur_off and must land at new_rest.
float DisplacedRestDelta(float old_rest, float cur_off, float new_rest);

// Contiguous run [pos, pos+len) of group gid's members in a strip order
// (display position -> tab index; tab_group_of maps tab index -> group id)
// that contains display position at. {0,0} when at is out of range or the
// tab there is not in gid. Single tabs hop a whole group by MoveTabRun on
// this run, so a dragged tab can never land inside a group.
struct GroupRun { int pos = 0; int len = 0; };
GroupRun FindGroupRun(const std::vector<int>& order,
                      const std::vector<int>& tab_group_of,
                      int at, int gid);
bool MoveTabGroupAcrossFreeTab(std::vector<int>& order,
                               const std::vector<int>& tab_group_of,
                               int member_pos, int dir);

struct Pane {
    Tab view;
    bool focused = false;
    bool target = false;
    float filter_expand = 0.0f;
    PaneHeaderAnimation header_animation;
    bool size_slider_open = false;  // narrow pane: the header's size button opened the slider
    float filter_animation_from = 0.0f;
    float filter_animation_target = 0.0f;
    uint64_t filter_animation_start = 0;

    Tab* ActiveTab() { return &view; }
    const Tab* ActiveTab() const { return &view; }

    // Open this folder in the pane's single view (replaces the current path).
    void NewTab(const std::wstring& path);
};

enum class SplitOrientation { Horizontal, Vertical };

// Vertical = left | right (vertical divider). Horizontal = top / bottom.
enum class LayoutPreset : int {
    Single = 0,
    TwoVertical = 1,
    TwoHorizontal = 2,
    Three = 3,
    FourGrid = 4,
    // M7k: a free split tree (a dropped tab split one pane in half) that is
    // none of the shapes above. Its pane count is its leaves.
    Custom = 5,
};

struct SplitContainer {
    bool is_leaf = true;
    SplitOrientation orientation = SplitOrientation::Horizontal;
    float ratio = 0.5f;
    std::unique_ptr<SplitContainer> first;
    std::unique_ptr<SplitContainer> second;
    Pane* pane = nullptr;

    static std::unique_ptr<SplitContainer> CreateLeaf(Pane* pane);
    static std::unique_ptr<SplitContainer> Join(SplitOrientation orient, float ratio,
                                                std::unique_ptr<SplitContainer> first,
                                                std::unique_ptr<SplitContainer> second);
    void CollectPanes(std::vector<Pane*>& out) const;
};

struct SplitterLayout {
    SplitContainer* node = nullptr;
    D2D1_RECT_F hit_rect{};
    D2D1_RECT_F parent_bounds{};
    SplitOrientation orientation = SplitOrientation::Vertical;
};

size_t LayoutPresetCount(LayoutPreset preset);
std::unique_ptr<SplitContainer> MakePresetTree(LayoutPreset preset,
                                               const std::vector<Pane*>& panes);
void LayoutSplitTree(const SplitContainer& root, const D2D1_RECT_F& bounds, float gap,
                     std::vector<std::pair<Pane*, D2D1_RECT_F>>& out,
                     std::vector<SplitterLayout>* splitters = nullptr);
float ClampSplitRatio(float ratio, const D2D1_RECT_F& bounds, SplitOrientation orientation,
                      float gap);
void ApplySplitRatio(SplitContainer& node, const D2D1_RECT_F& parent_bounds, float gap,
                     float pointer_x, float pointer_y);
void CollectSplitRatios(const SplitContainer& node, std::vector<float>& out);
void ApplySplitRatios(SplitContainer& node, const std::vector<float>& ratios);

// Browse-level folder compare: top level only, names matched case-insensitively,
// files compared by modified time (2 s tolerance) and then size.
struct FolderCompareResult {
    std::shared_ptr<const std::vector<uint8_t>> marks_a, marks_b;
    std::array<int, 5> counts_a{}, counts_b{};
};
FolderCompareResult CompareFolderTabs(const Tab& a, const Tab& b);
void FillPaneViewModel(ui::PaneViewModel& out, const Pane& pane,
                       const PlacesCatalog* places = nullptr);
// Task 46: the 重复文件 tab dresses its pane (banner, funnel, chips) on top of
// the ai-list view. Registered by dup::Start, so tests link without it.
using PaneDecorator = void (*)(const std::wstring& path, ui::PaneViewModel& out);
void SetDupPaneDecorator(PaneDecorator decorator);
// 媒体文件夹专用列: sets PaneViewModel::media_columns / media_cell. Registered
// by InstallMediaColumns (media_columns_ui.cpp), so tests link without it.
using MediaPaneDecorator = void (*)(const Tab& tab, ui::PaneViewModel& out);
void SetMediaPaneDecorator(MediaPaneDecorator decorator);
// Extension columns and badges (extension_columns_ui.cpp), after the media decorator.
void SetExtensionPaneDecorator(MediaPaneDecorator decorator);

// One window tab = one working layout (pane count, split ratios, each column).
struct LayoutTab {
    std::unique_ptr<ExplorerOpenTransaction> explorer_transaction;
    std::wstring title; // empty = derive from the focused folder
    std::wstring workspace_root; // non-empty while bound to a sidebar workspace (#638)
    uint32_t marker_rgb = 0;
    bool pinned = false;
    bool marker_from_pin = false; // A manually chosen color survives unpinning.
    int tab_group = 0;
    LayoutPreset layout = LayoutPreset::Single;
    std::vector<std::unique_ptr<Pane>> panes;
    std::unique_ptr<SplitContainer> root;
    int focused_index = 0;
    int target_index = -1;
    // Presentation only: the split tree and all background panes stay intact.
    int zoomed_pane_index = -1;
    int layout_hover_region = 0, layout_hover_index = -1;
    int layout_preview_preset = -1, layout_peek_index = -1;
    bool layout_tray_open = false, layout_hover_drag = false;
    uint64_t layout_hover_since = 0, layout_leave_at = 0;
    // Two-pane folder compare. Inputs of the last pass decide when to redo it.
    bool compare = false;
    bool compare_diff_only = false;
    fs::SnapshotPtr compare_snap_a, compare_snap_b;
    int compare_visibility = -1;

    Pane* FocusedPane();
    const Pane* FocusedPane() const;
    Tab* ActiveFolder();
    const Tab* ActiveFolder() const;
    std::vector<Pane*> VisiblePanes() const {
        std::vector<Pane*> result;
        if (root) root->CollectPanes(result);
        return result;
    }
};

struct WindowTabs {
    std::vector<std::unique_ptr<LayoutTab>> items;
    size_t active = 0;
    std::vector<TabGroup> tab_groups;
    int next_tab_group_id = 1;

    LayoutTab* Active() { return active < items.size() ? items[active].get() : nullptr; }
    const LayoutTab* Active() const { return active < items.size() ? items[active].get() : nullptr; }

    void EnsureDefault();
    LayoutTab& NewTab(const std::wstring& path);
    LayoutTab& NewTabAt(size_t index, const std::wstring& path);
    // Empty is an explicit This PC location, not an omitted default folder.
    LayoutTab& NewTabAtLocation(size_t index, const std::wstring& path) {
        auto& created = NewTabAt(index, path);
        if (path.empty()) {
            if (auto* folder = created.ActiveFolder()) folder->current_path.clear();
        }
        return created;
    }
    void CloseTab(size_t idx);
    void SwitchTab(size_t idx);
    void MoveTab(size_t from, size_t to);
    // Moving a tab between windows (M5b). TakeTab removes tab `idx` with its
    // panes intact; it refuses the last tab (a window keeps one) unless
    // `allow_last` (the window is about to close, M6a), but lets a pinned tab
    // go. The tab leaves its group, and a group it leaves empty is dropped;
    // `active` follows as in CloseTab.
    std::unique_ptr<LayoutTab> TakeTab(size_t idx, bool allow_last = false);
    // InsertTab places such a tab at `index`, clamped to its region (pinned
    // tabs first) and moved past a group run it would split, and makes it
    // active. Returns the index it landed at.
    size_t InsertTab(std::unique_ptr<LayoutTab> tab, size_t index);
};

std::unique_ptr<LayoutTab> MakeSingleLayoutTab(const std::wstring& path,
                                               const Tab* source = nullptr);
void RebuildLayoutRoot(LayoutTab& tab);
std::wstring LayoutTabTitle(const LayoutTab& tab);
std::wstring TabTitle(const std::wstring& path);
void FillWindowTabStrip(ui::WindowViewModel& vm, const WindowTabs& tabs);

// Pull every group's members into one contiguous run (group order by first
// appearance; member order preserved). Chromium keeps groups always
// contiguous (TabGroup::ListTabs contract); call after membership changes
// that can split a run. Remaps WindowTabs::active by pointer identity.
void NormalizeGroupRuns(WindowTabs& tabs);
bool SetTabGroup(WindowTabs& tabs, size_t index, int group);

// ---------------------------------------------------------------------------
// Staging tray: collect file paths into batches.
// ---------------------------------------------------------------------------
struct TrayItem {
    uint64_t id = 0;
    uint64_t inflight_task = 0;
    bool inflight_move = false;
    std::wstring inflight_source;
    std::wstring path;
    bool exists = true;
    bool is_dir = false;
    DWORD attrs = 0;
    uint64_t size = 0;
    // Content snippet metadata (0 = regular file/folder).
    uint8_t content_kind = 0;        // 0=File, 1=Pic, 2=Text, 3=Link
    bool owned_snippet = false;      // materialized under %LOCALAPPDATA%\Pulse\shelf
    std::wstring display_name;
    std::wstring domain;
    std::wstring source_label;
};

// Owned materializations are copied even under a forced move.
inline bool IsTraySnippet(const TrayItem& item) noexcept {
    return item.owned_snippet || item.content_kind != 0;
}

enum class TrayReleaseMode { Staged, Copy, Move };

struct TrayReleasePart {
    std::vector<std::wstring> sources;
    std::vector<uint64_t> item_ids;
};

struct TrayReleasePlan {
    TrayReleasePart copies;
    TrayReleasePart moves;
    size_t missing = 0;
    size_t already_there = 0;
};

struct TrayBatch {
    uint64_t id = 0;
    std::vector<TrayItem> items;
    bool move_intent = false;
    uint64_t total_size = 0;
};

inline constexpr uint32_t kShelfPaletteRgb[6] = {
    0x0067C0, 0x2AA05A, 0x8A63D2, 0xD2489A, 0x0E9AA7, 0xB8901A
};

struct TrayShelfRecord {
    uint64_t id = 1;
    std::wstring name;           // empty on default temp shelf -> resolves to localized "临时"
    bool custom_name = false;
    uint32_t color_rgb = 0x0067C0;
    bool temp = true;
    std::vector<TrayBatch> batches;
};

class StagingTray {
public:
    StagingTray();

    const std::vector<TrayBatch>& batches() const { return ActiveShelf().batches; }

    // Multi-shelf accessors and operations.
    const std::vector<TrayShelfRecord>& shelves() const { return shelves_; }
    const TrayShelfRecord& active_shelf() const { return ActiveShelf(); }
    uint64_t active_shelf_id() const { return ActiveShelf().id; }
    std::wstring ShelfDisplayName(const TrayShelfRecord& shelf) const;
    std::wstring ActiveShelfName() const { return ShelfDisplayName(ActiveShelf()); }
    const TrayShelfRecord* FindShelf(uint64_t shelf_id) const;
    bool SwitchShelf(uint64_t shelf_id);
    uint64_t CreateShelf(const std::wstring& custom_name = {});
    bool RenameShelf(uint64_t shelf_id, const std::wstring& new_name);
    bool SetShelfColor(uint64_t shelf_id, uint32_t rgb);
    bool SaveTempAsNamed(uint64_t shelf_id);
    bool DeleteShelf(uint64_t shelf_id, std::vector<std::wstring>* out_owned_snippets = nullptr);
    void ClearTempShelf(std::vector<std::wstring>* out_owned_snippets = nullptr);
    uint32_t NextShelfColor() const;

    // Collect rich items (files or snippets) into a specific shelf (0 = active).
    size_t CollectRichToShelf(uint64_t shelf_id, const std::vector<TrayItem>& proto_items,
                              bool move_intent, size_t* out_skipped = nullptr, bool prepend = false);
    // Move existing items from `from_shelf_id` into `to_shelf_id` ("换架").
    size_t MoveItemsBetweenShelves(uint64_t from_shelf_id, uint64_t to_shelf_id,
                                   const std::vector<uint64_t>& item_ids);
    bool RemoveItemById(uint64_t item_id, std::wstring* out_owned_snippet = nullptr);
    // Exact, non-active-shelf reference removal; never removes content backing files.
    bool RemoveReferenceByIdentity(uint64_t shelf_id, uint64_t batch_id, uint64_t item_id, const std::wstring& path);
    void AllReferencedSnippetPaths(std::vector<std::wstring>& out) const;

    // Collect selected full paths into the active shelf. move_intent = true for Ctrl+X.
    void Collect(const std::vector<std::wstring>& paths, bool move_intent);
    void RemoveBatch(size_t idx);
    // Follow a rename done from the tray (batch rename) so the card stays live.
    void ReplacePath(const std::wstring& from, const std::wstring& to);
    // Re-probe local items (moved/deleted outside Pulse); true when any flag flipped.
    struct ExistenceProbe {
        struct Item { std::wstring path; bool previous; bool observed; };
        std::unordered_map<uint64_t, Item> items;
        void ReadLocalAttributes();
    };
    ExistenceProbe SnapshotExistence() const;
    bool ApplyExistence(const ExistenceProbe& probe);
    bool RefreshExists();
    // Apply a completed background probe without performing I/O on the caller.
    void ApplyMetadata(const std::wstring& path, const WIN32_FILE_ATTRIBUTE_DATA& data);
    // Drop every item whose file is gone; returns how many were removed.
    size_t RemoveMissing(std::vector<std::wstring>* out_owned_snippets = nullptr);
    // Flip a batch between copy and move on release (tray intent chip).
    void SetMoveIntent(size_t idx, bool move_intent);
    void RemoveItem(size_t batch_idx, size_t item_idx);
    void RemoveDeleted(const std::vector<std::wstring>& paths);
    void MarkPendingMove(uint64_t task_id, const std::vector<std::wstring>& paths,
                         std::optional<size_t> batch = {});
    void CompleteMove(uint64_t task_id, const std::vector<std::wstring>& moved);
    void Clear(std::vector<std::wstring>* out_owned_snippets = nullptr);
    // Select checked cards, one batch, or all of the active shelf. No filesystem I/O.
    TrayReleasePlan PlanRelease(const std::wstring& dest, TrayReleaseMode mode,
                               const std::vector<uint64_t>& item_ids = {},
                               std::optional<size_t> batch_idx = {}, bool skip_same_folder = true) const;
    std::vector<TrayBatch> TakeIdleBatches();
    bool RestoreClearedBatches(uint64_t shelf_id, std::vector<TrayBatch> batches);
    void MarkInFlight(uint64_t task_id, const std::vector<uint64_t>& item_ids, bool move);
    void CompleteTask(uint64_t task_id, const std::vector<std::wstring>& moved_sources);
    bool IsInFlight(const std::wstring& path) const;

    // Active-shelf batch serialization (session tests) and full multi-shelf persistence.
    void ToJson(std::wstring& out) const;
    bool FromJson(const std::wstring& in);
    std::wstring NamedShelvesToJson() const;
    bool LoadNamedShelvesFromJson(const std::wstring& in);
    bool SaveNamedShelvesFile() const;
    bool LoadNamedShelvesFile();
    // Full state snapshot for Undo (delete shelf, clear shelf, etc.).
    std::wstring FullSnapshotJson() const;
    bool RestoreFullSnapshotJson(const std::wstring& in);

private:
    TrayShelfRecord& ActiveShelf();
    const TrayShelfRecord& ActiveShelf() const;
    TrayShelfRecord* FindShelfMut(uint64_t shelf_id);
    void EnsureTempShelf();

    std::vector<TrayShelfRecord> shelves_;
    size_t active_index_ = 0;
    uint64_t next_id_ = 2;
    std::map<uint64_t, std::vector<std::wstring>> inflight_sources_;
    // The same paths keyed for lookup, counted across tasks.
    std::unordered_map<std::wstring, size_t> inflight_keys_;
};

// ---------------------------------------------------------------------------
// Sidebar data (quick access + drives).
// ---------------------------------------------------------------------------
struct SidebarEntry {
    std::wstring label;
    std::wstring detail;
    std::wstring glyph;
    std::wstring fallback;
    std::wstring icon_path; // ui::SidebarItem::icon_path
    std::wstring badge;
    uint32_t badge_rgb = 0x0078D4;
    D2D1_COLOR_F color = {};
    D2D1_COLOR_F tag_dot = {};
    bool danger = false;
    bool is_tag = false;
    bool show_count = false;
    int count = 0;
    std::wstring path;
    bool is_drive = false;
    uint8_t drive_type = 0;
    bool drive_locked = false;
    float used_ratio = 0.0f;
    uint64_t free_bytes = ~uint64_t{0};  // drives: bytes left (all ones = unknown)
    uint64_t total_bytes = 0;            // drives: capacity (0 = unknown)
    bool expandable = false;
    // Built-in quick-access link (BuiltinQuickAccess), -1 for user entries.
    // The quick-access menu toggles these one by one.
    int builtin = -1;
    // 库: the folders of the Windows library behind a built-in link (文档,
    // 图片, 音乐, 视频), the save location first; empty when there is none.
    std::vector<std::wstring> library_folders;
    std::wstring default_location;  // resolved alongside path on the sidebar worker
};

// Built-in quick-access links. The stored mask (session "quickAccessHidden") is
// indexed by these values, so new links are appended and any other change needs
// a session migration (see kSessionVersion in session.cpp). The sidebar lists
// them in BuildSidebarModel's order, not in value order.
enum class BuiltinQuickAccess : int {
    Recent = 0,
    Desktop,
    Downloads,
    RecycleBin,
    Pictures,   // session version 9
    Videos,
    Documents,
    Music,
    Count,
};

// Links a fresh profile hides: Documents and Music are one click away in the
// section menu, but a default sidebar keeps to the folders people open most.
inline constexpr uint32_t kDefaultQuickAccessHiddenMask =
    (1u << static_cast<int>(BuiltinQuickAccess::Documents)) |
    (1u << static_cast<int>(BuiltinQuickAccess::Music));

// Layout keys of the built-in links in the quick-access order list (places
// "quick_access_order"): L"builtin:pictures" and so on. They are stored, so a
// name never changes. Empty for values outside BuiltinQuickAccess.
std::wstring BuiltinQuickAccessKey(int builtin);
// The BuiltinQuickAccess value of a key, or -1 for pins and unknown names.
int BuiltinQuickAccessFromKey(const std::wstring& key);
bool IsBuiltinQuickAccessFolder(int builtin);
std::wstring ResolveBuiltinQuickAccessFolder(int builtin);
// The known folder behind a built-in link (FOLDERID_Documents, …) and the
// Windows library that includes it (FOLDERID_DocumentsLibrary, …); null when
// the link has none.
const GUID* BuiltinQuickAccessKnownFolderId(int builtin);
const GUID* BuiltinQuickAccessLibraryId(int builtin);

// Sidebar sections. The ids are stable: the collapse/hide bitmasks stored in the
// session are indexed by them, and the user may reorder the groups by dragging.
enum class SidebarSectionId : int {
    Workspaces = 0,
    QuickAccess,
    SavedSearches,
    Drives,
    Tags,
    Networks,
    Cloud,   // OneDrive accounts; leads the pane, the way Explorer shows them.
    Starred, // Starred items: a section of their own, next to quick access.
    Count,
};

inline constexpr int kSidebarSectionCount = static_cast<int>(SidebarSectionId::Count);

// Sections whose rows are the section itself: they render without a header and
// cannot be folded as a whole. Single source of truth — the view-model builder
// and the section menu both ask here.
constexpr bool IsHeaderlessSection(SidebarSectionId id) {
    return id == SidebarSectionId::Starred || id == SidebarSectionId::Cloud;
}

// Display order used until the user drags a section header to a new position.
std::vector<int> DefaultSidebarOrder();

// Index of a section inside WindowViewModel::sidebar, or -1 when the model does
// not carry it. Lets callers address sections by id instead of open-coding a
// find_if over the group list.
int SidebarSectionIndex(const ui::WindowViewModel& vm, int section_id);

struct SidebarModel {
    std::vector<SidebarEntry> system_networks;
    std::vector<SidebarEntry> quick_access;
    std::vector<SidebarEntry> saved_searches;
    std::vector<SidebarEntry> drives;
    std::vector<SidebarEntry> cloud;   // OneDrive accounts (empty while signed out)
    std::vector<SidebarEntry> starred; // the "starred items" root row
    std::vector<SidebarEntry> devices; // phones after the drives (SyncDeviceSidebar)
};

SidebarModel BuildSidebarModel(const fs::RecycleBinInfo* recycle = nullptr, DWORD* optical_slots = nullptr);
std::vector<SidebarEntry> BuildBuiltinQuickAccess(const fs::RecycleBinInfo* recycle);
// Blocking volume queries: call only on a background worker.
void RefreshSidebarDriveCapacity(std::vector<SidebarEntry>& drives);

// ---------------------------------------------------------------------------
// View-model builders.
// ---------------------------------------------------------------------------
std::wstring FindGitRoot(const std::wstring& path);
ui::WindowViewModel BuildWindowViewModel(const Pane& pane,
                                         const SidebarModel& sidebar, bool focused, bool maximized, bool dark,
                                         const PlacesCatalog* places = nullptr,
                                         uint32_t sidebar_collapsed_mask = 0,
                                         uint32_t sidebar_hidden_mask = 0,
                                         bool starred_expanded = true,
                                         const std::vector<int>* sidebar_order = nullptr,
                                         uint32_t quick_access_hidden_mask = 0,
                                         uintptr_t window_key = 0);
// Keys of the built-in links in quick_access (the sidebar's default order).
std::vector<std::wstring> BuiltinQuickAccessDefaultKeys(const std::vector<SidebarEntry>& quick_access);
// Quick-access rows in display order: built-in links and pinned folders, in the
// user's arrangement when places has one (MergeQuickAccessOrder). Links switched
// off in hidden_mask are left out unless include_hidden (the editor lists them).
std::vector<std::wstring> QuickAccessDisplayKeys(const std::vector<SidebarEntry>& quick_access,
                                                 const PlacesCatalog* places,
                                                 uint32_t hidden_mask, bool include_hidden);

// Sanitizes a stored section order: keeps only known ids, appends the missing
// ones, drops duplicates. Returns DefaultSidebarOrder() when nothing survives.
std::vector<int> NormalizeSidebarOrder(const std::vector<int>& order);

} // namespace pulse::app
