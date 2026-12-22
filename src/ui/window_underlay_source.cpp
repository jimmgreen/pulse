#include "window_underlay_source.h"
#include "window_wallpaper_capture.h"
#include "../common/desktop_video_glass_ipc.h"
#include "../common/json_utils.h"
#include "../common/os_version.h"
#include <d2d1_1.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::ui {

namespace detail {
// Thread-safe wakeup sink: when configured via SetWakeEvent(), duplicates the event handle so
// async WGC/video/wallpaper threadpool callbacks can safely call SetEvent() even if the caller
// resets or closes its handle concurrently; otherwise falls back to PostMessageW(owner, msg).
struct UnderlayWakeTarget {
    struct Handle {
        HANDLE h = nullptr;
        explicit Handle(HANDLE dup) noexcept : h(dup) {}
        ~Handle() { if (h) CloseHandle(h); }
    };
    std::mutex mtx;
    std::shared_ptr<Handle> handle;
    std::atomic<bool> has_event{false};

    void Set(HANDLE raw) noexcept {
        std::shared_ptr<Handle> next;
        if (raw && raw != INVALID_HANDLE_VALUE) {
            HANDLE dup = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), raw, GetCurrentProcess(), &dup,
                                0, FALSE, DUPLICATE_SAME_ACCESS) && dup) {
                try { next = std::make_shared<Handle>(dup); }
                catch (...) { CloseHandle(dup); }
            }
        }
        std::lock_guard lk(mtx);
        handle = std::move(next);
        has_event.store(handle != nullptr, std::memory_order_release);
    }

    bool HasEvent() const noexcept { return has_event.load(std::memory_order_acquire); }

    bool Signal(HWND owner, UINT msg) noexcept {
        if (has_event.load(std::memory_order_acquire)) {
            std::shared_ptr<Handle> h;
            { std::lock_guard lk(mtx); h = handle; }
            if (h && h->h) return SetEvent(h->h) != FALSE;
        }
        return owner && msg && PostMessageW(owner, msg, 0, 0) != FALSE;
    }
};
} // namespace detail

namespace {
namespace wc = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

constexpr size_t kMaxUnderlayWindows = 4;
constexpr UINT kMaxCompositeEdge = 4096;
constexpr LONG kCropMarginPx = 256, kVideoCropMarginPx = 64, kDirtyHaloPadPx = 64, kRoundedCornerInsetPx = 8;
constexpr ULONGLONG kDragScanIntervalMs = 200u, kIdleScanIntervalMs = 500u;

inline LONG RectW(const RECT& r) noexcept { return r.right - r.left; }
inline LONG RectH(const RECT& r) noexcept { return r.bottom - r.top; }
inline bool RectValid(const RECT& r) noexcept { return r.right > r.left && r.bottom > r.top; }
inline bool RectContains(const RECT& o, const RECT& i) noexcept {
    return o.left <= i.left && o.top <= i.top && o.right >= i.right && o.bottom >= i.bottom;
}

int64_t QpcNowUs() noexcept {
    static const int64_t kFreq = []() noexcept { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart > 0 ? f.QuadPart : 1000000LL; }();
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    return (now.QuadPart / kFreq) * 1000000LL + ((now.QuadPart % kFreq) * 1000000LL) / kFreq;
}

inline void CloseFrame(wc::Direct3D11CaptureFrame& f) noexcept {
    if (f) { try { f.Close(); } catch (...) {} f = nullptr; }
}

wc::Direct3D11CaptureFrame DrainLatestFrame(const wc::Direct3D11CaptureFramePool& pool, bool* multi = nullptr) {
    wc::Direct3D11CaptureFrame latest{nullptr};
    while (auto next = pool.TryGetNextFrame()) {
        if (latest) { if (multi) *multi = true; CloseFrame(latest); }
        latest = std::move(next);
    }
    return latest;
}

bool HasWinRtProp(const wchar_t* type_name, const wchar_t* prop_name) noexcept {
    try { return winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(type_name, prop_name); }
    catch (...) { return false; }
}

D2D1_BITMAP_PROPERTIES1 BgraProps(D2D1_BITMAP_OPTIONS opts, D2D1_ALPHA_MODE alpha) noexcept {
    return D2D1::BitmapProperties1(opts, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha), 96.f, 96.f);
}

void CopySubbox(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, ID3D11Texture2D* src, UINT x, UINT y, UINT w, UINT h) noexcept {
    const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
    ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
}

FILETIME MakeRelativeDueTime(int64_t delay_100ns) noexcept {
    const int64_t due = -delay_100ns;
    return {static_cast<DWORD>(due & 0xFFFFFFFFULL), static_cast<DWORD>((static_cast<uint64_t>(due) >> 32) & 0xFFFFFFFFULL)};
}

void CloseThreadpoolTimerSync(std::mutex& mtx, PTP_TIMER& timer) noexcept {
    PTP_TIMER t = nullptr;
    { std::lock_guard lk(mtx); t = std::exchange(timer, nullptr); }
    if (!t) return;
    SetThreadpoolTimer(t, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(t, TRUE);
    CloseThreadpoolTimer(t);
}

bool CreateBgraGpuSurface(ID3D11Device* gpu, ID2D1DeviceContext* dc, UINT w, UINT h, D2D1_ALPHA_MODE alpha,
                          ComPtr<ID3D11Texture2D>& out_tex, ComPtr<ID2D1Bitmap1>& out_bmp) noexcept {
    out_tex.Reset(); out_bmp.Reset();
    if (!gpu || !dc || !w || !h) return false;
    D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<IDXGISurface> surf;
    const auto bp = BgraProps(D2D1_BITMAP_OPTIONS_NONE, alpha);
    if (FAILED(gpu->CreateTexture2D(&td, nullptr, &out_tex)) || FAILED(out_tex.As(&surf)) ||
        FAILED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &out_bmp)) || !out_bmp) {
        out_tex.Reset(); out_bmp.Reset();
        return false;
    }
    return true;
}

bool ResolveOwnerScreenRect(HWND owner, const RECT* override_rect, RECT& out) noexcept {
    out = {};
    if (!owner || !IsWindowVisible(owner) || IsIconic(owner) || GetAncestor(owner, GA_ROOT) != owner) return false;
    if (override_rect) {
        if (!RectValid(*override_rect)) return false;
        out = *override_rect;
        return true;
    }
    RECT rc{}; POINT org{};
    if (!GetClientRect(owner, &rc) || IsRectEmpty(&rc) || !ClientToScreen(owner, &org)) return false;
    OffsetRect(&rc, org.x, org.y);
    return RectValid(rc) ? (out = rc, true) : false;
}

HMONITOR ResolveMonitor(HWND owner, const RECT& owner_screen) noexcept {
    if (RectValid(owner_screen)) {
        if (HMONITOR m = MonitorFromRect(&owner_screen, MONITOR_DEFAULTTONEAREST)) return m;
    }
    return owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) : nullptr;
}

RECT InflateClamped(const RECT& rc, LONG m, const RECT& b) noexcept {
    const LONG l = std::max(b.left, rc.left - m), t = std::max(b.top, rc.top - m);
    return {l, t, std::max(l, std::min(b.right, rc.right + m)), std::max(t, std::min(b.bottom, rc.bottom + m))};
}

void ClampAxis(LONG& lo, LONG& hi, LONG owner_lo, LONG b_lo, LONG b_hi) noexcept {
    if (hi - lo > static_cast<LONG>(kMaxCompositeEdge)) {
        lo = std::clamp(owner_lo, b_lo, b_hi);
        hi = std::min(b_hi, lo + static_cast<LONG>(kMaxCompositeEdge));
    }
}

struct UnderlayTarget {
    HWND hwnd{}; DWORD pid{}; RECT frame{};
    bool opaque_full{}, translucent_layered{};
    detail::WallpaperWindow wallpaper{};
    bool SameId(const UnderlayTarget& o) const noexcept {
        return hwnd == o.hwnd && pid == o.pid && wallpaper.hwnd == o.wallpaper.hwnd && wallpaper.pid == o.wallpaper.pid;
    }
    bool SameBounds(const UnderlayTarget& o) const noexcept {
        return SameId(o) && EqualRect(&frame, &o.frame) && EqualRect(&wallpaper.bounds, &o.wallpaper.bounds);
    }
};

struct TargetList {
    std::array<UnderlayTarget, kMaxUnderlayWindows> items{}; size_t count = 0;
    bool HasWallpaperHost() const noexcept { return count && items[0].wallpaper.hwnd; }
    void Push(const UnderlayTarget& t) noexcept { if (count < kMaxUnderlayWindows) items[count++] = t; }
    bool SameBoundsAs(const TargetList& o) const noexcept {
        return count == o.count && std::equal(items.begin(), items.begin() + static_cast<ptrdiff_t>(count),
            o.items.begin(), [](const auto& a, const auto& b) noexcept { return a.SameBounds(b); });
    }
};

// Stack-allocated uncovered sub-rectangle tracker (0 heap allocs per Z-order scan).
struct RectRemainder {
    static constexpr size_t kCap = 32;
    std::array<RECT, kCap> rects{}; size_t count = 0;
    explicit RectRemainder(const RECT& r) noexcept { if (RectValid(r)) rects[count++] = r; }
    bool Empty() const noexcept { return count == 0; }
    bool Intersects(const RECT& r) const noexcept {
        for (size_t i = 0; i < count; ++i) if (RECT x{}; IntersectRect(&x, &rects[i], &r)) return true;
        return false;
    }
    void SubtractRect(const RECT& cut) noexcept {
        if (!count || !RectValid(cut)) return;
        std::array<RECT, kCap> next{}; size_t n = 0; bool overflow = false;
        auto push = [&](const RECT& r) noexcept { if (n < 24) next[n++] = r; else overflow = true; };
        for (size_t i = 0; i < count; ++i) {
            const RECT& c = rects[i]; RECT x{};
            if (!IntersectRect(&x, &c, &cut)) { push(c); continue; }
            if (x.top > c.top) push({c.left, c.top, c.right, x.top});
            if (x.bottom < c.bottom) push({c.left, x.bottom, c.right, c.bottom});
            if (x.left > c.left) push({c.left, x.top, x.left, x.bottom});
            if (x.right < c.right) push({x.right, x.top, c.right, x.bottom});
        }
        if (overflow) {
            RECT bb = next[0];
            auto grow = [&](const RECT& r) noexcept {
                bb = {std::min(bb.left, r.left), std::min(bb.top, r.top), std::max(bb.right, r.right), std::max(bb.bottom, r.bottom)};
            };
            for (size_t i = 1; i < n; ++i) grow(next[i]);
            for (size_t i = 0; i < count; ++i) grow(rects[i]);
            rects[0] = bb; count = 1;
        } else { rects = next; count = n; }
    }
    void SubtractOpaqueWindow(const RECT& f) noexcept {
        if (RectH(f) > kRoundedCornerInsetPx * 2) SubtractRect({f.left, f.top + kRoundedCornerInsetPx, f.right, f.bottom - kRoundedCornerInsetPx});
        if (RectW(f) > kRoundedCornerInsetPx * 2) SubtractRect({f.left + kRoundedCornerInsetPx, f.top, f.right - kRoundedCornerInsetPx, f.bottom});
    }
};

bool IsDesktopSurfaceVisible() noexcept;
bool HasTestUnderlayOverride() noexcept;

detail::WallpaperWindow FindLiveWallpaperChild(HWND host, DWORD explorer_pid, const RectRemainder& rem, int depth = 0) noexcept {
    unsigned guard = 0;
    for (HWND c = GetWindow(host, GW_CHILD); c && ++guard < 64; c = GetWindow(c, GW_HWNDNEXT)) {
        if (!IsWindowVisible(c) || IsIconic(c)) continue;
        wchar_t cls[64]{}; DWORD cloak = 0, cpid = 0; RECT cr{};
        if (!GetClassNameW(c, cls, static_cast<int>(std::size(cls))) || !wcscmp(cls, L"SHELLDLL_DefView") ||
            !wcscmp(cls, L"PulseDesktopSurfaceWindow") || !wcscmp(cls, L"PulseDesktopSecondaryVideoLayer")) continue;
        if (SUCCEEDED(DwmGetWindowAttribute(c, DWMWA_CLOAKED, &cloak, sizeof(cloak))) && cloak) continue;
        if (!wcscmp(cls, L"WorkerW")) {
            if (depth == 0) {
                const auto child = FindLiveWallpaperChild(c, explorer_pid, rem, depth + 1);
                if (child.hwnd) return child;
            }
            continue;
        }
        GetWindowThreadProcessId(c, &cpid);
        if (!cpid || cpid == explorer_pid || cpid == GetCurrentProcessId() ||
            !GetWindowRect(c, &cr) || !rem.Intersects(cr)) continue;
        // A small desktop widget must not start a desktop-sized capture. Compare against
        // one display, not the virtual desktop, for per-monitor video renderers.
        MONITORINFO mi{sizeof(mi)};
        RECT area{};
        if (!GetMonitorInfoW(MonitorFromRect(&cr, MONITOR_DEFAULTTONULL), &mi) ||
            !IntersectRect(&area, &cr, &mi.rcMonitor) ||
            int64_t(RectW(area)) * RectH(area) * 2 < int64_t(RectW(mi.rcMonitor)) * RectH(mi.rcMonitor)) continue;
        DWORD affinity = WDA_NONE;
        if (!GetWindowDisplayAffinity(c, &affinity) || affinity == WDA_NONE) return {c, cpid, cr};
    }
    return {};
}

bool CollectUnderlayTargets(HWND owner, bool allow_wgc, const RECT* override_owner_screen, RECT& owner_screen,
                            TargetList& out, bool& all_opaque, bool& uncapturable, bool& occluded_above,
                            UnderlaySelfPolicy self_policy = UnderlaySelfPolicy::Block) noexcept {
    out.count = 0; all_opaque = uncapturable = occluded_above = false;
    if (!ResolveOwnerScreenRect(owner, override_owner_screen, owner_screen)) return false;

    const DWORD self_pid = GetCurrentProcessId();
    const HWND shell = GetShellWindow(), desk = GetDesktopWindow();
    RectRemainder above_rem(owner_screen), below_rem(owner_screen);
    bool below = false;
    unsigned guard = 0;
    for (HWND win = GetTopWindow(nullptr); win && ++guard < 2048; win = GetWindow(win, GW_HWNDNEXT)) {
        if (win == owner) {
            below = true;
            occluded_above = above_rem.Empty();
            if (!allow_wgc) break;
            continue;
        }
        if ((!below && win == shell) || win == desk || !IsWindowVisible(win) || IsIconic(win)) continue;
        RECT rough{}, hit{}, frame{};
        if (!GetWindowRect(win, &rough) || !IntersectRect(&hit, &rough, &owner_screen)) continue;

        const LONG_PTR style = GetWindowLongPtrW(win, GWL_STYLE), ex = GetWindowLongPtrW(win, GWL_EXSTYLE);
        if ((style & WS_CHILD) || (!below && (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)))) continue;

        bool translucent = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0;
        if (ex & WS_EX_LAYERED) {
            DWORD fl{}; BYTE op = 255; COLORREF key{};
            if (GetLayeredWindowAttributes(win, &key, &op, &fl)) {
                if ((fl & LWA_ALPHA) && op < 16) continue;
                if (((fl & LWA_ALPHA) && op < 255) || (fl & LWA_COLORKEY)) translucent = true;
            } else translucent = true;
        }
        DWORD cloak = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(win, DWMWA_CLOAKED, &cloak, sizeof(cloak))) && cloak) continue;
        if (FAILED(DwmGetWindowAttribute(win, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || !RectValid(frame)) frame = rough;
        if (!RectValid(frame) || !IntersectRect(&hit, &frame, &owner_screen)) continue;

        if (!below) {
            RECT rgn{};
            if (!translucent && (GetWindowRgnBox(win, &rgn) == ERROR) && !above_rem.Empty()) above_rem.SubtractOpaqueWindow(frame);
            continue;
        }
        if (!below_rem.Intersects(frame)) continue;

        wchar_t cls[128]{}; DWORD pid = 0;
        if (!GetClassNameW(win, cls, static_cast<int>(std::size(cls)))) continue;
        GetWindowThreadProcessId(win, &pid);

        if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) {
            // The renderer is a child, but WGC needs its top-level host. On newer
            // desktops the host can be GetShellWindow() itself (Progman -> WorkerW).
            DWORD shell_pid = 0, affinity = WDA_NONE;
            if (self_policy != UnderlaySelfPolicy::Block || !shell ||
                !GetWindowThreadProcessId(shell, &shell_pid) || !pid || pid != shell_pid ||
                pid == self_pid || HasTestUnderlayOverride() ||
                (GetWindowDisplayAffinity(win, &affinity) && affinity != WDA_NONE)) continue;
            const auto child = FindLiveWallpaperChild(win, pid, below_rem);
            if (!child.hwnd) continue;
            const bool covers_all = RectContains(frame, owner_screen) && RectContains(child.bounds, owner_screen);
            out.Push({win, pid, frame, covers_all, false, child});
            // Keep the Pulse Desktop shared texture eligible when its surface is present.
            all_opaque = covers_all && !IsDesktopSurfaceVisible();
            break;
        }
        if (!wcscmp(cls, L"ApplicationFrameInputSinkWindow") ||
            !wcscmp(cls, L"PulseDesktopSurfaceWindow") || !wcscmp(cls, L"PulseDesktopSecondaryVideoLayer")) continue;
        const bool shell_chrome = !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd") ||
                                  !wcscmp(cls, L"NotifyIconOverflowWindow") || !wcscmp(cls, L"Windows.UI.Core.CoreWindow") ||
                                  !wcscmp(cls, L"Xaml_WindowedPopupClass");
        if (shell_chrome) {
            if (self_policy != UnderlaySelfPolicy::Block) continue;
            uncapturable = true; break;
        }
        if (pid == self_pid && !(ex & WS_EX_TRANSPARENT)) {
            if (self_policy == UnderlaySelfPolicy::IgnoreSelfPid) continue;
            if (self_policy == UnderlaySelfPolicy::CaptureOtherSelfWindows) {
                if (GetWindow(win, GW_OWNER) == owner) continue;
            } else {
                uncapturable = true; break;
            }
        }
        if (!pid || (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW))) continue;

        DWORD aff = WDA_NONE;
        if (GetWindowDisplayAffinity(win, &aff) && aff != WDA_NONE) {
            if (self_policy == UnderlaySelfPolicy::CaptureOtherSelfWindows) continue;
            uncapturable = true; break;
        }

        RECT rgn{};
        const bool opaque = !translucent && (GetWindowRgnBox(win, &rgn) == ERROR);
        const bool covers_all = opaque && RectContains(frame, owner_screen);
        out.Push({win, pid, frame, covers_all, translucent});
        if (opaque) { if (covers_all) below_rem.count = 0; else below_rem.SubtractOpaqueWindow(frame); }
        if (below_rem.Empty()) { all_opaque = true; break; }
        if (out.count >= kMaxUnderlayWindows) break;
    }
    std::reverse(out.items.begin(), out.items.begin() + static_cast<ptrdiff_t>(out.count));
    return true;
}

std::wstring ParseVideoWallpaperPoster(std::string_view utf8, bool& parsed_ok) {
    parsed_ok = false;
    if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF &&
        static_cast<unsigned char>(utf8[1]) == 0xBB && static_cast<unsigned char>(utf8[2]) == 0xBF)
        utf8.remove_prefix(3);
    const int n = utf8.empty() ? 0 : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), w.data(), n);
    if (!pulse::json::ConfigSyntax(w, false).Object()) return {};
    parsed_ok = true;
    const std::wstring vw = pulse::json::ExtractObject(w, L"video_wallpaper");
    if (vw.empty() || !pulse::json::ExtractBool(vw, L"active", false)) return {};
    return pulse::json::ExtractString(vw, L"poster_path");
}

bool IsDesktopSurfaceVisible() noexcept {
    HWND surf = FindWindowW(L"PulseDesktopSurfaceWindow", nullptr);
    return surf && IsWindowVisible(surf);
}

bool HasTestUnderlayOverride() noexcept {
#ifdef PULSE_WITH_SELFTEST
    wchar_t buf[8]{};
    return GetEnvironmentVariableW(L"PULSE_TEST_UNDERLAY_IMAGE", buf, static_cast<DWORD>(std::size(buf))) > 0;
#else
    return false;
#endif
}

std::wstring VideoGlassMetaName() noexcept {
#ifdef PULSE_WITH_SELFTEST
    wchar_t buf[256]{};
    if (const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_VIDEO_GLASS_META", buf, static_cast<DWORD>(std::size(buf)));
        n > 0 && n < std::size(buf)) return std::wstring(buf, n);
#endif
    return pulse::ipc::kDesktopVideoGlassMetaName;
}

std::wstring VideoGlassTexPrefix() noexcept {
#ifdef PULSE_WITH_SELFTEST
    wchar_t buf[256]{};
    if (const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_VIDEO_GLASS_TEX_PREFIX", buf, static_cast<DWORD>(std::size(buf)));
        n > 0 && n < std::size(buf)) return std::wstring(buf, n);
#endif
    return pulse::ipc::kDesktopVideoGlassTexPrefix;
}

bool QueryDeviceAdapterLuid(ID3D11Device* gpu, LUID& out) noexcept {
    out = {};
    if (!gpu) return false;
    ComPtr<IDXGIDevice> dxgi; ComPtr<IDXGIAdapter> adapter; DXGI_ADAPTER_DESC desc{};
    if (FAILED(gpu->QueryInterface(IID_PPV_ARGS(&dxgi))) || !dxgi ||
        FAILED(dxgi->GetAdapter(&adapter)) || !adapter || FAILED(adapter->GetDesc(&desc))) return false;
    out = desc.AdapterLuid;
    return true;
}

std::wstring QueryVideoWallpaperPosterPath() noexcept {
    try {
        if (!IsDesktopSurfaceVisible()) return {};
        wchar_t appdata[MAX_PATH * 2]{};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", appdata, static_cast<DWORD>(std::size(appdata)));
        if (!n || n >= std::size(appdata)) return {};
        std::wstring jp(appdata, n);
        if (!jp.empty() && jp.back() != L'\\' && jp.back() != L'/') jp.push_back(L'\\');
        jp += L"Pulse\\desktop_layout_state.json";

        WIN32_FILE_ATTRIBUTE_DATA st{};
        if (!GetFileAttributesExW(jp.c_str(), GetFileExInfoStandard, &st)) return {};
        const uint64_t mtime = (uint64_t(st.ftLastWriteTime.dwHighDateTime) << 32) | st.ftLastWriteTime.dwLowDateTime;
        const uint64_t fsize = (uint64_t(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
        if (!fsize || fsize > 8u * 1024u * 1024u) return {};

        static struct { std::mutex mtx; std::wstring path, poster; uint64_t mtime = 0, size = 0; bool valid = false; } cache;
        std::wstring poster; bool hit = false;
        {
            std::lock_guard lk(cache.mtx);
            if (cache.valid && cache.mtime == mtime && cache.size == fsize && cache.path == jp) { poster = cache.poster; hit = true; }
        }
        if (!hit) {
            HANDLE fh = CreateFileW(jp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh == INVALID_HANDLE_VALUE) return {};
            std::string raw(static_cast<size_t>(fsize), '\0');
            size_t total = 0;
            while (total < raw.size()) {
                DWORD rd = 0;
                if (!ReadFile(fh, raw.data() + total, static_cast<DWORD>(std::min<size_t>(raw.size() - total, 1u << 20)), &rd, nullptr) || !rd) break;
                total += rd;
            }
            CloseHandle(fh);
            if (total != raw.size()) return {};
            bool parsed_ok = false;
            poster = ParseVideoWallpaperPoster(raw, parsed_ok);
            if (parsed_ok) {
                std::lock_guard lk(cache.mtx);
                cache.path = std::move(jp); cache.mtime = mtime; cache.size = fsize; cache.poster = poster; cache.valid = true;
            }
        }
        if (!poster.empty()) {
            const DWORD attr = GetFileAttributesW(poster.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) return poster;
        }
    } catch (...) {}
    return {};
}

struct WallpaperKey {
    std::wstring path; uint64_t mtime = 0, size = 0; bool test_override = false;
    bool operator==(const WallpaperKey&) const = default;
};

WallpaperKey QueryWallpaperKey() noexcept {
    WallpaperKey k{};
#ifdef PULSE_WITH_SELFTEST
    wchar_t buf[MAX_PATH * 2]{};
    if (const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_UNDERLAY_IMAGE", buf, static_cast<DWORD>(std::size(buf)));
        n > 0 && n < std::size(buf)) { k.path.assign(buf, n); k.test_override = true; }
#endif
    if (k.path.empty()) k.path = ResolveDesktopWallpaperPath();
    if (WIN32_FILE_ATTRIBUTE_DATA st{}; !k.path.empty() && GetFileAttributesExW(k.path.c_str(), GetFileExInfoStandard, &st)) {
        k.mtime = (uint64_t(st.ftLastWriteTime.dwHighDateTime) << 32) | st.ftLastWriteTime.dwLowDateTime;
        k.size = (uint64_t(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
    }
    return k;
}

bool DecodeWallpaperPixels(const std::wstring& path, UINT mon_w, UINT mon_h,
                           std::vector<uint8_t>& out_px, UINT& out_w, UINT& out_h) noexcept {
    out_px.clear(); out_w = out_h = 0;
    if (path.empty()) return false;
    ComPtr<IWICImagingFactory> wic; ComPtr<IWICBitmapDecoder> dec; ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(dec->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
    const UINT cw = std::clamp<UINT>(mon_w ? mon_w : 3840u, 640u, 3840u), ch = std::clamp<UINT>(mon_h ? mon_h : 2160u, 480u, 3840u);
    const double sc = std::min({1.0, std::max(double(cw) / w, double(ch) / h), std::min(3840.0 / w, 3840.0 / h)});
    ComPtr<IWICBitmapSource> src = frame;
    if (sc < 0.999) {
        const UINT nw = std::max(1u, static_cast<UINT>(std::lround(w * sc))), nh = std::max(1u, static_cast<UINT>(std::lround(h * sc)));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && SUCCEEDED(scaler->Initialize(src.Get(), nw, nh, WICBitmapInterpolationModeLinear))) {
            src = scaler; w = nw; h = nh;
        }
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    std::vector<uint8_t> px(size_t(w) * h * 4u);
    if (FAILED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(px.size()), px.data()))) return false;
    out_px = std::move(px); out_w = w; out_h = h;
    return true;
}

struct AsyncWallpaperJob {
    WallpaperKey key; UINT mon_w = 3840, mon_h = 2160; HWND owner{}; UINT msg{};
    std::shared_ptr<detail::UnderlayWakeTarget> wake;
    std::atomic<bool> cancelled{false}, ready{false}, failed{false};
    std::mutex mtx; std::vector<uint8_t> pixels; UINT width = 0, height = 0;
};

VOID CALLBACK WallpaperDecodeCallback(PTP_CALLBACK_INSTANCE, PVOID ctx) noexcept {
    std::unique_ptr<std::shared_ptr<AsyncWallpaperJob>> holder(static_cast<std::shared_ptr<AsyncWallpaperJob>*>(ctx));
    if (!holder || !*holder || (*holder)->cancelled.load(std::memory_order_acquire)) return;
    auto& job = **holder;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<uint8_t> px; UINT w = 0, h = 0;
    const bool ok = DecodeWallpaperPixels(job.key.path, job.mon_w, job.mon_h, px, w, h);
    if (!job.cancelled.load(std::memory_order_acquire)) {
        if (ok && !px.empty()) {
            { std::lock_guard lk(job.mtx); job.pixels = std::move(px); job.width = w; job.height = h; }
            job.ready.store(true, std::memory_order_release);
        } else job.failed.store(true, std::memory_order_release);
        if (job.wake) job.wake->Signal(job.owner, job.msg);
        else if (job.owner && job.msg) PostMessageW(job.owner, job.msg, 0, 0);
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

bool ComputeWallpaperRect(HWND owner, const RECT& owner_screen, ID2D1Bitmap1* bmp, uint32_t fill_mode, RECT& out) noexcept {
    MONITORINFO mi{sizeof(mi)};
    if (!bmp || !GetMonitorInfoW(ResolveMonitor(owner, owner_screen), &mi)) return false;
    const auto sz = bmp->GetPixelSize();
    return detail::ComputeFittedRect(mi.rcMonitor, sz.width, sz.height, fill_mode, out);
}

bool DirtyRegionsMissWatch(const wc::Direct3D11CaptureFrame& frame, const winrt::Windows::Graphics::SizeInt32& csz,
                           const RECT& tf, const RECT& watch) noexcept {
    if constexpr (requires(const wc::Direct3D11CaptureFrame& f) { f.DirtyRegions(); }) {
        try {
            static const bool kDirty = HasWinRtProp(L"Windows.Graphics.Capture.Direct3D11CaptureFrame", L"DirtyRegions");
            if (!kDirty) return false;
            const auto dirty = frame.DirtyRegions();
            if (dirty.Size() == 0) return false;
            const float sx = static_cast<float>(csz.Width) / static_cast<float>(std::max<LONG>(1, RectW(tf)));
            const float sy = static_cast<float>(csz.Height) / static_cast<float>(std::max<LONG>(1, RectH(tf)));
            const RECT wloc{static_cast<LONG>(std::floor((watch.left - tf.left) * sx)), static_cast<LONG>(std::floor((watch.top - tf.top) * sy)),
                            static_cast<LONG>(std::ceil((watch.right - tf.left) * sx)), static_cast<LONG>(std::ceil((watch.bottom - tf.top) * sy))};
            for (const auto& d : dirty) {
                const RECT rc{d.X, d.Y, d.X + d.Width, d.Y + d.Height};
                if (RECT x{}; IntersectRect(&x, &rc, &wloc)) return false;
            }
            return true;
        } catch (...) {}
    }
    return false;
}

struct Signal;
VOID CALLBACK DeferredTimerCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept;

struct Signal {
    HWND owner{}; UINT msg{};
    std::shared_ptr<detail::UnderlayWakeTarget> wake;
    std::atomic<bool> alive{true}, closed{false};
    detail::UnderlayPacingGate gate{};
    std::mutex frame_mtx, timer_mtx;
    wc::Direct3D11CaptureFrame latest_frame{nullptr};
    bool has_delivered = false, force_full_dirty = true;
    int32_t last_w = 0, last_h = 0;
    RECT target_frame_px{}, watch_rect_screen{};
    PTP_TIMER deferred_timer = nullptr;

    ~Signal() { ShutdownTimer(); ClearLatestFrame(); }
    void ClearLatestFrame() noexcept {
        wc::Direct3D11CaptureFrame old{nullptr};
        { std::lock_guard lk(frame_mtx); old = std::move(latest_frame); }
        CloseFrame(old);
    }
    bool HasPendingFrame() noexcept { std::lock_guard lk(frame_mtx); return latest_frame != nullptr; }
    wc::Direct3D11CaptureFrame TakeLatestFrame() noexcept {
        std::lock_guard lk(frame_mtx);
        auto out = std::move(latest_frame);
        if (out) gate.deferred_frame.store(false, std::memory_order_release);
        return out;
    }
    void UpdateWatchGeometry(const RECT& tf, const RECT& owner_screen, bool mark_dirty) noexcept {
        std::lock_guard lk(frame_mtx);
        const RECT next{owner_screen.left - kDirtyHaloPadPx, owner_screen.top - kDirtyHaloPadPx,
                        owner_screen.right + kDirtyHaloPadPx, owner_screen.bottom + kDirtyHaloPadPx};
        if (mark_dirty || !EqualRect(&target_frame_px, &tf) || !EqualRect(&watch_rect_screen, &next)) force_full_dirty = true;
        target_frame_px = tf; watch_rect_screen = next;
    }
    void ShutdownTimer() noexcept { CloseThreadpoolTimerSync(timer_mtx, deferred_timer); }
    void ArmDeferredTimer(int64_t delay_us) noexcept {
        if (!alive.load(std::memory_order_acquire)) return;
        std::lock_guard lk(timer_mtx);
        if (!alive.load(std::memory_order_acquire)) return;
        if (!deferred_timer) deferred_timer = CreateThreadpoolTimer(DeferredTimerCallback, this, nullptr);
        if (!deferred_timer) return;
        FILETIME ft = MakeRelativeDueTime(std::clamp<int64_t>(delay_us, 100LL, 1000000LL) * 10LL);
        SetThreadpoolTimer(deferred_timer, &ft, 0, 1);
    }
    void Dispatch(const detail::UnderlayPacingGate::ArriveResult& res) noexcept {
        if (!alive.load(std::memory_order_acquire)) return;
        if (res.action == detail::UnderlayPacingGate::ArriveAction::PostNow) {
            const bool ok = wake ? wake->Signal(owner, msg) : (owner && msg && PostMessageW(owner, msg, 0, 0) != FALSE);
            if (!ok) gate.OnPostFailed();
        } else if (res.action == detail::UnderlayPacingGate::ArriveAction::DeferTimer) ArmDeferredTimer(res.defer_delay_us);
    }
    void Notify(bool force) noexcept { if (alive.load(std::memory_order_acquire)) Dispatch(gate.OnFrameArrived(QpcNowUs(), force)); }
};

VOID CALLBACK DeferredTimerCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept {
    if (auto* s = static_cast<Signal*>(ctx); s && s->alive.load(std::memory_order_acquire)) s->Dispatch(s->gate.OnDeferredTimer(QpcNowUs()));
}

struct WgcSession {
    ComPtr<ID3D11Device> gpu; std::shared_ptr<Signal> signal;
    wc::GraphicsCaptureItem item{nullptr}; wc::Direct3D11CaptureFramePool pool{nullptr}; wc::GraphicsCaptureSession session{nullptr};
    winrt::event_token arrived{}, closed{}; int32_t pool_w = 0, pool_h = 0;

    void Close() noexcept {
        try { if (pool && arrived.value) pool.FrameArrived(arrived); } catch (...) {}
        try { if (item && closed.value) item.Closed(closed); } catch (...) {}
        if (signal) { signal->ShutdownTimer(); signal->ClearLatestFrame(); }
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
        session = nullptr; pool = nullptr; item = nullptr; signal.reset(); gpu.Reset();
    }
};

VOID CALLBACK WgcCleanupCallback(PTP_CALLBACK_INSTANCE, PVOID ctx) noexcept {
    std::unique_ptr<WgcSession> s(static_cast<WgcSession*>(ctx));
    if (!s) return;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    s->Close(); s.reset();
    if (SUCCEEDED(co)) CoUninitialize();
}

// Only a shell host that returned E_INVALIDARG qualifies. Reuse the result
// briefly on restore without keeping a worker, window reference or frame alive.
class RecentWallpaperFallback {
public:
    void Remember(const UnderlayTarget& target) noexcept {
        std::lock_guard lock(mutex_);
        target_ = target;
        retry_at_ = GetTickCount64() + 15000u;
    }

    bool Matches(const UnderlayTarget& target) noexcept {
        std::lock_guard lock(mutex_);
        return target_.SameId(target) && GetTickCount64() < retry_at_;
    }

private:
    std::mutex mutex_;
    UnderlayTarget target_{};
    ULONGLONG retry_at_{};
};
RecentWallpaperFallback recent_wallpaper_fallback;

HRESULT OpenCaptureItem(HWND hwnd, wc::GraphicsCaptureItem& item) {
    auto factory = winrt::get_activation_factory<wc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    return factory->CreateForWindow(hwnd, winrt::guid_of<wc::GraphicsCaptureItem>(), winrt::put_abi(item));
}

// Probing a shell host can block for hundreds of milliseconds. Keep the first
// present independent of that call. Only the glass worker creates GPU sessions.
struct WallpaperHostProbe {
    UnderlayTarget target;
    std::weak_ptr<detail::UnderlayWakeTarget> wake;
    std::atomic<bool> ready{false};
    std::atomic<bool> cancelled{false};
    HRESULT hr = E_FAIL;
    wc::GraphicsCaptureItem item{nullptr};

    bool Attached() const noexcept {
        DWORD pid = 0;
        return GetWindowThreadProcessId(target.hwnd, &pid) && pid == target.pid &&
            target.wallpaper.StillAttached(target.hwnd);
    }

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context) noexcept {
        std::unique_ptr<std::shared_ptr<WallpaperHostProbe>> job(
            static_cast<std::shared_ptr<WallpaperHostProbe>*>(context));
        auto& probe = **job;
        if (probe.cancelled.load(std::memory_order_acquire)) return;
        const HRESULT init = RoInitialize(RO_INIT_MULTITHREADED);
        if (SUCCEEDED(init)) {
            try {
                if (wc::GraphicsCaptureSession::IsSupported() && probe.Attached())
                    probe.hr = OpenCaptureItem(probe.target.hwnd, probe.item);
            } catch (...) {} // Only CreateForWindow itself may authorize the child fallback.
        }
        if (!probe.cancelled.load(std::memory_order_acquire)) {
            probe.ready.store(true, std::memory_order_release);
            if (auto wake = probe.wake.lock()) wake->Signal(nullptr, 0);
        }
        job.reset();
        if (SUCCEEDED(init)) RoUninitialize();
    }
};

struct CaptureSlot {
    UnderlayTarget target{};
    bool wgc_attempted{}, wgc_failed{}, has_frame{}, fast_exact_size{};
    std::unique_ptr<WgcSession> wgc;
    std::shared_ptr<WallpaperHostProbe> probe;
    std::shared_ptr<detail::WallpaperCapture> wallpaper;
    uint64_t consumed_gen = 0; int64_t copy_us = 0; ULONGLONG last_retrigger_ms = 0, retry_wgc_at = 0;
    unsigned first_frame_retriggers = 0;
    ComPtr<ID3D11Texture2D> gpu_tex; ComPtr<ID2D1Bitmap1> bitmap;
    UINT tex_w = 0, tex_h = 0, bmp_w = 0, bmp_h = 0; RECT crop_screen{};

    ~CaptureSlot() { CloseWgc(); }
    bool Active() const noexcept { return wgc || wallpaper; }
    bool Drawable() const noexcept { return Active() && has_frame && bitmap && bmp_w && bmp_h; }

    void CloseWgc() noexcept {
        if (probe) {
            probe->cancelled.store(true, std::memory_order_release);
            probe.reset();
        }
        if (wallpaper) {
            // A long-running session can outlive the initial retry window.
            // Renew only when this renderer actually supplied usable pixels.
            if (Drawable()) recent_wallpaper_fallback.Remember(target);
            wallpaper->Cancel();
            wallpaper.reset();
            has_frame = false;
        }
        if (!wgc) return;
        if (wgc->signal) wgc->signal->alive.store(false, std::memory_order_release);
        if (auto* raw = wgc.release(); !TrySubmitThreadpoolCallback(WgcCleanupCallback, raw, nullptr)) std::unique_ptr<WgcSession>(raw)->Close();
    }
    void FailWgc() noexcept { CloseWgc(); wgc_failed = true; retry_wgc_at = GetTickCount64() + 15000u; }

    void SetRate(unsigned fps) noexcept {
        if (!wgc || !wgc->signal || !wgc->session) return;
        wgc->signal->gate.fps.store(fps, std::memory_order_relaxed);
        static const bool kMin = HasWinRtProp(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval");
        if (kMin) { try { wgc->session.MinUpdateInterval(std::chrono::microseconds(detail::UnderlayPacingGate::WgcMinUpdateIntervalUs(fps))); } catch (...) {} }
    }

    bool AllocateGpuSurface(ID3D11Device* gpu, ID2D1DeviceContext* dc, UINT w, UINT h) noexcept {
        tex_w = tex_h = 0;
        if (!CreateBgraGpuSurface(gpu, dc, w, h,
                target.translucent_layered ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE, gpu_tex, bitmap))
            return false;
        tex_w = w; tex_h = h;
        return true;
    }

    void BeginHostProbe(const std::shared_ptr<detail::UnderlayWakeTarget>& wake) noexcept {
        wgc_attempted = true;
        try {
            probe = std::make_shared<WallpaperHostProbe>();
            probe->target = target;
            probe->wake = wake;
            auto* job = new std::shared_ptr<WallpaperHostProbe>(probe);
            if (TrySubmitThreadpoolCallback(WallpaperHostProbe::Run, job, nullptr)) return;
            delete job;
        } catch (...) {}
        FailWgc();
    }

    bool StartWgc(ID3D11Device* gpu, const dx::Direct3D11::IDirect3DDevice& winrt_dev,
                  HWND owner, UINT msg, unsigned fps, const RECT& owner_screen,
                  const std::shared_ptr<detail::UnderlayWakeTarget>& wake) noexcept {
        auto completed = std::move(probe);
        CloseWgc(); wgc_attempted = true;
        std::unique_ptr<WgcSession> sess;
        try {
            if (!gpu || !winrt_dev || (!completed && !wc::GraphicsCaptureSession::IsSupported())) { FailWgc(); return false; }
            const bool can_use_child = target.wallpaper.hwnd && wake && (wake->HasEvent() || msg) &&
                !GetSystemMetrics(SM_REMOTESESSION);
            // The worker still checks ownership and display affinity each grab.
            auto start_child = [&]() {
                wallpaper = detail::WallpaperCapture::Start(target.hwnd, target.wallpaper, owner_screen, fps,
                    [wake, owner, msg]() noexcept { wake->Signal(owner, msg); });
                if (!wallpaper) { FailWgc(); return false; }
                wgc_failed = false;
                return true;
            };
            if (completed && (!can_use_child || !completed->Attached())) { FailWgc(); return false; }
            if (can_use_child && !completed && recent_wallpaper_fallback.Matches(target)) return start_child();
            sess = std::make_unique<WgcSession>();
            const HRESULT item_hr = completed ? completed->hr : OpenCaptureItem(target.hwnd, sess->item);
            if (completed) sess->item = std::move(completed->item);
            if (item_hr == E_INVALIDARG && can_use_child) {
                recent_wallpaper_fallback.Remember(target);
                return start_child();
            }
            winrt::check_hresult(item_hr);
            const auto sz = sess->item.Size();
            if (sz.Width <= 0 || sz.Height <= 0) { FailWgc(); return false; }

            sess->gpu = gpu; sess->pool_w = sz.Width; sess->pool_h = sz.Height;
            sess->pool = wc::Direct3D11CaptureFramePool::CreateFreeThreaded(winrt_dev, dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
            sess->session = sess->pool.CreateCaptureSession(sess->item);
            static constexpr wchar_t kSess[] = L"Windows.Graphics.Capture.GraphicsCaptureSession";
            static const bool kCursor = HasWinRtProp(kSess, L"IsCursorCaptureEnabled"), kBorder = HasWinRtProp(kSess, L"IsBorderRequired");
            if (kCursor) { try { sess->session.IsCursorCaptureEnabled(false); } catch (...) {} }
            if (kBorder) { try { sess->session.IsBorderRequired(false); } catch (...) {} }
            if constexpr (requires(wc::GraphicsCaptureSession& s) { s.DirtyRegionMode(wc::GraphicsCaptureDirtyRegionMode::ReportOnly); }) {
                static const bool kDirty = HasWinRtProp(kSess, L"DirtyRegionMode");
                if (kDirty) { try { sess->session.DirtyRegionMode(wc::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {} }
            }

            sess->signal = std::make_shared<Signal>();
            sess->signal->owner = owner; sess->signal->msg = msg; sess->signal->wake = wake;
            sess->signal->UpdateWatchGeometry(target.frame, owner_screen, true);
            sess->arrived = sess->pool.FrameArrived([s = sess->signal](auto const& ap, auto const&) {
                if (!s || !s->alive.load(std::memory_order_acquire)) return;
                try {
                    bool multi = false;
                    auto latest = DrainLatestFrame(ap, &multi);
                    if (!latest) return;
                    const auto csz = latest.ContentSize();
                    if (csz.Width <= 0 || csz.Height <= 0) { CloseFrame(latest); return; }
                    bool skip = false; wc::Direct3D11CaptureFrame old{nullptr};
                    {
                        std::lock_guard lk(s->frame_mtx);
                        const bool prune = s->has_delivered && !s->force_full_dirty && !multi && !s->latest_frame &&
                            csz.Width == s->last_w && csz.Height == s->last_h && RectValid(s->watch_rect_screen);
                        if (prune && DirtyRegionsMissWatch(latest, csz, s->target_frame_px, s->watch_rect_screen)) skip = true;
                        else {
                            old = std::move(s->latest_frame); s->latest_frame = std::move(latest);
                            s->last_w = csz.Width; s->last_h = csz.Height; s->has_delivered = true; s->force_full_dirty = false;
                        }
                    }
                    CloseFrame(old);
                    if (skip) { CloseFrame(latest); return; }
                    s->Notify(false);
                } catch (...) {}
            });
            sess->closed = sess->item.Closed([s = sess->signal](auto const&, auto const&) {
                if (s) { s->closed.store(true, std::memory_order_release); s->Notify(true); }
            });
            wgc = std::move(sess); SetRate(fps);
            last_retrigger_ms = GetTickCount64();
            first_frame_retriggers = 0;
            wgc->session.StartCapture(); wgc_failed = false;
            return true;
        } catch (...) { if (sess) sess->Close(); FailWgc(); return false; }
    }

    void RetriggerStatic(const dx::Direct3D11::IDirect3DDevice& dev, const RECT& owner_screen) noexcept {
        if (!wgc || !dev || wgc->pool_w <= 0 || wgc->pool_h <= 0) return;
        if ((has_frame && RectContains(crop_screen, owner_screen)) || wgc->signal->HasPendingFrame()) return;
        if (!has_frame && first_frame_retriggers >= 3u) return;
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG min_interval = has_frame ? 120u : 150u;
        if (now - last_retrigger_ms < min_interval) return;
        last_retrigger_ms = now;
        if (!has_frame) ++first_frame_retriggers;
        try {
            wgc->signal->UpdateWatchGeometry(target.frame, owner_screen, true);
            wgc->pool.Recreate(dev, dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, {wgc->pool_w, wgc->pool_h});
        } catch (...) {}
    }

    bool PumpWgcFrame(ID3D11Device* gpu, ID3D11DeviceContext* d3d_ctx, const dx::Direct3D11::IDirect3DDevice& winrt_dev,
                      ID2D1DeviceContext* dc, unsigned fps, const RECT& owner_screen, bool single_fast) noexcept {
        if (wallpaper) {
            return wallpaper->Consume(owner_screen, fps, [&](const detail::WallpaperCapture::Frame& frame) noexcept {
                const UINT w = frame.Width(), h = frame.Height();
                if ((!gpu_tex || !bitmap || tex_w != w || tex_h != h) && !AllocateGpuSurface(gpu, dc, w, h)) return false;
                d3d_ctx->UpdateSubresource(gpu_tex.Get(), 0, nullptr, frame.pixels.get(), w * 4, 0);
                bmp_w = w; bmp_h = h; crop_screen = frame.rect;
                fast_exact_size = single_fast && RectContains(crop_screen, owner_screen);
                if (fast_exact_size)
                    detail::SampleOpaqueWallpaper(frame.pixels.get(), w, h, wallpaper->uploaded_grid);
                has_frame = true;
                return true;
            });
        }
        if (!wgc || !gpu || !d3d_ctx || !dc) return false;
        auto& sig = *wgc->signal;
        if (sig.closed.load(std::memory_order_acquire)) { FailWgc(); return false; }

        const int64_t now_us = QpcNowUs();
        sig.gate.fps.store(fps, std::memory_order_relaxed);
        int64_t defer_us = 0;
        if (!sig.gate.BeginConsumeWith(now_us, has_frame, copy_us, [&]() noexcept { return sig.HasPendingFrame(); }, defer_us)) {
            if (defer_us > 0) sig.ArmDeferredTimer(defer_us);
            return false;
        }
        try {
            consumed_gen = sig.gate.generation.load(std::memory_order_acquire);
            wc::Direct3D11CaptureFrame frame = sig.TakeLatestFrame();
            if (!frame) frame = DrainLatestFrame(wgc->pool);
            if (!frame) return false;
            struct Guard { wc::Direct3D11CaptureFrame& f; ~Guard() { CloseFrame(f); } } guard{frame};

            const auto csz = frame.ContentSize();
            if (csz.Width <= 0 || csz.Height <= 0) return false;
            if ((csz.Width != wgc->pool_w || csz.Height != wgc->pool_h) && winrt_dev) {
                wgc->pool.Recreate(winrt_dev, dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, csz);
                wgc->pool_w = csz.Width; wgc->pool_h = csz.Height;
                sig.UpdateWatchGeometry(target.frame, owner_screen, true);
            }
            ComPtr<ID3D11Texture2D> input;
            if (FAILED(frame.Surface().as<IDirect3DDxgiInterfaceAccess>()->GetInterface(IID_PPV_ARGS(&input))) || !input) return false;
            D3D11_TEXTURE2D_DESC desc{}; input->GetDesc(&desc);
            const UINT fw = std::min(desc.Width, static_cast<UINT>(csz.Width)), fh = std::min(desc.Height, static_cast<UINT>(csz.Height));
            if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || !fw || !fh) return false;

            RECT wgc_rect = target.frame;
            auto match_dim = [&](const RECT& rc) noexcept { return static_cast<LONG>(fw) == RectW(rc) && static_cast<LONG>(fh) == RectH(rc); };
            bool exact = match_dim(wgc_rect);
            if (!exact) { if (RECT wr{}; GetWindowRect(target.hwnd, &wr) && match_dim(wr)) { wgc_rect = wr; exact = true; } }

            UINT sx = 0, sy = 0, cw = std::min(fw, kMaxCompositeEdge), ch = std::min(fh, kMaxCompositeEdge);
            RECT next_crop = target.frame; bool next_fast = false;
            if (exact) {
                RECT des = InflateClamped(owner_screen, target.wallpaper.hwnd ? kVideoCropMarginPx : kCropMarginPx, wgc_rect);
                if (single_fast && gpu_tex && bitmap && tex_w <= fw && tex_h <= fh &&
                    tex_w <= kMaxCompositeEdge && tex_h <= kMaxCompositeEdge) {
                    if (fast_exact_size && RectContains(crop_screen, owner_screen) && RectContains(wgc_rect, crop_screen) &&
                        static_cast<UINT>(RectW(crop_screen)) == tex_w && static_cast<UINT>(RectH(crop_screen)) == tex_h) {
                        des = crop_screen;
                    } else if (static_cast<UINT>(std::max<LONG>(1, RectW(owner_screen))) <= tex_w &&
                               static_cast<UINT>(std::max<LONG>(1, RectH(owner_screen))) <= tex_h) {
                        // Reuse existing grow-only GPU backing by re-centering a (tex_w x tex_h) crop over owner_screen.
                        const LONG tw = static_cast<LONG>(tex_w), th = static_cast<LONG>(tex_h);
                        const LONG mid_x = (owner_screen.left + owner_screen.right) / 2;
                        const LONG mid_y = (owner_screen.top + owner_screen.bottom) / 2;
                        const LONG cl = std::clamp(mid_x - tw / 2,
                            std::max(wgc_rect.left, owner_screen.right - tw),
                            std::min(wgc_rect.right - tw, owner_screen.left));
                        const LONG ct = std::clamp(mid_y - th / 2,
                            std::max(wgc_rect.top, owner_screen.bottom - th),
                            std::min(wgc_rect.bottom - th, owner_screen.top));
                        if (cl >= wgc_rect.left && ct >= wgc_rect.top &&
                            cl + tw <= wgc_rect.right && ct + th <= wgc_rect.bottom) {
                            des = {cl, ct, cl + tw, ct + th};
                        }
                    }
                }
                ClampAxis(des.left, des.right, owner_screen.left, wgc_rect.left, wgc_rect.right);
                ClampAxis(des.top, des.bottom, owner_screen.top, wgc_rect.top, wgc_rect.bottom);
                if (RectValid(des)) {
                    sx = static_cast<UINT>(des.left - wgc_rect.left); sy = static_cast<UINT>(des.top - wgc_rect.top);
                    cw = std::min(static_cast<UINT>(RectW(des)), fw - sx); ch = std::min(static_cast<UINT>(RectH(des)), fh - sy);
                    next_crop = {wgc_rect.left + static_cast<LONG>(sx), wgc_rect.top + static_cast<LONG>(sy),
                                 wgc_rect.left + static_cast<LONG>(sx + cw), wgc_rect.top + static_cast<LONG>(sy + ch)};
                    next_fast = single_fast && RectContains(next_crop, owner_screen);
                }
            }
            if (!cw || !ch) return false;
            const bool need_alloc = !gpu_tex || !bitmap || (next_fast ? (tex_w != cw || tex_h != ch) : (cw > tex_w || ch > tex_h));
            if (need_alloc && !AllocateGpuSurface(gpu, dc, next_fast ? cw : std::max(cw, tex_w), next_fast ? ch : std::max(ch, tex_h))) return false;

            CopySubbox(d3d_ctx, gpu_tex.Get(), input.Get(), sx, sy, cw, ch);
            bmp_w = cw; bmp_h = ch; crop_screen = next_crop;
            fast_exact_size = next_fast && tex_w == cw && tex_h == ch; has_frame = true; copy_us = now_us;
            return true;
        } catch (...) { FailWgc(); return false; }
    }

    bool TrimIfOversized(ID3D11Device* gpu, ID3D11DeviceContext* d3d_ctx, ID2D1DeviceContext* dc, const RECT& owner_screen) noexcept {
        if (!gpu || !d3d_ctx || !dc || !gpu_tex || !bitmap || !tex_w || !tex_h) return false;
        UINT rw = bmp_w, rh = bmp_h, sx = 0, sy = 0; RECT next_crop = crop_screen;
        if (RectValid(crop_screen) && static_cast<UINT>(RectW(crop_screen)) == bmp_w && static_cast<UINT>(RectH(crop_screen)) == bmp_h) {
            if (const RECT t = InflateClamped(owner_screen, 32, crop_screen); RectValid(t)) {
                rw = static_cast<UINT>(RectW(t)); rh = static_cast<UINT>(RectH(t));
                sx = static_cast<UINT>(t.left - crop_screen.left); sy = static_cast<UINT>(t.top - crop_screen.top); next_crop = t;
            }
        }
        if (!rw || !rh || static_cast<uint64_t>(tex_w) * tex_h * 2u <= static_cast<uint64_t>(rw) * rh * 3u) return false;
        ComPtr<ID3D11Texture2D> old = gpu_tex; const UINT ow = bmp_w, oh = bmp_h;
        if (!AllocateGpuSurface(gpu, dc, rw, rh)) return false;
        if (has_frame && old && sx + rw <= ow && sy + rh <= oh) {
            CopySubbox(d3d_ctx, gpu_tex.Get(), old.Get(), sx, sy, rw, rh);
            bmp_w = rw; bmp_h = rh; crop_screen = next_crop;
            if (fast_exact_size) fast_exact_size = (tex_w == bmp_w && tex_h == bmp_h);
        } else { has_frame = false; bmp_w = bmp_h = 0; fast_exact_size = false; }
        return true;
    }
};

struct SharedVideoUnderlay;
VOID CALLBACK VideoWakeCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept;

// Consumes live video wallpaper frames published by pulse_desktop_host via named DXGI shared texture
// + lock-free DesktopVideoGlassMeta IPC. Copies only the window's clamped sub-region (grow-only)
// inside non-blocking AcquireSync(0, 0), auto-disarms wake timer when idle, and falls back to poster.
struct SharedVideoUnderlay {
    pulse::ipc::DesktopVideoGlassReader reader;
    std::shared_ptr<detail::UnderlayWakeTarget> wake_target;
    ComPtr<ID3D11Texture2D> shared_tex, local_tex;
    ComPtr<IDXGIKeyedMutex> shared_km;
    ComPtr<ID2D1Bitmap1> local_bmp;
    uint32_t opened_pid = 0, opened_epoch = 0, shared_w = 0, shared_h = 0, alloc_w = 0, alloc_h = 0, fill_mode = 0;
    uint32_t checked_pid = 0, failed_pid = 0, failed_epoch = 0;
    uint64_t last_copied_frame_id = 0;
    int64_t last_copy_us = 0;
    ULONGLONG last_heartbeat_ms = 0, last_open_attempt_ms = 0, last_pid_check_ms = 0, failed_retry_ms = 0;
    RECT crop_screen{};
    bool producer_alive_cached = false, has_frame = false;

    std::mutex timer_mtx;
    PTP_TIMER wake_timer = nullptr;
    std::atomic<bool> timer_alive{true}, timer_armed{false}, wake_posted{false}, has_frame_atomic{false};
    std::atomic<uint64_t> watched_frame_id{0};
    std::atomic<uint32_t> idle_ticks{0};
    std::atomic<unsigned> target_fps{60};
    std::atomic<HWND> wake_owner{nullptr};
    std::atomic<UINT> wake_msg{0};

    ~SharedVideoUnderlay() { Release(); }
    bool Drawable() const noexcept { return has_frame && local_bmp != nullptr && RectValid(crop_screen); }
    ID2D1Bitmap1* Bitmap() const noexcept { return local_bmp.Get(); }
    uint32_t FillMode() const noexcept { return fill_mode; }
    bool GetScreenRect(RECT& out) const noexcept { if (!Drawable()) return false; out = crop_screen; return true; }

    void DisarmTimer() noexcept {
        std::lock_guard lk(timer_mtx);
        if (wake_timer && timer_armed.exchange(false, std::memory_order_acq_rel))
            SetThreadpoolTimer(wake_timer, nullptr, 0, 0);
    }
    void ShutdownTimer() noexcept {
        timer_alive.store(false, std::memory_order_release);
        timer_armed.store(false, std::memory_order_release);
        CloseThreadpoolTimerSync(timer_mtx, wake_timer);
    }
    bool SignalWake(HWND owner, UINT msg) const noexcept {
        return wake_target ? wake_target->Signal(owner, msg)
                           : (owner && msg && PostMessageW(owner, msg, 0, 0) != FALSE);
    }
    void ArmTimer(HWND owner, UINT msg, unsigned fps) noexcept {
        const bool has_wake = (wake_target && wake_target->HasEvent());
        if (!reader.IsOpen() || (!has_wake && (!owner || !msg))) return;
        fps = detail::UnderlayPacingGate::NormalizeRate(fps);
        const unsigned prev_fps = target_fps.exchange(fps, std::memory_order_relaxed);
        const DWORD period_ms = std::clamp<DWORD>(static_cast<DWORD>(1000u / fps), 6u, 33u);
        std::lock_guard lk(timer_mtx);
        timer_alive.store(true, std::memory_order_release);
        if (wake_owner.load(std::memory_order_relaxed) == owner && wake_msg.load(std::memory_order_relaxed) == msg &&
            prev_fps == fps && wake_timer && timer_armed.load(std::memory_order_acquire)) return;
        wake_owner.store(owner, std::memory_order_release);
        wake_msg.store(msg, std::memory_order_release);
        idle_ticks.store(0u, std::memory_order_relaxed);
        if (!wake_timer) wake_timer = CreateThreadpoolTimer(VideoWakeCallback, this, nullptr);
        if (!wake_timer) return;
        FILETIME ft = MakeRelativeDueTime(static_cast<int64_t>(period_ms) * 10000LL);
        timer_armed.store(true, std::memory_order_release);
        SetThreadpoolTimer(wake_timer, &ft, period_ms, 1u);
    }
    void ReleaseTexture() noexcept {
        DisarmTimer();
        shared_km.Reset(); shared_tex.Reset(); local_tex.Reset(); local_bmp.Reset();
        opened_pid = opened_epoch = shared_w = shared_h = alloc_w = alloc_h = fill_mode = 0;
        last_copied_frame_id = 0; last_copy_us = 0; crop_screen = {};
        has_frame = false; has_frame_atomic.store(false, std::memory_order_release);
        watched_frame_id.store(0u, std::memory_order_release);
        wake_posted.store(false, std::memory_order_release);
    }
    void Release() noexcept {
        ShutdownTimer();
        ReleaseTexture();
        reader.Close();
        checked_pid = failed_pid = failed_epoch = 0;
        last_heartbeat_ms = last_open_attempt_ms = last_pid_check_ms = failed_retry_ms = 0;
        producer_alive_cached = false;
    }
    void StampHeartbeatIfDue(ULONGLONG now, bool force = false) noexcept {
        if (reader.IsOpen() && (force || !last_heartbeat_ms || now - last_heartbeat_ms >= 500u)) {
            reader.StampHeartbeat(now); last_heartbeat_ms = now;
        }
    }
    bool CheckProducerAlive(uint32_t pid, ULONGLONG now) noexcept {
        if (!pid) return false;
        if (pid != checked_pid || !last_pid_check_ms || now - last_pid_check_ms >= 1000u) {
            checked_pid = pid; last_pid_check_ms = now;
            producer_alive_cached = pulse::ipc::IsDesktopVideoGlassProducerAlive(pid);
        }
        return producer_alive_cached;
    }
    enum class ReadStatus { NoReader, JustOpened, Invalid, Valid };
    ReadStatus EnsureReaderAndRead(const LUID& adapter_luid, ULONGLONG now, pulse::ipc::DesktopVideoGlassSnapshot& snap) noexcept {
        if (!reader.IsOpen()) {
            if (last_open_attempt_ms && now - last_open_attempt_ms < 1000u) return ReadStatus::NoReader;
            last_open_attempt_ms = now;
            const std::wstring mname = VideoGlassMetaName();
            if (!reader.Open(mname.c_str())) return ReadStatus::NoReader;
            StampHeartbeatIfDue(now, true);
            if (!reader.Read(snap) || !pulse::ipc::IsDesktopVideoGlassSnapshotValid(snap, adapter_luid) ||
                !CheckProducerAlive(snap.producer_pid, now)) return ReadStatus::JustOpened;
            return ReadStatus::Valid;
        }
        StampHeartbeatIfDue(now);
        if (!reader.Read(snap) || !pulse::ipc::IsDesktopVideoGlassSnapshotValid(snap, adapter_luid) ||
            !CheckProducerAlive(snap.producer_pid, now)) return ReadStatus::Invalid;
        return ReadStatus::Valid;
    }
    bool OpenSharedTexture(ID3D11Device* gpu, uint32_t pid, uint32_t epoch) noexcept {
        ReleaseTexture();
        if (!gpu || !pid || !epoch) return false;
        ComPtr<ID3D11Device1> dev1;
        if (FAILED(gpu->QueryInterface(IID_PPV_ARGS(&dev1))) || !dev1) return false;
        wchar_t name[160]{};
        const std::wstring prefix = VideoGlassTexPrefix();
        pulse::ipc::FormatDesktopVideoGlassTexName(pid, epoch, name, std::size(name), prefix.c_str());
        ComPtr<ID3D11Texture2D> sh;
        HRESULT hr = dev1->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&sh));
        if (FAILED(hr) || !sh) hr = dev1->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ, IID_PPV_ARGS(&sh));
        if (FAILED(hr) || !sh) return false;
        ComPtr<IDXGIKeyedMutex> km;
        if (FAILED(sh.As(&km)) || !km) return false;
        D3D11_TEXTURE2D_DESC sd{}; sh->GetDesc(&sd);
        if (sd.Format != DXGI_FORMAT_B8G8R8A8_UNORM || !sd.Width || !sd.Height ||
            sd.Width > pulse::ipc::kDesktopVideoGlassMaxDim || sd.Height > pulse::ipc::kDesktopVideoGlassMaxDim) return false;
        shared_tex = std::move(sh); shared_km = std::move(km);
        opened_pid = pid; opened_epoch = epoch; shared_w = sd.Width; shared_h = sd.Height;
        failed_pid = failed_epoch = 0; failed_retry_ms = 0;
        return true;
    }
    bool PollChanged(const LUID* adapter_luid) noexcept {
        if (!adapter_luid || !IsDesktopSurfaceVisible()) return reader.IsOpen() || has_frame;
        const ULONGLONG now = GetTickCount64();
        pulse::ipc::DesktopVideoGlassSnapshot snap{};
        const ReadStatus st = EnsureReaderAndRead(*adapter_luid, now, snap);
        if (st == ReadStatus::NoReader) return false;
        if (st == ReadStatus::JustOpened) return true;
        if (st == ReadStatus::Invalid) return has_frame;
        if (!has_frame) return !(snap.producer_pid == failed_pid && snap.texture_epoch == failed_epoch && now < failed_retry_ms);
        return snap.producer_pid != opened_pid || snap.texture_epoch != opened_epoch ||
               snap.fill_mode != fill_mode || snap.frame_id != last_copied_frame_id;
    }
    bool Update(ID3D11Device* gpu, ID3D11DeviceContext* d3d_ctx, ID2D1DeviceContext* dc,
                const LUID* adapter_luid, HWND owner, const RECT& owner_screen, UINT msg, unsigned fps) noexcept {
        wake_posted.store(false, std::memory_order_release);
        if (!gpu || !d3d_ctx || !dc || !adapter_luid || !IsDesktopSurfaceVisible()) {
            const bool had = has_frame; Release(); return had;
        }
        const ULONGLONG now = GetTickCount64();
        pulse::ipc::DesktopVideoGlassSnapshot snap{};
        const ReadStatus st = EnsureReaderAndRead(*adapter_luid, now, snap);
        if (st == ReadStatus::NoReader) return false;
        if (st != ReadStatus::Valid) { const bool had = has_frame; ReleaseTexture(); return had; }

        if (!shared_tex || opened_pid != snap.producer_pid || opened_epoch != snap.texture_epoch) {
            if (snap.producer_pid == failed_pid && snap.texture_epoch == failed_epoch && now < failed_retry_ms) return false;
            if (!OpenSharedTexture(gpu, snap.producer_pid, snap.texture_epoch)) {
                failed_pid = snap.producer_pid; failed_epoch = snap.texture_epoch; failed_retry_ms = now + 2000u;
                return false;
            }
        }
        const bool fill_changed = (fill_mode != snap.fill_mode);
        bool changed = fill_changed;
        fill_mode = snap.fill_mode;

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(ResolveMonitor(owner, owner_screen), &mi)) return false;
        const auto plan = detail::ComputeVideoSubregion(
            shared_w, shared_h, mi.rcMonitor, fill_mode, owner_screen, alloc_w, alloc_h, kVideoCropMarginPx, kMaxCompositeEdge);
        if (!plan.valid) return false;

        const bool region_miss = !has_frame || fill_changed || plan.need_alloc ||
                                 (RectValid(plan.clipped_owner) && !RectContains(crop_screen, plan.clipped_owner));
        const bool frame_new = snap.frame_id != last_copied_frame_id;
        const int64_t now_us = QpcNowUs();
        const int64_t iv = detail::UnderlayPacingGate::IntervalUs(fps);
        const int64_t min_us = iv - (iv / 7 < 2000 ? iv / 7 : 2000);
        const bool paced_ok = region_miss || last_copy_us == 0 || now_us < last_copy_us || (now_us - last_copy_us) >= min_us;

        if ((frame_new || region_miss) && paced_ok) {
            if (plan.need_alloc || !local_tex || !local_bmp) {
                if (!CreateBgraGpuSurface(gpu, dc, plan.cw, plan.ch, D2D1_ALPHA_MODE_IGNORE, local_tex, local_bmp)) {
                    alloc_w = alloc_h = 0; has_frame = false; has_frame_atomic.store(false, std::memory_order_release);
                    return false;
                }
                alloc_w = plan.cw; alloc_h = plan.ch;
            }
            const HRESULT acq = shared_km->AcquireSync(0, 0);
            if (acq == S_OK) {
                CopySubbox(d3d_ctx, local_tex.Get(), shared_tex.Get(), plan.sx, plan.sy, plan.cw, plan.ch);
                shared_km->ReleaseSync(0);
                crop_screen = plan.screen_rect;
                last_copied_frame_id = snap.frame_id;
                watched_frame_id.store(snap.frame_id, std::memory_order_release);
                last_copy_us = now_us;
                has_frame = true;
                has_frame_atomic.store(true, std::memory_order_release);
                idle_ticks.store(0u, std::memory_order_relaxed);
                changed = true;
            } else if (acq == WAIT_ABANDONED) {
                const bool had = has_frame; ReleaseTexture();
                failed_pid = snap.producer_pid; failed_epoch = snap.texture_epoch; failed_retry_ms = now + 2000u;
                return had;
            }
        }
        if (changed || !has_frame || timer_armed.load(std::memory_order_acquire)) ArmTimer(owner, msg, fps);
        return changed;
    }
    bool TrimIfOversized(ID3D11Device* gpu, ID3D11DeviceContext* d3d_ctx, ID2D1DeviceContext* dc,
                         HWND owner, const RECT& owner_screen) noexcept {
        if (!shared_tex || !local_tex || !alloc_w || !alloc_h) return false;
        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(ResolveMonitor(owner, owner_screen), &mi)) return false;
        const auto tight = detail::ComputeVideoSubregion(
            shared_w, shared_h, mi.rcMonitor, fill_mode, owner_screen, 0u, 0u, kVideoCropMarginPx, kMaxCompositeEdge);
        if (!tight.valid || static_cast<uint64_t>(alloc_w) * alloc_h * 2u <= static_cast<uint64_t>(tight.cw) * tight.ch * 3u)
            return false;
        if (!CreateBgraGpuSurface(gpu, dc, tight.cw, tight.ch, D2D1_ALPHA_MODE_IGNORE, local_tex, local_bmp)) {
            alloc_w = alloc_h = 0; has_frame = false; has_frame_atomic.store(false, std::memory_order_release);
            return true;
        }
        alloc_w = tight.cw; alloc_h = tight.ch;
        if (shared_km && shared_km->AcquireSync(0, 0) == S_OK) {
            CopySubbox(d3d_ctx, local_tex.Get(), shared_tex.Get(), tight.sx, tight.sy, tight.cw, tight.ch);
            shared_km->ReleaseSync(0);
            crop_screen = tight.screen_rect;
            has_frame = true; has_frame_atomic.store(true, std::memory_order_release);
        } else {
            crop_screen = {};
            has_frame = false; has_frame_atomic.store(false, std::memory_order_release);
        }
        return true;
    }
};

VOID CALLBACK VideoWakeCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept {
    auto* v = static_cast<SharedVideoUnderlay*>(ctx);
    if (!v || !v->timer_alive.load(std::memory_order_acquire) || !v->reader.IsOpen()) return;
    const HWND owner = v->wake_owner.load(std::memory_order_acquire);
    const UINT msg = v->wake_msg.load(std::memory_order_acquire);
    if (!v->reader.IsActive()) {
        if (v->has_frame_atomic.load(std::memory_order_acquire) && !v->wake_posted.exchange(true, std::memory_order_acq_rel)) {
            if (!v->SignalWake(owner, msg)) v->wake_posted.store(false, std::memory_order_release);
        }
        v->DisarmTimer();
        return;
    }
    const uint64_t fid = v->reader.PeekFrameId();
    if (!v->has_frame_atomic.load(std::memory_order_acquire) || fid != v->watched_frame_id.load(std::memory_order_acquire)) {
        v->idle_ticks.store(0u, std::memory_order_relaxed);
        if (!v->wake_posted.exchange(true, std::memory_order_acq_rel)) {
            if (!v->SignalWake(owner, msg)) v->wake_posted.store(false, std::memory_order_release);
        }
        return;
    }
    const unsigned fps = detail::UnderlayPacingGate::NormalizeRate(v->target_fps.load(std::memory_order_relaxed));
    const uint32_t idle_limit = std::max<uint32_t>(12u, (fps * 3u) / 5u);
    if (v->idle_ticks.fetch_add(1u, std::memory_order_relaxed) + 1u >= idle_limit) v->DisarmTimer();
}

} // namespace

struct WindowUnderlaySource::Impl {
    ComPtr<ID3D11Device> gpu; ComPtr<ID3D11DeviceContext> d3d_ctx;
    dx::Direct3D11::IDirect3DDevice winrt_d3d{nullptr};
    ComPtr<ID2D1DeviceContext> caller_dc, comp_dc; ComPtr<ID2D1Bitmap1> composite_bmp;
    UINT comp_w = 0, comp_h = 0; ID2D1Bitmap1* active_output_bmp = nullptr;
    RECT active_output_screen{}, last_owner_screen{}; uint64_t frame_generation = 0;
    std::array<std::unique_ptr<CaptureSlot>, kMaxUnderlayWindows> slots{}; size_t slot_count = 0;
    TargetList last_targets{}; ULONGLONG last_scan_tick = 0;
    bool targets_dirty = true, all_opaque_covered = false, uncapturable = false, paused_by_occlusion = false, valid = false;
    unsigned occluded_poll_strikes = 0, last_fps = 60; HWND last_owner{}; UINT last_msg{};
    UnderlaySelfPolicy last_self_policy = UnderlaySelfPolicy::Block;
    unsigned last_ready_mask = 0;
    HMONITOR last_monitor = nullptr;

    WallpaperKey wallpaper_key{}; ComPtr<ID2D1Bitmap1> wallpaper_bmp;
    std::shared_ptr<AsyncWallpaperJob> wallpaper_job;
    ULONGLONG wallpaper_checked_tick = 0; bool wallpaper_dirty = false, wallpaper_failed = false;
    LUID adapter_luid{}; bool has_adapter_luid = false;
    std::shared_ptr<detail::UnderlayWakeTarget> wake_target;
    SharedVideoUnderlay shared_video;

    ~Impl() { shared_video.Release(); ReleaseWallpaper(); ClearSlots(); }
    void ReleaseSharedVideo() noexcept {
        if (active_output_bmp && active_output_bmp == shared_video.Bitmap()) active_output_bmp = nullptr;
        shared_video.Release();
    }
    std::span<std::unique_ptr<CaptureSlot>> ActiveSlots() noexcept { return {slots.data(), slot_count}; }
    void ClearSlots() noexcept { for (auto& s : ActiveSlots()) s.reset(); slot_count = 0; }
    void DropComposite() noexcept { composite_bmp.Reset(); comp_w = comp_h = 0; }

    void ReleaseWallpaper() noexcept {
        if (wallpaper_job) { wallpaper_job->cancelled.store(true, std::memory_order_release); wallpaper_job.reset(); }
        if (active_output_bmp && active_output_bmp == wallpaper_bmp.Get()) active_output_bmp = nullptr;
        wallpaper_bmp.Reset(); wallpaper_key = {}; wallpaper_checked_tick = 0; wallpaper_dirty = wallpaper_failed = false;
    }

    bool UploadWallpaper(const std::vector<uint8_t>& px, UINT w, UINT h) noexcept {
        const auto bp = BgraProps(D2D1_BITMAP_OPTIONS_NONE, D2D1_ALPHA_MODE_PREMULTIPLIED);
        ComPtr<ID2D1Bitmap1> bmp;
        if (!comp_dc || px.empty() || !w || !h || FAILED(comp_dc->CreateBitmap(D2D1::SizeU(w, h), px.data(), w * 4u, &bp, &bmp)) || !bmp) {
            wallpaper_failed = true; return false;
        }
        wallpaper_bmp = std::move(bmp); wallpaper_dirty = true; wallpaper_failed = false;
        return true;
    }

    void RefreshWallpaper(HWND owner, const RECT& owner_screen, UINT msg, bool force) noexcept {
        if (wallpaper_job) {
            if (wallpaper_job->ready.exchange(false, std::memory_order_acq_rel)) {
                std::vector<uint8_t> px; UINT w = 0, h = 0; WallpaperKey dk;
                { std::lock_guard lk(wallpaper_job->mtx); px = std::move(wallpaper_job->pixels); w = wallpaper_job->width; h = wallpaper_job->height; dk = wallpaper_job->key; }
                wallpaper_job.reset();
                if (dk == wallpaper_key) UploadWallpaper(px, w, h);
            } else if (wallpaper_job->failed.exchange(false, std::memory_order_acq_rel)) {
                wallpaper_job.reset(); wallpaper_failed = true;
            }
        }
        const ULONGLONG now = GetTickCount64();
        if (!force && wallpaper_checked_tick && now - wallpaper_checked_tick < 3000u) return;
        wallpaper_checked_tick = now;

        const WallpaperKey cur = QueryWallpaperKey();
        if (cur == wallpaper_key && (cur.path.empty() || wallpaper_bmp || wallpaper_job || wallpaper_failed)) return;

        ReleaseWallpaper(); wallpaper_checked_tick = now; wallpaper_key = cur; wallpaper_dirty = true;
        if (cur.path.empty()) return;

        UINT mw = 3840u, mh = 2160u; MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(ResolveMonitor(owner, owner_screen), &mi)) {
            mw = static_cast<UINT>(std::max(640L, RectW(mi.rcMonitor))); mh = static_cast<UINT>(std::max(480L, RectH(mi.rcMonitor)));
        }
        if (cur.test_override) {
            std::vector<uint8_t> px; UINT w = 0, h = 0;
            if (!DecodeWallpaperPixels(cur.path, mw, mh, px, w, h) || !UploadWallpaper(px, w, h)) wallpaper_failed = true;
            return;
        }
        auto job = std::make_shared<AsyncWallpaperJob>();
        job->key = cur; job->mon_w = mw; job->mon_h = mh; job->owner = owner; job->msg = msg; job->wake = wake_target;
        wallpaper_job = job;
        auto* raw = new (std::nothrow) std::shared_ptr<AsyncWallpaperJob>(job);
        if (!raw || !TrySubmitThreadpoolCallback(WallpaperDecodeCallback, raw, nullptr)) { delete raw; wallpaper_job.reset(); wallpaper_failed = true; }
    }

    bool EnsureWinRtDevice() noexcept {
        if (winrt_d3d) return true;
        if (!gpu) return false;
        try {
            ComPtr<ID3D11Multithread> mt;
            if (SUCCEEDED(gpu->QueryInterface(IID_PPV_ARGS(&mt))) && mt) mt->SetMultithreadProtected(TRUE);
            ComPtr<IDXGIDevice> dxgi; winrt::check_hresult(gpu->QueryInterface(IID_PPV_ARGS(&dxgi)));
            winrt::com_ptr<::IInspectable> insp;
            winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), insp.put()));
            winrt_d3d = insp.as<dx::Direct3D11::IDirect3DDevice>();
            return winrt_d3d != nullptr;
        } catch (...) { winrt_d3d = nullptr; return false; }
    }

    void StartPendingWgc(const RECT& owner_screen, HWND owner, UINT msg, unsigned fps) noexcept {
        // Off-UI-thread dedicated glass worker (wake_target->HasEvent()) batches pending WGC
        // slots within a 25 ms per-call budget so heavy multi-window cold starts never blow
        // past Frame 1's sync budget while 1-2 light windows still start in a single pass;
        // UI-thread callers keep strict 1-at-a-time throttling.
        const bool batch_all = (wake_target && wake_target->HasEvent());
        bool started = false, more = false; const ULONGLONG now = GetTickCount64();
        for (size_t i = slot_count; i-- > 0;) {
            auto& s = slots[i];
            if (!s || s->Active()) continue;
            if (s->probe ? !s->probe->ready.load(std::memory_order_acquire)
                         : s->wgc_attempted && (!s->wgc_failed || now < s->retry_wgc_at)) continue;
            if (started && (!batch_all || (GetTickCount64() - now) >= 25u)) { more = true; break; }
            started = true;
            if (batch_all && s->target.wallpaper.hwnd && !s->probe && !GetSystemMetrics(SM_REMOTESESSION) &&
                !recent_wallpaper_fallback.Matches(s->target)) {
                s->BeginHostProbe(wake_target);
            } else if (EnsureWinRtDevice()) {
                s->StartWgc(gpu.Get(), winrt_d3d, owner, msg, fps, owner_screen, wake_target);
            } else {
                s->FailWgc();
            }
        }
        if (more) {
            if (wake_target) wake_target->Signal(owner, msg);
            else if (owner && msg) PostMessageW(owner, msg, 0, 0);
        }
    }

    void SyncSlots(const TargetList& targets, const RECT& owner_screen, bool moved, HWND owner, UINT msg, unsigned fps) noexcept {
        std::array<std::unique_ptr<CaptureSlot>, kMaxUnderlayWindows> next{}; size_t n = 0;
        const bool skip_host = targets.HasWallpaperHost() && shared_video.Drawable();
        for (size_t ti = skip_host ? 1u : 0u; ti < targets.count; ++ti) {
            const auto& t = targets.items[ti]; std::unique_ptr<CaptureSlot> slot;
            for (auto& old : ActiveSlots()) if (old && old->target.SameId(t)) { slot = std::move(old); break; }
            if (!slot) { slot = std::make_unique<CaptureSlot>(); slot->target = t; }
            else {
                const bool t_moved = !EqualRect(&slot->target.frame, &t.frame);
                slot->target = t;
                if (slot->wgc) {
                    if (slot->wgc->signal->gate.fps.load(std::memory_order_relaxed) != fps) slot->SetRate(fps);
                    if (moved || t_moved) slot->wgc->signal->UpdateWatchGeometry(t.frame, owner_screen, true);
                }
            }
            next[n++] = std::move(slot);
        }
        ClearSlots(); slots = std::move(next); slot_count = n;
        StartPendingWgc(owner_screen, owner, msg, fps);
    }

    bool Composite(HWND owner, const RECT& owner_screen, ID2D1Bitmap1* bg_bmp, uint32_t bg_fill, bool bg_is_video,
                   const RECT* bg_screen_override, bool fully_usable_opaque_coverage,
                   RECT& out_comp_screen) noexcept {
        const UINT cw = static_cast<UINT>(RectW(owner_screen)), ch = static_cast<UINT>(RectH(owner_screen));
        if (!comp_dc || !cw || !ch || cw > kMaxCompositeEdge || ch > kMaxCompositeEdge) return false;
        // Grow-only composite backing (clamped within monitor right/bottom slack) avoids per-pixel reallocation on WM_SIZING.
        UINT max_slack_x = 0, max_slack_y = 0;
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(ResolveMonitor(owner, owner_screen), &mi)) {
            max_slack_x = static_cast<UINT>(std::clamp<LONG>(mi.rcMonitor.right - owner_screen.right, 0L, 128L));
            max_slack_y = static_cast<UINT>(std::clamp<LONG>(mi.rcMonitor.bottom - owner_screen.bottom, 0L, 128L));
        }
        const bool oversized = composite_bmp && (comp_w > cw + max_slack_x || comp_h > ch + max_slack_y ||
                               static_cast<uint64_t>(comp_w) * comp_h > static_cast<uint64_t>(cw) * ch * 2u);
        if (!composite_bmp || cw > comp_w || ch > comp_h || oversized) {
            DropComposite();
            const UINT nw = std::min(kMaxCompositeEdge, cw + max_slack_x);
            const UINT nh = std::min(kMaxCompositeEdge, ch + max_slack_y);
            const auto bp = BgraProps(D2D1_BITMAP_OPTIONS_TARGET, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (FAILED(comp_dc->CreateBitmap(D2D1::SizeU(nw, nh), nullptr, 0, &bp, &composite_bmp)) || !composite_bmp) return false;
            comp_w = nw; comp_h = nh;
        }
        out_comp_screen = {owner_screen.left, owner_screen.top,
                           owner_screen.left + static_cast<LONG>(comp_w), owner_screen.top + static_cast<LONG>(comp_h)};
        comp_dc->SetTarget(composite_bmp.Get()); comp_dc->SetDpi(96.f, 96.f); comp_dc->SetTransform(D2D1::Matrix3x2F::Identity());
        comp_dc->BeginDraw();
        if (!fully_usable_opaque_coverage) {
            if (bg_is_video) comp_dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 1.f));
            else {
                const COLORREF bg = GetSysColor(COLOR_DESKTOP);
                comp_dc->Clear(D2D1::ColorF(GetRValue(bg) / 255.f, GetGValue(bg) / 255.f, GetBValue(bg) / 255.f, 1.f));
            }
            RECT c{};
            const bool have_c = bg_bmp && (bg_screen_override ? (c = *bg_screen_override, RectValid(c))
                                                              : ComputeWallpaperRect(owner, owner_screen, bg_bmp, bg_fill, c));
            if (have_c) {
                comp_dc->DrawBitmap(bg_bmp, {float(c.left - owner_screen.left), float(c.top - owner_screen.top),
                    float(c.right - owner_screen.left), float(c.bottom - owner_screen.top)}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        } else comp_dc->Clear(D2D1::ColorF(0, 0.f));
        for (const auto& s : ActiveSlots()) {
            if (!s || !s->Drawable()) continue;
            const RECT& f = RectValid(s->crop_screen) ? s->crop_screen : s->target.frame;
            const D2D1_RECT_F dst{float(f.left - owner_screen.left), float(f.top - owner_screen.top), float(f.right - owner_screen.left), float(f.bottom - owner_screen.top)};
            const D2D1_RECT_F src{0.f, 0.f, float(s->bmp_w), float(s->bmp_h)};
            comp_dc->DrawBitmap(s->bitmap.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
        }
        const HRESULT hr = comp_dc->EndDraw(); comp_dc->SetTarget(nullptr);
        return SUCCEEDED(hr);
    }

    ID2D1Bitmap1* Publish(ID2D1Bitmap1* bmp, const RECT& out_rc, const RECT& owner_rc, bool bump, RECT& res) noexcept {
        active_output_bmp = bmp; active_output_screen = out_rc; last_owner_screen = owner_rc; valid = true;
        if (bump || frame_generation == 0) ++frame_generation;
        res = out_rc; return bmp;
    }
};

bool BorderlessWindowCaptureSupported() noexcept {
    static const bool kSupported = []() noexcept {
        const unsigned build = os::TrueWindowsBuild();
        if (build < 19043u) return false;
        bool wgc_ok = false;
        try { wgc_ok = wc::GraphicsCaptureSession::IsSupported(); } catch (...) {}
        const bool border_ok = HasWinRtProp(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired");
        return BorderlessWgcEligible(build, wgc_ok, border_ok);
    }();
    return kSupported;
}

std::wstring ResolveDesktopWallpaperPath() noexcept {
    if (auto poster = QueryVideoWallpaperPosterPath(); !poster.empty()) return poster;
    try {
        wchar_t buf[MAX_PATH * 2]{};
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(buf)), buf, 0) && buf[0]) {
            return std::wstring(buf);
        }
    } catch (...) {}
    return {};
}

WindowUnderlaySource::WindowUnderlaySource() = default;
WindowUnderlaySource::~WindowUnderlaySource() = default;
void WindowUnderlaySource::Reset() noexcept { impl_.reset(); }
uint64_t WindowUnderlaySource::FrameGeneration() const noexcept { return impl_ ? impl_->frame_generation : 0u; }
bool WindowUnderlaySource::CopyWallpaperGrid(ID2D1Bitmap1* shown, const RECT& client, uint32_t* out, size_t count) const noexcept {
    if (!impl_ || !shown || !out || impl_->slot_count != 1 || impl_->active_output_bmp != shown) return false;
    const auto& slot = impl_->slots[0];
    if (!slot || !slot->wallpaper || !slot->fast_exact_size || slot->bitmap.Get() != shown ||
        !EqualRect(&slot->crop_screen, &client) || !slot->Drawable()) return false;
    const auto& grid = slot->wallpaper->uploaded_grid;
    if (count != grid.size()) return false;
    std::copy(grid.begin(), grid.end(), out);
    return true;
}
bool WindowUnderlaySource::WallpaperLoaded() const noexcept { return impl_ && (impl_->wallpaper_bmp != nullptr || impl_->shared_video.Drawable()); }

void WindowUnderlaySource::SetWakeEvent(HANDLE event) noexcept {
    try {
        if (!event || event == INVALID_HANDLE_VALUE) {
            if (wake_target_) wake_target_->Set(nullptr);
            return;
        }
        if (!wake_target_) wake_target_ = std::make_shared<detail::UnderlayWakeTarget>();
        wake_target_->Set(event);
    } catch (...) {}
}

void WindowUnderlaySource::TrimOversizedBuffers() noexcept {
    if (!impl_) return;
    auto& p = *impl_;
    if (p.composite_bmp && p.active_output_bmp != p.composite_bmp.Get()) p.DropComposite();
    bool trimmed = false;
    {
        ID2D1Bitmap1* prev_vid = p.shared_video.Bitmap();
        const bool was_active = prev_vid && p.active_output_bmp == prev_vid;
        if (p.shared_video.TrimIfOversized(p.gpu.Get(), p.d3d_ctx.Get(), p.comp_dc.Get(), p.last_owner, p.last_owner_screen)) {
            trimmed = true;
            if (was_active) {
                p.active_output_bmp = p.shared_video.Drawable() ? p.shared_video.Bitmap() : nullptr;
                p.shared_video.GetScreenRect(p.active_output_screen);
            }
        }
    }
    for (auto& s : p.ActiveSlots()) {
        if (!s) continue;
        const bool was_active = (p.active_output_bmp == s->bitmap.Get());
        if (s->TrimIfOversized(p.gpu.Get(), p.d3d_ctx.Get(), p.comp_dc.Get(), p.last_owner_screen)) {
            trimmed = true;
            if (was_active) { p.active_output_bmp = s->has_frame ? s->bitmap.Get() : nullptr; p.active_output_screen = s->crop_screen; }
        }
    }
    if (trimmed) ++p.frame_generation;
}

bool WindowUnderlaySource::HasPendingFirstFrame() const noexcept {
    if (!impl_ || impl_->uncapturable || impl_->paused_by_occlusion || impl_->active_output_bmp) {
        return false;
    }
    const auto& p = *impl_;
    for (size_t i = 0; i < p.slot_count; ++i) {
        const auto* s = p.slots[i].get();
        if (s && !s->Drawable() && (s->wgc || s->probe || !s->wgc_attempted || (s->wallpaper && s->wallpaper->Pending()))) return true;
    }
    if (!p.all_opaque_covered && !p.shared_video.Drawable() && p.wallpaper_job) {
        return true;
    }
    return false;
}

bool WindowUnderlaySource::PollChanged(HWND owner, const RECT* override_window_rect) noexcept {
    if (!owner) return impl_ != nullptr;
    const auto policy = impl_ ? impl_->last_self_policy : UnderlaySelfPolicy::Block;
    RECT owner_screen{}; TargetList targets{}; bool all_opaque = false, uncapt = false, occluded = false;
    if (!CollectUnderlayTargets(owner, BorderlessWindowCaptureSupported(), override_window_rect, owner_screen, targets, all_opaque, uncapt, occluded, policy)) return impl_ != nullptr;
    if (!impl_) return !occluded;

    auto& p = *impl_;
    if (occluded) {
        if (++p.occluded_poll_strikes >= 2u && !p.paused_by_occlusion) {
            for (auto& s : p.ActiveSlots()) if (s && (s->Active() || s->probe)) { s->CloseWgc(); s->wgc_attempted = s->wgc_failed = false; }
            p.ReleaseSharedVideo();
            p.paused_by_occlusion = true;
        }
        return false;
    }
    p.occluded_poll_strikes = 0;
    if (p.paused_by_occlusion) { p.paused_by_occlusion = false; p.targets_dirty = true; return true; }
    if (!EqualRect(&owner_screen, &p.last_owner_screen) || all_opaque != p.all_opaque_covered ||
        uncapt != p.uncapturable || !targets.SameBoundsAs(p.last_targets)) { p.targets_dirty = true; return true; }
    const ULONGLONG now = GetTickCount64();
    p.last_scan_tick = now; // PollChanged just verified Z-order cleanly; suppress redundant Update() rescan overlap.
    if (!all_opaque && !uncapt && !HasTestUnderlayOverride() &&
        p.shared_video.PollChanged(p.has_adapter_luid ? &p.adapter_luid : nullptr)) return true;
    if (p.wallpaper_job && (p.wallpaper_job->ready.load(std::memory_order_acquire) || p.wallpaper_job->failed.load(std::memory_order_acquire))) return true;
    if (!all_opaque && !uncapt && !p.shared_video.Drawable() && p.wallpaper_checked_tick && now - p.wallpaper_checked_tick >= 3000u) {
        if (QueryWallpaperKey() != p.wallpaper_key) return true;
        p.wallpaper_checked_tick = now;
    }
    for (const auto& s : p.ActiveSlots()) {
        if (!s) continue;
        if (s->probe && s->probe->ready.load(std::memory_order_acquire)) return true;
        if (s->wallpaper) {
            if (s->wallpaper->Changed()) return true;
        } else if (s->wgc) {
            const auto& sig = *s->wgc->signal;
            if (sig.closed.load(std::memory_order_acquire) || sig.gate.deferred_frame.load(std::memory_order_acquire) ||
                sig.gate.generation.load(std::memory_order_acquire) != s->consumed_gen) return true;
        } else if (s->wgc_failed && now >= s->retry_wgc_at) return true;
    }
    return false;
}

ID2D1Bitmap1* WindowUnderlaySource::Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc,
                                           UINT message, unsigned fps, bool active, RECT& result,
                                           const RECT* override_window_rect, bool ignore_self_windows) noexcept {
    return Update(owner, gpu, dc, message, fps, active, result, override_window_rect,
                  ignore_self_windows ? UnderlaySelfPolicy::IgnoreSelfPid : UnderlaySelfPolicy::Block);
}

ID2D1Bitmap1* WindowUnderlaySource::Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc,
                                           UINT message, unsigned fps, bool active, RECT& result,
                                           const RECT* override_window_rect, UnderlaySelfPolicy self_policy) noexcept {
    result = {};
    try {
        const bool has_wake = (wake_target_ && wake_target_->HasEvent());
        RECT owner_screen{};
        if (!active || !gpu || !dc || (!message && !has_wake) || !UnderlaySupportedOnBuild(os::TrueWindowsBuild()) ||
            !ResolveOwnerScreenRect(owner, override_window_rect, owner_screen)) { Reset(); return nullptr; }
        const UINT rw = static_cast<UINT>(RectW(owner_screen)), rh = static_cast<UINT>(RectH(owner_screen));
        if (!rw || !rh || rw > kMaxCompositeEdge || rh > kMaxCompositeEdge) { Reset(); return nullptr; }

        fps = detail::UnderlayPacingGate::NormalizeRate(fps);
        if (impl_ && (impl_->gpu.Get() != gpu || impl_->caller_dc.Get() != dc || impl_->last_owner != owner ||
                      impl_->last_msg != message || impl_->last_self_policy != self_policy)) Reset();
        if (!impl_) {
            if (!wake_target_) wake_target_ = std::make_shared<detail::UnderlayWakeTarget>();
            auto p = std::make_unique<Impl>();
            p->gpu = gpu; gpu->GetImmediateContext(&p->d3d_ctx); p->caller_dc = dc; p->last_owner = owner; p->last_msg = message; p->last_fps = fps;
            p->last_self_policy = self_policy;
            p->wake_target = wake_target_;
            p->shared_video.wake_target = wake_target_;
            p->has_adapter_luid = QueryDeviceAdapterLuid(gpu, p->adapter_luid);
            ComPtr<ID2D1Device> d2d_dev; dc->GetDevice(&d2d_dev);
            if (!p->d3d_ctx || !d2d_dev || FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &p->comp_dc))) return nullptr;
            impl_ = std::move(p);
        }

        auto& p = *impl_;
        const bool fps_changed = (p.last_fps != fps);
        p.last_fps = fps; p.paused_by_occlusion = false; p.occluded_poll_strikes = 0;

        const ULONGLONG now = GetTickCount64();
        const HMONITOR cur_mon = ResolveMonitor(owner, owner_screen);
        const bool monitor_changed = (cur_mon != p.last_monitor);
        const bool moved = !p.valid || !EqualRect(&owner_screen, &p.last_owner_screen);
        bool layout_changed = moved;
        const bool need_scan = !p.valid || p.targets_dirty || monitor_changed ||
                               (moved && (now - p.last_scan_tick >= kDragScanIntervalMs)) ||
                               (!moved && (now - p.last_scan_tick >= kIdleScanIntervalMs));
        if (need_scan) {
            TargetList targets{}; RECT scanned{}; bool all_opaque = false, uncapt = false, occluded = false;
            if (!CollectUnderlayTargets(owner, BorderlessWindowCaptureSupported(), override_window_rect, scanned, targets, all_opaque, uncapt, occluded, self_policy)) { Reset(); return nullptr; }
            owner_screen = scanned;
            layout_changed = moved || all_opaque != p.all_opaque_covered || uncapt != p.uncapturable || !targets.SameBoundsAs(p.last_targets);
            p.last_scan_tick = now; p.last_monitor = cur_mon; p.targets_dirty = false;
            p.all_opaque_covered = all_opaque; p.uncapturable = uncapt; p.last_targets = targets;
            if (uncapt) p.ClearSlots();
        }

        if (p.uncapturable) { p.ReleaseSharedVideo(); p.ReleaseWallpaper(); p.DropComposite(); p.last_owner_screen = owner_screen; p.valid = true; p.active_output_bmp = nullptr; return nullptr; }
        const bool had_shared_video = p.shared_video.Drawable();
        bool video_updated = false;
        if (p.all_opaque_covered) { p.ReleaseSharedVideo(); p.ReleaseWallpaper(); }
        else {
            ID2D1Bitmap1* prev_vid = p.shared_video.Bitmap();
            if (!HasTestUnderlayOverride()) {
                video_updated = p.shared_video.Update(gpu, p.d3d_ctx.Get(), p.comp_dc.Get(),
                    p.has_adapter_luid ? &p.adapter_luid : nullptr, owner, owner_screen, message, fps);
            } else p.ReleaseSharedVideo();
            if (p.active_output_bmp && prev_vid && p.active_output_bmp == prev_vid && p.shared_video.Bitmap() != prev_vid) p.active_output_bmp = nullptr;
            if (p.shared_video.Drawable()) p.ReleaseWallpaper();
            else p.RefreshWallpaper(owner, owner_screen, message, !p.valid || (!p.wallpaper_bmp && !p.wallpaper_job && !p.wallpaper_failed && !p.wallpaper_key.path.empty()));
        }

        // A ready shared video replaces the wallpaper host, never the windows above it.
        const bool base_changed = p.last_targets.HasWallpaperHost() && had_shared_video != p.shared_video.Drawable();
        if (need_scan || base_changed) {
            p.SyncSlots(p.last_targets, owner_screen, moved, owner, message, fps);
            layout_changed |= base_changed;
        } else {
            for (auto& s : p.ActiveSlots()) {
                if (!s || !s->wgc) continue;
                if (fps_changed) s->SetRate(fps);
                if (moved) s->wgc->signal->UpdateWatchGeometry(s->target.frame, owner_screen, false);
            }
            p.StartPendingWgc(owner_screen, owner, message, fps);
        }
        const bool single_fast = (p.slot_count == 1u && p.slots[0] && p.slots[0]->target.opaque_full && p.slots[0]->Active());
        bool updated = std::exchange(p.wallpaper_dirty, false) || video_updated;
        unsigned ready_mask = 0, slot_index = 0;
        for (auto& s : p.ActiveSlots()) {
            if (s && s->Active()) {
                if (s->PumpWgcFrame(gpu, p.d3d_ctx.Get(), p.winrt_d3d, p.comp_dc.Get(), fps, owner_screen, single_fast)) updated = true;
                else if (s->wgc && (!s->has_frame || (moved && !RectContains(s->crop_screen, owner_screen))) && p.EnsureWinRtDevice()) s->RetriggerStatic(p.winrt_d3d, owner_screen);
            }
            if (s && s->Drawable()) ready_mask |= 1u << slot_index;
            ++slot_index;
        }
        // Invalidate the composite when any slot becomes drawable or loses its
        // frame (even when the total number of usable slots stays unchanged).
        updated |= ready_mask != std::exchange(p.last_ready_mask, ready_mask);
        const bool bg_is_video = p.shared_video.Drawable();
        ID2D1Bitmap1* bg_bmp = bg_is_video ? p.shared_video.Bitmap() : p.wallpaper_bmp.Get();
        const uint32_t bg_fill = bg_is_video ? p.shared_video.FillMode() : 0u;
        const bool wall_ready = p.all_opaque_covered || bg_bmp != nullptr || (p.wallpaper_key.path.empty() && !p.wallpaper_job && !p.wallpaper_failed);
        // A ghost/protected/unresponsive lower window must not discard a
        // valid frame from a closer window. Pending or failed slots retry
        // normally and join this composite as soon as frames arrive.
        if (!detail::CanPublishUnderlay(p.slot_count, ready_mask, wall_ready)) {
            p.last_owner_screen = owner_screen; p.valid = true; p.active_output_bmp = nullptr; p.DropComposite();
            return nullptr;
        }
        if (single_fast && ready_mask == 1u && p.slots[0]->fast_exact_size && RectValid(p.slots[0]->crop_screen)) {
            auto& s = *p.slots[0]; p.DropComposite();
            return p.Publish(s.bitmap.Get(), s.crop_screen, owner_screen, updated || p.active_output_bmp != s.bitmap.Get() || !EqualRect(&p.active_output_screen, &s.crop_screen), result);
        }
        RECT video_screen{};
        const bool have_video_screen = bg_is_video && p.shared_video.GetScreenRect(video_screen);
        if (!p.all_opaque_covered && ready_mask == 0 && bg_bmp) {
            RECT c{};
            const bool have_c = bg_is_video ? (have_video_screen ? (c = video_screen, true) : false)
                                            : ComputeWallpaperRect(owner, owner_screen, bg_bmp, bg_fill, c);
            if (have_c && RectContains(c, owner_screen)) {
                p.DropComposite();
                return p.Publish(bg_bmp, c, owner_screen, updated || p.active_output_bmp != bg_bmp || !EqualRect(&p.active_output_screen, &c), result);
            }
        }
        if (layout_changed || updated || !p.composite_bmp || p.active_output_bmp != p.composite_bmp.Get()) {
            RECT comp_screen{};
            if (!p.Composite(owner, owner_screen, bg_bmp, bg_fill, bg_is_video,
                             have_video_screen ? &video_screen : nullptr,
                             detail::UseOpaqueCoverageWithoutBase(p.all_opaque_covered, ready_mask, p.slot_count),
                             comp_screen)) return nullptr;
            return p.Publish(p.composite_bmp.Get(), comp_screen, owner_screen, true, result);
        }
        if (p.valid && p.composite_bmp) { result = p.active_output_screen; return p.composite_bmp.Get(); }
    } catch (...) { Reset(); }
    return nullptr;
}

} // namespace pulse::ui
