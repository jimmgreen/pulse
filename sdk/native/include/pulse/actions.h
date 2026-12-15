#ifndef PULSE_NATIVE_ACTIONS_H
#define PULSE_NATIVE_ACTIONS_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_ACTIONS_INTERFACE "pulse.actions"
#define PULSE_ACTIONS_INTERFACE_NAME "pulse.actions"
#define PULSE_ACTIONS_VERSION_1 1u
#define PULSE_ACTIONS_VERSION_2 2u
#define PULSE_ACTIONS_VERSION_3 3u
#define PULSE_ACTIONS_VERSION_4 4u
/* UI-thread only, strictly typed workspace action bridge bound to the calling
   plugin's owner window and CallerBinding generation. Never accepts internal
   action IDs or arbitrary paths.
   - tab_close_active refuses the last tab or a pinned tab with
     PULSE_ERROR_STATE and never closes the host window.
   - view_set_mode, view_set_sort, and selection_* operate only on the active
     focused pane when it holds a loaded ordinary directory; virtual/search
     views return PULSE_ERROR_UNAVAILABLE and loading states return
     PULSE_ERROR_STATE.
   - Query structs require caller-initialized `size >= sizeof(...)`.
   No C++ exception may cross this ABI boundary. */
#pragma pack(push, 8)
enum {
    PULSE_ACTION_LAYOUT_SINGLE = 0u,
    PULSE_ACTION_LAYOUT_TWO_VERTICAL = 1u,
    PULSE_ACTION_LAYOUT_TWO_HORIZONTAL = 2u,
    PULSE_ACTION_LAYOUT_THREE = 3u,
    PULSE_ACTION_LAYOUT_FOUR_GRID = 4u,
    /* Read-only value reported by pane_query_state for custom split trees;
       rejected by set_layout with PULSE_ERROR_ARGUMENT. */
    PULSE_ACTION_LAYOUT_CUSTOM = 5u
};

enum {
    PULSE_ACTION_VIEW_EXTRA_LARGE_ICONS = 0u,
    PULSE_ACTION_VIEW_LARGE_ICONS = 1u,
    PULSE_ACTION_VIEW_MEDIUM_ICONS = 2u,
    PULSE_ACTION_VIEW_SMALL_ICONS = 3u,
    PULSE_ACTION_VIEW_LIST = 4u,
    PULSE_ACTION_VIEW_DETAILS = 5u,
    PULSE_ACTION_VIEW_TILES = 6u,
    PULSE_ACTION_VIEW_CONTENT = 7u
};

enum {
    PULSE_ACTION_SORT_NAME = 0u,
    PULSE_ACTION_SORT_MODIFIED = 1u,
    PULSE_ACTION_SORT_TYPE = 2u,
    PULSE_ACTION_SORT_SIZE = 3u,
    PULSE_ACTION_SORT_CREATED = 4u,
    PULSE_ACTION_SORT_ACCESSED = 5u
};

enum {
    PULSE_ACTION_TAB_COLOR_NONE = 0u,
    PULSE_ACTION_TAB_COLOR_RED = 1u,
    PULSE_ACTION_TAB_COLOR_ORANGE = 2u,
    PULSE_ACTION_TAB_COLOR_YELLOW = 3u,
    PULSE_ACTION_TAB_COLOR_GREEN = 4u,
    PULSE_ACTION_TAB_COLOR_TEAL = 5u,
    PULSE_ACTION_TAB_COLOR_BLUE = 6u,
    PULSE_ACTION_TAB_COLOR_PURPLE = 7u,
    PULSE_ACTION_TAB_COLOR_PINK = 8u
};

typedef struct PulseTabState {
    uint32_t size;          /* sizeof(PulseTabState) */
    uint32_t count;         /* Number of top-level layout tabs in owner window. */
    uint32_t active_index;  /* Zero-based index of the active tab. */
    uint32_t active_pinned; /* 1 if the active tab is pinned, 0 otherwise. */
    uint32_t active_color;  /* PULSE_ACTION_TAB_COLOR_* of the active tab. */
    uint32_t reserved;      /* Always 0. */
} PulseTabState;

typedef struct PulsePaneState {
    uint32_t size;          /* sizeof(PulsePaneState) */
    uint32_t layout_preset; /* PULSE_ACTION_LAYOUT_* (0..5). */
    uint32_t count;         /* Number of visible panes on screen in active tab. */
    uint32_t focused_index; /* Zero-based screen-order index of focused pane. */
} PulsePaneState;

typedef struct PulseActionsV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    /* Navigation */
    PulseStatus(PULSE_CALL *nav_back)(void* context);
    PulseStatus(PULSE_CALL *nav_forward)(void* context);
    PulseStatus(PULSE_CALL *nav_up)(void* context);
    PulseStatus(PULSE_CALL *nav_refresh)(void* context);
    /* Tabs */
    PulseStatus(PULSE_CALL *tab_new)(void* context);
    PulseStatus(PULSE_CALL *tab_close_active)(void* context);
    PulseStatus(PULSE_CALL *tab_duplicate)(void* context);
    PulseStatus(PULSE_CALL *tab_activate)(void* context, uint32_t index);
    PulseStatus(PULSE_CALL *tab_set_pinned)(void* context, uint32_t index, uint32_t pinned);
    PulseStatus(PULSE_CALL *tab_set_color)(void* context, uint32_t index, uint32_t color);
    PulseStatus(PULSE_CALL *tab_query_state)(void* context, PulseTabState* out);
    /* Panes & layout */
    PulseStatus(PULSE_CALL *set_layout)(void* context, uint32_t layout_preset);
    PulseStatus(PULSE_CALL *pane_focus)(void* context, uint32_t pane_index);
    PulseStatus(PULSE_CALL *pane_query_state)(void* context, PulsePaneState* out);
    /* View (loaded ordinary directory only) */
    PulseStatus(PULSE_CALL *view_set_mode)(void* context, uint32_t mode);
    PulseStatus(PULSE_CALL *view_set_sort)(void* context, uint32_t column, uint32_t descending);
    /* Selection (focused pane loaded ordinary directory only) */
    PulseStatus(PULSE_CALL *selection_select_all)(void* context);
    PulseStatus(PULSE_CALL *selection_invert)(void* context);
    PulseStatus(PULSE_CALL *selection_clear)(void* context);
} PulseActionsV1;

/* List positions, not filesystem paths or persistent file identifiers. */
enum {
    PULSE_ACTION_ITEM_DIRECTORY = 1u,
    PULSE_ACTION_ITEM_REPARSE = 2u,
    PULSE_ACTION_ITEM_SELECTED = 4u,
    PULSE_ACTION_ITEM_FOCUSED = 8u,
    PULSE_ACTION_SORT_OTHER = 6u, /* Read-only: a media, extension or other column. */
    PULSE_ACTION_PAGE_LIMIT = 256u,
    PULSE_ACTION_SELECTION_LIMIT = 4096u
};
enum {
    PULSE_ACTION_SELECT_REPLACE = 0u,
    PULSE_ACTION_SELECT_ADD = 1u,
    PULSE_ACTION_SELECT_REMOVE = 2u,
    PULSE_ACTION_SELECT_TOGGLE = 3u
};

typedef struct PulseActionViewItem {
    uint32_t size;
    uint32_t flags; /* PULSE_ACTION_ITEM_* */
    PulseStringView name;
    uint64_t size_bytes;
    uint64_t modified_filetime; /* UTC 100 ns since 1601. Zero if unknown. */
    uint64_t created_filetime;
    uint64_t accessed_filetime;
    uint32_t attributes; /* Win32 file attributes from the listing. */
    uint32_t reserved;
} PulseActionViewItem;

typedef struct PulseActionViewPage {
    uint32_t size;
    uint32_t offset;
    uint64_t revision;
    uint32_t total; /* Rows after filtering and group collapse, including off-screen rows. */
    uint32_t count;
    const PulseActionViewItem* items; /* Row of items[i] is offset + i. */
    PulseStringView directory;
    PulseStringView filter;
    uint32_t view_mode;   /* PULSE_ACTION_VIEW_* */
    uint32_t sort_column; /* PULSE_ACTION_SORT_* */
    uint32_t descending;
    uint32_t reserved;
} PulseActionViewPage;
typedef void(PULSE_CALL *PulseActionViewFn)(void* user, const PulseActionViewPage* page);

/* V1 prefix. The three new operations require context.read and
   files.readCurrentDirectory. They use the focused ordinary directory only,
   without disk I/O. Expanded inline trees and virtual views are unavailable.
   - Start view_read with revision=0, offset=0, limit=1..256. A successful
     start supersedes this attachment's previous revision. Reuse the returned
     revision for further pages (offset <= total), reveal and selection.
     The callback runs once synchronously on success, even on an empty page.
     Copy borrowed data before returning. No recursive V2 calls in the callback.
   - view_reveal scrolls one zero-based row into view without selecting it.
   - selection_apply validates the whole batch before changing selection.
     Pass 1..4096 distinct row positions. Only REPLACE accepts zero (clear).
     ADD, REMOVE and TOGGLE preserve unrelated selections. A successful apply
     consumes the revision, even for a no-op. Other changes to the focused
     pane, listing, filter, sort or selection can invalidate it (ERROR_STATE).
     Read again before retrying. No operation opens or modifies any files. */
typedef struct PulseActionsV2 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *nav_back)(void* context);
    PulseStatus(PULSE_CALL *nav_forward)(void* context);
    PulseStatus(PULSE_CALL *nav_up)(void* context);
    PulseStatus(PULSE_CALL *nav_refresh)(void* context);
    PulseStatus(PULSE_CALL *tab_new)(void* context);
    PulseStatus(PULSE_CALL *tab_close_active)(void* context);
    PulseStatus(PULSE_CALL *tab_duplicate)(void* context);
    PulseStatus(PULSE_CALL *tab_activate)(void* context, uint32_t index);
    PulseStatus(PULSE_CALL *tab_set_pinned)(void* context, uint32_t index, uint32_t pinned);
    PulseStatus(PULSE_CALL *tab_set_color)(void* context, uint32_t index, uint32_t color);
    PulseStatus(PULSE_CALL *tab_query_state)(void* context, PulseTabState* out);
    PulseStatus(PULSE_CALL *set_layout)(void* context, uint32_t layout_preset);
    PulseStatus(PULSE_CALL *pane_focus)(void* context, uint32_t pane_index);
    PulseStatus(PULSE_CALL *pane_query_state)(void* context, PulsePaneState* out);
    PulseStatus(PULSE_CALL *view_set_mode)(void* context, uint32_t mode);
    PulseStatus(PULSE_CALL *view_set_sort)(void* context, uint32_t column, uint32_t descending);
    PulseStatus(PULSE_CALL *selection_select_all)(void* context);
    PulseStatus(PULSE_CALL *selection_invert)(void* context);
    PulseStatus(PULSE_CALL *selection_clear)(void* context);
    PulseStatus(PULSE_CALL *view_read)(void* context, uint64_t revision, uint32_t offset,
        uint32_t limit, PulseActionViewFn callback, void* user);
    PulseStatus(PULSE_CALL *view_reveal)(void* context, uint64_t revision, uint32_t row);
    PulseStatus(PULSE_CALL *selection_apply)(void* context, uint64_t revision, uint32_t mode,
        const uint32_t* rows, uint32_t count);
} PulseActionsV2;
enum {
    PULSE_ACTION_PANE_FOCUSED = 1u, /* Within this tab */
    PULSE_ACTION_PANE_LOADING = 2u,
    PULSE_ACTION_PANE_DIRECTORY = 4u, /* Loaded ordinary directory */
    PULSE_ACTION_GROUP_NONE = 0u,
    PULSE_ACTION_GROUP_NAME = 1u,
    PULSE_ACTION_GROUP_DATE = 2u,
    PULSE_ACTION_GROUP_TYPE = 3u,
    PULSE_ACTION_GROUP_SIZE = 4u,
    PULSE_ACTION_GROUP_TAG = 5u,
    PULSE_ACTION_GROUP_COLUMN = 6u
};
typedef struct PulseActionPane {
    uint32_t size;
    uint32_t flags;
    PulseStringView directory; /* Empty unless PANE_DIRECTORY. */
} PulseActionPane;
typedef struct PulseActionWorkspace {
    uint32_t size;
    uint32_t tab;
    uint32_t tab_count;
    uint32_t active;
    uint32_t pinned;
    uint32_t color;
    uint32_t layout;
    uint32_t count;
    const PulseActionPane* panes; /* Screen order, as for pane_focus. */
} PulseActionWorkspace;
typedef void(PULSE_CALL *PulseActionWorkspaceFn)(void* user, const PulseActionWorkspace* workspace);

/* V2 prefix. workspace_read reads one window tab. pane_read pages its loaded
   panes without activating either tab or pane. Both require context.read and
   files.readDirectory. Borrowed callbacks use the view_read lifetime rules.
   pane_read has a separate read-only revision, valid for the same tab and
   pane indices only. A new pane scan supersedes the previous pane scan.
   view_set_filter and view_set_group consume a focused view_read revision and
   use the V2 permissions. Filter uses the built-in name/tag expression (empty
   clears, max 511 UTF-16 code units). Grouping follows the UI including its
   folder preference. For COLUMN supply a visible pulse.columns id owned by
   this package in Details, otherwise pass an empty column_id. */
typedef struct PulseActionsV3 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *nav_back)(void* context);
    PulseStatus(PULSE_CALL *nav_forward)(void* context);
    PulseStatus(PULSE_CALL *nav_up)(void* context);
    PulseStatus(PULSE_CALL *nav_refresh)(void* context);
    PulseStatus(PULSE_CALL *tab_new)(void* context);
    PulseStatus(PULSE_CALL *tab_close_active)(void* context);
    PulseStatus(PULSE_CALL *tab_duplicate)(void* context);
    PulseStatus(PULSE_CALL *tab_activate)(void* context, uint32_t index);
    PulseStatus(PULSE_CALL *tab_set_pinned)(void* context, uint32_t index, uint32_t pinned);
    PulseStatus(PULSE_CALL *tab_set_color)(void* context, uint32_t index, uint32_t color);
    PulseStatus(PULSE_CALL *tab_query_state)(void* context, PulseTabState* out);
    PulseStatus(PULSE_CALL *set_layout)(void* context, uint32_t layout_preset);
    PulseStatus(PULSE_CALL *pane_focus)(void* context, uint32_t pane_index);
    PulseStatus(PULSE_CALL *pane_query_state)(void* context, PulsePaneState* out);
    PulseStatus(PULSE_CALL *view_set_mode)(void* context, uint32_t mode);
    PulseStatus(PULSE_CALL *view_set_sort)(void* context, uint32_t column, uint32_t descending);
    PulseStatus(PULSE_CALL *selection_select_all)(void* context);
    PulseStatus(PULSE_CALL *selection_invert)(void* context);
    PulseStatus(PULSE_CALL *selection_clear)(void* context);
    PulseStatus(PULSE_CALL *view_read)(void* context, uint64_t revision, uint32_t offset,
        uint32_t limit, PulseActionViewFn callback, void* user);
    PulseStatus(PULSE_CALL *view_reveal)(void* context, uint64_t revision, uint32_t row);
    PulseStatus(PULSE_CALL *selection_apply)(void* context, uint64_t revision, uint32_t mode,
        const uint32_t* rows, uint32_t count);
    PulseStatus(PULSE_CALL *workspace_read)(void* context, uint32_t tab,
        PulseActionWorkspaceFn callback, void* user);
    PulseStatus(PULSE_CALL *pane_read)(void* context, uint32_t tab, uint32_t pane, uint64_t revision,
        uint32_t offset, uint32_t limit, PulseActionViewFn callback, void* user);
    PulseStatus(PULSE_CALL *view_set_filter)(void* context, uint64_t revision, PulseStringView expression);
    PulseStatus(PULSE_CALL *view_set_group)(void* context, uint64_t revision, uint32_t group, PulseStringView column_id);
} PulseActionsV3;
typedef uint64_t PulseWorkspaceSubscriptionId;
enum {
    PULSE_WORKSPACE_TABS = 1u,       /* Add, remove, reorder, pin or color. */
    PULSE_WORKSPACE_LAYOUT = 2u,     /* Split tree, pane order, zoom or divider. */
    PULSE_WORKSPACE_FOCUS = 4u,      /* Active tab or focused pane. */
    PULSE_WORKSPACE_DIRECTORY = 8u,  /* Navigation, loading or a new listing. */
    PULSE_WORKSPACE_SELECTION = 16u,
    PULSE_WORKSPACE_VIEW = 32u,      /* Filter, mode, sort, grouping or visibility. */
    PULSE_WORKSPACE_ALL = 63u,
    PULSE_WORKSPACE_INITIAL = 64u,   /* Delivered once irrespective of the mask. */
    PULSE_WORKSPACE_SUBSCRIPTION_LIMIT = 16u
};
typedef struct PulseActionWorkspaceEvent {
    uint32_t size;
    uint32_t changes;
    uint64_t sequence; /* Monotonic per attachment. Not a page revision. */
    uint32_t tab_count;
    uint32_t active_tab; /* UINT32_MAX when unavailable. */
    uint32_t changed_tab; /* Hint only. UINT32_MAX for initial, structural or multi-tab changes. */
    uint32_t reserved;
} PulseActionWorkspaceEvent;
typedef void(PULSE_CALL *PulseWorkspaceChangeFn)(void* user, const PulseActionWorkspaceEvent* event);

/* V3 prefix. Subscribe with a nonzero subset of PULSE_WORKSPACE_ALL.
   Requires context.read, files.readDirectory and context.events. Owner UI
   thread only. Initial delivery is deferred. The session tick coalesces
   changes across all tabs, including background panes. This is an invalidation
   signal, not a journal. Read the current tab/pane again for data. No paths
   or row buffers are retained by the event. The event is borrowed only through
   the callback. Unsubscribe and stop suppress further deliveries. */
typedef struct PulseActionsV4 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *nav_back)(void* context);
    PulseStatus(PULSE_CALL *nav_forward)(void* context);
    PulseStatus(PULSE_CALL *nav_up)(void* context);
    PulseStatus(PULSE_CALL *nav_refresh)(void* context);
    PulseStatus(PULSE_CALL *tab_new)(void* context);
    PulseStatus(PULSE_CALL *tab_close_active)(void* context);
    PulseStatus(PULSE_CALL *tab_duplicate)(void* context);
    PulseStatus(PULSE_CALL *tab_activate)(void* context, uint32_t index);
    PulseStatus(PULSE_CALL *tab_set_pinned)(void* context, uint32_t index, uint32_t pinned);
    PulseStatus(PULSE_CALL *tab_set_color)(void* context, uint32_t index, uint32_t color);
    PulseStatus(PULSE_CALL *tab_query_state)(void* context, PulseTabState* out);
    PulseStatus(PULSE_CALL *set_layout)(void* context, uint32_t layout_preset);
    PulseStatus(PULSE_CALL *pane_focus)(void* context, uint32_t pane_index);
    PulseStatus(PULSE_CALL *pane_query_state)(void* context, PulsePaneState* out);
    PulseStatus(PULSE_CALL *view_set_mode)(void* context, uint32_t mode);
    PulseStatus(PULSE_CALL *view_set_sort)(void* context, uint32_t column, uint32_t descending);
    PulseStatus(PULSE_CALL *selection_select_all)(void* context);
    PulseStatus(PULSE_CALL *selection_invert)(void* context);
    PulseStatus(PULSE_CALL *selection_clear)(void* context);
    PulseStatus(PULSE_CALL *view_read)(void* context, uint64_t revision, uint32_t offset,
        uint32_t limit, PulseActionViewFn callback, void* user);
    PulseStatus(PULSE_CALL *view_reveal)(void* context, uint64_t revision, uint32_t row);
    PulseStatus(PULSE_CALL *selection_apply)(void* context, uint64_t revision, uint32_t mode,
        const uint32_t* rows, uint32_t count);
    PulseStatus(PULSE_CALL *workspace_read)(void* context, uint32_t tab,
        PulseActionWorkspaceFn callback, void* user);
    PulseStatus(PULSE_CALL *pane_read)(void* context, uint32_t tab, uint32_t pane, uint64_t revision,
        uint32_t offset, uint32_t limit, PulseActionViewFn callback, void* user);
    PulseStatus(PULSE_CALL *view_set_filter)(void* context, uint64_t revision, PulseStringView expression);
    PulseStatus(PULSE_CALL *view_set_group)(void* context, uint64_t revision, uint32_t group, PulseStringView column_id);
    PulseStatus(PULSE_CALL *workspace_subscribe)(void* context, uint32_t mask,
        PulseWorkspaceChangeFn callback, void* user, PulseWorkspaceSubscriptionId* out_id);
    PulseStatus(PULSE_CALL *workspace_unsubscribe)(void* context, PulseWorkspaceSubscriptionId id);
} PulseActionsV4;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
