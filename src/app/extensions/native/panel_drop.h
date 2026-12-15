#pragma once

#include "../../../../sdk/native/include/pulse/ui_mount.h"
#include <windows.h>
#include <ole2.h>
#include <functional>
#include <map>
#include <memory>

namespace pulse::extensions::native {

using PanelScale = std::function<float()>;
PulseStatus GetPanelBounds(HWND window, float scale, PulseUiPanelBounds* bounds);
PulseStatus SetPanelWindowBounds(HWND window, const PanelScale& scale, const PulseUiPanelBounds* bounds);

// One OLE registration per panel HWND, retained across remounts. The owner
// revokes it before closing the panel, independently of outstanding COM refs.
class PanelDropTarget final : public IDropTarget {
public:
    struct Revoke {
        void operator()(PanelDropTarget* target) const noexcept;
    };
    using Ptr = std::unique_ptr<PanelDropTarget, Revoke>;
    using Handler = std::function<uint32_t(const PulseUiDropEvent&)>;
    static PulseStatus Register(Ptr& target, HWND window, PanelScale scale, uint64_t token,
                                const PulseUiDropRegion* region, Handler handler);
    static PulseStatus Unregister(Ptr& target, uint64_t token);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL point, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;

private:
    PanelDropTarget() = default;
    struct Registration {
        PulseUiDropRegion region;
        Handler handler;
    };
    template<class F> HRESULT Run(DWORD* effect, F operation) noexcept;
    uint64_t Hit(POINTL point);
    bool Dispatch(uint32_t phase, const PulseStringView* paths = nullptr, uint32_t count = 0);
    void Leave();
    bool Hover(POINTL point, DWORD keys, bool dropping);

    LONG refs_ = 1;
    const DWORD thread_ = GetCurrentThreadId();
    HWND window_ = nullptr;
    PanelScale scale_;
    std::map<uint64_t, Registration> targets_;
    uint64_t active_ = 0;
    bool busy_ = false;
    bool files_ = false;
    bool accepted_ = false;
    int32_t x_ = 0, y_ = 0;
    uint32_t keys_ = 0;
};

} // namespace pulse::extensions::native
