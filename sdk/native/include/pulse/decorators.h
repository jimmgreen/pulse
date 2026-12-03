#ifndef PULSE_NATIVE_DECORATORS_H
#define PULSE_NATIVE_DECORATORS_H
#include "abi.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_DECORATORS_INTERFACE "pulse.decorators"
#define PULSE_DECORATORS_INTERFACE_NAME "pulse.decorators"
#define PULSE_DECORATORS_VERSION_1 1u

#define PULSE_DECORATOR_MAX_PILLS 2u
#define PULSE_DECORATOR_MAX_BADGES 3u
#define PULSE_DECORATOR_MAX_DETAILS_ROWS 12u
#define PULSE_DECORATOR_MAX_BATCH 64u

#pragma pack(push, 8)
typedef uint64_t PulseDecoratorHandle;

enum {
    PULSE_DECORATOR_APPLIES_FILES = 1u << 0,
    PULSE_DECORATOR_APPLIES_FOLDERS = 1u << 1,
    PULSE_DECORATOR_APPLIES_ALL = (1u << 2) - 1u
};

enum {
    PULSE_DECORATOR_ITEM_DIRECTORY = 1u << 0
};

/* Semantic color roles matching pulse.columns tones 0..5, plus custom 0x00RRGGBB. */
enum {
    PULSE_DECORATOR_TONE_DEFAULT = 0u,
    PULSE_DECORATOR_TONE_MUTED = 1u,
    PULSE_DECORATOR_TONE_ACCENT = 2u,
    PULSE_DECORATOR_TONE_SUCCESS = 3u,
    PULSE_DECORATOR_TONE_WARNING = 4u,
    PULSE_DECORATOR_TONE_DANGER = 5u,
    PULSE_DECORATOR_TONE_RGB = 6u
};

/* Preferred corner for an icon badge. Host avoids corners already occupied by
   built-in Pulse overlays (bottom-left link, bottom-right protected, top-left
   cloud/mtime) and falls back to top-right as the primary slot. */
enum {
    PULSE_DECORATOR_CORNER_AUTO = 0u,
    PULSE_DECORATOR_CORNER_TOP_RIGHT = 1u,
    PULSE_DECORATOR_CORNER_TOP_LEFT = 2u,
    PULSE_DECORATOR_CORNER_BOTTOM_RIGHT = 3u,
    PULSE_DECORATOR_CORNER_BOTTOM_LEFT = 4u
};

/* Visual layers enabled on a PulseItemDecoration record. */
enum {
    PULSE_DECORATOR_ROW_TINT = 1u << 0,
    PULSE_DECORATOR_ROW_LEFT_BAR = 1u << 1,
    PULSE_DECORATOR_NAME_COLOR = 1u << 2,
    PULSE_DECORATOR_FLAGS_ALL = (1u << 3) - 1u
};

/* One listed or selected item, borrowed for the duration of the query call.
   Host only queries eligible local and mounted VFS paths (never UNC or virtual). */
typedef struct PulseDecoratorItem {
    uint32_t size; /* sizeof(PulseDecoratorItem) */
    uint32_t flags; /* PULSE_DECORATOR_ITEM_* */
    PulseStringView path; /* Full UTF-8 file system or VFS path */
    uint64_t size_bytes; /* 0 for folders */
    int64_t modified_unix_ms; /* <= 0 when unknown */
} PulseDecoratorItem;

/* One inline pill drawn after the item name in Details view (at most 2 per item
   across all plugins). */
typedef struct PulseDecoratorPill {
    uint32_t size; /* sizeof(PulseDecoratorPill) */
    uint32_t tone; /* PULSE_DECORATOR_TONE_* (DEFAULT..RGB) */
    uint32_t rgb; /* 0x00RRGGBB when tone == PULSE_DECORATOR_TONE_RGB; else 0 */
    uint32_t reserved; /* Reserved; set to 0 */
    PulseStringView text; /* UTF-8, 1..48 bytes, no control characters */
} PulseDecoratorPill;

/* One icon badge drawn on an item's icon corner (at most 3 merged per item,
   converged to <= 2 on 16 DIP Details icons). */
typedef struct PulseDecoratorBadge {
    uint32_t size; /* sizeof(PulseDecoratorBadge) */
    uint32_t tone; /* PULSE_DECORATOR_TONE_DEFAULT..DANGER */
    uint32_t corner_hint; /* PULSE_DECORATOR_CORNER_* */
    uint32_t reserved; /* Reserved; set to 0 */
    PulseStringView icon; /* Built-in icon name, package icon name, "<package>/<name>"
                             or "#<id>" (optional "icon:" prefix), 1..96 bytes */
} PulseDecoratorBadge;

/* Deep list-row decoration payload for one item. Borrowed during set_decoration. */
typedef struct PulseItemDecoration {
    uint32_t size; /* sizeof(PulseItemDecoration) */
    uint32_t flags; /* Combination of PULSE_DECORATOR_ROW_TINT / ROW_LEFT_BAR / NAME_COLOR */
    uint32_t row_tone; /* PULSE_DECORATOR_TONE_* when ROW_TINT or ROW_LEFT_BAR is set */
    uint32_t row_rgb; /* 0x00RRGGBB when row_tone == PULSE_DECORATOR_TONE_RGB; else 0 */
    float row_alpha; /* 0.0f = host default (0.08f); positive values clamped to 0.04f..0.14f */
    uint32_t name_tone; /* PULSE_DECORATOR_TONE_* when NAME_COLOR is set */
    uint32_t name_rgb; /* 0x00RRGGBB when name_tone == PULSE_DECORATOR_TONE_RGB; else 0 */
    uint32_t pill_count; /* 0..PULSE_DECORATOR_MAX_PILLS (2) */
    const PulseDecoratorPill* pills; /* Borrowed array of pill_count entries */
    uint32_t badge_count; /* 0..PULSE_DECORATOR_MAX_BADGES (3) */
    uint32_t reserved; /* Reserved; set to 0 */
    const PulseDecoratorBadge* badges; /* Borrowed array of badge_count entries */
} PulseItemDecoration;

/* One batch of list items, valid for the duration of the query call. */
typedef struct PulseItemDecorationBatch {
    uint32_t size; /* sizeof(PulseItemDecorationBatch) */
    uint32_t count; /* 1..PULSE_DECORATOR_MAX_BATCH (64) */
    const PulseDecoratorItem* items;
    void* context;
    /* Non-zero once the host no longer needs this batch (folder left, invalidated, removed). */
    uint32_t(PULSE_CALL *is_cancelled)(void* context);
    /* Sets the decoration of items[index]. At most once per index. */
    PulseStatus(PULSE_CALL *set_decoration)(
        void* context, uint32_t index, const PulseItemDecoration* value);
} PulseItemDecorationBatch;

/* Runs on a host worker thread, never on the UI thread, one batch at a time per
   provider. Items left unset remain undecorated; results are cached per (path, size,
   mtime) until the file changes or the plugin calls invalidate. */
typedef PulseStatus(PULSE_CALL *PulseItemDecoratorQueryFn)(
    void* user, const PulseItemDecorationBatch* batch);

/* One key/value metadata row inside a details-panel extension section. */
typedef struct PulseDetailsRow {
    uint32_t size; /* sizeof(PulseDetailsRow) */
    uint32_t tone; /* PULSE_DECORATOR_TONE_DEFAULT..DANGER */
    uint32_t monospace; /* Non-zero: render value in monospace (hashes, IDs, paths) */
    uint32_t reserved; /* Reserved; set to 0 */
    PulseStringView label; /* UTF-8, 1..64 bytes, no control characters */
    PulseStringView value; /* UTF-8, 0..512 bytes, no control characters */
} PulseDetailsRow;

/* One collapsible metadata card shown in the details panel (at most 4 cards per file
   across all plugins). Borrowed during set_section. */
typedef struct PulseDetailsSection {
    uint32_t size; /* sizeof(PulseDetailsSection) */
    uint32_t row_count; /* 1..PULSE_DECORATOR_MAX_DETAILS_ROWS (12) */
    PulseStringView title; /* UTF-8, 1..64 bytes, no control characters */
    const PulseDetailsRow* rows; /* Borrowed array of row_count entries */
} PulseDetailsSection;

/* Single-item details metadata query, valid for the duration of the query call. */
typedef struct PulseDetailsRequest {
    uint32_t size; /* sizeof(PulseDetailsRequest) */
    uint32_t reserved; /* 0 */
    const PulseDecoratorItem* item;
    void* context;
    /* Non-zero once the host no longer needs this query (selection changed, invalidated, removed). */
    uint32_t(PULSE_CALL *is_cancelled)(void* context);
    /* Sets the section for item. At most once per request; omit to show no card. */
    PulseStatus(PULSE_CALL *set_section)(
        void* context, const PulseDetailsSection* section);
} PulseDetailsRequest;

/* Runs on a host worker thread, never on the UI thread, one item at a time per
   provider. Cached by (path, size, mtime) until file change or invalidate. */
typedef PulseStatus(PULSE_CALL *PulseDetailsQueryFn)(
    void* user, const PulseDetailsRequest* request);

typedef struct PulseItemDecoratorDesc {
    uint32_t size; /* sizeof(PulseItemDecoratorDesc) */
    uint32_t applies_to; /* PULSE_DECORATOR_APPLIES_*; 0 = files and folders */
    PulseStringView id; /* ASCII [A-Za-z0-9._-], 1..64 bytes, unique within package */
    PulseStringView title; /* UTF-8 display name, 1..64 bytes, no control characters */
    PulseStringView extensions; /* Optional ".jpg;.png", 0..512 bytes: only these files are asked */
    PulseItemDecoratorQueryFn query;
    void* user;
} PulseItemDecoratorDesc;

typedef struct PulseDetailsProviderDesc {
    uint32_t size; /* sizeof(PulseDetailsProviderDesc) */
    uint32_t applies_to; /* PULSE_DECORATOR_APPLIES_*; 0 = files and folders */
    PulseStringView id; /* ASCII [A-Za-z0-9._-], 1..64 bytes, unique within package */
    PulseStringView title; /* UTF-8 default section title, 1..64 bytes, no control characters */
    PulseStringView extensions; /* Optional ".jpg;.png", 0..512 bytes */
    PulseDetailsQueryFn query;
    void* user;
} PulseDetailsProviderDesc;

/* Deep file-list item decorators and details-panel metadata sections for local and
   mounted VFS paths. All table calls run on the owner UI thread. Up to 2 item
   decorators and 2 details providers per package. Queries run asynchronously on
   dedicated host worker threads; invalidate with an empty path drops every cached
   entry of the provider, or with a path drops that item's cached entry. unregister
   blocks until any in-flight query callback for that provider returns (observing
   is_cancelled != 0), so provider user data may be freed immediately after; query
   callbacks must therefore never wait on the UI thread. */
typedef struct PulseDecoratorsV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *register_item_decorator)(
        void* context, const PulseItemDecoratorDesc* desc, PulseDecoratorHandle* out_handle);
    PulseStatus(PULSE_CALL *register_details_provider)(
        void* context, const PulseDetailsProviderDesc* desc, PulseDecoratorHandle* out_handle);
    PulseStatus(PULSE_CALL *invalidate)(
        void* context, PulseDecoratorHandle handle, PulseStringView path);
    PulseStatus(PULSE_CALL *unregister)(
        void* context, PulseDecoratorHandle handle);
} PulseDecoratorsV1;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
