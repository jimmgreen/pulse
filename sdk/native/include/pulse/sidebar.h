#ifndef PULSE_NATIVE_SIDEBAR_H
#define PULSE_NATIVE_SIDEBAR_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_SIDEBAR_INTERFACE "pulse.sidebar"
#define PULSE_SIDEBAR_INTERFACE_NAME PULSE_SIDEBAR_INTERFACE
#define PULSE_SIDEBAR_VERSION_1 1u
/* Custom sidebar sections and two-level trees (pulse.sidebar V1).
   - Quotas: at most 2 custom sections per package, 32 items per section, and
     8 plugin sections globally per window.
   - Tree depth: at most 2 levels. Top-level items have an empty parent_id
     (indent 0); child items name an existing top-level item in the same
     section (indent 1). Removing a top-level item also removes its children.
   - Threading: register_section, unregister_section, upsert_item and
     remove_item run on the owner UI thread only. set_item_badge is safe to
     call from ANY thread (including background workers) and atomically bumps
     the host sidebar revision to trigger a repaint.
   - Navigation allowlist (PULSE_SIDEBAR_ACTION_NAVIGATE): accepts only local
     absolute drive paths (e.g. "C:\\..."), valid "pulse:vfs:..." URIs, and
     the exact lowercase "pulse:this-pc" URI. UNC paths, relative paths, and
     arbitrary internal "pulse:" URIs are rejected with PULSE_ERROR_ARGUMENT.
   - Callbacks run on the owner UI thread and are never invoked after
     remove_item, unregister_section, or session close returns.
   No C++ exception may cross this ABI boundary. */
#pragma pack(push, 8)
typedef uint64_t PulseSidebarSectionHandle;

enum {
    PULSE_SIDEBAR_TONE_DEFAULT = 0u,
    PULSE_SIDEBAR_TONE_MUTED   = 1u,
    PULSE_SIDEBAR_TONE_ACCENT  = 2u,
    PULSE_SIDEBAR_TONE_SUCCESS = 3u,
    PULSE_SIDEBAR_TONE_WARNING = 4u,
    PULSE_SIDEBAR_TONE_DANGER  = 5u
};

enum {
    PULSE_SIDEBAR_SECTION_COLLAPSED = 1u << 0 /* Start collapsed by default. */
};

enum {
    PULSE_SIDEBAR_ITEM_EXPANDABLE = 1u << 0, /* Top-level item displays an expand chevron. */
    PULSE_SIDEBAR_ITEM_EXPANDED   = 1u << 1  /* Top-level item starts expanded (children visible). */
};

enum {
    PULSE_SIDEBAR_ACTION_NONE     = 0u, /* Display-only or expand-only row. */
    PULSE_SIDEBAR_ACTION_NAVIGATE = 1u, /* Navigate active pane to target_path. */
    PULSE_SIDEBAR_ACTION_COMMAND  = 2u  /* Invoke on_activate callback on UI thread. */
};

typedef void(PULSE_CALL *PulseSidebarActivateFn)(
    void* user, PulseSidebarSectionHandle section, PulseStringView item_id);

typedef void(PULSE_CALL *PulseSidebarToggleExpandFn)(
    void* user, PulseSidebarSectionHandle section, PulseStringView item_id, uint32_t expanded);

typedef struct PulseSidebarSectionDesc {
    uint32_t size;              /* sizeof(PulseSidebarSectionDesc) */
    uint32_t flags;             /* PULSE_SIDEBAR_SECTION_* */
    PulseStringView id;         /* ASCII [A-Za-z0-9._-], 1..64 bytes, unique within package */
    PulseStringView title;      /* UTF-8 header text, 1..64 bytes, no control characters */
    PulseStringView rail_title; /* Optional UTF-8 short rail label, 0..32 bytes, no control chars */
    PulseStringView icon;       /* Optional icon name, "<pkg>/<name>", or "#<id>" (optional "icon:" prefix), 0..96 bytes */
    uint32_t icon_tone;         /* PULSE_SIDEBAR_TONE_* */
    uint32_t reserved;          /* Must be 0 */
} PulseSidebarSectionDesc;

typedef struct PulseSidebarItemDesc {
    uint32_t size;              /* sizeof(PulseSidebarItemDesc) */
    uint32_t flags;             /* PULSE_SIDEBAR_ITEM_* (top-level items only) */
    PulseStringView id;         /* ASCII [A-Za-z0-9._-], 1..64 bytes, unique within section */
    PulseStringView parent_id;  /* Empty for top-level (indent 0), or existing top-level item id (indent 1) */
    PulseStringView label;      /* UTF-8 row label, 1..96 bytes, no control characters */
    PulseStringView detail;     /* Optional UTF-8 detail/tooltip, 0..256 bytes, no control characters */
    PulseStringView icon;       /* Optional icon name, "<pkg>/<name>", or "#<id>" (optional "icon:" prefix), 0..96 bytes */
    PulseStringView badge_text; /* Optional UTF-8 badge text, 0..32 bytes, no control characters */
    uint32_t icon_tone;         /* PULSE_SIDEBAR_TONE_* */
    uint32_t badge_tone;        /* PULSE_SIDEBAR_TONE_* */
    uint32_t action_kind;       /* PULSE_SIDEBAR_ACTION_* */
    uint32_t reserved;          /* Must be 0 */
    PulseStringView target_path;/* Required for ACTION_NAVIGATE (1..4096 bytes); empty otherwise */
    PulseSidebarActivateFn on_activate;          /* Required for ACTION_COMMAND; NULL otherwise */
    PulseSidebarToggleExpandFn on_toggle_expand; /* Optional for top-level items; NULL for children */
    void* user;                 /* Opaque pointer passed to on_activate and on_toggle_expand */
} PulseSidebarItemDesc;

typedef struct PulseSidebarV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *register_section)(
        void* context, const PulseSidebarSectionDesc* desc, PulseSidebarSectionHandle* out_handle);
    PulseStatus(PULSE_CALL *unregister_section)(
        void* context, PulseSidebarSectionHandle section);
    PulseStatus(PULSE_CALL *upsert_item)(
        void* context, PulseSidebarSectionHandle section, const PulseSidebarItemDesc* desc);
    PulseStatus(PULSE_CALL *remove_item)(
        void* context, PulseSidebarSectionHandle section, PulseStringView item_id);
    /* Any-thread safe: updates badge_text (0..32 UTF-8 bytes, no control chars; empty clears)
       and badge_tone (PULSE_SIDEBAR_TONE_*) for an existing item in an owned section. */
    PulseStatus(PULSE_CALL *set_item_badge)(
        void* context, PulseSidebarSectionHandle section, PulseStringView item_id,
        PulseStringView badge_text, uint32_t badge_tone);
} PulseSidebarV1;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
