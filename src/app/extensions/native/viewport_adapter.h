#pragma once
#include "../../../../sdk/native/include/pulse/preview_viewport.h"
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pulse::extensions::native {

struct ViewportHostCallbacks {
    std::function<bool(HANDLE surface_handle, uint32_t width, uint32_t height)> on_attach_surface;
    std::function<void()> on_detach_surface;
    std::function<void(uint32_t state, std::wstring message)> on_status;
    std::function<void(uint32_t cursor)> on_cursor;
    std::function<void(std::wstring status_text, std::wstring hint_text)> on_footer;
    std::function<void()> on_closed;
};

class ViewportSession {
public:
    struct Impl;
    ViewportSession() = default;
    explicit ViewportSession(std::shared_ptr<Impl> impl);
    ~ViewportSession();
    ViewportSession(const ViewportSession&) = delete;
    ViewportSession& operator=(const ViewportSession&) = delete;
    ViewportSession(ViewportSession&& other) noexcept;
    ViewportSession& operator=(ViewportSession&& other) noexcept;

    bool Valid() const noexcept;
    bool MatchesProvider(HWND owner, const std::wstring& path) const noexcept;
    PulseStatus LoadFile(const std::wstring& path, uint64_t modified, uint64_t size_bytes, uint64_t generation) noexcept;
    void CancelLoad(uint64_t generation) noexcept;
    void Resize(uint32_t width, uint32_t height, float dpi_scale) noexcept;
    void SetTheme(bool dark_theme) noexcept;
    void SetVisible(bool visible) noexcept;
    uint32_t DispatchPointer(const PulseViewportPointerEvent& event) noexcept;
    uint32_t DispatchKey(const PulseViewportKeyEvent& event) noexcept;
    void Close() noexcept;

private:
    std::shared_ptr<Impl> impl_;
};

class ViewportAdapter {
    friend class ViewportSession;
    friend struct ViewportSession::Impl;
public:
    ViewportAdapter(HWND owner, std::function<bool()> live);
    ~ViewportAdapter();
    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    void Close() noexcept;
    bool InCallback() const noexcept;

    static bool Available(HWND owner, const std::wstring& path);
    static ViewportSession OpenSession(HWND owner, const std::wstring& path,
        ViewportHostCallbacks callbacks, uint32_t width, uint32_t height,
        float dpi_scale, bool dark_theme, bool embedded);

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
