// Only the Dock gets a temporary topmost HWND; never reparent or raise the desktop.
#pragma once
#include <windows.h>
#include <windowsx.h>
#include <cstdlib>
#include <functional>
#include <cstring>

namespace pulse::desktop::overlays {

// A per-pixel-alpha layered window: the clear part above and beside the capsule passes every click through to
// the fullscreen app, with no region to keep in step with the magnification.
class EdgeDock {
public:
    EdgeDock() = default;
    EdgeDock(const EdgeDock&) = delete;
    EdgeDock& operator=(const EdgeDock&) = delete;
    ~EdgeDock() { Close(); }

    static bool AtEdge(POINT p, const RECT& monitor, unsigned side, int thickness) noexcept {
        if (!PtInRect(&monitor, p)) return false;
        if (side == 1) return p.x < monitor.left + thickness;
        if (side == 2) return p.x >= monitor.right - thickness;
        return p.y >= monitor.bottom - thickness;
    }

    // True once the pointer has rested on the edge (or while the Dock is up). Leaving() says the pointer has
    // been away long enough for it to slide out; coming back before it is gone cancels that.
    bool Ready(HWND foreground, unsigned side, bool at_edge, bool in_corridor, double now) {
        if (foreground != candidate_ || side != side_) Close();
        if (!foreground) return false;
        candidate_ = foreground;
        side_ = side;
        if (hwnd_) {
            if (at_edge || in_corridor || GetCapture() == hwnd_) last_inside_ = now;
            leaving_ = now - last_inside_ >= 320.0;
            return true;
        }
        if (!at_edge) { since_ = -1; return false; }
        if (since_ < 0) since_ = now;
        if (now - since_ < 420.0) return false;
        last_inside_ = now;
        leaving_ = false;
        return true;
    }
    bool Leaving() const noexcept { return hwnd_ && leaving_; }
    // Hands a Dock brought up some other way (the Windows key) to the edge logic: it stays while the pointer is
    // on it and slides away as usual once it is not.
    void Adopt(HWND foreground, unsigned side, double now) noexcept {
        if (!hwnd_) return;
        candidate_ = foreground;
        side_ = side;
        last_inside_ = now;
        since_ = now;
        leaving_ = false;
    }

    using Paint = std::function<bool(void* pixels, unsigned w, unsigned h)>;
    using Click = std::function<void(POINT screen, bool menu)>;
    bool Show(RECT rc, const Paint& paint, Click click) {
        const LONG w = rc.right - rc.left, h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
        if (!hwnd_) {
            WNDCLASSW wc{};
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpfnWndProc = Proc;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = L"PulseDesktopEdgeDock";
            if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | (resident_ ? 0 : WS_EX_TOPMOST),
                wc.lpszClassName, L"", WS_POPUP, rc.left, rc.top, w, h, nullptr, nullptr, wc.hInstance, this);
            if (!hwnd_) return false;
        }
        // One DIB for as long as the size holds: the Dock is painted every frame it moves.
        if (!dib_ || dib_w_ != w || dib_h_ != h) {
            FreeDib();
            mem_dc_ = CreateCompatibleDC(nullptr);
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
            dib_ = mem_dc_ ? CreateDIBSection(mem_dc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0) : nullptr;
            if (!dib_ || !bits_) { Close(); return false; }
            old_ = SelectObject(mem_dc_, dib_);
            dib_w_ = w;
            dib_h_ = h;
        }
        bool ok = false;
        if (paint(bits_, static_cast<unsigned>(w), static_cast<unsigned>(h))) {
            GdiFlush();
            POINT dst{rc.left, rc.top}, src{};
            SIZE size{w, h};
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            ok = UpdateLayeredWindow(hwnd_, nullptr, &dst, &size, mem_dc_, &src, 0, &blend, ULW_ALPHA) != FALSE;
        }
        if (ok && !IsWindowVisible(hwnd_))
            ok = SetWindowPos(hwnd_, resident_ ? DesktopLayerInsertAfter() : HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) != FALSE;
        if (!ok) { Close(); return false; }
        click_ = std::move(click);
        bounds_ = rc;
        return true;
    }
    void Close() noexcept {
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        FreeDib();
        candidate_ = nullptr;
        since_ = -1;
        leaving_ = false;
        bounds_ = {};
        click_ = {};
        pressed_ = 0;
    }
    // A screen's own Dock (所有屏幕) lives at the desktop layer, just above `desktop_layer` and under every app
    // window, instead of on top.
    void SetResident(bool resident, HWND desktop_layer) noexcept {
        resident_ = resident;
        desktop_layer_ = desktop_layer;
    }
    void SetDesktopLayer(HWND desktop_layer) noexcept { desktop_layer_ = desktop_layer; }
    // Back just above the desktop when something moved it: it never comes up over a window.
    void KeepAtDesktopLayer() noexcept {
        if (!hwnd_ || !resident_ || !desktop_layer_ || !IsWindow(desktop_layer_)) return;
        if (GetWindow(hwnd_, GW_HWNDNEXT) == desktop_layer_) return;
        SetWindowPos(hwnd_, DesktopLayerInsertAfter(), 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    HWND Window() const { return hwnd_; }
    RECT Bounds() const { return bounds_; }
    // The left button is down on the Dock (the icon under it sinks, as on the desktop's Dock).
    bool Pressed() const noexcept { return hwnd_ && pressed_ == WM_LBUTTONDOWN; }
private:
    // The window to go under so this one sits right above the desktop layer.
    HWND DesktopLayerInsertAfter() const noexcept {
        if (!desktop_layer_ || !IsWindow(desktop_layer_)) return HWND_BOTTOM;
        HWND above = GetWindow(desktop_layer_, GW_HWNDPREV);
        while (above && above == hwnd_) above = GetWindow(above, GW_HWNDPREV);
        // Nothing but topmost windows above the desktop: the top of the normal band is right above it.
        if (!above || (GetWindowLongW(above, GWL_EXSTYLE) & WS_EX_TOPMOST)) return HWND_NOTOPMOST;
        return above;
    }
    void FreeDib() noexcept {
        if (mem_dc_ && old_) SelectObject(mem_dc_, old_);
        if (dib_) DeleteObject(dib_);
        if (mem_dc_) DeleteDC(mem_dc_);
        mem_dc_ = nullptr;
        dib_ = nullptr;
        old_ = nullptr;
        bits_ = nullptr;
        dib_w_ = dib_h_ = 0;
    }
    static LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(
                reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self = reinterpret_cast<EdgeDock*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (self && (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN)) {
            self->pressed_ = m;
            self->down_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            SetCapture(w);
            return 0;
        }
        if (self && (m == WM_LBUTTONUP || m == WM_RBUTTONUP)) {
            const bool menu = m == WM_RBUTTONUP;
            const bool pressed = self->pressed_ == static_cast<UINT>(menu ? WM_RBUTTONDOWN : WM_LBUTTONDOWN);
            self->pressed_ = 0;
            if (GetCapture() == w) ReleaseCapture();
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT client{};
            GetClientRect(w, &client);
            if (pressed && PtInRect(&client,p) &&
                std::abs(p.x-self->down_.x) <= GetSystemMetrics(SM_CXDRAG) &&
                std::abs(p.y-self->down_.y) <= GetSystemMetrics(SM_CYDRAG) && self->click_) {
                ClientToScreen(w, &p);
                auto click = self->click_;
                click(p, menu);
            }
            return 0;
        }
        if (self && m == WM_CAPTURECHANGED) self->pressed_ = 0;
        return DefWindowProcW(w,m,wp,lp);
    }
    HWND hwnd_ = nullptr, candidate_ = nullptr;
    unsigned side_ = 0;
    double since_ = -1, last_inside_ = 0;
    bool leaving_ = false;
    bool resident_ = false;
    HWND desktop_layer_ = nullptr;
    RECT bounds_{};
    Click click_;
    UINT pressed_ = 0;
    POINT down_{};
    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_ = nullptr;
    void* bits_ = nullptr;
    LONG dib_w_ = 0, dib_h_ = 0;
};

} // namespace pulse::desktop::overlays
