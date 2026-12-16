#include "../common/windows_compat.h"
#include "../common/os_version.h"
#include "window_helpers.h"
#include "dialog_dpi_placement.h"
#include "surface_capture.h"
#include "dialog_glass_link.h"
#include "glass_adaptive_ink.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <wrl/client.h>

namespace pulse::ui {

namespace {
thread_local const wchar_t* surface_capture_path = nullptr;
thread_local bool surface_capture_saved = false;
}

bool CaptureDialogSurface(const std::wstring& path, const std::function<void()>& render) {
    struct Restore {
        const wchar_t* path = surface_capture_path;
        bool saved = surface_capture_saved;
        ~Restore() { surface_capture_path = path; surface_capture_saved = saved; }
    } restore;
    surface_capture_path = path.c_str();
    surface_capture_saved = false;
    render();
    return surface_capture_saved;
}

float ScaleDip(float scale, float value) { return value * scale; }

D2D1_RECT_F DipRect(float scale, float x, float y, float width, float height) {
    return D2D1::RectF(ScaleDip(scale, x), ScaleDip(scale, y),
                       ScaleDip(scale, x + width), ScaleDip(scale, y + height));
}

bool ContainsRect(const D2D1_RECT_F& rect, float x, float y) {
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

LRESULT BorderlessHitTest(HWND hwnd, LPARAM lparam, float title_height,
                          const D2D1_RECT_F& client_buttons) {
    POINT point{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
    RECT window{};
    GetWindowRect(hwnd, &window);
    const UINT dpi = pulse::compat::WindowDpi(hwnd);
    const int frame_x = pulse::compat::SystemMetricsForDpi(SM_CXSIZEFRAME, dpi)
                      + pulse::compat::SystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const int frame_y = pulse::compat::SystemMetricsForDpi(SM_CYSIZEFRAME, dpi)
                      + pulse::compat::SystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    const bool left = point.x < window.left + frame_x;
    const bool right = point.x >= window.right - frame_x;
    const bool top = point.y < window.top + frame_y;
    const bool bottom = point.y >= window.bottom - frame_y;
    if (top && left) return HTTOPLEFT;
    if (top && right) return HTTOPRIGHT;
    if (bottom && left) return HTBOTTOMLEFT;
    if (bottom && right) return HTBOTTOMRIGHT;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    if (top) return HTTOP;
    if (bottom) return HTBOTTOM;
    ScreenToClient(hwnd, &point);
    if (point.y >= 0 && point.y < title_height &&
        !ContainsRect(client_buttons, static_cast<float>(point.x), static_cast<float>(point.y)))
        return HTCAPTION;
    return HTCLIENT;
}

bool InRootResizeBorder(HWND child, LPARAM lparam) {
    const HWND root = GetAncestor(child, GA_ROOT);
    if (!root || root == child || IsZoomed(root) || IsIconic(root)) return false;
    if (GetWindowThreadProcessId(root, nullptr) != GetCurrentThreadId()) return false;
    const POINT point{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
    RECT window{};
    if (!GetWindowRect(root, &window) || !PtInRect(&window, point)) return false;
    // Only near the edge: the root's own hit test can be costly (its title bar).
    const UINT dpi = pulse::compat::WindowDpi(root);
    const int band = 2 * (pulse::compat::SystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                          pulse::compat::SystemMetricsForDpi(SM_CXPADDEDBORDER, dpi)) + 4;
    if (point.x - window.left >= band && window.right - point.x > band &&
        point.y - window.top >= band && window.bottom - point.y > band) return false;
    const LRESULT hit = SendMessageW(root, WM_NCHITTEST, 0, lparam);
    return hit >= HTLEFT && hit <= HTBOTTOMRIGHT;
}

// ---- Windows 10: corners and shadow of our own ------------------------------
// Windows 10 neither rounds a window nor gives a borderless one a rounded
// shadow. The dialogs clip their card to 8 px corners (BeginSurface, the
// corners stay transparent) and a click-through layered window right behind
// each dialog draws a soft rounded shadow. Windows 11 does both itself.
namespace {

// 液态玻璃对话框：整块玻璃大圆角（DWM 只给 8 px，所以 Windows 11 上也自己画角和投影）。
constexpr float kCornerRadiusDip = 24.0f;
constexpr wchar_t kOwnCornersProp[] = L"Pulse.DialogOwnCorners";
constexpr wchar_t kShadowClass[] = L"PulseDialogShadow";
constexpr UINT_PTR kShadowSubclassId = 0x50534844;  // 'PSHD'

bool ForcedOwnCorners() {
    // Lets the Windows 10 path be checked on Windows 11.
    wchar_t value[4]{};
    return GetEnvironmentVariableW(L"PULSE_TEST_OWN_CORNERS", value, 4) && value[0] == L'1';
}

// Test-only escape hatch back to the DWM 8 px frame for Acrylic/Mica dialogs.
bool NativeDialogCorners() {
    wchar_t value[4]{};
    return GetEnvironmentVariableW(L"PULSE_TEST_DWM_DIALOG_CORNERS", value, 4) && value[0] == L'1';
}

struct WindowShadow {
    HWND window = nullptr;
    bool dark = false;
    bool suppressed = false;   // until the dialog hides (exit animations)
    int width = 0, height = 0;
    UINT dpi = 0;
    bool painted_dark = false;
};

// 画廊玻璃面板的投影：又宽又软、往下沉。
int ShadowSpread(UINT dpi) { return MulDiv(34, static_cast<int>(dpi), 96); }
int ShadowDrop(UINT dpi) { return MulDiv(12, static_cast<int>(dpi), 96); }

HWND CreateShadowWindow(HWND dialog) {
    static const ATOM atom = [] {
        WNDCLASSEXW cls{ sizeof(cls) };
        cls.lpfnWndProc = DefWindowProcW;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = kShadowClass;
        return RegisterClassExW(&cls);
    }();
    if (!atom) return nullptr;
    // Owned like the dialog, so raising the owner keeps the two together.
    const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
        static_cast<DWORD>(GetWindowLongPtrW(dialog, GWL_EXSTYLE) & WS_EX_TOPMOST);
    return CreateWindowExW(ex, kShadowClass, L"", WS_POPUP, 0, 0, 0, 0,
                           GetWindow(dialog, GW_OWNER), nullptr, GetModuleHandleW(nullptr), nullptr);
}

// A black rounded rectangle blurred outward, premultiplied, placed at `origin`.
void PaintShadow(WindowShadow& shadow, int width, int height, UINT dpi, POINT origin) {
    const int spread = ShadowSpread(dpi);
    const int w = width + 2 * spread, h = height + 2 * spread;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HDC screen = GetDC(nullptr);
    const HDC memory = CreateCompatibleDC(screen);
    const HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap && bits && memory) {
        auto* pixels = static_cast<uint32_t*>(bits);
        const float radius = kCornerRadiusDip * static_cast<float>(dpi) / 96.0f;
        const float blur = static_cast<float>(spread);
        const float peak = shadow.dark ? 0.46f : 0.20f;
        const float cx = static_cast<float>(w) * 0.5f;
        const float cy = static_cast<float>(h) * 0.5f + static_cast<float>(ShadowDrop(dpi));
        const float hx = static_cast<float>(width) * 0.5f - radius;
        const float hy = static_cast<float>(height) * 0.5f - radius;
        for (int y = 0; y < h; ++y) {
            const float qy = std::fabs(static_cast<float>(y) + 0.5f - cy) - hy;
            for (int x = 0; x < w; ++x) {
                const float qx = std::fabs(static_cast<float>(x) + 0.5f - cx) - hx;
                const float ox = (std::max)(qx, 0.0f), oy = (std::max)(qy, 0.0f);
                // Signed distance to the card's rounded edge.
                const float d = std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.0f) - radius;
                float alpha = 0.0f;
                if (d <= 0.0f) alpha = peak;
                else if (d < blur) {
                    const float t = d / blur;
                    alpha = peak * std::exp(-3.2f * t * t) * (1.0f - t) * (1.0f - t * 0.35f);
                }
                pixels[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
                    static_cast<uint32_t>(alpha * 255.0f + 0.5f) << 24;
            }
        }
        const HGDIOBJ old = SelectObject(memory, bitmap);
        POINT source{};
        SIZE size{ w, h };
        BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(shadow.window, screen, &origin, &size, memory, &source, 0, &blend, ULW_ALPHA);
        SelectObject(memory, old);
        shadow.width = width;
        shadow.height = height;
        shadow.dpi = dpi;
        shadow.painted_dark = shadow.dark;
    }
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
}

void SyncShadow(HWND dialog, WindowShadow& shadow) {
    const bool show = !shadow.suppressed && IsWindowVisible(dialog) && !IsIconic(dialog) && !IsZoomed(dialog);
    if (!show) {
        if (shadow.window && IsWindowVisible(shadow.window)) ShowWindow(shadow.window, SW_HIDE);
        return;
    }
    if (!shadow.window) shadow.window = CreateShadowWindow(dialog);
    if (!shadow.window) return;
    RECT rect{};
    GetWindowRect(dialog, &rect);
    const UINT dpi = pulse::compat::WindowDpi(dialog);
    const int spread = ShadowSpread(dpi);
    const int width = rect.right - rect.left, height = rect.bottom - rect.top;
    const POINT origin{ rect.left - spread, rect.top - spread };
    if (width != shadow.width || height != shadow.height || dpi != shadow.dpi || shadow.dark != shadow.painted_dark)
        PaintShadow(shadow, width, height, dpi, origin);
    // Right behind the dialog, moved along with it.
    SetWindowPos(shadow.window, dialog, origin.x, origin.y, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
}

LRESULT CALLBACK ShadowSubclass(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                UINT_PTR, DWORD_PTR data) {
    auto* shadow = reinterpret_cast<WindowShadow*>(data);
    if (message == WM_WINDOWPOSCHANGED) {
        const LRESULT result = DefSubclassProc(hwnd, message, wparam, lparam);
        if (reinterpret_cast<const WINDOWPOS*>(lparam)->flags & SWP_HIDEWINDOW) shadow->suppressed = false;
        SyncShadow(hwnd, *shadow);
        return result;
    }
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ShadowSubclass, kShadowSubclassId);
        if (shadow->window) DestroyWindow(shadow->window);
        delete shadow;
    }
    return DefSubclassProc(hwnd, message, wparam, lparam);
}

WindowShadow* FindShadow(HWND hwnd) {
    DWORD_PTR data = 0;
    return GetWindowSubclass(hwnd, ShadowSubclass, kShadowSubclassId, &data)
        ? reinterpret_cast<WindowShadow*>(data) : nullptr;
}

void AttachWindowShadow(HWND hwnd, bool dark) {
    if (WindowShadow* shadow = FindShadow(hwnd)) {
        shadow->dark = dark;
        SyncShadow(hwnd, *shadow);
        return;
    }
    auto* shadow = new WindowShadow;
    shadow->dark = dark;
    if (!SetWindowSubclass(hwnd, ShadowSubclass, kShadowSubclassId, reinterpret_cast<DWORD_PTR>(shadow))) {
        delete shadow;
        return;
    }
    SyncShadow(hwnd, *shadow);
}

// ---- Acrylic: the Pulse window under the dialog, blurred -------------------
// Same material as menu acrylic, on Windows 10 and 11 alike: the plate is
// built from the frame copy of our window right under the dialog and redone
// when the dialog moves or (at most 4 times a second) when that window has
// presented since. Elsewhere the dialog keeps its plain surface.
constexpr UINT_PTR kAcrylicSubclassId = 0x50414352;  // 'PACR'
constexpr ULONGLONG kPlateRefreshMs = 250;

struct DialogPlate {
    HWND hwnd = nullptr;
    RECT key{};
    bool dark = false;
    const Compositor* source = nullptr;
    unsigned long long serial = 0;
    ULONGLONG tick = 0;
    ComPtr<ID2D1Bitmap1> plate;
};
thread_local std::vector<DialogPlate> t_dialog_plates;

DialogPlate* FindPlate(HWND hwnd) {
    for (auto& entry : t_dialog_plates)
        if (entry.hwnd == hwnd) return &entry;
    return nullptr;
}

void DropPlate(HWND hwnd) {
    t_dialog_plates.erase(std::remove_if(t_dialog_plates.begin(), t_dialog_plates.end(),
                                         [hwnd](const DialogPlate& entry) { return entry.hwnd == hwnd; }),
                          t_dialog_plates.end());
}

LRESULT CALLBACK AcrylicSubclass(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                 UINT_PTR, DWORD_PTR) {
    if (message == WM_WINDOWPOSCHANGED) {
        // Moved: what lies under the dialog changed.
        if (!(reinterpret_cast<const WINDOWPOS*>(lparam)->flags & SWP_NOMOVE) && FindPlate(hwnd))
            InvalidateRect(hwnd, nullptr, FALSE);
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, AcrylicSubclass, kAcrylicSubclassId);
        DropPlate(hwnd);
    }
    return DefSubclassProc(hwnd, message, wparam, lparam);
}

void TrackAcrylic(HWND hwnd) {
    DWORD_PTR data = 0;
    if (!GetWindowSubclass(hwnd, AcrylicSubclass, kAcrylicSubclassId, &data))
        SetWindowSubclass(hwnd, AcrylicSubclass, kAcrylicSubclassId, 0);
}

// Called inside BeginDraw before any layer is pushed (the build switches
// targets). Null: draw the plain surface.
ID2D1Bitmap1* DialogAcrylicPlate(Compositor& compositor, bool dark, float scale) {
    const HWND hwnd = compositor.Hwnd();
    const auto builder = Compositor::GetAcrylicPlateBuilder();
    if (!hwnd || !builder || !Compositor::FrameCopyEnabled()) {
        if (hwnd) DropPlate(hwnd);
        return nullptr;
    }
    RECT card{};
    GetClientRect(hwnd, &card);
    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&card), 2);
    if (card.right <= card.left || card.bottom <= card.top) return nullptr;
    DialogPlate* entry = FindPlate(hwnd);
    if (!entry) {
        t_dialog_plates.push_back({});
        entry = &t_dialog_plates.back();
        entry->hwnd = hwnd;
    }
    Compositor* source = Compositor::FrameSourceUnder(hwnd, card);
    if (!source || !source->FrameCopy()) {
        entry->plate.reset();
        entry->source = nullptr;
        return nullptr;
    }
    const ULONGLONG now = GetTickCount64();
    const bool stale = !entry->plate.get() || !EqualRect(&entry->key, &card) || entry->dark != dark ||
        entry->source != source ||
        (entry->serial != source->FrameCopySerial() && now - entry->tick >= kPlateRefreshMs);
    if (stale) {
        POINT origin{ 0, 0 };
        ComPtr<ID2D1Bitmap1> plate;
        if (!ClientToScreen(source->Hwnd(), &origin) ||
            !builder(compositor.Dc(), source->FrameCopy(), origin, card, scale, dark, plate)) {
            entry->plate.reset();
            entry->source = nullptr;
            return nullptr;
        }
        entry->plate = std::move(plate);
        entry->key = card;
        entry->dark = dark;
        entry->source = source;
        entry->serial = source->FrameCopySerial();
        entry->tick = now;
    }
    return entry->plate.get();
}

// BeginSurface's clip and the edge drawn over everything at EndSurface.
struct OwnCornerFrame {
    bool layer = false;
    D2D1_ROUNDED_RECT edge{};
    D2D1_COLOR_F color{};
    bool liquid = false;   // 玻璃面板：亮边 + 边缘厚度，而不是一根细线
    bool dark = false;
    float scale = 1.0f;
};
thread_local OwnCornerFrame g_own_corner_frame;

// ---- Windows 11: the system acrylic ------------------------------------------
constexpr wchar_t kAcrylicProp[] = L"Pulse.DialogAcrylic";
constexpr UINT_PTR kKeepFrostedId = 0x5046524F;  // 'PFRO'

// Settings > Personalization > Colors > Transparency effects.
bool SystemTransparencyEnabled() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
        return true;
    }
    return value != 0;
}

// DWM flattens acrylic to a solid colour once the window is inactive; telling
// it the frame is still active keeps the dialog frosted behind other windows.
LRESULT CALLBACK KeepFrostedProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                 UINT_PTR id, DWORD_PTR) {
    if (message == WM_NCACTIVATE) return DefSubclassProc(hwnd, message, TRUE, lparam);
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, KeepFrostedProc, id);
        RemovePropW(hwnd, kAcrylicProp);
    }
    return DefSubclassProc(hwnd, message, wparam, lparam);
}

} // namespace

bool DrawsOwnCorners() {
    static const bool own = pulse::os::TrueWindowsBuild() < 22000 || ForcedOwnCorners();
    return own;
}

namespace {
// Windows 10 always; Windows 11 for liquid-glass and solid dialogs (ApplyBackdrop marks them).
bool OwnCornersFor(HWND hwnd) {
    return DrawsOwnCorners() || (hwnd && GetPropW(hwnd, kOwnCornersProp) != nullptr);
}
} // namespace

void UseOwnWindowCorners(HWND hwnd, bool dark) {
    if (!hwnd) return;
    SetPropW(hwnd, kOwnCornersProp, reinterpret_cast<HANDLE>(1));
    const COLORREF no_border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    const DWORD corner = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    // DWM 的阴影是方的，会在圆角外露出方角：交给 Pulse 的阴影窗口。
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
    DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    AttachWindowShadow(hwnd, dark);
    if (WindowShadow* shadow = FindShadow(hwnd); shadow && shadow->suppressed) {
        shadow->suppressed = false;
        SyncShadow(hwnd, *shadow);
    }
}

void ClearOwnWindowCorners(HWND hwnd) {
    if (!hwnd || !GetPropW(hwnd, kOwnCornersProp)) return;
    RemovePropW(hwnd, kOwnCornersProp);
    const COLORREF border = DWMWA_COLOR_DEFAULT;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
    const DWMNCRENDERINGPOLICY policy = DWMNCRP_USEWINDOWSTYLE;
    DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
    const DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    if (WindowShadow* shadow = FindShadow(hwnd)) {
        shadow->suppressed = true;
        SyncShadow(hwnd, *shadow);
    }
}

bool HasOwnWindowCorners(HWND hwnd) {
    return hwnd && GetPropW(hwnd, kOwnCornersProp) != nullptr;
}

float WindowCornerRadiusDip(HWND hwnd) {
    if (!hwnd || IsZoomed(hwnd)) return 0.0f;
    if (HasOwnWindowCorners(hwnd)) return kCornerRadiusDip;
    return pulse::os::TrueWindowsBuild() >= 22000u ? 8.0f : 0.0f;
}

void SuppressWindowShadow(HWND hwnd) {
    if (WindowShadow* shadow = FindShadow(hwnd)) {
        shadow->suppressed = true;
        SyncShadow(hwnd, *shadow);
    }
}

bool DialogTransparencyEnabled() { return SystemTransparencyEnabled(); }

bool ApplyBackdrop(HWND hwnd, bool dark) { return ApplyBackdrop(hwnd, dark, WindowEffect::Acrylic); }

bool ApplyBackdrop(HWND hwnd, bool dark, WindowEffect effect) {
    UpdateWindowTheme(hwnd, dark);
    const bool solid = !SystemTransparencyEnabled() || effect == WindowEffect::None || dialog_glass::Mode(hwnd) == dialog_glass::Policy::Solid;
    if (solid) RemovePropW(hwnd, L"Pulse.DialogBackdropAllowed");
    else SetPropW(hwnd, L"Pulse.DialogBackdropAllowed", reinterpret_cast<HANDLE>(1));
    // These dialogs draw their own title in the client area. As in the main
    // window, suppress DWM's accent-colored caption band over that content.
    const COLORREF caption = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
    // 液态玻璃（Optical）与实色对话框在 Windows 11 上也走自己的圆角：DWM 的 8 px 圆角太小，
    // 玻璃面板要 24 DIP 大圆角、柔和投影；系统亚克力（Acrylic/Mica 效果）仍交给 DWM。
    // Acrylic / Mica dialogs use the same Pulse glass card as liquid glass: 24 DIP
    // corners, Pulse's shadow, rim and sheen, frosted from the Pulse window under
    // the card. The DWM 8 px frame did not match the 24 DIP plate drawn inside it.
    const bool own = DrawsOwnCorners() || solid || dialog_glass::Mode(hwnd) == dialog_glass::Policy::Optical ||
        !NativeDialogCorners();
    if (own) SetPropW(hwnd, kOwnCornersProp, reinterpret_cast<HANDLE>(1));
    else RemovePropW(hwnd, kOwnCornersProp);
    if (own) {
        RemovePropW(hwnd, kAcrylicProp);
        RemoveWindowSubclass(hwnd, KeepFrostedProc, kKeepFrostedId);
        const MARGINS zero{};
        DwmExtendFrameIntoClientArea(hwnd, &zero);
        const COLORREF no_border = DWMWA_COLOR_NONE;
        DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
        // Windows 10 has no system acrylic: the dialog draws the Pulse window
        // under it, blurred (DialogAcrylicPlate), inside its own corners.
        if (!solid) TrackAcrylic(hwnd);
        // No DWM frame: its square shadow would show around the rounded card.
        const DWORD corner = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
        const DWORD none = DWMSBT_NONE;
        DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &none, sizeof(none));
        const DWMNCRENDERINGPOLICY policy = DWMNCRP_DISABLED;
        DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
        AttachWindowShadow(hwnd, dark);
        return false;
    }
    const DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    HRESULT result = E_FAIL;
    DWORD backdrop = DWMSBT_NONE;
    const bool live = !solid && dialog_glass::Realtime(hwnd);
    if (solid || live) {
        result = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    } else {
        // The requested material first; Mica Alt / Mica where it is missing.
        const DWORD acrylic_first[] = {DWMSBT_TRANSIENTWINDOW, DWMSBT_TABBEDWINDOW, DWMSBT_MAINWINDOW};
        const DWORD mica_alt_first[] = {DWMSBT_TABBEDWINDOW, DWMSBT_MAINWINDOW};
        const DWORD mica_first[] = {DWMSBT_MAINWINDOW};
        const DWORD* order = effect == WindowEffect::Mica ? mica_first : effect == WindowEffect::MicaAlt ? mica_alt_first : acrylic_first;
        const size_t count = effect == WindowEffect::Mica ? std::size(mica_first) : effect == WindowEffect::MicaAlt ? std::size(mica_alt_first) : std::size(acrylic_first);
        for (size_t i = 0; i < count; ++i) {
            backdrop = order[i];
            result = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
            if (SUCCEEDED(result)) break;
        }
    }
    const bool acrylic = !solid && SUCCEEDED(result) && backdrop == DWMSBT_TRANSIENTWINDOW;
    if (acrylic) {
        SetPropW(hwnd, kAcrylicProp, reinterpret_cast<HANDLE>(1));
        SetWindowSubclass(hwnd, KeepFrostedProc, kKeepFrostedId, 0);
        if (GetForegroundWindow() != hwnd) SendMessageW(hwnd, WM_NCACTIVATE, TRUE, 0);
    } else {
        RemovePropW(hwnd, kAcrylicProp);
        RemoveWindowSubclass(hwnd, KeepFrostedProc, kKeepFrostedId);
    }
    const MARGINS margins = live ? MARGINS{} : MARGINS{-1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    return !solid && SUCCEEDED(result);
}

bool IsAcrylicBackdrop(HWND hwnd) {
    return hwnd && GetPropW(hwnd, kAcrylicProp) != nullptr;
}

D2D1_COLOR_F GlassCard(bool dark) {
    return dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f)
                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.62f);
}

D2D1_COLOR_F GlassSheet(bool dark) {
    D2D1_COLOR_F sheet = dark ? D2D1::ColorF(24.0f / 255.0f, 26.0f / 255.0f, 25.0f / 255.0f, 0.55f)
                              : D2D1::ColorF(236.0f / 255.0f, 238.0f / 255.0f, 233.0f / 255.0f, 0.38f);
    // A theme pack's sheet colour, kept see-through so the backdrop still shows.
    const float alpha = sheet.a;
    sheet = ThemePackColorOr("surfaceSheet", dark, sheet);
    sheet.a = alpha;
    return sheet;
}

void ApplyGlass(Theme& theme, bool dark) {
    theme.surface_card = GlassCard(dark);
    theme.surface_sheet = GlassSheet(dark);
}

std::wstring FitTextEnd(const std::wstring& text, float width,
                       const std::function<float(std::wstring_view)>& measure) {
    if (measure(text) <= width) return text;
    size_t lo = 0, hi = text.size();
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (measure(text.substr(0, mid) + L"\u2026") <= width) lo = mid; else hi = mid - 1;
    }
    if (lo > 0 && IS_HIGH_SURROGATE(text[lo - 1])) --lo;
    return text.substr(0, lo) + L"\u2026";
}

std::wstring FitPathMiddle(const std::wstring& text, float width,
                           const std::function<float(std::wstring_view)>& measure) {
    if (text.empty() || measure(text) <= width) return text;
    std::vector<std::wstring> parts;
    for (size_t start = 0;;) {
        const size_t next = text.find(L'\\', start);
        parts.push_back(text.substr(start, next == std::wstring::npos ? std::wstring::npos
                                                                       : next - start));
        if (next == std::wstring::npos) break;
        start = next + 1;
    }
    if (parts.size() < 3 || parts.back().empty()) return FitTextEnd(text, width, measure);
    // A UNC path keeps its server as the root.
    size_t first = 1;
    std::wstring root = parts[0] + L"\\";
    if (parts[0].empty() && parts.size() > 3 && parts[1].empty()) {
        root = L"\\\\" + parts[2] + L"\\";
        first = 3;
    }
    std::wstring tail = parts.back();
    std::wstring best;
    for (size_t i = parts.size() - 1; i-- > first;) {
        const std::wstring candidate = root + L"\u2026\\" + parts[i] + L"\\" + tail;
        if (measure(candidate) > width) break;
        tail = parts[i] + L"\\" + tail;
        best = candidate;
    }
    if (!best.empty()) return best;
    const std::wstring last = root + L"\u2026\\" + parts.back();
    if (measure(last) <= width) return last;
    return FitTextEnd(parts.back(), width, measure);
}

void RedirectStrayModalKey(MSG& message, HWND dialog) {
    if (message.message < WM_KEYFIRST || message.message > WM_KEYLAST || !dialog) return;
    if (message.hwnd == dialog || IsChild(dialog, message.hwnd)) return;
    // Other enabled windows of this thread keep their typing.
    const HWND root = message.hwnd ? GetAncestor(message.hwnd, GA_ROOT) : nullptr;
    if (!root || IsWindowEnabled(root)) return;
    if (GetForegroundWindow() != dialog) SetForegroundWindow(dialog);
    const HWND focus = GetFocus();
    message.hwnd = (focus == dialog || IsChild(dialog, focus)) ? focus : dialog;
    constexpr LPARAM kAltDown = 1 << 29;
    if (!(message.lParam & kAltDown)) {
        if (message.message == WM_SYSKEYDOWN) message.message = WM_KEYDOWN;
        else if (message.message == WM_SYSKEYUP) message.message = WM_KEYUP;
        else if (message.message == WM_SYSCHAR) message.message = WM_CHAR;
    }
}

namespace {
// The rect a dialog centres on: its owner, else the work area of `fallback`.
RECT OwnedAnchor(HWND owner, HMONITOR fallback, RECT* work, bool* has_work) {
    RECT anchor{};
    if (!owner || !GetWindowRect(owner, &anchor)) {
        MONITORINFO monitor{ sizeof(monitor) };
        GetMonitorInfoW(fallback, &monitor);
        anchor = monitor.rcWork;
    }
    MONITORINFO monitor{ sizeof(monitor) };
    *has_work = GetMonitorInfoW(MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST), &monitor) != FALSE;
    *work = monitor.rcWork;
    return anchor;
}

RECT OwnedRect(HWND owner, HMONITOR fallback, int width, int height, bool clamp_to_work_area) {
    RECT work{};
    bool has_work = false;
    const RECT anchor = OwnedAnchor(owner, fallback, &work, &has_work);
    return placement::CenteredRect(anchor, clamp_to_work_area && has_work ? &work : nullptr, width, height);
}
} // namespace

void CenterOwnedWindow(HWND hwnd, HWND owner, int width, int height,
                       bool clamp_to_work_area) {
    const RECT rect = OwnedRect(owner, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                                width, height, clamp_to_work_area);
    SetWindowPos(hwnd, HWND_TOP, rect.left, rect.top, width, height, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

POINT OwnedWindowOrigin(HWND owner, int width, int height, bool clamp_to_work_area) {
    // Without an owner CenterOwnedWindow falls back to the monitor the window
    // is on, which for a window not created yet is the primary one.
    const POINT origin_point{ 0, 0 };
    const RECT rect = OwnedRect(owner, MonitorFromPoint(origin_point, MONITOR_DEFAULTTOPRIMARY),
                                width, height, clamp_to_work_area);
    return POINT{ rect.left, rect.top };
}

UINT CenterOwnedWindowDip(HWND hwnd, HWND owner, float width_dip, float height_dip,
                          bool clamp_to_work_area) {
    // The move can cross onto a monitor of another scale (WM_DPICHANGED runs
    // inside SetWindowPos and may resize the window). Settle on the DPI the
    // window ends up with and size it from DIP for exactly that DPI.
    return placement::SettleDipSize(pulse::compat::WindowDpi(hwnd), width_dip, height_dip,
        [&](int width, int height) { CenterOwnedWindow(hwnd, owner, width, height, clamp_to_work_area); },
        [&] {
            RECT placed{};
            GetWindowRect(hwnd, &placed);
            return placement::Placed{ pulse::compat::WindowDpi(hwnd),
                                      static_cast<int>(placed.right - placed.left),
                                      static_cast<int>(placed.bottom - placed.top) };
        });
}

void BeginSurface(Compositor& compositor, glass::Painter& painter,
                  Theme& theme, bool dark,
                  bool backdrop_enabled, float scale, DialogOpticalPlate optical_plate) {
    auto* dc = compositor.Dc();
    dc->BeginDraw();
    const auto policy = dialog_glass::Mode(compositor.Hwnd());
    const bool allowed = !surface_capture_path && GetPropW(compositor.Hwnd(), L"Pulse.DialogBackdropAllowed") != nullptr && policy != dialog_glass::Policy::Solid;
    // Independent dialogs can start with native acrylic and receive optical
    // pixels later. Their controls must keep one plate and ink polarity
    // across that handoff, rather than flashing from light to dark.
    const bool stable_optical_plate = allowed && policy == dialog_glass::Policy::Optical &&
        optical_plate == DialogOpticalPlate::Stable;
    dc->Clear(D2D1::ColorF(0, 0.0f));
    bool light_ink = dark;
    const auto area = D2D1::RectF(0, 0, static_cast<float>(compositor.Width()), static_cast<float>(compositor.Height()));
    if (!allowed && !surface_capture_path) dialog_glass::Reset(compositor.Hwnd());
    const bool own_corners = OwnCornersFor(compositor.Hwnd());
    const bool optical = allowed && dialog_glass::Draw(compositor, area, scale, dark, light_ink, nullptr, nullptr,
                                                       own_corners ? kCornerRadiusDip * scale : -1.0f);
    D2D1_COLOR_F optical_veil{};
    ID2D1Bitmap1* plate = !optical && !stable_optical_plate && allowed && own_corners
        ? DialogAcrylicPlate(compositor, dark, scale) : nullptr;
    const float width = static_cast<float>(compositor.Width());
    const float height = static_cast<float>(compositor.Height());
    const float inv_scale = 1.0f / (std::max)(0.1f, scale);
    if (optical && !stable_optical_plate) {
        dialog_glass::SampledGrid grid{};
        if (dialog_glass::CopySampledGrid(compositor.Hwnd(), grid) && grid.valid) {
            AdaptiveGlassInkField field;
            GlassOpticalModel opt_model{};
            opt_model.saturation = grid.saturation;
            opt_model.glass_tint = grid.glass_tint;
            opt_model.blur_passes = grid.frosted ? 2 : 1;
            opt_model.active = true;
            if (field.Update(grid.pixels, dialog_glass::SampledGrid::kSide, grid.sampled_rect,
                             grid.window_rect, opt_model, 1u, false, light_ink)) {
                const D2D1_SIZE_F win_dip{(std::max)(1.0f, width * inv_scale), (std::max)(1.0f, height * inv_scale)};
                const auto surf = field.ResolveSurface({0.0f, 0.0f, win_dip.width, win_dip.height}, win_dip, light_ink, 0.14f, 0.46f, 5.2f);
                light_ink = surf.light_ink;
                optical_veil = surf.veil_color;
            }
        }
        if (optical_veil.a <= 0.001f) {
            optical_veil = AdaptiveGlassInkField::MakeSurfaceVeilColor(light_ink, 0.16f);
        }
        theme = MakeTheme(light_ink, theme.accent);
        ApplyGlass(theme, light_ink);
        // The ordinary theme's focused-field token is opaque white/#1e1e1e.
        // A transparent native glyph layer must not sit over that second plate.
        theme.fill_input.a = 0.0f;
        theme.fill_input_hover.a = 0.08f;
        theme.fill_input_focus.a = 0.0f;
    }
    if (stable_optical_plate) {
        // Keep the selected theme's text on the same palette on the hidden
        // prepaint and visible frames. Glass remains visible under the plate.
        // 90% 的实底把底下的玻璃盖死了（传输窗、确认框读作一块灰板，板上的玻璃控件也只能
        // 取样到一片灰）。墨色仍按所选主题，不随背景翻转；底色留到能透出背景的程度，
        // 与其它对话框（Adaptive）同一种观感。
        optical_veil = theme.bg;
        // 还没拿到光学像素时（底下没有磨砂）仍用 90%，免得透出未磨砂的桌面。
        optical_veil.a = !optical ? 0.90f : dark ? 0.66f : 0.72f;
    }
    painter.BeginFrame(theme);
    painter.SetGlassMode(optical && !stable_optical_plate, optical_veil.a);
    D2D1_COLOR_F tint = theme.bg;
    // Acrylic carries its own frost, so the tint stays thin (效果图 ④); Mica
    // needs more to read as a dialog rather than the wallpaper.
    // Own corners have no DWM material behind them: without optical pixels or a
    // frosted plate the card base is opaque, never the bare desktop.
    const bool bare_card = own_corners && !optical && !plate && !stable_optical_plate;
    tint.a = surface_capture_path || !backdrop_enabled || !allowed || bare_card ? 1.0f
           : IsAcrylicBackdrop(compositor.Hwnd()) ? 0.42f
           : (dark ? 0.76f : 0.82f);
    if (stable_optical_plate) tint = optical_veil;
    const float inset = 0.5f;
    const float radius = kCornerRadiusDip * scale;
    // 不走自绘圆角时，窗口的形状是 DWM 给的（Windows 11 是 8 DIP、带抗锯齿的圆角）。
    // 此前这里仍按 24 DIP 画卡片和描边：24 与 8 之间那一角没有任何像素，没有系统背景
    // 材质时就是一块黑，描边又被 DWM 的弧线切掉，锯齿很重。现在卡片铺满整个窗口
    // （方角，交给 DWM 去圆），描边沿 DWM 的同一条弧线。
    const float dwm_radius_dip = WindowCornerRadiusDip(compositor.Hwnd());
    const float plate_radius_dip = own_corners ? kCornerRadiusDip : 0.01f;   // Menu 的 position <= 0 会取默认 14
    // The desktop, acrylic or owner frame is already frosted. Use one kit
    // overlay with the resolved veil, not a second scene over those pixels.
    // The same path paints the hidden first frame and the visible dialog.
    auto draw_plate = [&](float corner) {
        if (plate) dc->DrawBitmap(plate, area, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        const auto wash = optical ? optical_veil : tint;
        if (painter.Glass().Active() && allowed) {
            const bool composed = optical || plate || stable_optical_plate || (backdrop_enabled && !own_corners);
            if (!composed) painter.FillRoundedRect(area, 0, tint);
            if (painter.Glass().Widget(GlassWidget::Menu, area, {.selected = composed},
                                       plate ? GlassCard(dark) : wash, plate_radius_dip)) return;
        }
        if (!plate) painter.FillRoundedRect(area, optical ? corner : 0.0f, wash);
    };
    g_own_corner_frame = {};
    if (own_corners) {
        // Everything drawn this frame is clipped to the rounded card; the
        // edge goes on last so footer bands do not cover it.
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> shape;
        if (factory && SUCCEEDED(factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(0, 0, width, height), radius, radius), &shape))) {
            dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), shape.Get()), nullptr);
            g_own_corner_frame.layer = true;
        }
        g_own_corner_frame.edge = D2D1::RoundedRect(
            D2D1::RectF(inset, inset, width - inset, height - inset), radius - inset, radius - inset);
        g_own_corner_frame.color = theme.stroke_card;
        g_own_corner_frame.color.a = (std::max)(g_own_corner_frame.color.a, dark ? 0.16f : 0.14f);
        g_own_corner_frame.liquid = !surface_capture_path && allowed;
        g_own_corner_frame.dark = light_ink;
        g_own_corner_frame.scale = scale;
        draw_plate(0.0f);
        if (g_own_corner_frame.liquid) {
            // 顶部一层柔光：玻璃面板迎光的那一半更亮（画廊面板的高光）。
            const D2D1_GRADIENT_STOP stops[] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, light_ink ? 0.07f : 0.30f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> sheen;
            const float sheen_h = (std::min)(height * 0.5f, 120.0f * scale);
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &collection)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0, 0), D2D1::Point2F(0, sheen_h)), collection.Get(), &sheen)))
                dc->FillRectangle(D2D1::RectF(0, 0, width, sheen_h), sheen.Get());
        }
        return;
    }
    const float dwm_radius = dwm_radius_dip * scale;
    draw_plate(0.0f);
    // DWM rounds the window by 8 px and draws its own edge: ours follows the
    // same curve, or the two part at the corners.
    painter.StrokeRoundedRect(D2D1::RectF(inset, inset, width - inset, height - inset),
                              (std::max)(0.0f, dwm_radius - inset), theme.stroke_card);
}

void DrawOwnCornerEdge(ID2D1DeviceContext* dc, const D2D1_ROUNDED_RECT& edge, const D2D1_COLOR_F& color,
                       bool liquid, bool light_ink, float scale) {
    if (!dc) return;
    {
        // 边全部画在圆角卡片的抗锯齿蒙版里面（层还没弹出）：外轮廓只有蒙版这一条抗锯齿边。
        // 以前亮边以 0.5 px 为中心、宽 1.25 px（高 DPI 下 2.5 px），一半落在卡片外；最外那根
        // 0.5 px 的暗线又正好骑在弧线上，弧上每个像素只盖到零点几，于是沿弧出现一颗颗亮点 /
        // 暗点（截图里“锯齿”最重的就是这两根线）。现在每一根都整宽落在卡片里、与弧同心。
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
        const struct { D2D1_ROUNDED_RECT edge; D2D1_COLOR_F color; bool liquid, dark; float scale; } f{
            edge, color, liquid, light_ink, scale};
        const D2D1_RECT_F full = D2D1::RectF(f.edge.rect.left - 0.5f, f.edge.rect.top - 0.5f,
                                             f.edge.rect.right + 0.5f, f.edge.rect.bottom + 0.5f);
        const float full_r = f.edge.radiusX + 0.5f;
        // 一根宽 w、外缘离卡片边 at 的同心圆角线（中心在 at + w/2）。
        const auto band = [&](float at, float w) {
            const float c = at + w * 0.5f;
            return D2D1::RoundedRect(D2D1::RectF(full.left + c, full.top + c, full.right - c, full.bottom - c),
                                     (std::max)(0.0f, full_r - c), (std::max)(0.0f, full_r - c));
        };
        if (f.liquid) {
            // 液态玻璃的边：最外一根极淡的暗线（白边在浅色背景上也站得住），紧贴着一根上亮下暗的
            // 亮边，再往里几圈由外向内变淡的白光（玻璃的厚度）。
            const float px = (std::max)(1.0f, f.scale);
            const float hair = (std::max)(1.0f, std::round(0.5f * px));
            const float rim_w = 1.25f * px;
            for (int k = 0; k < 4; ++k) {
                const float in = hair + rim_w + 2.0f * px * static_cast<float>(k);
                const float a = (f.dark ? 0.050f : 0.15f) * (1.0f - 0.24f * static_cast<float>(k));
                if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, a), &brush)))
                    dc->DrawRoundedRectangle(band(in, 2.0f * px), brush.Get(), 2.0f * px);
                brush.Reset();
            }
            const D2D1_GRADIENT_STOP stops[] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, f.dark ? 0.42f : 0.98f)},
                {0.55f, D2D1::ColorF(1.0f, 1.0f, 1.0f, f.dark ? 0.16f : 0.62f)},
                {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, f.dark ? 0.24f : 0.80f)}};
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> rim;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &collection)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(full.left, full.top), D2D1::Point2F(full.left, full.bottom)),
                    collection.Get(), &rim)))
                dc->DrawRoundedRectangle(band(hair, rim_w), rim.Get(), rim_w);
            if (SUCCEEDED(dc->CreateSolidColorBrush(f.dark ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f)
                                                           : D2D1::ColorF(0.11f, 0.24f, 0.43f, 0.12f), &brush)))
                dc->DrawRoundedRectangle(band(0.0f, hair), brush.Get(), hair);
        } else if (SUCCEEDED(dc->CreateSolidColorBrush(f.color, &brush))) {
            dc->DrawRoundedRectangle(band(0.0f, 1.0f), brush.Get(), 1.0f);
        }
    }
}

void EndSurface(Compositor& compositor) {
    auto* dc = compositor.Dc();
    if (g_own_corner_frame.layer) {
        const auto& f = g_own_corner_frame;
        DrawOwnCornerEdge(dc, f.edge, f.color, f.liquid, f.dark, f.scale);
        dc->PopLayer();
    }
    g_own_corner_frame = {};
    const HRESULT hr = dc->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
        compositor.NotifyDeviceLost(hr);
        return;
    }
    if (dialog_glass::capture_for_test) dialog_glass::capture_for_test(compositor);
    if (surface_capture_path) surface_capture_saved = compositor.SaveSnapshot(surface_capture_path);
    else compositor.Present();
}

} // namespace pulse::ui
