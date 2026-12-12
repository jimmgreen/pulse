// Only the Dock gets a temporary topmost HWND; never reparent or raise the desktop.
#pragma once

#include <utility>
#include <windows.h>
#include <windowsx.h>
#include <cstdlib>
#include <functional>
#include <cstring>
#include <cmath>
#include <cstdint>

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
    bool Ready(HWND foreground, unsigned side, bool at_edge, bool in_corridor, double now, double dwell_ms = 420.0) {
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
        if (now - since_ < dwell_ms) return false;
        last_inside_ = now;
        leaving_ = false;
        return true;
    }
    bool Leaving() const noexcept { return hwnd_ && leaving_; }
    // How far along the rest on the edge is (0..1), before the Dock is up.
    double DwellProgress(double now, double dwell_ms) const noexcept {
        if (hwnd_ || since_ < 0 || dwell_ms <= 0.0) return 0.0;
        const double p = (now - since_) / dwell_ms;
        return p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
    }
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
    void SetMotionWake(std::function<void()> wake) { motion_wake_ = std::move(wake); }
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
        if (HWND old = std::exchange(hwnd_, nullptr)) DestroyWindow(old);
        FreeDib();
        candidate_ = nullptr;
        since_ = -1;
        leaving_ = false;
        bounds_ = {};
        click_ = {};
        tracking_ = false;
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
        if (self && self->hwnd_ == w && self->motion_wake_) {
            if (m == WM_MOUSEMOVE && !self->tracking_) {
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, w, 0};
                self->tracking_ = TrackMouseEvent(&track) != FALSE;
            }
            if (m == WM_MOUSELEAVE) self->tracking_ = false;
            if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN ||
                m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_CAPTURECHANGED)
                self->motion_wake_();
        }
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
    std::function<void()> motion_wake_;
    bool tracking_ = false;
    UINT pressed_ = 0;
    POINT down_{};
    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_ = nullptr;
    void* bits_ = nullptr;
    LONG dib_w_ = 0, dib_h_ = 0;
};

// 流转栏 over a fullscreen app: while the pointer rests on the bottom edge, a thin line of light grows out from under
// it, so the short wait before the bar comes up reads as progress, not lag. Click-through, never activated.
class EdgeLine {
public:
    EdgeLine() = default;
    EdgeLine(const EdgeLine&) = delete;
    EdgeLine& operator=(const EdgeLine&) = delete;
    ~EdgeLine() { Close(); }
    bool Visible() const noexcept { return hwnd_ && shown_; }

    // `progress`: 0..1 of the rest; `cx`: the pointer's x; `scale`: pixels per DIP; `still`: no growth (animations off).
    void Show(const RECT& monitor, LONG cx, float progress, float scale, bool still) {
        const float s = scale < 0.5f ? 0.5f : (scale > 4.0f ? 4.0f : scale);
        const LONG w = static_cast<LONG>(300.0f * s), h = static_cast<LONG>(12.0f * s);
        if (w <= 0 || h <= 0 || monitor.right - monitor.left < w) return;
        LONG left = cx - w / 2;
        if (left < monitor.left) left = monitor.left;
        if (left + w > monitor.right) left = monitor.right - w;
        const LONG top = monitor.bottom - h;
        if (!hwnd_) {
            WNDCLASSW wc{};
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpfnWndProc = DefWindowProcW;
            wc.lpszClassName = L"PulseDesktopEdgeLine";
            if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
            hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                wc.lpszClassName, L"", WS_POPUP, left, top, w, h, nullptr, nullptr, wc.hInstance, nullptr);
            if (!hwnd_) return;
        }
        if (!dib_ || dib_w_ != w || dib_h_ != h) {
            FreeDib();
            mem_dc_ = CreateCompatibleDC(nullptr);
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
            dib_ = mem_dc_ ? CreateDIBSection(mem_dc_, &bi, DIB_RGB_COLORS, &bits_, nullptr, 0) : nullptr;
            if (!dib_ || !bits_) { FreeDib(); return; }
            old_ = SelectObject(mem_dc_, dib_);
            dib_w_ = w;
            dib_h_ = h;
        }
        const float p = still ? 1.0f : (progress < 0.0f ? 0.0f : (progress > 1.0f ? 1.0f : progress));
        const float eased = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
        const float half = (0.08f + 0.92f * eased) * (static_cast<float>(w) * 0.5f - 6.0f * s);
        const float pcx = static_cast<float>(cx - left);
        const float ly = static_cast<float>(h) - 3.0f * s;   // the line's centre, just above the screen's edge
        const float fade = 18.0f * s, core = 1.1f * s, glow = 3.2f * s;
        const float strength = still ? 0.9f : 0.35f + 0.65f * p;
        auto* px = static_cast<uint32_t*>(bits_);
        for (LONG y = 0; y < h; ++y) {
            const float dy = std::fabs(static_cast<float>(y) + 0.5f - ly);
            const float c = dy <= core ? 1.0f : (dy <= core + 1.0f ? core + 1.0f - dy : 0.0f);   // antialiased core
            const float g = 0.55f * std::exp(-(dy * dy) / (glow * glow));
            const float va = c > g ? c : g;
            for (LONG x = 0; x < w; ++x) {
                const float dx = std::fabs(static_cast<float>(x) + 0.5f - pcx);
                float t = (half - dx) / fade;
                t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
                const float ends = t * t * (3.0f - 2.0f * t);
                const float centre = 0.7f + 0.3f * (1.0f - (half > 1.0f ? (dx < half ? dx / half : 1.0f) : 1.0f));
                const float a = va * ends * centre * strength;
                if (a <= 0.002f) { px[y * w + x] = 0; continue; }
                // A blue glow around a near-white core: the glow still reads over a white fullscreen page.
                const float r = 0.30f + 0.58f * c, gg = 0.58f + 0.36f * c, b = 1.0f;
                const uint32_t A = static_cast<uint32_t>(a * 255.0f + 0.5f);
                const uint32_t R = static_cast<uint32_t>(r * a * 255.0f + 0.5f);
                const uint32_t G = static_cast<uint32_t>(gg * a * 255.0f + 0.5f);
                const uint32_t B = static_cast<uint32_t>(b * a * 255.0f + 0.5f);
                px[y * w + x] = (A << 24) | (R << 16) | (G << 8) | B;
            }
        }
        POINT pos{left, top}, src{0, 0};
        SIZE size{w, h};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd_, nullptr, &pos, &size, mem_dc_, &src, 0, &blend, ULW_ALPHA);
        if (!shown_) {
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            shown_ = true;
        }
    }
    void Hide() noexcept {
        if (hwnd_ && shown_) ShowWindow(hwnd_, SW_HIDE);
        shown_ = false;
    }
    void Close() noexcept {
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        shown_ = false;
        FreeDib();
    }

private:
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
    HWND hwnd_ = nullptr;
    bool shown_ = false;
    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_ = nullptr;
    void* bits_ = nullptr;
    LONG dib_w_ = 0, dib_h_ = 0;
};

} // namespace pulse::desktop::overlays
