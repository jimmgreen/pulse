#pragma once
// pulse.ai.tools V1 adapter for one plugin session.
// Zero GUI DLL dependencies so headless harnesses (pulse_plugin_harness) link cleanly.

#include "../../../../sdk/native/include/pulse/ai_tools.h"
#include "../ai_tool_registry.h"
#include <windows.h>
#include <functional>
#include <memory>
#include <string>

namespace pulse::extensions::native {

class DiagnosticsSink;

class AiToolsAdapter {
public:
    AiToolsAdapter(std::string package_id,
                   std::function<bool()> alive,
                   std::shared_ptr<DiagnosticsSink> diagnostics = nullptr,
                   ai_tools::Registry* registry = &ai_tools::Registry::Instance());
    ~AiToolsAdapter();
    AiToolsAdapter(const AiToolsAdapter&) = delete;
    AiToolsAdapter& operator=(const AiToolsAdapter&) = delete;

    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    void Close() noexcept;
    bool CallbackActive() const noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
