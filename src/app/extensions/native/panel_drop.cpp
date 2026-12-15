#include "panel_drop.h"

#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace pulse::extensions::native {
namespace {

constexpr size_t kMaxBytes = 1024 * 1024;
constexpr UINT kMaxItems = 256;
constexpr DWORD kModifiers = PULSE_UI_DROP_KEY_CONTROL | PULSE_UI_DROP_KEY_SHIFT | PULSE_UI_DROP_KEY_ALT;

FORMATETC FileFormat() { return {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL}; }

// DragQueryFileW also handles ANSI lists. Bound the memory and verify that
// the double terminator is present before asking it to enumerate the list.
bool ValidList(HGLOBAL data) {
    const SIZE_T bytes = GlobalSize(data);
    if (bytes < sizeof(DROPFILES) || bytes > 2 * kMaxBytes + 4096) return false;
    const auto* header = static_cast<const DROPFILES*>(GlobalLock(data));
    if (!header) return false;
    const auto valid = [&] {
        if (header->pFiles < sizeof(DROPFILES) || header->pFiles >= bytes) return false;
        const auto* first = reinterpret_cast<const char*>(header) + header->pFiles;
        const auto length = bytes - header->pFiles;
        const auto terminated = [](const auto* begin, size_t size) {
            const auto* end = begin + size / sizeof(*begin);
            return std::adjacent_find(begin, end, [](auto a, auto b) { return !a && !b; }) != end;
        };
        if (!header->fWide) return terminated(first, length);
        return !(header->pFiles % alignof(wchar_t)) && terminated(reinterpret_cast<const wchar_t*>(first), length);
    }();
    GlobalUnlock(data);
    return valid;
}

struct DroppedFiles {
    STGMEDIUM medium{};
    std::vector<std::string> paths;
    std::vector<PulseStringView> views;
    ~DroppedFiles() { ReleaseStgMedium(&medium); }

    bool Read(IDataObject* data) {
        auto format = FileFormat();
        if (!data || data->GetData(&format, &medium) != S_OK || medium.tymed != TYMED_HGLOBAL ||
            !medium.hGlobal || !ValidList(medium.hGlobal)) return false;
        const HDROP drop = static_cast<HDROP>(medium.hGlobal);
        const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
        if (!count || count > kMaxItems) return false;
        paths.reserve(count);
        views.reserve(count);
        size_t available = kMaxBytes;
        for (UINT i = 0; i < count; ++i) {
            const auto length = DragQueryFileW(drop, i, nullptr, 0);
            if (!length || length > 32767) return false;
            std::wstring path(length + 1u, L'\0');
            if (DragQueryFileW(drop, i, path.data(), length + 1u) != length) return false;
            const bool drive = (path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z');
            if (!path.starts_with(L"\\\\") && !(drive && path[1] == L':' && path[2] == L'\\')) return false;
            const auto convert = [&](char* output, int capacity) {
                return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(), static_cast<int>(length),
                                           output, capacity, nullptr, nullptr);
            };
            const int bytes = convert(nullptr, 0);
            if (bytes <= 0 || static_cast<size_t>(bytes) > available) return false;
            auto& text = paths.emplace_back(static_cast<size_t>(bytes), '\0');
            if (convert(text.data(), bytes) != bytes) return false;
            available -= static_cast<size_t>(bytes);
            views.push_back({text.data(), static_cast<uint32_t>(bytes)});
        }
        return true;
    }
};

} // namespace

PulseStatus GetPanelBounds(HWND window, float scale, PulseUiPanelBounds* bounds) {
    if (!bounds || bounds->size != sizeof(*bounds)) return PULSE_ERROR_ARGUMENT;
    RECT rect{};
    if (!GetWindowRect(window, &rect) || !std::isfinite(scale) || scale <= 0) return PULSE_ERROR_STATE;
    const auto dip = [scale](LONG value) {
        return static_cast<uint32_t>(std::lround(static_cast<float>(value) / scale));
    };
    *bounds = {sizeof(*bounds), rect.left, rect.top, dip(rect.right - rect.left), dip(rect.bottom - rect.top)};
    return PULSE_OK;
}

PulseStatus SetPanelWindowBounds(HWND window, const PanelScale& scale, const PulseUiPanelBounds* bounds) {
    if (!bounds || bounds->size != sizeof(*bounds) || bounds->width_dip < 160 || bounds->height_dip < 96 ||
        bounds->width_dip > 8192 || bounds->height_dip > 8192) return PULSE_ERROR_ARGUMENT;
    if (!IsWindow(window) || (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD)) return PULSE_ERROR_STATE;
    const auto request = *bounds;
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromPoint({request.x_px, request.y_px}, MONITOR_DEFAULTTONEAREST), &info))
        return PULSE_ERROR_STATE;
    const auto work = info.rcWork;
    // ExtensionPanel handles WM_DPICHANGED synchronously when crossing screens.
    // Reapply the requested DIP size once if that changed its scale.
    for (int pass = 0; pass < 2; ++pass) {
        const float dpi_scale = scale();
        if (!std::isfinite(dpi_scale) || dpi_scale <= 0) return PULSE_ERROR_STATE;
        const auto px = [dpi_scale](uint32_t dip) { return std::lround(static_cast<float>(dip) * dpi_scale); };
        const LONG width = (std::min)(px(request.width_dip), work.right - work.left);
        const LONG height = (std::min)(px(request.height_dip), work.bottom - work.top);
        const LONG x = std::clamp<LONG>(request.x_px, work.left, work.right - width);
        const LONG y = std::clamp<LONG>(request.y_px, work.top, work.bottom - height);
        if (!SetWindowPos(window, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER))
            return PULSE_ERROR_STATE;
        if (dpi_scale == scale()) return PULSE_OK;
    }
    return PULSE_ERROR_STATE;
}

void PanelDropTarget::Revoke::operator()(PanelDropTarget* target) const noexcept {
    const HWND window = std::exchange(target->window_, nullptr);
    target->targets_.clear();
    target->active_ = 0;
    if (window) RevokeDragDrop(window);
    target->Release();
}

PulseStatus PanelDropTarget::Register(Ptr& target, HWND window, PanelScale scale, uint64_t token,
                                      const PulseUiDropRegion* region, Handler handler) {
    if (!token || !handler || !scale || (region && (region->size != sizeof(*region) ||
        region->left_dip < 0 || region->top_dip < 0 || region->right_dip <= region->left_dip ||
        region->bottom_dip <= region->top_dip))) return PULSE_ERROR_ARGUMENT;
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return PULSE_ERROR_STATE;
    if (target && (target->window_ != window || target->targets_.size() >= 16 ||
                   target->targets_.contains(token))) return PULSE_ERROR_STATE;
    Ptr created;
    if (!target) {
        created.reset(new PanelDropTarget());
        created->scale_ = std::move(scale);
        if (FAILED(RegisterDragDrop(window, created.get()))) return PULSE_ERROR_UNAVAILABLE;
        created->window_ = window;
    }
    auto& entries = (target ? target : created)->targets_;
    entries.emplace(token, Registration{region ? *region : PulseUiDropRegion{}, std::move(handler)});
    if (created) target = std::move(created);
    return PULSE_OK;
}

PulseStatus PanelDropTarget::Unregister(Ptr& target, uint64_t token) {
    if (!target || target->thread_ != GetCurrentThreadId() || !target->targets_.erase(token))
        return PULSE_ERROR_STATE;
    if (token == target->active_) target->active_ = 0;
    if (target->targets_.empty()) target.reset();
    return PULSE_OK;
}

HRESULT PanelDropTarget::QueryInterface(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IDropTarget)) return E_NOINTERFACE;
    *out = static_cast<IDropTarget*>(this);
    AddRef();
    return S_OK;
}
ULONG PanelDropTarget::AddRef() { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
ULONG PanelDropTarget::Release() {
    const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (!refs) delete this;
    return refs;
}

uint64_t PanelDropTarget::Hit(POINTL point) {
    POINT client{point.x, point.y};
    RECT bounds{};
    if (!window_ || !ScreenToClient(window_, &client) || !GetClientRect(window_, &bounds) ||
        !PtInRect(&bounds, client)) return 0;
    const auto scale = scale_();
    if (!std::isfinite(scale) || scale <= 0) return 0;
    x_ = static_cast<int32_t>(static_cast<float>(client.x) / scale);
    y_ = static_cast<int32_t>(static_cast<float>(client.y) / scale);
    uint64_t fallback = 0;
    for (auto it = targets_.rbegin(); it != targets_.rend(); ++it) {
        const auto& rect = it->second.region;
        if (!rect.size) {
            if (!fallback) fallback = it->first;
        } else if (x_ >= rect.left_dip && x_ < rect.right_dip && y_ >= rect.top_dip && y_ < rect.bottom_dip) {
            return it->first;
        }
    }
    return fallback;
}

bool PanelDropTarget::Dispatch(uint32_t phase, const PulseStringView* paths, uint32_t count) {
    const auto it = targets_.find(active_);
    if (it == targets_.end()) return false;
    const auto handler = it->second.handler;
    const PulseUiDropEvent event{sizeof(event), phase, x_, y_, keys_, count, paths, active_};
    return handler(event) == PULSE_UI_DROP_COPY;
}

void PanelDropTarget::Leave() {
    if (active_) Dispatch(PULSE_UI_DROP_PHASE_LEAVE);
    active_ = 0;
    accepted_ = false;
}

bool PanelDropTarget::Hover(POINTL point, DWORD keys, bool dropping) {
    keys_ = keys & kModifiers;
    const auto hit = Hit(point);
    if (hit != active_) {
        Leave();
        if (!hit || !targets_.contains(hit)) return false;
        active_ = hit;
        accepted_ = Dispatch(PULSE_UI_DROP_PHASE_ENTER);
    } else if (hit && !dropping) {
        accepted_ = Dispatch(PULSE_UI_DROP_PHASE_OVER);
    }
    return active_ && accepted_;
}

template<class F> HRESULT PanelDropTarget::Run(DWORD* effect, F operation) noexcept {
    if (!effect) return E_POINTER;
    const bool copy = (*effect & DROPEFFECT_COPY) != 0;
    *effect = DROPEFFECT_NONE;
    if (GetCurrentThreadId() != thread_) return RPC_E_WRONG_THREAD;
    if (busy_ || !window_) return S_OK;
    // A provider can pump messages and a listener can close its own panel.
    AddRef();
    busy_ = true;
    try {
        if (operation(copy)) *effect = DROPEFFECT_COPY;
    } catch (...) {
        files_ = false;
        active_ = 0;
    }
    busy_ = false;
    Release();
    return S_OK;
}

HRESULT PanelDropTarget::DragEnter(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) {
    return Run(effect, [&](bool copy) {
        Leave();
        auto format = FileFormat();
        files_ = copy && data && data->QueryGetData(&format) == S_OK;
        return files_ && Hover(point, keys, false);
    });
}
HRESULT PanelDropTarget::DragOver(DWORD keys, POINTL point, DWORD* effect) {
    return Run(effect, [&](bool copy) {
        if (!files_ || !copy) {
            Leave();
            return false;
        }
        return Hover(point, keys, false);
    });
}
HRESULT PanelDropTarget::DragLeave() {
    DWORD effect = 0;
    return Run(&effect, [&](bool) {
        files_ = false;
        Leave();
        return false;
    });
}
HRESULT PanelDropTarget::Drop(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) {
    return Run(effect, [&](bool copy) {
        DroppedFiles payload;
        if (!std::exchange(files_, false) || !copy || !Hover(point, keys, true) || !payload.Read(data)) {
            Leave();
            return false;
        }
        const bool copied = Dispatch(PULSE_UI_DROP_PHASE_DROP, payload.views.data(),
                                     static_cast<uint32_t>(payload.views.size()));
        active_ = 0;
        return copied;
    });
}

} // namespace pulse::extensions::native
