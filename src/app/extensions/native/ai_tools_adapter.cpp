#include "ai_tools_adapter.h"
#include "diagnostics_adapter.h"

#include <atomic>
#include <cstring>
#include <set>
#include <utility>

namespace pulse::extensions::native {
namespace {

std::string_view View(PulseStringView view) noexcept {
    return view.data && view.length ? std::string_view(view.data, view.length) : std::string_view{};
}

} // namespace

struct AiToolsAdapter::State : std::enable_shared_from_this<State> {
    DWORD thread = GetCurrentThreadId();
    std::string package_id;
    std::function<bool()> alive;
    std::shared_ptr<DiagnosticsSink> diagnostics;
    ai_tools::Registry* registry = nullptr;
    std::shared_ptr<std::atomic<uint32_t>> active_calls = std::make_shared<std::atomic<uint32_t>>(0);
    bool closed = false;
    std::set<PulseAiToolHandle> owned_tools;
    std::set<PulseAiContextHandle> owned_contexts;

    State(std::string pkg, std::function<bool()> live, std::shared_ptr<DiagnosticsSink> sink,
          ai_tools::Registry* reg)
        : package_id(std::move(pkg)),
          alive(std::move(live)),
          diagnostics(std::move(sink)),
          registry(reg ? reg : &ai_tools::Registry::Instance()) {}

    bool Valid() const noexcept {
        return GetCurrentThreadId() == thread && !closed && (!alive || alive());
    }

    PulseStatus Fail(PulseStatus status, std::string_view op, std::string_view subject,
                     std::string_view field, std::string_view msg) const {
        if (diagnostics) diagnostics->Record(status, PULSE_AI_TOOLS_INTERFACE, op, subject, field, msg);
        return status;
    }

    template <class F>
    static PulseStatus Guard(void* context, F action) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (GetCurrentThreadId() != self->thread) {
                return self->Fail(PULSE_ERROR_STATE, "", "", "thread",
                                  "pulse.ai.tools registration must run on the owner UI thread");
            }
            if (!self->Valid()) return PULSE_ERROR_STATE;
            return action(*self);
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL RegisterTool(void* context, const PulseAiToolDesc* desc,
                                               PulseAiToolHandle* out_handle) noexcept {
        if (out_handle) *out_handle = 0;
        return Guard(context, [&](State& self) -> PulseStatus {
            if (!desc || !out_handle) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_tool", "", "desc",
                                 "desc and out_handle must be non-null");
            }
            if (desc->size < sizeof(PulseAiToolDesc)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_tool", "", "size",
                                 "desc->size must be >= sizeof(PulseAiToolDesc)");
            }
            if (desc->reserved != 0) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_tool", "", "reserved",
                                 "desc->reserved must be 0");
            }
            if ((desc->title.length && !desc->title.data) ||
                (desc->id.length && !desc->id.data) ||
                (desc->description.length && !desc->description.data) ||
                (desc->input_schema_json.length && !desc->input_schema_json.data)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_tool", "", "desc",
                                 "non-empty string views must have non-null data");
            }
            ai_tools::ToolRegistration reg;
            reg.package_id = self.package_id;
            reg.id = std::string(View(desc->id));
            reg.title = std::string(View(desc->title));
            reg.description = std::string(View(desc->description));
            reg.input_schema_json = std::string(View(desc->input_schema_json));
            reg.risk = desc->risk;
            reg.timeout_ms = desc->timeout_ms;
            reg.invoke = desc->invoke;
            reg.user = desc->user;
            reg.session_active_calls = self.active_calls;

            std::string error;
            uint64_t handle = 0;
            const std::string subject = reg.id;
            const PulseStatus st = self.registry->RegisterTool(std::move(reg), handle, &error);
            if (st != PULSE_OK) {
                return self.Fail(st, "register_tool", subject, "desc",
                                 error.empty() ? "invalid tool registration" : error);
            }
            self.owned_tools.insert(handle);
            *out_handle = handle;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL UnregisterTool(void* context, PulseAiToolHandle handle) noexcept {
        return Guard(context, [&](State& self) -> PulseStatus {
            if (handle == 0 || !self.owned_tools.contains(handle)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "unregister_tool", "", "handle",
                                 "unknown or unowned tool handle");
            }
            self.owned_tools.erase(handle);
            self.registry->UnregisterTool(handle, true);
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL RegisterContextProvider(void* context,
                                                          const PulseAiContextProviderDesc* desc,
                                                          PulseAiContextHandle* out_handle) noexcept {
        if (out_handle) *out_handle = 0;
        return Guard(context, [&](State& self) -> PulseStatus {
            if (!desc || !out_handle) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_context_provider", "", "desc",
                                 "desc and out_handle must be non-null");
            }
            if (desc->size < sizeof(PulseAiContextProviderDesc)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_context_provider", "", "size",
                                 "desc->size must be >= sizeof(PulseAiContextProviderDesc)");
            }
            if (desc->reserved != 0) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_context_provider", "", "reserved",
                                 "desc->reserved must be 0");
            }
            if ((desc->id.length && !desc->id.data) || (desc->title.length && !desc->title.data)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "register_context_provider", "", "desc",
                                 "non-empty string views must have non-null data");
            }
            ai_tools::ContextProviderRegistration reg;
            reg.package_id = self.package_id;
            reg.id = std::string(View(desc->id));
            reg.title = std::string(View(desc->title));
            reg.provide = desc->provide;
            reg.user = desc->user;
            reg.session_active_calls = self.active_calls;

            std::string error;
            uint64_t handle = 0;
            const std::string subject = reg.id;
            const PulseStatus st = self.registry->RegisterContextProvider(std::move(reg), handle, &error);
            if (st != PULSE_OK) {
                return self.Fail(st, "register_context_provider", subject, "desc",
                                 error.empty() ? "invalid context provider registration" : error);
            }
            self.owned_contexts.insert(handle);
            *out_handle = handle;
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL UnregisterContextProvider(void* context,
                                                            PulseAiContextHandle handle) noexcept {
        return Guard(context, [&](State& self) -> PulseStatus {
            if (handle == 0 || !self.owned_contexts.contains(handle)) {
                return self.Fail(PULSE_ERROR_ARGUMENT, "unregister_context_provider", "", "handle",
                                 "unknown or unowned context provider handle");
            }
            self.owned_contexts.erase(handle);
            self.registry->UnregisterContextProvider(handle, true);
            return PULSE_OK;
        });
    }
};

AiToolsAdapter::AiToolsAdapter(std::string package_id,
                               std::function<bool()> alive,
                               std::shared_ptr<DiagnosticsSink> diagnostics,
                               ai_tools::Registry* registry)
    : state_(std::make_shared<State>(std::move(package_id), std::move(alive),
                                     std::move(diagnostics), registry)) {}

AiToolsAdapter::~AiToolsAdapter() { Close(); }

void AiToolsAdapter::SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink) {
    if (state_) state_->diagnostics = std::move(sink);
}

PulseStatus AiToolsAdapter::Query(uint32_t version, void* out, uint32_t size) const noexcept {
    try {
        if (!state_->Valid()) return PULSE_ERROR_STATE;
        if (version != PULSE_AI_TOOLS_VERSION_1) return PULSE_ERROR_ABI;
        if (!out || size < sizeof(PulseAiToolsV1)) return PULSE_ERROR_ARGUMENT;
        const PulseAiToolsV1 table{
            sizeof(PulseAiToolsV1),
            PULSE_AI_TOOLS_VERSION_1,
            state_.get(),
            State::RegisterTool,
            State::UnregisterTool,
            State::RegisterContextProvider,
            State::UnregisterContextProvider,
        };
        std::memcpy(out, &table, sizeof(table));
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

void AiToolsAdapter::Close() noexcept {
    if (!state_ || GetCurrentThreadId() != state_->thread || state_->closed) return;
    state_->closed = true;
    const auto tools = std::move(state_->owned_tools);
    const auto contexts = std::move(state_->owned_contexts);
    state_->owned_tools.clear();
    state_->owned_contexts.clear();
    for (const auto handle : tools) state_->registry->UnregisterTool(handle, false);
    for (const auto handle : contexts) state_->registry->UnregisterContextProvider(handle, false);
}

bool AiToolsAdapter::CallbackActive() const noexcept {
    return state_ && state_->active_calls && state_->active_calls->load(std::memory_order_acquire) > 0;
}

} // namespace pulse::extensions::native
