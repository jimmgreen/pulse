#pragma once

#include "../../../../sdk/native/include/pulse/decorators.h"
#include "../decorator_registry.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <functional>
#include <memory>
#include <string>

namespace pulse::extensions::native {

class DiagnosticsSink;

// pulse.decorators V1 adapter for one plugin session: validates descriptors,
// owns the session's item-decorator and details-provider handles in the shared
// decorators::Registry, and releases them on Close. Zero GUI DLL dependencies
// so pulse_plugin_harness and headless tests can link it directly.
class DecoratorsAdapter {
public:
    DecoratorsAdapter(std::string package_id,
                      std::function<bool()> alive,
                      std::shared_ptr<DiagnosticsSink> diagnostics = nullptr,
                      std::function<void()> wake = nullptr,
                      decorators::Registry* registry = &decorators::Registry::Instance());
    ~DecoratorsAdapter();
    DecoratorsAdapter(const DecoratorsAdapter&) = delete;
    DecoratorsAdapter& operator=(const DecoratorsAdapter&) = delete;

    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    void Close() noexcept;
    bool CallbackActive() const noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
