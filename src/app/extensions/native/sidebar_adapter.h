#pragma once
// pulse.sidebar V1 adapter for one plugin session.
// Zero GUI DLL dependencies so pulse_plugin_harness and headless tests can link it directly.

#include "../../../../sdk/native/include/pulse/sidebar.h"
#include "../sidebar_registry.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pulse::extensions::native {

class DiagnosticsSink;

class SidebarAdapter {
public:
    SidebarAdapter(std::string package_id,
                   std::function<bool()> alive,
                   std::shared_ptr<DiagnosticsSink> diagnostics = nullptr,
                   std::function<void()> wake = nullptr,
                   sidebar::Registry* registry = &sidebar::Registry::Instance(),
                   uintptr_t window_key = 0);

    // Convenience constructor accepting an owner window handle (e.g. HWND) without
    // forcing <windows.h> onto headless consumers.
    SidebarAdapter(const void* owner_hwnd,
                   std::string package_id,
                   std::function<bool()> alive,
                   std::shared_ptr<DiagnosticsSink> diagnostics = nullptr,
                   std::function<void()> wake = nullptr,
                   sidebar::Registry* registry = &sidebar::Registry::Instance());

    ~SidebarAdapter();
    SidebarAdapter(const SidebarAdapter&) = delete;
    SidebarAdapter& operator=(const SidebarAdapter&) = delete;

    void SetDiagnostics(std::shared_ptr<DiagnosticsSink> sink);
    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    void Close() noexcept;
    bool CallbackActive() const noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
