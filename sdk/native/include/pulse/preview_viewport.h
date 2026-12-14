#ifndef PULSE_NATIVE_PREVIEW_VIEWPORT_H
#define PULSE_NATIVE_PREVIEW_VIEWPORT_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_PREVIEW_VIEWPORT_INTERFACE_NAME "pulse.preview.viewport"
#define PULSE_PREVIEW_VIEWPORT_VERSION_1 1u
#pragma pack(push, 8)
typedef uint64_t PulseViewportProviderId;
enum {
    PULSE_VIEWPORT_LOADING = 1u,
    PULSE_VIEWPORT_READY = 2u,
    PULSE_VIEWPORT_FAILED = 3u
};
enum {
    PULSE_VIEWPORT_CURSOR_ARROW = 0u,
    PULSE_VIEWPORT_CURSOR_HAND = 1u,
    PULSE_VIEWPORT_CURSOR_SIZEALL = 2u,
    PULSE_VIEWPORT_CURSOR_CROSS = 3u,
    PULSE_VIEWPORT_CURSOR_WAIT = 4u
};
enum {
    PULSE_VIEWPORT_POINTER_MOVE = 1u,
    PULSE_VIEWPORT_POINTER_DOWN = 2u,
    PULSE_VIEWPORT_POINTER_UP = 3u,
    PULSE_VIEWPORT_POINTER_DBLCLK = 4u,
    PULSE_VIEWPORT_POINTER_WHEEL = 5u,
    PULSE_VIEWPORT_POINTER_HWHEEL = 6u,
    PULSE_VIEWPORT_POINTER_LEAVE = 7u,
    PULSE_VIEWPORT_POINTER_CANCEL = 8u
};
enum {
    PULSE_VIEWPORT_BUTTON_NONE = 0u,
    PULSE_VIEWPORT_BUTTON_LEFT = 1u,
    PULSE_VIEWPORT_BUTTON_RIGHT = 2u,
    PULSE_VIEWPORT_BUTTON_MIDDLE = 3u,
    PULSE_VIEWPORT_BUTTON_X1 = 4u,
    PULSE_VIEWPORT_BUTTON_X2 = 5u
};
enum {
    PULSE_VIEWPORT_MOD_SHIFT = 1u << 0,
    PULSE_VIEWPORT_MOD_CTRL = 1u << 1,
    PULSE_VIEWPORT_MOD_ALT = 1u << 2,
    PULSE_VIEWPORT_MOD_LBUTTON = 1u << 3,
    PULSE_VIEWPORT_MOD_RBUTTON = 1u << 4,
    PULSE_VIEWPORT_MOD_MBUTTON = 1u << 5
};
enum {
    PULSE_VIEWPORT_EVENT_HANDLED = 1u << 0,
    PULSE_VIEWPORT_EVENT_CAPTURE = 1u << 1,
    PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE = 1u << 2
};
enum {
    PULSE_VIEWPORT_KEY_DOWN = 1u,
    PULSE_VIEWPORT_KEY_UP = 2u,
    PULSE_VIEWPORT_KEY_CHAR = 3u
};
typedef struct PulseViewportHostV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *attach_surface)(void* context, uint64_t surface_handle, uint32_t width, uint32_t height);
    PulseStatus(PULSE_CALL *detach_surface)(void* context);
    PulseStatus(PULSE_CALL *set_status)(void* context, uint32_t state, PulseStringView message);
    PulseStatus(PULSE_CALL *set_cursor)(void* context, uint32_t cursor);
    PulseStatus(PULSE_CALL *set_footer_hint)(void* context, PulseStringView status_text, PulseStringView hint_text);
} PulseViewportHostV1;
typedef struct PulseViewportSessionInit {
    uint32_t size;
    uint32_t reserved;
    PulseViewportHostV1 host;
    uint64_t host_process_id;
    uint32_t width;
    uint32_t height;
    float dpi_scale;
    uint32_t dark_theme;
    uint32_t embedded;
    uint32_t flags;
} PulseViewportSessionInit;
typedef struct PulseViewportFile {
    uint32_t size;
    uint32_t reserved;
    PulseStringView path;
    uint64_t modified;
    uint64_t size_bytes;
    uint64_t generation;
} PulseViewportFile;
typedef struct PulseViewportPointerEvent {
    uint32_t size;
    uint32_t kind;
    uint32_t button;
    uint32_t modifiers;
    float x;
    float y;
    int32_t wheel_delta;
    uint32_t reserved;
} PulseViewportPointerEvent;
typedef struct PulseViewportKeyEvent {
    uint32_t size;
    uint32_t kind;
    uint32_t vk;
    uint32_t modifiers;
    uint32_t repeat;
    uint32_t reserved;
} PulseViewportKeyEvent;
typedef struct PulsePreviewViewportProvider {
    uint32_t size;
    PulseStringView extension; /* Lowercase dotted ASCII extension, 2..32 bytes. */
    void* user;
    PulseStatus(PULSE_CALL *create_session)(void* user, const PulseViewportSessionInit* init, void** out_session);
    PulseStatus(PULSE_CALL *load_file)(void* session, const PulseViewportFile* file);
    void(PULSE_CALL *cancel_load)(void* session, uint64_t generation);
    void(PULSE_CALL *resize)(void* session, uint32_t width, uint32_t height, float dpi_scale);
    void(PULSE_CALL *set_theme)(void* session, uint32_t dark_theme);
    void(PULSE_CALL *set_visible)(void* session, uint32_t visible);
    uint32_t(PULSE_CALL *on_pointer)(void* session, const PulseViewportPointerEvent* event);
    uint32_t(PULSE_CALL *on_key)(void* session, const PulseViewportKeyEvent* event);
    void(PULSE_CALL *destroy_session)(void* session);
} PulsePreviewViewportProvider;
typedef struct PulsePreviewViewportV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus(PULSE_CALL *register_provider)(void* context, const PulsePreviewViewportProvider* provider, PulseViewportProviderId* out_id);
    PulseStatus(PULSE_CALL *unregister_provider)(void* context, PulseViewportProviderId id);
} PulsePreviewViewportV1;
/* Register/unregister and all session/host callbacks run on the owner UI thread;
   use pulse.dispatch to marshal updates from background or worker threads.
   <=16 providers per instance; extensions may overlap pulse.preview static providers
   (Quick Preview prefers pulse.preview.viewport when DirectComposition is active and
   falls back to pulse.preview when unavailable or session creation fails).
   attach_surface borrows surface_handle (a DirectComposition surface handle valid in
   host_process_id, created via DCompositionCreateSurfaceHandle) and duplicates it for
   host ownership; the plugin remains responsible for closing its own handle.
   Pointer coordinates (x, y) are physical pixels relative to the viewport top-left.
   No exceptions cross ABI. All strings are UTF-8; never free memory from the other side. */
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
