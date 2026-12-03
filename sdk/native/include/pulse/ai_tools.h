#ifndef PULSE_NATIVE_AI_TOOLS_H
#define PULSE_NATIVE_AI_TOOLS_H
#include "abi.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PULSE_AI_TOOLS_INTERFACE "pulse.ai.tools"
#define PULSE_AI_TOOLS_INTERFACE_NAME PULSE_AI_TOOLS_INTERFACE
#define PULSE_AI_TOOLS_VERSION_1 1u

#define PULSE_AI_TOOLS_MAX_PER_PACKAGE 8u
#define PULSE_AI_CONTEXT_PROVIDERS_MAX_PER_PACKAGE 2u
#define PULSE_AI_TOOL_MAX_SCHEMA_BYTES 8192u
#define PULSE_AI_TOOL_MIN_TIMEOUT_MS 1000u
#define PULSE_AI_TOOL_MAX_TIMEOUT_MS 30000u
#define PULSE_AI_TOOL_DEFAULT_TIMEOUT_MS 15000u
#define PULSE_AI_TOOL_MAX_RESULT_BYTES 49152u
#define PULSE_AI_CONTEXT_TIMEOUT_MS 150u
#define PULSE_AI_CONTEXT_MAX_PROVIDER_BYTES 2048u
#define PULSE_AI_CONTEXT_MAX_TOTAL_BYTES 6144u
#define PULSE_AI_CONTEXT_MAX_SELECTED_PATHS 64u

#pragma pack(push, 8)

typedef uint64_t PulseAiToolHandle;
typedef uint64_t PulseAiContextHandle;

/* Mandatory risk classification (Prompt Injection defense).
   In V1, BOTH levels require explicit interactive user confirmation on every
   invocation (Gate::Confirm + McpGroup::External) and forbid "always allow".
   PULSE_AI_RISK_READ_ONLY only supplies read-only metadata hints. */
enum {
    PULSE_AI_RISK_EXTERNAL = 0u,
    PULSE_AI_RISK_READ_ONLY = 1u
};

/* Passed to PulseAiToolInvokeFn on a host background worker thread (NEVER UI thread).
   Borrowed strings and pointers expire when the callback returns. */
typedef struct PulseAiToolInvocation {
    uint32_t size; /* sizeof(PulseAiToolInvocation) */
    uint32_t reserved;
    PulseStringView arguments_json; /* Valid UTF-8 JSON object text, borrowed during call. */
    void* context;
    /* Non-zero once the call was cancelled, timed out, or the tool is unregistering. */
    uint32_t (PULSE_CALL *is_cancelled)(void* context);
    /* Sets the tool's JSON result (valid UTF-8 JSON, <= 48 KiB). Host stamps
       "untrusted_extension_tool": true automatically. Call at most once. */
    PulseStatus (PULSE_CALL *set_result_json)(void* context, PulseStringView json_utf8);
    /* Sets a structured tool error (ASCII code 1..64 bytes, UTF-8 message 0..1024 bytes). */
    PulseStatus (PULSE_CALL *set_error)(void* context, PulseStringView code, PulseStringView message);
} PulseAiToolInvocation;

/* Runs strictly on a background worker thread, never on the host UI thread.
   Must never wait on the UI thread; no C++ exceptions may cross this boundary. */
typedef PulseStatus (PULSE_CALL *PulseAiToolInvokeFn)(void* user, const PulseAiToolInvocation* invocation);

typedef struct PulseAiToolDesc {
    uint32_t size; /* sizeof(PulseAiToolDesc) */
    uint32_t risk; /* PULSE_AI_RISK_EXTERNAL (0, default) or PULSE_AI_RISK_READ_ONLY (1). */
    PulseStringView id; /* Package-local ASCII [A-Za-z0-9._-], 1..64 bytes. */
    PulseStringView title; /* Optional UTF-8 display title, 0..128 bytes (defaults to id). */
    PulseStringView description; /* UTF-8 description for the AI model, 1..1024 bytes. */
    PulseStringView input_schema_json; /* Valid UTF-8 JSON Object Schema (type:"object"), 2..8192 bytes. */
    uint32_t timeout_ms; /* 0 = default 15000 ms; clamped to 1000..30000 ms. */
    uint32_t reserved; /* Must be 0. */
    PulseAiToolInvokeFn invoke;
    void* user;
} PulseAiToolDesc;

/* Passed to PulseAiContextFn on a host background worker thread (NEVER UI thread).
   All active context providers run concurrently under a shared 150 ms total deadline.
   Results are truncated to <= 2 KiB per provider and <= 6 KiB globally, and injected
   into the AI assistant prompt wrapped inside <untrusted_extension_context>. */
typedef struct PulseAiContextRequest {
    uint32_t size; /* sizeof(PulseAiContextRequest) */
    uint32_t reserved;
    PulseStringView directory; /* Current active directory UTF-8 (may be empty), borrowed during call. */
    const PulseStringView* selected_paths; /* Up to 64 selected UTF-8 paths, borrowed during call. */
    uint32_t selected_count;
    uint32_t reserved2;
    void* context;
    /* Non-zero once the 150 ms deadline elapsed or the provider is unregistering. */
    uint32_t (PULSE_CALL *is_cancelled)(void* context);
    /* Supplies UTF-8 context text (<= 2 KiB; longer valid UTF-8 is truncated at a codepoint boundary). */
    PulseStatus (PULSE_CALL *set_context)(void* context, PulseStringView text_utf8);
} PulseAiContextRequest;

typedef PulseStatus (PULSE_CALL *PulseAiContextFn)(void* user, const PulseAiContextRequest* request);

typedef struct PulseAiContextProviderDesc {
    uint32_t size; /* sizeof(PulseAiContextProviderDesc) */
    uint32_t reserved; /* Must be 0. */
    PulseStringView id; /* Package-local ASCII [A-Za-z0-9._-], 1..64 bytes. */
    PulseStringView title; /* Optional UTF-8 label, 0..128 bytes. */
    PulseAiContextFn provide;
    void* user;
} PulseAiContextProviderDesc;

/* Registration functions run on the owner UI thread; invoke/provide callbacks always
   run on background worker threads. Up to 8 tools and 2 context providers per package.
   Tool names are normalized to "ext__<sanitized_pkg>__<id>".
   unregister_tool / unregister_context_provider block until any in-flight callback for
   that handle has returned (seeing is_cancelled != 0), so user data may be freed right
   after unregister returns. Closing the session unregisters everything and waits for
   callbacks during session drain before DLL unload. */
typedef struct PulseAiToolsV1 {
    uint32_t size;
    uint32_t version;
    void* context;
    PulseStatus (PULSE_CALL *register_tool)(
        void* context, const PulseAiToolDesc* desc, PulseAiToolHandle* out_handle);
    PulseStatus (PULSE_CALL *unregister_tool)(
        void* context, PulseAiToolHandle handle);
    PulseStatus (PULSE_CALL *register_context_provider)(
        void* context, const PulseAiContextProviderDesc* desc, PulseAiContextHandle* out_handle);
    PulseStatus (PULSE_CALL *unregister_context_provider)(
        void* context, PulseAiContextHandle handle);
} PulseAiToolsV1;

#pragma pack(pop)
#ifdef __cplusplus
}
#endif
#endif
