#include "native_viewport_view.h"
#include "../app/extensions/native/viewport_adapter.h"
#include "../app/extensions/native/session.h"
#include "../app/app_runtime.h"
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace pulse::ui {
namespace {
const std::wstring kEmptyString;

uint32_t CurrentKeyModifiers() noexcept {
    uint32_t mods = 0;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_SHIFT;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_CTRL;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_ALT;
    if ((GetKeyState(VK_LBUTTON) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_LBUTTON;
    if ((GetKeyState(VK_RBUTTON) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_RBUTTON;
    if ((GetKeyState(VK_MBUTTON) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_MBUTTON;
    return mods;
}

uint32_t PointerModifiers(WPARAM wparam) noexcept {
    uint32_t mods = 0;
    if ((wparam & MK_SHIFT) != 0 || (GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_SHIFT;
    if ((wparam & MK_CONTROL) != 0 || (GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_CTRL;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) mods |= PULSE_VIEWPORT_MOD_ALT;
    if ((wparam & MK_LBUTTON) != 0) mods |= PULSE_VIEWPORT_MOD_LBUTTON;
    if ((wparam & MK_RBUTTON) != 0) mods |= PULSE_VIEWPORT_MOD_RBUTTON;
    if ((wparam & MK_MBUTTON) != 0) mods |= PULSE_VIEWPORT_MOD_MBUTTON;
    return mods;
}

void EnsureViewportPackagesStarted(AppState& state, const std::wstring& path) {
    extensions::native::PrepareCommandPackages(state);
    const auto sep = path.find_last_of(L"\\/");
    const auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) return;
    std::string ext;
    ext.reserve(path.size() - dot);
    for (size_t i = dot; i < path.size(); ++i) {
        const wchar_t wc = path[i];
        if (wc <= 0 || wc > 0x7f) return;
        char c = static_cast<char>(wc);
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        ext.push_back(c);
    }
    extensions::native::ActivatePreviewPackages(state, ext);
}

HCURSOR CursorForKind(uint32_t kind) noexcept {
    switch (kind) {
    case PULSE_VIEWPORT_CURSOR_HAND: return LoadCursorW(nullptr, IDC_HAND);
    case PULSE_VIEWPORT_CURSOR_SIZEALL: return LoadCursorW(nullptr, IDC_SIZEALL);
    case PULSE_VIEWPORT_CURSOR_CROSS: return LoadCursorW(nullptr, IDC_CROSS);
    case PULSE_VIEWPORT_CURSOR_WAIT: return LoadCursorW(nullptr, IDC_WAIT);
    default: return LoadCursorW(nullptr, IDC_ARROW);
    }
}
} // namespace

struct NativeViewportView::State : std::enable_shared_from_this<State> {
    HWND owner = nullptr;
    HWND notify = nullptr;
    Compositor* compositor = nullptr;
    extensions::native::ViewportSession session;
    D2D1_RECT_F bounds{};
    uint32_t width = 0;
    uint32_t height = 0;
    float dpi_scale = 1.0f;
    bool dark = false;
    bool embedded = false;
    bool visible = false;
    std::wstring path;
    uint64_t modified = 0;
    uint64_t size = 0;
    uint64_t loaded_generation = 0;

    bool surface_attached = false;
    uint32_t status_state = PULSE_VIEWPORT_LOADING;
    std::wstring status_message;
    uint32_t cursor_kind = PULSE_VIEWPORT_CURSOR_ARROW;
    std::wstring footer_status;
    std::wstring footer_hint;

    bool captured = false;
    bool pointer_inside = false;
    bool releasing_capture = false;
    bool rbutton_down = false;
    bool rbutton_dragged = false;
    bool rbutton_handled = false;
    bool rbutton_consumed = false;
    POINT rbutton_anchor{};
};

NativeViewportView::NativeViewportView() = default;
NativeViewportView::~NativeViewportView() { Reset(nullptr); }

bool NativeViewportView::Available(HWND owner, const std::wstring& path) {
    if (auto* app = GetAppState(owner)) EnsureViewportPackagesStarted(*app, path);
    return extensions::native::ViewportAdapter::Available(owner, path);
}

bool NativeViewportView::CanReuseFor(HWND owner, const std::wstring& path) const noexcept {
    return state_ && state_->owner == owner && state_->session.Valid() &&
           state_->session.MatchesProvider(owner, path);
}

void NativeViewportView::Reset(Compositor* compositor) {
    if (!state_) {
        if (compositor) compositor->DetachViewportSurface();
        return;
    }
    auto state = std::move(state_);
    Compositor* target_compositor = compositor ? compositor : state->compositor;
    state->compositor = nullptr;
    state->notify = nullptr;
    state->captured = false;
    state->pointer_inside = false;
    state->releasing_capture = false;
    state->rbutton_down = false;
    state->rbutton_dragged = false;
    state->rbutton_handled = false;
    state->rbutton_consumed = false;
    if (state->loaded_generation != 0 && state->session.Valid())
        state->session.CancelLoad(state->loaded_generation);
    state->session.Close();
    if (target_compositor) target_compositor->DetachViewportSurface();
}

bool NativeViewportView::Sync(HWND owner, HWND notify, Compositor& compositor,
                              const D2D1_RECT_F& bounds, const std::wstring& path,
                              uint64_t modified, uint64_t size, uint64_t generation,
                              float dpi_scale, bool dark, bool embedded, bool visible) {
    using namespace extensions::native;
    if (!compositor.UsesTransparentComposition()) {
        Reset(&compositor);
        return false;
    }
    if (generation != 0 && failed_open_generation_ == generation && !state_)
        return false;
    if (failed_open_generation_ != generation)
        failed_open_generation_ = 0;
    // The host copy of the surface is gone after a failed device rebind. Drop the
    // session so this same call opens a new one and the plugin can attach again.
    if (state_ && state_->surface_attached && !compositor.HasAttachedViewport())
        Reset(&compositor);

    const uint32_t width = (std::max)(1u, static_cast<uint32_t>(std::lround((std::max)(0.0f, bounds.right - bounds.left))));
    const uint32_t height = (std::max)(1u, static_cast<uint32_t>(std::lround((std::max)(0.0f, bounds.bottom - bounds.top))));

    const bool can_reuse = state_ && state_->owner == owner && state_->embedded == embedded &&
                           state_->session.Valid() && state_->session.MatchesProvider(owner, path);
    if (!can_reuse) {
        Reset(&compositor);
        auto state = std::make_shared<State>();
        state->owner = owner;
        state->notify = notify;
        state->compositor = &compositor;
        state->bounds = bounds;
        state->width = width;
        state->height = height;
        state->dpi_scale = dpi_scale;
        state->dark = dark;
        state->embedded = embedded;
        state->visible = visible;

        const std::weak_ptr<State> weak = state;
        ViewportHostCallbacks callbacks;
        callbacks.on_attach_surface = [weak](HANDLE surface_handle, uint32_t, uint32_t) -> bool {
            auto self = weak.lock();
            if (!self || !self->compositor) return false;
            if (!self->compositor->AttachViewportSurface(surface_handle, self->bounds)) return false;
            self->surface_attached = true;
            const bool show = self->visible && self->status_state == PULSE_VIEWPORT_READY;
            self->compositor->UpdateViewportBounds(self->bounds, show);
            if (self->notify) InvalidateRect(self->notify, nullptr, FALSE);
            return true;
        };
        callbacks.on_detach_surface = [weak]() {
            auto self = weak.lock();
            if (!self) return;
            self->surface_attached = false;
            if (self->compositor) self->compositor->DetachViewportSurface();
            if (self->notify) InvalidateRect(self->notify, nullptr, FALSE);
        };
        callbacks.on_status = [weak](uint32_t status_state, std::wstring message) {
            auto self = weak.lock();
            if (!self) return;
            self->status_state = status_state;
            self->status_message = std::move(message);
            if (self->compositor && self->surface_attached) {
                self->compositor->UpdateViewportBounds(
                    self->bounds, self->visible && self->status_state == PULSE_VIEWPORT_READY);
            }
            if (self->notify) InvalidateRect(self->notify, nullptr, FALSE);
        };
        callbacks.on_cursor = [weak](uint32_t cursor) {
            auto self = weak.lock();
            if (!self) return;
            self->cursor_kind = cursor;
            if (!self->visible || !self->notify) return;
            bool apply = self->captured || GetCapture() == self->notify;
            if (!apply) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(self->notify, &pt)) {
                    apply = static_cast<float>(pt.x) >= self->bounds.left &&
                            static_cast<float>(pt.x) < self->bounds.right &&
                            static_cast<float>(pt.y) >= self->bounds.top &&
                            static_cast<float>(pt.y) < self->bounds.bottom;
                }
            }
            if (apply) SetCursor(CursorForKind(cursor));
        };
        callbacks.on_footer = [weak](std::wstring status_text, std::wstring hint_text) {
            auto self = weak.lock();
            if (!self) return;
            self->footer_status = std::move(status_text);
            self->footer_hint = std::move(hint_text);
            if (self->notify) InvalidateRect(self->notify, nullptr, FALSE);
        };
        callbacks.on_closed = [weak]() {
            auto self = weak.lock();
            if (!self) return;
            self->surface_attached = false;
            self->status_state = PULSE_VIEWPORT_FAILED;
            if (self->compositor) self->compositor->DetachViewportSurface();
            if (self->notify) InvalidateRect(self->notify, nullptr, FALSE);
        };

        state->session = ViewportAdapter::OpenSession(
            owner, path, std::move(callbacks), width, height, dpi_scale, dark, embedded);
        if (!state->session.Valid()) {
            failed_open_generation_ = generation;
            compositor.DetachViewportSurface();
            return false;
        }
        failed_open_generation_ = 0;
        state->session.SetVisible(visible);
        state_ = std::move(state);
    } else {
        state_->notify = notify;
        state_->compositor = &compositor;
        state_->bounds = bounds;
        if (state_->width != width || state_->height != height || state_->dpi_scale != dpi_scale) {
            state_->width = width;
            state_->height = height;
            state_->dpi_scale = dpi_scale;
            state_->session.Resize(width, height, dpi_scale);
        }
        if (state_->dark != dark) {
            state_->dark = dark;
            state_->session.SetTheme(dark);
        }
        if (state_->visible != visible) {
            state_->visible = visible;
            state_->session.SetVisible(visible);
        }
    }

    if (state_->path != path || state_->modified != modified ||
        state_->size != size || state_->loaded_generation != generation) {
        if (state_->loaded_generation != 0 && state_->loaded_generation != generation)
            state_->session.CancelLoad(state_->loaded_generation);
        state_->path = path;
        state_->modified = modified;
        state_->size = size;
        state_->loaded_generation = generation;
        state_->status_state = PULSE_VIEWPORT_LOADING;
        state_->status_message.clear();
        state_->footer_status.clear();
        state_->footer_hint.clear();
        state_->cursor_kind = PULSE_VIEWPORT_CURSOR_ARROW;
        if (state_->session.LoadFile(path, modified, size, generation) != PULSE_OK) {
            state_->status_state = PULSE_VIEWPORT_FAILED;
        }
    }

    if (state_->surface_attached) {
        compositor.UpdateViewportBounds(bounds, state_->visible && state_->status_state == PULSE_VIEWPORT_READY);
    }
    return state_ && state_->session.Valid();
}

void NativeViewportView::SetVisible(Compositor& compositor, bool visible) {
    if (!state_) return;
    if (state_->visible != visible) {
        state_->visible = visible;
        if (state_->session.Valid()) state_->session.SetVisible(visible);
    }
    if (!visible && state_->captured) CancelPointer(state_->notify);
    if (state_->surface_attached) {
        compositor.UpdateViewportBounds(state_->bounds, visible && state_->status_state == PULSE_VIEWPORT_READY);
    }
}

bool NativeViewportView::IsActive() const noexcept {
    return state_ && state_->session.Valid();
}

bool NativeViewportView::SurfaceReady() const noexcept {
    return state_ && state_->session.Valid() && state_->surface_attached &&
           state_->status_state == PULSE_VIEWPORT_READY;
}

bool NativeViewportView::IsFailed() const noexcept {
    return !state_ || state_->status_state == PULSE_VIEWPORT_FAILED;
}

bool NativeViewportView::IsCaptured() const noexcept {
    return state_ && state_->captured;
}

uint32_t NativeViewportView::StatusState() const noexcept {
    return state_ ? state_->status_state : PULSE_VIEWPORT_FAILED;
}

const std::wstring& NativeViewportView::StatusMessage() const noexcept {
    return state_ ? state_->status_message : kEmptyString;
}

const std::wstring& NativeViewportView::FooterStatus() const noexcept {
    return state_ ? state_->footer_status : kEmptyString;
}

const std::wstring& NativeViewportView::FooterHint() const noexcept {
    return state_ ? state_->footer_hint : kEmptyString;
}

HCURSOR NativeViewportView::Cursor() const noexcept {
    return CursorForKind(state_ ? state_->cursor_kind : PULSE_VIEWPORT_CURSOR_ARROW);
}

bool NativeViewportView::HandlePointer(HWND hwnd, const D2D1_RECT_F& bounds, UINT message,
                                       WPARAM wparam, LPARAM lparam, bool& suppress_context_menu) {
    suppress_context_menu = false;
    if (!IsActive()) return false;
    auto self = state_;

    PulseViewportPointerEvent event{};
    event.size = sizeof(event);

    if (message == WM_MOUSELEAVE) {
        if (self->pointer_inside) {
            self->pointer_inside = false;
            event.kind = PULSE_VIEWPORT_POINTER_LEAVE;
            event.modifiers = CurrentKeyModifiers();
            self->session.DispatchPointer(event);
        }
        return false;
    }

    POINT pt{};
    if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
        pt.x = GET_X_LPARAM(lparam);
        pt.y = GET_Y_LPARAM(lparam);
        if (hwnd) ScreenToClient(hwnd, &pt);
        event.wheel_delta = GET_WHEEL_DELTA_WPARAM(wparam);
        event.modifiers = PointerModifiers(GET_KEYSTATE_WPARAM(wparam));
    } else {
        pt.x = GET_X_LPARAM(lparam);
        pt.y = GET_Y_LPARAM(lparam);
        event.modifiers = PointerModifiers(wparam);
    }

    const bool in_bounds = static_cast<float>(pt.x) >= bounds.left && static_cast<float>(pt.x) < bounds.right &&
                           static_cast<float>(pt.y) >= bounds.top && static_cast<float>(pt.y) < bounds.bottom;
    const bool allow_outside = self->captured || (message == WM_RBUTTONUP && self->rbutton_down);
    if (!in_bounds && !allow_outside) {
        if (message == WM_MOUSEMOVE && self->pointer_inside) {
            self->pointer_inside = false;
            event.kind = PULSE_VIEWPORT_POINTER_LEAVE;
            event.modifiers = CurrentKeyModifiers();
            self->session.DispatchPointer(event);
        }
        return false;
    }
    if (in_bounds) self->pointer_inside = true;

    event.x = static_cast<float>(pt.x) - bounds.left;
    event.y = static_cast<float>(pt.y) - bounds.top;

    switch (message) {
    case WM_MOUSEMOVE:
        event.kind = PULSE_VIEWPORT_POINTER_MOVE;
        if (self->rbutton_down && !self->rbutton_dragged) {
            const int dx = std::abs(pt.x - self->rbutton_anchor.x);
            const int dy = std::abs(pt.y - self->rbutton_anchor.y);
            if (dx >= GetSystemMetrics(SM_CXDRAG) || dy >= GetSystemMetrics(SM_CYDRAG))
                self->rbutton_dragged = true;
        }
        break;
    case WM_LBUTTONDOWN:
        event.kind = PULSE_VIEWPORT_POINTER_DOWN;
        event.button = PULSE_VIEWPORT_BUTTON_LEFT;
        break;
    case WM_LBUTTONUP:
        event.kind = PULSE_VIEWPORT_POINTER_UP;
        event.button = PULSE_VIEWPORT_BUTTON_LEFT;
        break;
    case WM_LBUTTONDBLCLK:
        event.kind = PULSE_VIEWPORT_POINTER_DBLCLK;
        event.button = PULSE_VIEWPORT_BUTTON_LEFT;
        break;
    case WM_RBUTTONDOWN:
        event.kind = PULSE_VIEWPORT_POINTER_DOWN;
        event.button = PULSE_VIEWPORT_BUTTON_RIGHT;
        self->rbutton_down = true;
        self->rbutton_dragged = false;
        self->rbutton_handled = false;
        self->rbutton_consumed = false;
        self->rbutton_anchor = pt;
        break;
    case WM_RBUTTONUP:
        event.kind = PULSE_VIEWPORT_POINTER_UP;
        event.button = PULSE_VIEWPORT_BUTTON_RIGHT;
        break;
    case WM_MBUTTONDOWN:
        event.kind = PULSE_VIEWPORT_POINTER_DOWN;
        event.button = PULSE_VIEWPORT_BUTTON_MIDDLE;
        break;
    case WM_MBUTTONUP:
        event.kind = PULSE_VIEWPORT_POINTER_UP;
        event.button = PULSE_VIEWPORT_BUTTON_MIDDLE;
        break;
    case WM_MOUSEWHEEL:
        event.kind = PULSE_VIEWPORT_POINTER_WHEEL;
        break;
    case WM_MOUSEHWHEEL:
        event.kind = PULSE_VIEWPORT_POINTER_HWHEEL;
        break;
    default:
        return false;
    }

    auto release_capture = [&]() noexcept {
        self->captured = false;
        if (hwnd && GetCapture() == hwnd) {
            self->releasing_capture = true;
            ReleaseCapture();
            self->releasing_capture = false;
        }
    };

    const uint32_t result = self->session.DispatchPointer(event);
    if ((result & PULSE_VIEWPORT_EVENT_CAPTURE) != 0 && hwnd) {
        self->captured = true;
        if (GetCapture() != hwnd) SetCapture(hwnd);
    }
    const bool release_requested = (result & PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE) != 0;

    if (message == WM_RBUTTONDOWN) {
        if ((result & PULSE_VIEWPORT_EVENT_HANDLED) != 0)
            self->rbutton_consumed = true;
        if ((result & (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE)) != 0)
            self->rbutton_handled = true;
        if (release_requested) release_capture();
        return (result & PULSE_VIEWPORT_EVENT_HANDLED) != 0;
    }
    if (message == WM_RBUTTONUP) {
        const bool dragged = self->rbutton_dragged;
        const bool handled = self->rbutton_handled || ((result & PULSE_VIEWPORT_EVENT_HANDLED) != 0);
        const bool consumed = self->rbutton_consumed || ((result & PULSE_VIEWPORT_EVENT_HANDLED) != 0);
        self->rbutton_down = false;
        self->rbutton_dragged = false;
        self->rbutton_handled = false;
        self->rbutton_consumed = false;
        if (release_requested ||
            (self->captured && (event.modifiers & (PULSE_VIEWPORT_MOD_LBUTTON | PULSE_VIEWPORT_MOD_MBUTTON)) == 0)) {
            release_capture();
        }
        if (consumed || (dragged && handled)) {
            suppress_context_menu = true;
            return true;
        }
        return false;
    }
    if (release_requested ||
        ((message == WM_LBUTTONUP || message == WM_MBUTTONUP) && self->captured &&
         (event.modifiers & (PULSE_VIEWPORT_MOD_LBUTTON | PULSE_VIEWPORT_MOD_RBUTTON | PULSE_VIEWPORT_MOD_MBUTTON)) == 0)) {
        release_capture();
    }
    return (result & PULSE_VIEWPORT_EVENT_HANDLED) != 0;
}

bool NativeViewportView::HandleKey(UINT message, WPARAM wparam, LPARAM lparam) {
    if (!IsActive()) return false;
    PulseViewportKeyEvent event{};
    event.size = sizeof(event);
    if (message == WM_KEYDOWN) event.kind = PULSE_VIEWPORT_KEY_DOWN;
    else if (message == WM_KEYUP) event.kind = PULSE_VIEWPORT_KEY_UP;
    else if (message == WM_CHAR) event.kind = PULSE_VIEWPORT_KEY_CHAR;
    else return false;
    event.vk = static_cast<uint32_t>(wparam);
    event.modifiers = CurrentKeyModifiers();
    event.repeat = (message == WM_KEYDOWN && (lparam & (1LL << 30)) != 0) ? 1u : 0u;
    return state_->session.DispatchKey(event) != 0u;
}

void NativeViewportView::CancelPointer(HWND hwnd) {
    if (!state_ || state_->releasing_capture) return;
    const bool had_state = state_->captured || state_->rbutton_down || state_->pointer_inside;
    state_->captured = false;
    state_->pointer_inside = false;
    state_->rbutton_down = false;
    state_->rbutton_dragged = false;
    state_->rbutton_handled = false;
    state_->rbutton_consumed = false;
    if (hwnd && GetCapture() == hwnd) ReleaseCapture();
    if (had_state && state_->session.Valid()) {
        PulseViewportPointerEvent event{};
        event.size = sizeof(event);
        event.kind = PULSE_VIEWPORT_POINTER_CANCEL;
        event.modifiers = CurrentKeyModifiers();
        state_->session.DispatchPointer(event);
    }
}

} // namespace pulse::ui
