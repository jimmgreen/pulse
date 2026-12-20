#ifndef PULSE_NATIVE_PALETTE_H
#define PULSE_NATIVE_PALETTE_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#pragma pack(push, 8)
#define PULSE_PALETTE_INTERFACE "pulse.palette"
#define PULSE_PALETTE_VERSION_1 1u

/* Each row is a command or a single selectable option. Match (id, key,
   variant, option) within a list. Only persist semantic identifiers, never
   handles, localized text, positions or variants. A setting has id
   "settings.set" and a nonempty key. choice_key is stable for settings.
   Action parameters requiring free-form or private input are not synthesized. */
enum {
    PULSE_PALETTE_ENABLED = 1u,
    PULSE_PALETTE_CHECKED = 2u,
    PULSE_PALETTE_CHOICE = 4u,
    PULSE_PALETTE_SWITCH = 8u,
    PULSE_PALETTE_CONFIRM = 16u,
    PULSE_PALETTE_USER_ONLY = 32u
};
typedef struct PulsePaletteItem {
    uint32_t size;
    uint32_t flags;
    uint64_t token;
    uint32_t variant;
    int32_t option;
    PulseStringView id;
    PulseStringView key;
    PulseStringView choice_key;
    PulseStringView title;
    PulseStringView group;
    PulseStringView shortcut;
    PulseStringView value;
    PulseStringView choice;
    PulseStringView disabled_reason;
} PulsePaletteItem;
typedef void (PULSE_CALL *PulsePaletteVisitor)(void* user, const PulsePaletteItem* item);

/* Owner UI thread only. list requires context.read. Its visitor is synchronous
   with borrowed strings, no nested palette calls. A subsequent successful list
   replaces all tokens for this instance. invoke also requires operations.own.
   Tokens are single-use. The host checks live context and option identity,
   keeps confirmation and never relays arbitrary Win32/menu command values.
   OK means dispatched, not that a pending operation finished. */
typedef struct PulsePaletteV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus (PULSE_CALL *list)(void* context, PulsePaletteVisitor visit, void* user);
    PulseStatus (PULSE_CALL *invoke)(void* context, uint64_t token);
} PulsePaletteV1;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
