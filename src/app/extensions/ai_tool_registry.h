#pragma once
// Controlled AI extension bridge (pulse.ai.tools V1):
// - Manages extension-registered AI tools (<=8/package) and context providers (<=2/package).
// - Enforces strict JSON Object Schema validation (<=8 KiB), timeout clamping (1000..30000 ms),
//   result size capping (<=48 KiB) with mandatory "untrusted_extension_tool": true stamping,
//   and concurrent 150 ms context aggregation (<=2 KiB/provider, <=6 KiB global) isolated with
//   <untrusted_extension_context> tags.
// - Zero GUI DLL dependencies (kernel32 + STL + json_value only) so headless harnesses link cleanly.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../../../sdk/native/include/pulse/ai_tools.h"
#include "../../common/json_value.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions::ai_tools {

inline constexpr size_t kMaxToolsPerPackage = PULSE_AI_TOOLS_MAX_PER_PACKAGE;
inline constexpr size_t kMaxContextProvidersPerPackage = PULSE_AI_CONTEXT_PROVIDERS_MAX_PER_PACKAGE;
inline constexpr size_t kMaxSchemaBytes = PULSE_AI_TOOL_MAX_SCHEMA_BYTES;
inline constexpr uint32_t kMinTimeoutMs = PULSE_AI_TOOL_MIN_TIMEOUT_MS;
inline constexpr uint32_t kMaxTimeoutMs = PULSE_AI_TOOL_MAX_TIMEOUT_MS;
inline constexpr uint32_t kDefaultTimeoutMs = PULSE_AI_TOOL_DEFAULT_TIMEOUT_MS;
inline constexpr size_t kMaxResultBytes = PULSE_AI_TOOL_MAX_RESULT_BYTES;
inline constexpr uint32_t kContextTimeoutMs = PULSE_AI_CONTEXT_TIMEOUT_MS;
inline constexpr size_t kMaxProviderContextBytes = PULSE_AI_CONTEXT_MAX_PROVIDER_BYTES;
inline constexpr size_t kMaxTotalContextBytes = PULSE_AI_CONTEXT_MAX_TOTAL_BYTES;
inline constexpr size_t kMaxSelectedPaths = PULSE_AI_CONTEXT_MAX_SELECTED_PATHS;

struct ToolInfo {
    uint64_t handle = 0;
    std::string package_id;
    std::string id;
    std::string full_name; // "ext__<sanitized_pkg>__<sanitized_id>"
    std::string title;
    std::string description;
    json::Value input_schema;
    uint32_t risk = PULSE_AI_RISK_EXTERNAL;
    uint32_t timeout_ms = kDefaultTimeoutMs;

    // V1 mandatory guardrail: every extension tool requires interactive confirmation
    // and never allows "always allow", even when tagged PULSE_AI_RISK_READ_ONLY.
    bool RequiresConfirmation() const noexcept { return true; }
    bool AllowsAlwaysAllow() const noexcept { return false; }
};

struct ToolRegistration {
    std::string package_id;
    std::string id;
    std::string title;
    std::string description;
    std::string input_schema_json;
    uint32_t risk = PULSE_AI_RISK_EXTERNAL;
    uint32_t timeout_ms = 0;
    PulseAiToolInvokeFn invoke = nullptr;
    void* user = nullptr;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;
};

struct ToolInvokeResult {
    bool ok = false;
    json::Value data;
    std::string error_code;
    std::string error_message;
    bool retryable = false;
};

struct ContextProviderRegistration {
    std::string package_id;
    std::string id;
    std::string title;
    PulseAiContextFn provide = nullptr;
    void* user = nullptr;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;
};

struct ContextQuery {
    std::string directory;
    std::vector<std::string> selected_paths;
};

struct ContextEntryResult {
    std::string package_id;
    std::string id;
    std::string title;
    std::string text; // Valid UTF-8, <= kMaxProviderContextBytes
};

struct ContextAggregate {
    std::vector<ContextEntryResult> entries;
    size_t total_bytes = 0;
    size_t timed_out_count = 0;
    bool truncated = false;
};

// Validates package-local ASCII identifier [A-Za-z0-9._-], 1..64 bytes, not "." or "..".
bool ValidIdentifier(std::string_view id) noexcept;
// Normalizes to "ext__<sanitized_pkg>__<sanitized_id>" without dots; empty on invalid input.
std::string NormalizeToolName(std::string_view package_id, std::string_view tool_id);
// Strictly validates UTF-8 JSON Object Schema (<= 8 KiB, root type:"object", no $ref).
bool ValidateInputSchemaJson(std::string_view schema_json, json::Value& out_schema, std::string* out_error = nullptr);
// Clamps timeout_ms to [1000, 30000] (0 -> 15000).
uint32_t ClampTimeoutMs(uint32_t timeout_ms) noexcept;
// Truncates valid UTF-8 text to <= max_bytes on a UTF-8 codepoint boundary.
std::string TruncateUtf8Bytes(std::string_view text, size_t max_bytes);
// Escapes <untrusted_extension_context / </untrusted_extension_context tags inside plugin text.
std::string SanitizeUntrustedContextTag(std::string_view text);
// Wraps aggregated context in <untrusted_extension_context>...</untrusted_extension_context> (empty when none).
std::string FormatExtensionContextForPrompt(const ContextAggregate& aggregate);

class Registry {
public:
    static Registry& Instance();

    Registry() = default;
    ~Registry();
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    PulseStatus RegisterTool(ToolRegistration reg, uint64_t& out_handle, std::string* out_error = nullptr);
    bool UnregisterTool(uint64_t handle, bool wait = false);

    PulseStatus RegisterContextProvider(ContextProviderRegistration reg, uint64_t& out_handle,
                                        std::string* out_error = nullptr);
    bool UnregisterContextProvider(uint64_t handle, bool wait = false);

    bool HasTools() const;
    std::vector<ToolInfo> ListTools() const;
    std::optional<ToolInfo> FindTool(std::string_view full_name) const;

    // Always invokes the plugin callback on a background worker thread (never caller thread).
    ToolInvokeResult InvokeTool(std::string_view full_name,
                                const json::Value& args,
                                const std::atomic<bool>& cancelled,
                                uint32_t override_timeout_ms = 0);

    bool HasContextProviders() const;
    // Queries all registered context providers concurrently on background worker threads
    // with a shared total timeout (default 150 ms), <= 2 KiB/provider, <= 6 KiB global.
    ContextAggregate CollectContext(const ContextQuery& query, uint32_t timeout_ms = kContextTimeoutMs);

    uint64_t Revision() const noexcept { return revision_.load(std::memory_order_acquire); }

private:
    struct ToolEntry;
    struct ContextEntry;

    mutable std::mutex mutex_;
    uint64_t next_handle_ = 1;
    std::map<uint64_t, std::shared_ptr<ToolEntry>> tools_;
    std::map<uint64_t, std::shared_ptr<ContextEntry>> context_providers_;
    std::atomic<uint64_t> revision_{1};
};

} // namespace pulse::extensions::ai_tools
