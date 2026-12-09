#ifndef PULSE_NATIVE_ACTIONS_H
#define PULSE_NATIVE_ACTIONS_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_ACTIONS_INTERFACE "pulse.actions"
#define PULSE_ACTIONS_INTERFACE_NAME "pulse.actions"
#define PULSE_ACTIONS_VERSION_1 1u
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
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
