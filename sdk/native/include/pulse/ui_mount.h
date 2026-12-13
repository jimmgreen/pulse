#ifndef PULSE_NATIVE_UI_MOUNT_H
#define PULSE_NATIVE_UI_MOUNT_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_UI_MOUNT_INTERFACE "pulse.ui.mount"
#define PULSE_UI_MOUNT_INTERFACE_NAME PULSE_UI_MOUNT_INTERFACE
#define PULSE_UI_MOUNT_VERSION_1 1u
#define PULSE_UI_MOUNT_VERSION_2 2u
#define PULSE_UI_MOUNT_VERSION_3 3u
/* UI-thread attachment API. A mount moves the existing panel and preserves its
   controls, state and subscriptions. SIDEBAR (1) docks in the host extension
   dock following the user's global preference (ui_extension_dock: right or
   bottom); WORKSPACE (2) is the host content area, not a tab or desktop.
   V2 adds explicit dock-side overrides SIDEBAR_RIGHT (3) and BOTTOM (4), which
   share the host extension dock with SIDEBAR (1). V1 set() rejects placements
   > PULSE_UI_MOUNT_WORKSPACE with PULSE_ERROR_ARGUMENT. V2/V3 set() accept 0..4.
   WORKSPACE has one occupant. A busy workspace or full dock returns STATE
   without replacing its occupant. A narrow or short host may fall back to
   WINDOW; get/events report actual placement. subscribe schedules an initial
   snapshot for a later host turn. Changes to placement, client dimensions, DPI,
   theme and focus are coalesced per turn. At most 16 subscriptions exist per
   attachment. unsubscribe/close/stop cancel queued delivery. Callbacks may
   unsubscribe, move or close their panel and never nest. Info is borrowed until
   callback return. size must equal sizeof PulseUiMountInfo. No exception may
   cross this ABI. */
#pragma pack(push, 8)
enum {
    PULSE_UI_MOUNT_WINDOW = 0u,
    PULSE_UI_MOUNT_SIDEBAR = 1u,
    PULSE_UI_MOUNT_WORKSPACE = 2u,
    PULSE_UI_MOUNT_SIDEBAR_RIGHT = 3u,
    PULSE_UI_MOUNT_BOTTOM = 4u
};
typedef struct PulseUiMountInfo {
    uint32_t size;
    uint32_t placement;
    uint32_t width_dip;
    uint32_t height_dip;
    uint32_t dpi;
    uint32_t dark;
    uint32_t focused;
    uint32_t reserved;
    uint64_t revision;
} PulseUiMountInfo;
typedef void(PULSE_CALL *PulseUiMountChangedFn)(void *user, uint64_t panel, const PulseUiMountInfo *info);
typedef struct PulseUiMountV1 {
    uint32_t size;
    uint32_t version;
    void *context;
    PulseStatus(PULSE_CALL *set)(void *context, uint64_t panel, uint32_t placement);
    PulseStatus(PULSE_CALL *get)(void *context, uint64_t panel, PulseUiMountInfo *info);
    PulseStatus(PULSE_CALL *subscribe)(void *context, uint64_t panel, PulseUiMountChangedFn callback,
                                       void *user, uint64_t *token);
    PulseStatus(PULSE_CALL *unsubscribe)(void *context, uint64_t token);
} PulseUiMountV1;
/* V2 interface table: append-only prefix extension of PulseUiMountV1 whose
   set() also accepts PULSE_UI_MOUNT_SIDEBAR_RIGHT (3) and PULSE_UI_MOUNT_BOTTOM (4),
   and whose supported_placements() reports the bitmask (1u << placement) of
   placements supported by the host. */
typedef struct PulseUiMountV2 {
    uint32_t size;
    uint32_t version;
    void *context;
    PulseStatus(PULSE_CALL *set)(void *context, uint64_t panel, uint32_t placement);
    PulseStatus(PULSE_CALL *get)(void *context, uint64_t panel, PulseUiMountInfo *info);
    PulseStatus(PULSE_CALL *subscribe)(void *context, uint64_t panel, PulseUiMountChangedFn callback,
                                       void *user, uint64_t *token);
    PulseStatus(PULSE_CALL *unsubscribe)(void *context, uint64_t token);
    PulseStatus(PULSE_CALL *supported_placements)(void *context, uint32_t *out_mask);
} PulseUiMountV2;

/* V3. All structs require size == sizeof(struct). get_bounds reports the
   panel's outer rectangle for any placement. The origin is in virtual screen
   pixels (negative coordinates are valid), dimensions in DIPs. Only WINDOW
   can be positioned. Requested dimensions must be 160..8192 by 96..8192
   DIPs. The host fits the result to the nearest monitor's work area without
   activating the window. activate selects a dock tab if needed and requests
   keyboard focus inside the active host. Embedded settings pages do not
   support these operations or drop targets. */
typedef struct PulseUiPanelBounds {
    uint32_t size;
    int32_t x_px;
    int32_t y_px;
    uint32_t width_dip;
    uint32_t height_dip;
} PulseUiPanelBounds;
typedef struct PulseUiDropRegion {
    uint32_t size;
    int32_t left_dip;
    int32_t top_dip;
    int32_t right_dip;
    int32_t bottom_dip;
} PulseUiDropRegion;
enum {
    PULSE_UI_DROP_PHASE_ENTER = 1u,
    PULSE_UI_DROP_PHASE_OVER = 2u,
    PULSE_UI_DROP_PHASE_LEAVE = 3u,
    PULSE_UI_DROP_PHASE_DROP = 4u
};
enum {
    PULSE_UI_DROP_NONE = 0u,
    PULSE_UI_DROP_COPY = 1u
};
enum {
    PULSE_UI_DROP_KEY_SHIFT = 4u,
    PULSE_UI_DROP_KEY_CONTROL = 8u,
    PULSE_UI_DROP_KEY_ALT = 32u
};
typedef struct PulseUiDropEvent {
    uint32_t size;
    uint32_t phase;
    int32_t x_dip;
    int32_t y_dip;
    uint32_t keys;
    uint32_t path_count;
    const PulseStringView *paths;
    uint64_t token;
} PulseUiDropEvent;
/* Targets are scoped to the caller's panel, up to 16 per panel. NULL region
   covers the client area. Explicit rectangles use client DIPs and exclude
   the right and bottom edges. The newest matching rectangle wins, then the
   newest whole-panel target. Moving between targets sends LEAVE then ENTER.
   Return COPY to accept ENTER/OVER and confirm DROP. All other results reject.
   Cancellation, rejected hover or invalid data ends with LEAVE (result ignored).
   Unregister, close and stop revoke callbacks immediately, even inside a call.
   Only DROP carries borrowed UTF-8 paths (CF_HDROP, up to 256 paths and 1 MiB
   of UTF-8). Copy data before returning. No file is opened, moved or deleted
   by this API. The host does not stage virtual files or retain source data. */
typedef uint32_t(PULSE_CALL *PulseUiDropFn)(void *user, uint64_t panel, const PulseUiDropEvent *event);
typedef struct PulseUiMountV3 {
    uint32_t size;
    uint32_t version;
    void *context;
    PulseStatus(PULSE_CALL *set)(void *context, uint64_t panel, uint32_t placement);
    PulseStatus(PULSE_CALL *get)(void *context, uint64_t panel, PulseUiMountInfo *info);
    PulseStatus(PULSE_CALL *subscribe)(void *context, uint64_t panel, PulseUiMountChangedFn callback,
                                       void *user, uint64_t *token);
    PulseStatus(PULSE_CALL *unsubscribe)(void *context, uint64_t token);
    PulseStatus(PULSE_CALL *supported_placements)(void *context, uint32_t *out_mask);
    PulseStatus(PULSE_CALL *get_bounds)(void *context, uint64_t panel, PulseUiPanelBounds *bounds);
    PulseStatus(PULSE_CALL *set_window_bounds)(void *context, uint64_t panel, const PulseUiPanelBounds *bounds);
    PulseStatus(PULSE_CALL *activate)(void *context, uint64_t panel);
    PulseStatus(PULSE_CALL *register_drop_target)(void *context, uint64_t panel, const PulseUiDropRegion *region,
                                                 PulseUiDropFn callback, void *user, uint64_t *token);
    PulseStatus(PULSE_CALL *unregister_drop_target)(void *context, uint64_t token);
} PulseUiMountV3;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
