#ifndef PULSE_NATIVE_DIAGNOSTICS_H
#define PULSE_NATIVE_DIAGNOSTICS_H
#include "abi.h"
#ifdef __cplusplus
extern "C" {
#endif
#define PULSE_DIAGNOSTICS_INTERFACE_NAME "pulse.diagnostics"
#define PULSE_DIAGNOSTICS_VERSION_1 1u
#define PULSE_DIAGNOSTICS_VERSION_2 2u
#pragma pack(push, 8)
/* Per-session structured error record and host runtime logging for native host
   interfaces (pulse.ui.model, pulse.dialogs, pulse.settings.pages, pulse.pickers,
   pulse.workbench, etc.).
   get_last_error and clear_last_error are UI-thread only. Failed calls overwrite
   the session's last error and advance the monotonic sequence counter; successful
   calls leave the previous failure intact until clear_last_error() is called.
   When no error has been recorded (or after clear_last_error), status is PULSE_OK,
   sequence is 0, and string views are empty. All PulseStringView fields in
   PulseDiagnosticInfo are borrowed only for the duration of PulseDiagnosticFn;
   copy before returning.
   V2 log() is any-thread safe until session close/destroy:
   - level must be PULSE_LOG_INFO (0), PULSE_LOG_WARN (1), or PULSE_LOG_ERROR (2).
   - category must be 1..64 ASCII bytes ([A-Za-z0-9._:/-]).
   - message must be 1..1024 valid UTF-8 bytes without NUL or control characters
     (TAB/LF/CR permitted).
   - Per-session token-bucket rate limiting (60 messages/sec, burst 60) protects
     host logs and returns PULSE_ERROR_STATE when exceeded.
   - log() does not overwrite last_error.
   No C++ exception may cross this ABI. */
enum {
    PULSE_LOG_INFO = 0u,
    PULSE_LOG_WARN = 1u,
    PULSE_LOG_ERROR = 2u
};

typedef struct PulseDiagnosticInfo {
    uint32_t size;
    PulseStatus status;
    uint64_t sequence;
    PulseStringView interface_name;
    PulseStringView operation;
    PulseStringView subject;
    PulseStringView field;
    PulseStringView message;
} PulseDiagnosticInfo;

typedef void(PULSE_CALL *PulseDiagnosticFn)(void* user, const PulseDiagnosticInfo* info);

typedef struct PulseDiagnosticsV1 {
    uint32_t size, version;
    void* context;
    PulseStatus(PULSE_CALL *get_last_error)(void* context, PulseDiagnosticFn callback, void* user);
    PulseStatus(PULSE_CALL *clear_last_error)(void* context);
} PulseDiagnosticsV1;

/* Append-only V2 prefix extension of PulseDiagnosticsV1: adds any-thread host
   runtime logging (extension_log) with category/message validation and
   per-session rate limiting. */
typedef struct PulseDiagnosticsV2 {
    uint32_t size, version;
    void* context;
    PulseStatus(PULSE_CALL *get_last_error)(void* context, PulseDiagnosticFn callback, void* user);
    PulseStatus(PULSE_CALL *clear_last_error)(void* context);
    PulseStatus(PULSE_CALL *log)(void* context, uint32_t level, PulseStringView category, PulseStringView message);
} PulseDiagnosticsV2;
#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
