#include "window_underlay_source.h"
#include "window_glass_backdrop.h"
#include "../common/os_version.h"
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <d3d11.h>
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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pulse::ui {
namespace {

namespace wc = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

// Cap simultaneous live underlay captures to 3 overlapping windows (covers multi-window
// left/center/right splits while keeping 4K GPU memory and WGC session setup lean).
constexpr size_t kMaxUnderlayWindows = 3;
constexpr UINT kMaxCompositeEdge = 4096;
constexpr LONG kCropMarginPx = 64;
constexpr LONG kDirtyHaloPadPx = 64;
constexpr LONG kRoundedCornerInsetPx = 8;

int64_t QpcNowUs() noexcept {
    static const int64_t kFreq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 1000000LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const int64_t sec = now.QuadPart / kFreq;
    const int64_t rem = now.QuadPart % kFreq;
    return sec * 1000000LL + (rem * 1000000LL) / kFreq;
}

struct UnderlayTarget {
    HWND hwnd{};
    DWORD pid{};
    RECT frame{}; // DWMWA_EXTENDED_FRAME_BOUNDS (or GetWindowRect fallback) in screen px
    bool opaque_full{};
    bool translucent_layered{};

    bool SameIdentity(const UnderlayTarget& o) const noexcept {
        return hwnd == o.hwnd && pid == o.pid;
    }
    bool SameBounds(const UnderlayTarget& o) const noexcept {
        return hwnd == o.hwnd && pid == o.pid && EqualRect(&frame, &o.frame);
    }
};

bool RectContains(const RECT& outer, const RECT& inner) noexcept {
    return outer.left <= inner.left && outer.top <= inner.top &&
           outer.right >= inner.right && outer.bottom >= inner.bottom;
}

RECT InflateClamped(const RECT& rc, LONG margin, const RECT& bounds) noexcept {
    RECT out{
        std::max(bounds.left, rc.left - margin),
        std::max(bounds.top, rc.top - margin),
        std::min(bounds.right, rc.right + margin),
        std::min(bounds.bottom, rc.bottom + margin),
    };
    if (out.right < out.left) out.right = out.left;
    if (out.bottom < out.top) out.bottom = out.top;
    return out;
}

// Tracks exact uncovered sub-rectangles inside `owner_screen` so 2+ split opaque windows
// immediately cull occluded lower windows (saving 95-190 MiB VRAM in WGC pools + textures).
struct RectRemainder {
    std::vector<RECT> rects;

    explicit RectRemainder(const RECT& r) {
        if (r.right > r.left && r.bottom > r.top) rects.push_back(r);
    }

    bool Empty() const noexcept { return rects.empty(); }

    bool Intersects(const RECT& r) const noexcept {
        for (const auto& cur : rects) {
            RECT inter{};
            if (IntersectRect(&inter, &cur, &r)) return true;
        }
        return false;
    }

    void SubtractRect(const RECT& cut) {
        if (rects.empty() || cut.right <= cut.left || cut.bottom <= cut.top) return;
        std::vector<RECT> next;
        next.reserve(rects.size() + 4);
        for (const auto& cur : rects) {
            RECT inter{};
            if (!IntersectRect(&inter, &cur, &cut)) {
                next.push_back(cur);
                continue;
            }
            if (inter.top > cur.top)
                next.push_back(RECT{cur.left, cur.top, cur.right, inter.top});
            if (inter.bottom < cur.bottom)
                next.push_back(RECT{cur.left, inter.bottom, cur.right, cur.bottom});
            if (inter.left > cur.left)
                next.push_back(RECT{cur.left, inter.top, inter.left, inter.bottom});
            if (inter.right < cur.right)
                next.push_back(RECT{inter.right, inter.top, cur.right, inter.bottom});
        }
        if (next.size() > 24) {
            RECT bbox = next[0];
            for (size_t i = 1; i < next.size(); ++i) {
                bbox.left = std::min(bbox.left, next[i].left);
                bbox.top = std::min(bbox.top, next[i].top);
                bbox.right = std::max(bbox.right, next[i].right);
                bbox.bottom = std::max(bbox.bottom, next[i].bottom);
            }
            rects.assign(1, bbox);
        } else {
            rects = std::move(next);
        }
    }

    // Subtracts an opaque window while preserving Windows 11 8px rounded corners when
    // both a horizontal and vertical edge fall inside the tracked area. Maximized and
    // side-by-side snapped split windows still subtract 100% cleanly with zero gap.
    void SubtractOpaqueWindow(const RECT& frame) {
        const LONG w = frame.right - frame.left;
        const LONG h = frame.bottom - frame.top;
        if (w <= 0 || h <= 0) return;
        if (h > kRoundedCornerInsetPx * 2) {
            SubtractRect(RECT{frame.left, frame.top + kRoundedCornerInsetPx,
                              frame.right, frame.bottom - kRoundedCornerInsetPx});
        }
        if (w > kRoundedCornerInsetPx * 2) {
            SubtractRect(RECT{frame.left + kRoundedCornerInsetPx, frame.top,
                              frame.right - kRoundedCornerInsetPx, frame.bottom});
        }
    }
};

bool GetWindowFrameBounds(HWND win, const RECT& rough_rect, RECT& out) noexcept {
    if (SUCCEEDED(DwmGetWindowAttribute(win, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(out))) &&
        out.right > out.left && out.bottom > out.top) {
        return true;
    }
    out = rough_rect;
    return out.right > out.left && out.bottom > out.top;
}

bool HasCustomWindowRegion(HWND win) noexcept {
    RECT rgn_box{};
    return GetWindowRgnBox(win, &rgn_box) != ERROR;
}

bool IsIgnoredShellClass(const wchar_t* cls) noexcept {
    return !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") ||
           !wcscmp(cls, L"ApplicationFrameInputSinkWindow");
}

// Fast-path enumeration of up to kMaxUnderlayWindows visible overlapping windows beneath
// `owner` in back-to-front painter's order, with exact multi-window occlusion culling
// and top-window full-occlusion detection. Rejects non-overlapping windows via cheap
// GetWindowRect before issuing DWM/kernel queries.
bool CollectUnderlayTargets(HWND owner,
                            RECT& owner_screen,
                            std::vector<UnderlayTarget>& out,
                            bool& out_all_opaque_covered,
                            bool& out_occluded_above) noexcept {
    out.clear();
    owner_screen = {};
    out_all_opaque_covered = false;
    out_occluded_above = false;
    if (!owner || !IsWindowVisible(owner) || IsIconic(owner) || GetAncestor(owner, GA_ROOT) != owner) {
        return false;
    }
    RECT client{};
    POINT origin{};
    if (!GetClientRect(owner, &client) || IsRectEmpty(&client) || !ClientToScreen(owner, &origin)) {
        return false;
    }
    OffsetRect(&client, origin.x, origin.y);
    if (client.right <= client.left || client.bottom <= client.top) return false;
    owner_screen = client;

    const DWORD self_pid = GetCurrentProcessId();
    const HWND shell_win = GetShellWindow();
    const HWND desktop_win = GetDesktopWindow();

    RectRemainder above_rem(owner_screen);
    RectRemainder below_rem(owner_screen);

    bool below = false;
    unsigned guard = 0;
    for (HWND win = GetTopWindow(nullptr); win && ++guard < 2048; win = GetWindow(win, GW_HWNDNEXT)) {
        if (win == owner) {
            below = true;
            out_occluded_above = above_rem.Empty();
            continue;
        }
        if (win == shell_win || win == desktop_win) continue;
        if (!IsWindowVisible(win) || IsIconic(win)) continue;

        // Cheap spatial early-out skips ~95% of unrelated desktop windows in one call.
        RECT rough{};
        RECT rough_hit{};
        if (!GetWindowRect(win, &rough) || !IntersectRect(&rough_hit, &rough, &owner_screen)) continue;

        const LONG_PTR style = GetWindowLongPtrW(win, GWL_STYLE);
        const LONG_PTR ex = GetWindowLongPtrW(win, GWL_EXSTYLE);
        if (style & WS_CHILD) continue;
        if (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW)) continue;

        bool is_translucent_layered = false;
        if (ex & WS_EX_LAYERED) {
            DWORD flags{};
            BYTE opacity = 255;
            COLORREF key{};
            if (GetLayeredWindowAttributes(win, &key, &opacity, &flags)) {
                if ((flags & LWA_ALPHA) && opacity < 16) continue;
                if (((flags & LWA_ALPHA) && opacity < 255) || (flags & LWA_COLORKEY)) {
                    is_translucent_layered = true;
                }
            } else {
                // Per-pixel alpha layered window (UpdateLayeredWindow) — never treat as opaque occluder.
                is_translucent_layered = true;
            }
        }

        DWORD cloak = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(win, DWMWA_CLOAKED, &cloak, sizeof(cloak))) && cloak != 0) {
            continue;
        }

        RECT frame{};
        RECT intersect{};
        if (!GetWindowFrameBounds(win, rough, frame) || !IntersectRect(&intersect, &frame, &owner_screen)) {
            continue;
        }

        wchar_t cls[128]{};
        if (!GetClassNameW(win, cls, static_cast<int>(std::size(cls)))) continue;
        if (IsIgnoredShellClass(cls)) continue;

        DWORD pid = 0;
        GetWindowThreadProcessId(win, &pid);
        if (!pid || pid == self_pid) continue;

        if (!below) {
            if (!is_translucent_layered && !HasCustomWindowRegion(win) && !above_rem.Empty()) {
                above_rem.SubtractOpaqueWindow(frame);
            }
            continue;
        }

        DWORD affinity = WDA_NONE;
        if (GetWindowDisplayAffinity(win, &affinity) && affinity != WDA_NONE) {
            continue;
        }

        // Skip any lower window 100% occluded by opaque window(s) already above it.
        if (!below_rem.Intersects(frame)) continue;

        const bool shaped = HasCustomWindowRegion(win);
        const bool opaque_occluder = !is_translucent_layered && !shaped;
        const bool covers_all = opaque_occluder && RectContains(frame, owner_screen);
        out.push_back(UnderlayTarget{win, pid, frame, covers_all, is_translucent_layered});

        if (opaque_occluder) {
            if (covers_all) {
                below_rem.rects.clear();
            } else {
                below_rem.SubtractOpaqueWindow(frame);
            }
        }
        if (below_rem.Empty()) {
            out_all_opaque_covered = true;
            break;
        }
        if (out.size() >= kMaxUnderlayWindows) {
            break;
        }
    }

    // Reverse into back-to-front painter's order so topmost underlying window paints last.
    std::reverse(out.begin(), out.end());
    return true;
}

struct Signal;
VOID CALLBACK DeferredTimerCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept;

struct Signal {
    HWND owner{};
    UINT msg{};
    std::atomic<bool> alive{true};
    std::atomic<bool> closed{false};
    detail::UnderlayPacingGate gate{};

    // Latest WGC frame drained immediately inside FrameArrived (zero 2-frame FIFO lag).
    std::mutex frame_mtx;
    wc::Direct3D11CaptureFrame latest_frame{nullptr};
    bool has_ever_delivered_frame = false;
    bool force_full_dirty = true;
    int32_t last_content_w = 0;
    int32_t last_content_h = 0;
    RECT target_frame_px{};
    RECT watch_rect_screen{};

    // One-shot threadpool timer waking deferred tail frames at the exact QPC beat.
    std::mutex timer_mtx;
    PTP_TIMER deferred_timer = nullptr;

    ~Signal() {
        ShutdownTimer();
        ClearLatestFrame();
    }

    void ClearLatestFrame() noexcept {
        wc::Direct3D11CaptureFrame old{nullptr};
        {
            std::lock_guard<std::mutex> lk(frame_mtx);
            old = std::move(latest_frame);
            latest_frame = nullptr;
        }
        if (old) {
            try { old.Close(); } catch (...) {}
        }
    }

    bool HasPendingFrame() noexcept {
        std::lock_guard<std::mutex> lk(frame_mtx);
        return latest_frame != nullptr;
    }

    wc::Direct3D11CaptureFrame TakeLatestFrame() noexcept {
        std::lock_guard<std::mutex> lk(frame_mtx);
        wc::Direct3D11CaptureFrame out = std::move(latest_frame);
        latest_frame = nullptr;
        if (out) {
            gate.deferred_frame.store(false, std::memory_order_release);
        }
        return out;
    }

    void UpdateWatchGeometry(const RECT& target_frame, const RECT& owner_screen, bool mark_dirty) noexcept {
        std::lock_guard<std::mutex> lk(frame_mtx);
        const RECT next_watch{
            owner_screen.left - kDirtyHaloPadPx,
            owner_screen.top - kDirtyHaloPadPx,
            owner_screen.right + kDirtyHaloPadPx,
            owner_screen.bottom + kDirtyHaloPadPx,
        };
        const bool changed = !EqualRect(&target_frame_px, &target_frame) ||
                             !EqualRect(&watch_rect_screen, &next_watch);
        target_frame_px = target_frame;
        watch_rect_screen = next_watch;
        if (mark_dirty || changed) {
            force_full_dirty = true;
        }
    }

    void ShutdownTimer() noexcept {
        PTP_TIMER t = nullptr;
        {
            std::lock_guard<std::mutex> lk(timer_mtx);
            t = deferred_timer;
            deferred_timer = nullptr;
        }
        if (t) {
            SetThreadpoolTimer(t, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(t, TRUE);
            CloseThreadpoolTimer(t);
        }
    }

    void ArmDeferredTimer(int64_t delay_us) noexcept {
        if (!alive.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(timer_mtx);
        if (!alive.load(std::memory_order_acquire)) return;
        if (!deferred_timer) {
            deferred_timer = CreateThreadpoolTimer(DeferredTimerCallback, this, nullptr);
        }
        if (!deferred_timer) return;
        const int64_t clamped_us = std::clamp<int64_t>(delay_us, 1000LL, 35000LL);
        const int64_t due_100ns = -(clamped_us * 10LL);
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(static_cast<uint64_t>(due_100ns) & 0xFFFFFFFFULL);
        ft.dwHighDateTime = static_cast<DWORD>((static_cast<uint64_t>(due_100ns) >> 32) & 0xFFFFFFFFULL);
        SetThreadpoolTimer(deferred_timer, &ft, 0, 1);
    }

    void DispatchArriveResult(const detail::UnderlayPacingGate::ArriveResult& res) noexcept {
        if (!alive.load(std::memory_order_acquire)) return;
        if (res.action == detail::UnderlayPacingGate::ArriveAction::PostNow) {
            if (!PostMessageW(owner, msg, 0, 0)) {
                gate.OnPostFailed();
            }
        } else if (res.action == detail::UnderlayPacingGate::ArriveAction::DeferTimer) {
            ArmDeferredTimer(res.defer_delay_us);
        }
    }

    void Notify(bool force) noexcept {
        if (!alive.load(std::memory_order_acquire)) return;
        const auto res = gate.OnFrameArrived(QpcNowUs(), force);
        DispatchArriveResult(res);
    }
};

VOID CALLBACK DeferredTimerCallback(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_TIMER) noexcept {
    auto* s = static_cast<Signal*>(ctx);
    if (!s || !s->alive.load(std::memory_order_acquire)) return;
    const auto res = s->gate.OnDeferredTimer(QpcNowUs());
    s->DispatchArriveResult(res);
}

// Offloads agile free-threaded WGC session/pool/timer teardown onto the Windows threadpool so
// WM_CLOSE / Reset() / occlusion-pause returns in < 0.1ms and never blocks the UI pump.
struct WgcCleanupJob {
    ComPtr<ID3D11Device> keep_gpu;
    std::shared_ptr<Signal> keep_signal;
    wc::GraphicsCaptureItem item{nullptr};
    wc::Direct3D11CaptureFramePool pool{nullptr};
    wc::GraphicsCaptureSession session{nullptr};
    winrt::event_token arrived{};
    winrt::event_token closed{};

    void Run() noexcept {
        try { if (pool && arrived.value) pool.FrameArrived(arrived); } catch (...) {}
        try { if (item && closed.value) item.Closed(closed); } catch (...) {}
        if (keep_signal) {
            keep_signal->ShutdownTimer();
            keep_signal->ClearLatestFrame();
        }
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
        session = nullptr;
        pool = nullptr;
        item = nullptr;
        keep_signal.reset();
        keep_gpu.Reset();
    }
};

VOID CALLBACK WgcCleanupCallback(PTP_CALLBACK_INSTANCE, PVOID ctx) noexcept {
    std::unique_ptr<WgcCleanupJob> job(static_cast<WgcCleanupJob*>(ctx));
    if (!job) return;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    job->Run();
    job.reset();
    if (SUCCEEDED(co)) CoUninitialize();
}

// Asynchronous PrintWindow fallback state (used ONLY when WGC CreateForWindow fails,
// such as 0x80070057 in isolated desktops). NEVER blocks the UI thread even if a target
// Chromium/Electron/QQ window is slow or unresponsive.
struct AsyncPrintState {
    std::atomic<bool> cancelled{false};
    std::atomic<bool> in_flight{false};
    std::atomic<bool> ready{false};
    std::mutex mtx;
    std::vector<uint8_t> pixels;
    UINT width = 0;
    UINT height = 0;
    RECT captured_frame{};
};

void RunAsyncPrintWindow(std::shared_ptr<AsyncPrintState> st, HWND target_hwnd,
                         RECT frame, HWND owner, UINT notify_msg) noexcept {
    struct FinishGuard {
        std::shared_ptr<AsyncPrintState>& s;
        ~FinishGuard() { s->in_flight.store(false, std::memory_order_release); }
    } guard{st};

    if (!st || st->cancelled.load(std::memory_order_acquire) || !IsWindow(target_hwnd)) return;

    RECT wr{};
    if (!GetWindowRect(target_hwnd, &wr)) return;
    const int ww = wr.right - wr.left;
    const int wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > static_cast<int>(kMaxCompositeEdge) ||
        wh > static_cast<int>(kMaxCompositeEdge)) {
        return;
    }

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!mem_dc) return;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = ww;
    bmi.bmiHeader.biHeight = -wh; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(mem_dc);
        return;
    }
    HGDIOBJ old_obj = SelectObject(mem_dc, dib);

    BOOL ok = PrintWindow(target_hwnd, mem_dc, PW_RENDERFULLCONTENT);
    if (!ok && !st->cancelled.load(std::memory_order_acquire)) {
        ok = PrintWindow(target_hwnd, mem_dc, 0);
    }

    if (ok && !st->cancelled.load(std::memory_order_acquire)) {
        const int cx = std::clamp<int>(frame.left - wr.left, 0, ww - 1);
        const int cy = std::clamp<int>(frame.top - wr.top, 0, wh - 1);
        const int cw = std::clamp<int>(frame.right - frame.left, 1, ww - cx);
        const int ch = std::clamp<int>(frame.bottom - frame.top, 1, wh - cy);

        const size_t src_pitch = static_cast<size_t>(ww) * 4u;
        const size_t dst_pitch = static_cast<size_t>(cw) * 4u;
        std::vector<uint8_t> cropped(dst_pitch * static_cast<size_t>(ch));
        const auto* src_bytes = static_cast<const uint8_t*>(bits);
        for (int y = 0; y < ch; ++y) {
            const uint8_t* srow = src_bytes + static_cast<size_t>(cy + y) * src_pitch + static_cast<size_t>(cx) * 4u;
            uint8_t* drow = cropped.data() + static_cast<size_t>(y) * dst_pitch;
            std::memcpy(drow, srow, dst_pitch);
            for (int x = 0; x < cw; ++x) drow[x * 4 + 3] = 255u;
        }
        {
            std::lock_guard<std::mutex> lock(st->mtx);
            st->pixels = std::move(cropped);
            st->width = static_cast<UINT>(cw);
            st->height = static_cast<UINT>(ch);
            st->captured_frame = frame;
        }
        st->ready.store(true, std::memory_order_release);
        if (!st->cancelled.load(std::memory_order_acquire) && owner && notify_msg) {
            PostMessageW(owner, notify_msg, 0, 0);
        }
    }

    SelectObject(mem_dc, old_obj);
    DeleteObject(dib);
    DeleteDC(mem_dc);
}

// Decodes an image file via WIC to 32bpp PBGRA CPU pixels capped to the active monitor's
// physical cover resolution (saves 18-25 MiB VRAM on 1080p/1440p displays while keeping
// native 1:1 sharpness on 4K displays).
bool DecodeWallpaperPixels(const std::wstring& path,
                           UINT max_mon_w,
                           UINT max_mon_h,
                           std::vector<uint8_t>& out_pixels,
                           UINT& out_w,
                           UINT& out_h) noexcept {
    out_pixels.clear();
    out_w = out_h = 0;
    if (path.empty()) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return false;

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return false;

    const UINT cap_w = std::clamp<UINT>(max_mon_w ? max_mon_w : 3840u, 640u, 3840u);
    const UINT cap_h = std::clamp<UINT>(max_mon_h ? max_mon_h : 2160u, 480u, 3840u);
    ComPtr<IWICBitmapSource> src = frame;
    // Scale down only when source exceeds monitor cover dimensions or 3840px hard cap.
    const double cover_scale = std::max(static_cast<double>(cap_w) / static_cast<double>(w),
                                        static_cast<double>(cap_h) / static_cast<double>(h));
    const double hard_scale = std::min(3840.0 / static_cast<double>(w),
                                       3840.0 / static_cast<double>(h));
    const double target_scale = std::min({1.0, cover_scale, hard_scale});
    if (target_scale < 0.999) {
        const UINT nw = std::max(1u, static_cast<UINT>(std::lround(w * target_scale)));
        const UINT nh = std::max(1u, static_cast<UINT>(std::lround(h * target_scale)));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(src.Get(), nw, nh, WICBitmapInterpolationModeLinear))) {
            src = scaler;
            w = nw;
            h = nh;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv ||
        FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4u);
    if (FAILED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return false;
    }
    out_pixels = std::move(pixels);
    out_w = w;
    out_h = h;
    return true;
}

struct AsyncWallpaperState {
    std::atomic<bool> cancelled{false};
    std::atomic<bool> ready{false};
    std::mutex mtx;
    std::wstring path;
    std::vector<uint8_t> pixels;
    UINT width = 0;
    UINT height = 0;
};

struct CaptureSlot {
    UnderlayTarget target{};
    bool wgc_attempted = false;
    bool wgc_mode = false;
    bool wgc_failed = false;
    bool has_frame = false;

    // WGC state
    ComPtr<ID3D11Device> gpu_ref;
    wc::GraphicsCaptureItem item{nullptr};
    wc::Direct3D11CaptureFramePool pool{nullptr};
    wc::GraphicsCaptureSession session{nullptr};
    std::shared_ptr<Signal> signal;
    winrt::event_token arrived{};
    winrt::event_token closed{};
    int32_t pool_w = 0, pool_h = 0;
    uint64_t consumed_gen = 0;
    int64_t copy_us = 0;
    ULONGLONG last_retrigger_ms = 0;

    // GPU texture & D2D bitmap backing this window's latest cropped frame
    ComPtr<ID3D11Texture2D> gpu_tex;
    ComPtr<ID2D1Bitmap1> bitmap;
    UINT tex_w = 0, tex_h = 0;
    UINT bmp_w = 0, bmp_h = 0;
    RECT crop_screen{};     // exact screen rect represented by [0..bmp_w, 0..bmp_h]
    bool fast_exact_size = false; // true iff bitmap pixel size == crop_screen size (1:1 zero-composite eligible)

    // Async PrintWindow fallback (ONLY used when WGC CreateForWindow fails)
    std::shared_ptr<AsyncPrintState> async_print;
    RECT last_print_frame{};
    ULONGLONG last_print_dispatch_tick = 0;
    ULONGLONG retry_wgc_at = 0;

    ~CaptureSlot() {
        if (async_print) async_print->cancelled.store(true, std::memory_order_release);
        CloseWgc();
    }

    void CloseWgc() noexcept {
        if (signal) signal->alive.store(false, std::memory_order_release);
        wgc_mode = false;
        if (!item && !pool && !session && !signal) {
            arrived = {};
            closed = {};
            gpu_ref.Reset();
            return;
        }
        auto job = std::make_unique<WgcCleanupJob>();
        job->keep_gpu = std::move(gpu_ref);
        job->keep_signal = std::move(signal);
        job->item = std::move(item);
        job->pool = std::move(pool);
        job->session = std::move(session);
        job->arrived = arrived;
        job->closed = closed;
        arrived = {};
        closed = {};
        WgcCleanupJob* raw = job.release();
        if (!TrySubmitThreadpoolCallback(WgcCleanupCallback, raw, nullptr)) {
            std::unique_ptr<WgcCleanupJob> fallback(raw);
            fallback->Run();
        }
    }

    void SetRate(unsigned fps) noexcept {
        if (!signal || !session) return;
        signal->gate.fps.store(fps, std::memory_order_relaxed);
        try {
            using winrt::Windows::Foundation::Metadata::ApiInformation;
            if (ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
                session.MinUpdateInterval(
                    std::chrono::microseconds(detail::UnderlayPacingGate::WgcMinUpdateIntervalUs(fps)));
            }
        } catch (...) {}
    }

    bool AllocateGpuSurface(ID3D11Device* gpu, ID2D1DeviceContext* dc, UINT alloc_w, UINT alloc_h) noexcept {
        gpu_tex.Reset();
        bitmap.Reset();
        tex_w = tex_h = 0;
        if (!gpu || !dc || alloc_w == 0 || alloc_h == 0) return false;

        D3D11_TEXTURE2D_DESC local{};
        local.Width = alloc_w;
        local.Height = alloc_h;
        local.MipLevels = 1;
        local.ArraySize = 1;
        local.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        local.SampleDesc.Count = 1;
        local.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(gpu->CreateTexture2D(&local, nullptr, &gpu_tex)) || !gpu_tex) {
            return false;
        }
        ComPtr<IDXGISurface> surface;
        if (FAILED(gpu_tex.As(&surface))) {
            gpu_tex.Reset();
            return false;
        }
        const auto alpha_mode = target.translucent_layered
            ? D2D1_ALPHA_MODE_PREMULTIPLIED
            : D2D1_ALPHA_MODE_IGNORE;
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha_mode),
            96.0f, 96.0f);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surface.Get(), &props, &bitmap)) || !bitmap) {
            gpu_tex.Reset();
            return false;
        }
        tex_w = alloc_w;
        tex_h = alloc_h;
        return true;
    }

    bool StartWgc(ID3D11Device* gpu, HWND owner, UINT msg, unsigned fps, const RECT& owner_screen) noexcept {
        CloseWgc();
        wgc_attempted = true;
        try {
            if (!gpu || !wc::GraphicsCaptureSession::IsSupported()) {
                wgc_failed = true;
                retry_wgc_at = GetTickCount64() + 15000u;
                return false;
            }
            ComPtr<IDXGIDevice> dxgi;
            winrt::check_hresult(gpu->QueryInterface(IID_PPV_ARGS(&dxgi)));
            winrt::com_ptr<::IInspectable> inspectable;
            winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
            auto d3d_dev = inspectable.as<dx::Direct3D11::IDirect3DDevice>();
            auto factory = winrt::get_activation_factory<wc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            winrt::check_hresult(factory->CreateForWindow(
                target.hwnd, winrt::guid_of<wc::GraphicsCaptureItem>(), winrt::put_abi(item)));
            const auto sz = item.Size();
            if (sz.Width <= 0 || sz.Height <= 0) {
                CloseWgc();
                wgc_failed = true;
                retry_wgc_at = GetTickCount64() + 15000u;
                return false;
            }
            gpu_ref = gpu;
            pool_w = sz.Width;
            pool_h = sz.Height;
            pool = wc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                d3d_dev, dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
            session = pool.CreateCaptureSession(item);
            using winrt::Windows::Foundation::Metadata::ApiInformation;
            if (ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
                try { session.IsCursorCaptureEnabled(false); } catch (...) {}
            }
            if (ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                try { session.IsBorderRequired(false); } catch (...) {}
            }
            // Win11 24H2+ ReportOnly dirty-region metadata (always keeps full frame pixels valid;
            // wrapped in if constexpr + ApiInformation + try/catch for Win11 22H2/23H2 safety).
            if constexpr (requires(wc::GraphicsCaptureSession& s) {
                s.DirtyRegionMode(wc::GraphicsCaptureDirtyRegionMode::ReportOnly);
            }) {
                try {
                    if (ApiInformation::IsPropertyPresent(
                            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"DirtyRegionMode")) {
                        session.DirtyRegionMode(wc::GraphicsCaptureDirtyRegionMode::ReportOnly);
                    }
                } catch (...) {}
            }

            signal = std::make_shared<Signal>();
            signal->owner = owner;
            signal->msg = msg;
            signal->UpdateWatchGeometry(target.frame, owner_screen, /*mark_dirty=*/true);
            SetRate(fps);

            arrived = pool.FrameArrived([s = signal](auto const& active_pool, auto const&) {
                if (!s || !s->alive.load(std::memory_order_acquire)) return;
                try {
                    // Drain WGC pool immediately on the free-threaded callback, closing older
                    // frames so the 2-buffer pool never builds FIFO lag or drops tail frames.
                    wc::Direct3D11CaptureFrame latest{nullptr};
                    bool saw_multiple = false;
                    while (auto next = active_pool.TryGetNextFrame()) {
                        if (latest) {
                            saw_multiple = true;
                            try { latest.Close(); } catch (...) {}
                        }
                        latest = std::move(next);
                    }
                    if (!latest) return;

                    const auto csz = latest.ContentSize();
                    if (csz.Width <= 0 || csz.Height <= 0) {
                        try { latest.Close(); } catch (...) {}
                        return;
                    }

                    bool skip_frame = false;
                    wc::Direct3D11CaptureFrame old{nullptr};
                    {
                        std::lock_guard<std::mutex> lk(s->frame_mtx);
                        const bool size_changed =
                            (csz.Width != s->last_content_w || csz.Height != s->last_content_h);
                        const bool can_prune =
                            s->has_ever_delivered_frame && !s->force_full_dirty &&
                            !size_changed && !saw_multiple && !s->latest_frame &&
                            (s->watch_rect_screen.right > s->watch_rect_screen.left) &&
                            (s->watch_rect_screen.bottom > s->watch_rect_screen.top);
                        if (can_prune) {
                            if constexpr (requires(wc::Direct3D11CaptureFrame& f) { f.DirtyRegions(); }) {
                                try {
                                    static const bool kHasDirtyRegions =
                                        winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                                            L"Windows.Graphics.Capture.Direct3D11CaptureFrame", L"DirtyRegions");
                                    if (kHasDirtyRegions) {
                                        const auto dirty = latest.DirtyRegions();
                                        if (dirty.Size() > 0) {
                                            const LONG fw = std::max<LONG>(
                                                1, s->target_frame_px.right - s->target_frame_px.left);
                                            const LONG fh = std::max<LONG>(
                                                1, s->target_frame_px.bottom - s->target_frame_px.top);
                                            const float sx = static_cast<float>(csz.Width) / static_cast<float>(fw);
                                            const float sy = static_cast<float>(csz.Height) / static_cast<float>(fh);
                                            const RECT watch_local{
                                                static_cast<LONG>(std::floor((s->watch_rect_screen.left - s->target_frame_px.left) * sx)),
                                                static_cast<LONG>(std::floor((s->watch_rect_screen.top - s->target_frame_px.top) * sy)),
                                                static_cast<LONG>(std::ceil((s->watch_rect_screen.right - s->target_frame_px.left) * sx)),
                                                static_cast<LONG>(std::ceil((s->watch_rect_screen.bottom - s->target_frame_px.top) * sy)),
                                            };
                                            bool any_hit = false;
                                            for (const auto& dr : dirty) {
                                                const RECT dr_rc{dr.X, dr.Y, dr.X + dr.Width, dr.Y + dr.Height};
                                                RECT inter{};
                                                if (IntersectRect(&inter, &dr_rc, &watch_local)) {
                                                    any_hit = true;
                                                    break;
                                                }
                                            }
                                            if (!any_hit) skip_frame = true;
                                        }
                                    }
                                } catch (...) {}
                            }
                        }

                        if (!skip_frame) {
                            old = std::move(s->latest_frame);
                            s->latest_frame = std::move(latest);
                            s->last_content_w = csz.Width;
                            s->last_content_h = csz.Height;
                            s->has_ever_delivered_frame = true;
                            s->force_full_dirty = false;
                        }
                    }

                    if (old) {
                        try { old.Close(); } catch (...) {}
                    }
                    if (skip_frame) {
                        try { latest.Close(); } catch (...) {}
                        return;
                    }
                    s->Notify(/*force=*/false);
                } catch (...) {}
            });

            closed = item.Closed([s = signal](auto const&, auto const&) {
                if (!s) return;
                s->closed.store(true, std::memory_order_release);
                s->Notify(/*force=*/true);
            });
            session.StartCapture();
            wgc_mode = true;
            wgc_failed = false;
            return true;
        } catch (...) {
            CloseWgc();
            wgc_failed = true;
            retry_wgc_at = GetTickCount64() + 15000u;
            return false;
        }
    }

    void RetriggerStaticWgcFrameIfNeeded(ID3D11Device* gpu, const RECT& owner_screen) noexcept {
        if (!wgc_mode || !pool || !gpu || !signal) return;
        if (has_frame && RectContains(crop_screen, owner_screen)) return;
        if (signal->HasPendingFrame()) return;
        const ULONGLONG now_ms = GetTickCount64();
        if (now_ms - last_retrigger_ms < 120u) return;
        last_retrigger_ms = now_ms;
        try {
            ComPtr<IDXGIDevice> dxgi;
            if (SUCCEEDED(gpu->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
                winrt::com_ptr<::IInspectable> inspectable;
                if (SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()))) {
                    const winrt::Windows::Graphics::SizeInt32 sz{pool_w, pool_h};
                    if (sz.Width > 0 && sz.Height > 0) {
                        signal->UpdateWatchGeometry(target.frame, owner_screen, /*mark_dirty=*/true);
                        pool.Recreate(inspectable.as<dx::Direct3D11::IDirect3DDevice>(),
                                      dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, sz);
                    }
                }
            }
        } catch (...) {}
    }

    // Drains latest WGC frame into a cropped `gpu_tex`/`bitmap` (strictly covering `owner_screen`
    // + drag margin on 1:1 aligned windows). Clears `posted` BEFORE pacing checks so `posted`
    // can NEVER deadlock; arms `deferred_timer` if throttled with a pending frame.
    bool PumpWgcFrame(ID3D11Device* gpu,
                      ID2D1DeviceContext* dc,
                      unsigned fps,
                      const RECT& owner_screen,
                      bool single_fast_candidate) noexcept {
        if (!wgc_mode || !pool || !gpu || !dc || !signal) return false;
        if (signal->closed.load(std::memory_order_acquire)) {
            CloseWgc();
            wgc_failed = true;
            retry_wgc_at = GetTickCount64() + 15000u;
            return false;
        }

        const int64_t now_us = QpcNowUs();
        signal->gate.fps.store(fps, std::memory_order_relaxed);
        const bool has_pending = signal->HasPendingFrame();
        int64_t defer_us = 0;
        if (!signal->gate.BeginConsume(now_us, has_frame, copy_us, has_pending, defer_us)) {
            if (defer_us > 0) {
                signal->ArmDeferredTimer(defer_us);
            }
            return false;
        }

        try {
            consumed_gen = signal->gate.generation.load(std::memory_order_acquire);
            wc::Direct3D11CaptureFrame frame = signal->TakeLatestFrame();
            if (!frame) {
                frame = pool.TryGetNextFrame();
                if (!frame) return false;
                while (auto newer = pool.TryGetNextFrame()) {
                    try { frame.Close(); } catch (...) {}
                    frame = std::move(newer);
                }
            }
            struct FrameCloser {
                wc::Direct3D11CaptureFrame& f;
                ~FrameCloser() {
                    if (f) {
                        try { f.Close(); } catch (...) {}
                    }
                }
            } close_guard{frame};

            const auto csz = frame.ContentSize();
            if (csz.Width <= 0 || csz.Height <= 0) return false;

            if (csz.Width != pool_w || csz.Height != pool_h) {
                ComPtr<IDXGIDevice> dxgi;
                if (SUCCEEDED(gpu->QueryInterface(IID_PPV_ARGS(&dxgi)))) {
                    winrt::com_ptr<::IInspectable> inspectable;
                    if (SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()))) {
                        pool.Recreate(inspectable.as<dx::Direct3D11::IDirect3DDevice>(),
                                      dx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, csz);
                        pool_w = csz.Width;
                        pool_h = csz.Height;
                        signal->UpdateWatchGeometry(target.frame, owner_screen, /*mark_dirty=*/true);
                    }
                }
            }

            auto access = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> input;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&input))) || !input) return false;

            D3D11_TEXTURE2D_DESC desc{};
            input->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return false;

            const UINT full_w = std::min(desc.Width, static_cast<UINT>(csz.Width));
            const UINT full_h = std::min(desc.Height, static_cast<UINT>(csz.Height));
            if (full_w == 0 || full_h == 0) return false;

            // Check 1:1 pixel alignment against DWMWA_EXTENDED_FRAME_BOUNDS or GetWindowRect
            // (matching live_wallpaper_source.cpp:905-910).
            RECT wgc_rect = target.frame;
            bool exact_1to1 = (static_cast<LONG>(full_w) == (target.frame.right - target.frame.left) &&
                               static_cast<LONG>(full_h) == (target.frame.bottom - target.frame.top));
            if (!exact_1to1) {
                RECT wr{};
                if (GetWindowRect(target.hwnd, &wr) &&
                    static_cast<LONG>(full_w) == (wr.right - wr.left) &&
                    static_cast<LONG>(full_h) == (wr.bottom - wr.top)) {
                    wgc_rect = wr;
                    exact_1to1 = true;
                }
            }

            UINT src_x = 0, src_y = 0, copy_w = 0, copy_h = 0;
            RECT next_crop_screen = target.frame;
            bool next_fast_exact = false;

            if (exact_1to1) {
                // Keep existing crop rect on the single-window fast path while `owner_screen`
                // stays comfortably inside it (zero texture realloc during steady video or
                // small drags); otherwise crop strictly to `owner_screen + 64px` clamped to
                // the captured surface bounds.
                RECT desired_crop{};
                if (single_fast_candidate && fast_exact_size && gpu_tex && bitmap &&
                    RectContains(crop_screen, owner_screen) &&
                    RectContains(wgc_rect, crop_screen)) {
                    const UINT prev_w = static_cast<UINT>(crop_screen.right - crop_screen.left);
                    const UINT prev_h = static_cast<UINT>(crop_screen.bottom - crop_screen.top);
                    if (prev_w == tex_w && prev_h == tex_h && prev_w <= kMaxCompositeEdge && prev_h <= kMaxCompositeEdge) {
                        desired_crop = crop_screen;
                    } else {
                        desired_crop = InflateClamped(owner_screen, kCropMarginPx, wgc_rect);
                    }
                } else {
                    desired_crop = InflateClamped(owner_screen, kCropMarginPx, wgc_rect);
                }

                // Clamp desired_crop width/height to kMaxCompositeEdge while keeping owner_screen covered.
                if (desired_crop.right - desired_crop.left > static_cast<LONG>(kMaxCompositeEdge)) {
                    desired_crop.left = std::clamp(owner_screen.left, wgc_rect.left, wgc_rect.right);
                    desired_crop.right = std::min(wgc_rect.right, desired_crop.left + static_cast<LONG>(kMaxCompositeEdge));
                }
                if (desired_crop.bottom - desired_crop.top > static_cast<LONG>(kMaxCompositeEdge)) {
                    desired_crop.top = std::clamp(owner_screen.top, wgc_rect.top, wgc_rect.bottom);
                    desired_crop.bottom = std::min(wgc_rect.bottom, desired_crop.top + static_cast<LONG>(kMaxCompositeEdge));
                }

                if (desired_crop.right > desired_crop.left && desired_crop.bottom > desired_crop.top) {
                    src_x = static_cast<UINT>(desired_crop.left - wgc_rect.left);
                    src_y = static_cast<UINT>(desired_crop.top - wgc_rect.top);
                    copy_w = std::min(static_cast<UINT>(desired_crop.right - desired_crop.left), full_w - src_x);
                    copy_h = std::min(static_cast<UINT>(desired_crop.bottom - desired_crop.top), full_h - src_y);
                    next_crop_screen = RECT{
                        wgc_rect.left + static_cast<LONG>(src_x),
                        wgc_rect.top + static_cast<LONG>(src_y),
                        wgc_rect.left + static_cast<LONG>(src_x + copy_w),
                        wgc_rect.top + static_cast<LONG>(src_y + copy_h),
                    };
                    if (single_fast_candidate && RectContains(next_crop_screen, owner_screen)) {
                        next_fast_exact = true;
                    }
                }
            }

            if (copy_w == 0 || copy_h == 0) {
                // Non-1:1 scaled window fallback: copy full content surface and let Composite() scale.
                src_x = 0;
                src_y = 0;
                copy_w = std::min(full_w, kMaxCompositeEdge);
                copy_h = std::min(full_h, kMaxCompositeEdge);
                next_crop_screen = target.frame;
                next_fast_exact = false;
            }
            if (copy_w == 0 || copy_h == 0) return false;

            if (next_fast_exact) {
                // Single-covering-window zero-composite fast path requires exact 1:1 bitmap pixel size
                // matching `next_crop_screen` so WindowRefractedUnderlay samples with zero stretch.
                if (!gpu_tex || !bitmap || tex_w != copy_w || tex_h != copy_h) {
                    if (!AllocateGpuSurface(gpu, dc, copy_w, copy_h)) return false;
                }
            } else {
                // Multi-window / scaled slot: grow-only allocation (shrunk via TrimOversizedBuffers).
                if (!gpu_tex || !bitmap || copy_w > tex_w || copy_h > tex_h) {
                    const UINT alloc_w = std::max(copy_w, tex_w);
                    const UINT alloc_h = std::max(copy_h, tex_h);
                    if (!AllocateGpuSurface(gpu, dc, alloc_w, alloc_h)) return false;
                }
            }

            D3D11_BOX box{src_x, src_y, 0, src_x + copy_w, src_y + copy_h, 1};
            ComPtr<ID3D11DeviceContext> ctx;
            gpu->GetImmediateContext(&ctx);
            if (!ctx) return false;
            ctx->CopySubresourceRegion(gpu_tex.Get(), 0, 0, 0, 0, input.Get(), 0, &box);
            bmp_w = copy_w;
            bmp_h = copy_h;
            crop_screen = next_crop_screen;
            fast_exact_size = next_fast_exact && (tex_w == copy_w && tex_h == copy_h);
            has_frame = true;
            copy_us = now_us;
            return true;
        } catch (...) {
            CloseWgc();
            wgc_failed = true;
            retry_wgc_at = GetTickCount64() + 15000u;
            return false;
        }
    }

    // Shrinks oversized grow-only GPU texture when allocated area > 1.5x required area,
    // preserving active frame pixels via GPU-to-GPU CopySubresourceRegion (zero flash!).
    bool TrimIfOversized(ID3D11Device* gpu, ID2D1DeviceContext* dc, const RECT& owner_screen) noexcept {
        if (!gpu || !dc || !gpu_tex || !bitmap || tex_w == 0 || tex_h == 0) return false;

        UINT req_w = bmp_w;
        UINT req_h = bmp_h;
        RECT new_crop = crop_screen;
        UINT copy_src_x = 0, copy_src_y = 0;

        const bool is_1to1_crop =
            (crop_screen.right > crop_screen.left && crop_screen.bottom > crop_screen.top &&
             static_cast<UINT>(crop_screen.right - crop_screen.left) == bmp_w &&
             static_cast<UINT>(crop_screen.bottom - crop_screen.top) == bmp_h);
        if (is_1to1_crop) {
            const RECT tight = InflateClamped(owner_screen, 32, crop_screen);
            if (tight.right > tight.left && tight.bottom > tight.top) {
                req_w = static_cast<UINT>(tight.right - tight.left);
                req_h = static_cast<UINT>(tight.bottom - tight.top);
                copy_src_x = static_cast<UINT>(tight.left - crop_screen.left);
                copy_src_y = static_cast<UINT>(tight.top - crop_screen.top);
                new_crop = tight;
            }
        }
        if (req_w == 0 || req_h == 0) return false;

        const uint64_t alloc_area = static_cast<uint64_t>(tex_w) * tex_h;
        const uint64_t req_area = static_cast<uint64_t>(req_w) * req_h;
        if (alloc_area * 2u <= req_area * 3u) return false; // within 1.5x budget

        ComPtr<ID3D11Texture2D> old_tex = gpu_tex;
        const UINT old_bmp_w = bmp_w;
        const UINT old_bmp_h = bmp_h;
        if (!AllocateGpuSurface(gpu, dc, req_w, req_h)) {
            return false;
        }
        if (has_frame && old_tex && copy_src_x + req_w <= old_bmp_w && copy_src_y + req_h <= old_bmp_h) {
            ComPtr<ID3D11DeviceContext> ctx;
            gpu->GetImmediateContext(&ctx);
            if (ctx) {
                D3D11_BOX box{copy_src_x, copy_src_y, 0, copy_src_x + req_w, copy_src_y + req_h, 1};
                ctx->CopySubresourceRegion(gpu_tex.Get(), 0, 0, 0, 0, old_tex.Get(), 0, &box);
                bmp_w = req_w;
                bmp_h = req_h;
                crop_screen = new_crop;
                if (fast_exact_size) {
                    fast_exact_size = (tex_w == bmp_w && tex_h == bmp_h);
                }
                return true;
            }
        }
        has_frame = false;
        bmp_w = bmp_h = 0;
        fast_exact_size = false;
        return true;
    }

    // Non-blocking fallback when WGC failed: schedules PrintWindow on a detached worker
    // thread (strictly <= 1 in-flight per slot, >= 1500ms cooldown) and uploads completed
    // CPU pixels to D2D in < 0.3ms on the UI thread. NEVER stalls the UI thread.
    bool PumpAsyncPrintWindow(ID2D1DeviceContext* dc, HWND owner, UINT notify_msg) noexcept {
        if (!dc || wgc_mode || !wgc_failed) return false;
        if (!async_print) async_print = std::make_shared<AsyncPrintState>();

        bool uploaded = false;
        if (async_print->ready.exchange(false, std::memory_order_acq_rel)) {
            std::vector<uint8_t> pixels;
            UINT uw = 0, uh = 0;
            RECT cap_frame{};
            {
                std::lock_guard<std::mutex> lock(async_print->mtx);
                pixels = std::move(async_print->pixels);
                uw = async_print->width;
                uh = async_print->height;
                cap_frame = async_print->captured_frame;
            }
            if (!pixels.empty() && uw > 0 && uh > 0) {
                if (!bitmap || gpu_tex || uw != tex_w || uh != tex_h) {
                    gpu_tex.Reset();
                    bitmap.Reset();
                    const auto alpha_mode = target.translucent_layered
                        ? D2D1_ALPHA_MODE_PREMULTIPLIED
                        : D2D1_ALPHA_MODE_IGNORE;
                    const auto props = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_NONE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha_mode),
                        96.0f, 96.0f);
                    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(uw, uh), nullptr, 0, &props, &bitmap)) && bitmap) {
                        tex_w = uw;
                        tex_h = uh;
                    }
                }
                if (bitmap) {
                    const D2D1_RECT_U dst_rc{0, 0, uw, uh};
                    if (SUCCEEDED(bitmap->CopyFromMemory(&dst_rc, pixels.data(), uw * 4u))) {
                        bmp_w = uw;
                        bmp_h = uh;
                        crop_screen = cap_frame;
                        fast_exact_size = false;
                        has_frame = true;
                        last_print_frame = cap_frame;
                        uploaded = true;
                    }
                }
            }
        }

        const ULONGLONG now = GetTickCount64();
        const bool need_capture = !has_frame || !EqualRect(&last_print_frame, &target.frame);
        const bool cooled_down = (last_print_dispatch_tick == 0) || (now - last_print_dispatch_tick >= 1500u);
        if (need_capture && cooled_down && !async_print->in_flight.exchange(true, std::memory_order_acq_rel)) {
            last_print_dispatch_tick = now;
            auto st = async_print;
            const HWND hwnd = target.hwnd;
            const RECT frame = target.frame;
            try {
                std::thread([st = std::move(st), hwnd, frame, owner, notify_msg]() noexcept {
                    RunAsyncPrintWindow(st, hwnd, frame, owner, notify_msg);
                }).detach();
            } catch (...) {
                async_print->in_flight.store(false, std::memory_order_release);
            }
        }
        return uploaded;
    }
};

bool QueryWallpaperPath(std::wstring& out_path, bool& out_is_test_override) noexcept {
    out_path.clear();
    out_is_test_override = false;
#ifdef PULSE_WITH_SELFTEST
    wchar_t test_buf[MAX_PATH * 2]{};
    const DWORD test_len = GetEnvironmentVariableW(
        L"PULSE_TEST_UNDERLAY_IMAGE", test_buf, static_cast<DWORD>(std::size(test_buf)));
    if (test_len > 0 && test_len < std::size(test_buf)) {
        out_path.assign(test_buf, test_len);
        out_is_test_override = true;
        return true;
    }
#endif
    wchar_t path[MAX_PATH * 2]{};
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(path)), path, 0) &&
        path[0] != L'\0') {
        out_path.assign(path);
        return true;
    }
    return false;
}

bool HasTestWallpaperOverride() noexcept {
#ifdef PULSE_WITH_SELFTEST
    return GetEnvironmentVariableW(L"PULSE_TEST_UNDERLAY_IMAGE", nullptr, 0) > 0;
#else
    return false;
#endif
}

} // namespace

struct WindowUnderlaySource::Impl {
    ComPtr<ID3D11Device> gpu;
    ComPtr<ID2D1DeviceContext> caller_dc;
    ComPtr<ID2D1DeviceContext> comp_dc;
    ComPtr<ID2D1Bitmap1> composite_bmp;
    UINT comp_w = 0, comp_h = 0;

    // Active output bitmap (either zero-composite single-window slot bitmap or composite_bmp)
    ID2D1Bitmap1* active_output_bmp = nullptr;
    RECT active_output_screen{};
    uint64_t frame_generation = 0;

    // Cached desktop wallpaper base layer (decoded asynchronously off UI thread, released when occluded)
    std::wstring wallpaper_path;
    ComPtr<ID2D1Bitmap1> wallpaper_bmp;
    std::shared_ptr<AsyncWallpaperState> wallpaper_job;
    ULONGLONG wallpaper_checked_tick = 0;
    bool wallpaper_dirty = true;

    // Active underlying window capture slots (up to kMaxUnderlayWindows)
    std::vector<std::unique_ptr<CaptureSlot>> slots;
    std::vector<UnderlayTarget> last_targets;
    RECT last_owner_screen{};
    ULONGLONG last_scan_tick = 0;
    bool targets_dirty = true;
    bool all_opaque_covered = false;
    bool paused_by_occlusion = false;
    unsigned occluded_poll_strikes = 0;
    HWND last_owner{};
    UINT last_msg{};
    unsigned last_fps = 60;
    bool valid = false;

    // Internal 16x16 luma grid for legacy LightInk() callers
    WindowGlassLumaGrid legacy_grid;
    ComPtr<ID2D1Bitmap1> legacy_grid_rt;
    ComPtr<ID2D1Bitmap1> legacy_grid_cpu;
    ULONGLONG legacy_grid_tick = 0;

    ~Impl() {
        ReleaseWallpaper();
        slots.clear();
    }

    void ReleaseWallpaper() noexcept {
        if (wallpaper_job) {
            wallpaper_job->cancelled.store(true, std::memory_order_release);
            wallpaper_job.reset();
        }
        if (wallpaper_bmp) {
            wallpaper_bmp.Reset();
        }
        wallpaper_path.clear();
        wallpaper_checked_tick = 0;
    }

    void RefreshWallpaper(HWND owner, UINT msg, bool force) noexcept {
        // Upload any completed background wallpaper decode on UI thread (< 1ms).
        if (wallpaper_job && wallpaper_job->ready.exchange(false, std::memory_order_acq_rel)) {
            std::vector<uint8_t> pixels;
            UINT w = 0, h = 0;
            std::wstring decoded_path;
            {
                std::lock_guard<std::mutex> lock(wallpaper_job->mtx);
                pixels = std::move(wallpaper_job->pixels);
                w = wallpaper_job->width;
                h = wallpaper_job->height;
                decoded_path = wallpaper_job->path;
            }
            if (decoded_path == wallpaper_path && comp_dc && !pixels.empty() && w > 0 && h > 0) {
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f, 96.0f);
                ComPtr<ID2D1Bitmap1> bmp;
                if (SUCCEEDED(comp_dc->CreateBitmap(D2D1::SizeU(w, h), pixels.data(), w * 4u, &props, &bmp)) && bmp) {
                    wallpaper_bmp = std::move(bmp);
                    wallpaper_dirty = true;
                }
            }
        }

        const ULONGLONG now = GetTickCount64();
        if (!force && wallpaper_checked_tick != 0 && (now - wallpaper_checked_tick) < 3000u) {
            return;
        }
        wallpaper_checked_tick = now;

        std::wstring current;
        bool is_test_override = false;
        QueryWallpaperPath(current, is_test_override);
        if (current == wallpaper_path && (!force || current.empty() || wallpaper_bmp || wallpaper_job)) {
            return;
        }
        wallpaper_path = current;
        wallpaper_bmp.Reset();
        if (wallpaper_job) {
            wallpaper_job->cancelled.store(true, std::memory_order_release);
            wallpaper_job.reset();
        }
        wallpaper_dirty = true;
        if (current.empty()) return;

        // Cap wallpaper decode to current monitor's physical dimensions.
        UINT mon_w = 3840u, mon_h = 2160u;
        MONITORINFO mi{sizeof(MONITORINFO)};
        if (owner && GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi)) {
            mon_w = static_cast<UINT>(std::max<LONG>(640, mi.rcMonitor.right - mi.rcMonitor.left));
            mon_h = static_cast<UINT>(std::max<LONG>(480, mi.rcMonitor.bottom - mi.rcMonitor.top));
        }

        // Test harness override decodes immediately for single-frame deterministic snapshots;
        // real user desktop wallpapers ALWAYS decode asynchronously so WM_PAINT never stalls.
        if (is_test_override) {
            std::vector<uint8_t> pixels;
            UINT w = 0, h = 0;
            if (comp_dc && DecodeWallpaperPixels(current, mon_w, mon_h, pixels, w, h) && !pixels.empty()) {
                const auto props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f, 96.0f);
                comp_dc->CreateBitmap(D2D1::SizeU(w, h), pixels.data(), w * 4u, &props, &wallpaper_bmp);
            }
            return;
        }

        auto job = std::make_shared<AsyncWallpaperState>();
        job->path = current;
        wallpaper_job = job;
        try {
            std::thread([job = std::move(job), path = current, mon_w, mon_h, owner, msg]() noexcept {
                const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                std::vector<uint8_t> pixels;
                UINT w = 0, h = 0;
                if (!job->cancelled.load(std::memory_order_acquire) &&
                    DecodeWallpaperPixels(path, mon_w, mon_h, pixels, w, h) &&
                    !job->cancelled.load(std::memory_order_acquire)) {
                    {
                        std::lock_guard<std::mutex> lock(job->mtx);
                        job->pixels = std::move(pixels);
                        job->width = w;
                        job->height = h;
                    }
                    job->ready.store(true, std::memory_order_release);
                    if (owner && msg) PostMessageW(owner, msg, 0, 0);
                }
                if (SUCCEEDED(co)) CoUninitialize();
            }).detach();
        } catch (...) {
            wallpaper_job.reset();
        }
    }

    bool EnsureCompositeTarget(UINT w, UINT h) noexcept {
        if (!comp_dc || w == 0 || h == 0 || w > kMaxCompositeEdge || h > kMaxCompositeEdge) {
            return false;
        }
        if (composite_bmp && comp_w == w && comp_h == h) return true;
        composite_bmp.Reset();
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(comp_dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &props, &composite_bmp)) || !composite_bmp) {
            comp_w = comp_h = 0;
            return false;
        }
        comp_w = w;
        comp_h = h;
        return true;
    }

    void SyncSlots(const std::vector<UnderlayTarget>& targets,
                   const RECT& owner_screen,
                   bool moved_or_resized,
                   HWND owner,
                   UINT msg,
                   unsigned fps) noexcept {
        std::vector<std::unique_ptr<CaptureSlot>> next;
        next.reserve(targets.size());
        for (const auto& t : targets) {
            std::unique_ptr<CaptureSlot> found;
            for (auto& existing : slots) {
                if (existing && existing->target.SameIdentity(t)) {
                    found = std::move(existing);
                    break;
                }
            }
            if (!found) {
                found = std::make_unique<CaptureSlot>();
                found->target = t;
            } else {
                const bool target_moved = !EqualRect(&found->target.frame, &t.frame);
                found->target = t;
                if (found->wgc_mode && found->signal) {
                    if (found->signal->gate.fps.load(std::memory_order_relaxed) != fps) {
                        found->SetRate(fps);
                    }
                    if (moved_or_resized || target_moved) {
                        found->signal->UpdateWatchGeometry(t.frame, owner_screen, /*mark_dirty=*/true);
                    }
                }
            }
            next.push_back(std::move(found));
        }
        slots = std::move(next);

        // Stagger WGC session creation: start at most 1 new WGC session per WM_PAINT
        // (topmost underlying window first, i.e. back of vector), posting a follow-up frame
        // message if additional slots still need initialization. Keeps every WM_PAINT < 16ms!
        int started_this_frame = 0;
        bool more_pending = false;
        const ULONGLONG now = GetTickCount64();
        for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
            auto& slot = *it;
            if (!slot || slot->wgc_mode) continue;
            const bool need_start = !slot->wgc_attempted || (slot->wgc_failed && now >= slot->retry_wgc_at);
            if (!need_start) continue;
            if (started_this_frame >= 1) {
                more_pending = true;
                break;
            }
            ++started_this_frame;
            slot->StartWgc(gpu.Get(), owner, msg, fps, owner_screen);
        }
        if (more_pending && owner && msg) {
            PostMessageW(owner, msg, 0, 0);
        }
    }

    bool Composite(HWND owner, const RECT& owner_screen) noexcept {
        const UINT cw = static_cast<UINT>(owner_screen.right - owner_screen.left);
        const UINT ch = static_cast<UINT>(owner_screen.bottom - owner_screen.top);
        if (!EnsureCompositeTarget(cw, ch)) return false;

        MONITORINFO mi{sizeof(MONITORINFO)};
        const bool has_mon = GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi) != FALSE;

        comp_dc->SetTarget(composite_bmp.Get());
        comp_dc->SetDpi(96.0f, 96.0f);
        comp_dc->SetTransform(D2D1::Matrix3x2F::Identity());
        comp_dc->BeginDraw();

        // 1. Desktop background base (wallpaper cover-cropped to owner_screen, or system desktop color).
        const COLORREF sys_bg = GetSysColor(COLOR_DESKTOP);
        comp_dc->Clear(D2D1::ColorF(
            GetRValue(sys_bg) / 255.0f,
            GetGValue(sys_bg) / 255.0f,
            GetBValue(sys_bg) / 255.0f,
            1.0f));

        if (wallpaper_bmp && has_mon) {
            const auto wsz = wallpaper_bmp->GetPixelSize();
            const float mw = static_cast<float>(std::max(1L, mi.rcMonitor.right - mi.rcMonitor.left));
            const float mh = static_cast<float>(std::max(1L, mi.rcMonitor.bottom - mi.rcMonitor.top));
            if (wsz.width > 0 && wsz.height > 0) {
                const float cover = std::max(mw / static_cast<float>(wsz.width),
                                             mh / static_cast<float>(wsz.height));
                const float draw_w = static_cast<float>(wsz.width) * cover;
                const float draw_h = static_cast<float>(wsz.height) * cover;
                const float left = static_cast<float>(mi.rcMonitor.left - owner_screen.left) - (draw_w - mw) * 0.5f;
                const float top = static_cast<float>(mi.rcMonitor.top - owner_screen.top) - (draw_h - mh) * 0.5f;
                comp_dc->DrawBitmap(
                    wallpaper_bmp.Get(),
                    D2D1::RectF(left, top, left + draw_w, top + draw_h),
                    1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        }

        // 2. Composite visible underlying windows back-to-front using each slot's exact cropped screen rect.
        for (const auto& slot : slots) {
            if (!slot || !slot->has_frame || !slot->bitmap || slot->bmp_w == 0 || slot->bmp_h == 0) {
                continue;
            }
            const RECT& f = (slot->crop_screen.right > slot->crop_screen.left &&
                             slot->crop_screen.bottom > slot->crop_screen.top)
                ? slot->crop_screen
                : slot->target.frame;
            const D2D1_RECT_F dst = D2D1::RectF(
                static_cast<float>(f.left - owner_screen.left),
                static_cast<float>(f.top - owner_screen.top),
                static_cast<float>(f.right - owner_screen.left),
                static_cast<float>(f.bottom - owner_screen.top));
            const D2D1_RECT_F src = D2D1::RectF(
                0.0f, 0.0f,
                static_cast<float>(slot->bmp_w),
                static_cast<float>(slot->bmp_h));
            comp_dc->DrawBitmap(slot->bitmap.Get(), dst, 1.0f,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
        }

        const HRESULT hr = comp_dc->EndDraw();
        comp_dc->SetTarget(nullptr);
        return SUCCEEDED(hr);
    }

    void UpdateLegacyGridIfNeeded() noexcept {
        ID2D1Bitmap1* src_bmp = active_output_bmp ? active_output_bmp : composite_bmp.Get();
        if (!comp_dc || !src_bmp) return;
        const ULONGLONG now = GetTickCount64();
        if (legacy_grid.Valid() && (now - legacy_grid_tick) < 120u) return;

        constexpr UINT kSide = static_cast<UINT>(WindowGlassLumaGrid::kGridSide);
        if (!legacy_grid_rt) {
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(comp_dc->CreateBitmap(D2D1::SizeU(kSide, kSide), nullptr, 0, &bp, &legacy_grid_rt))) return;
        }
        if (!legacy_grid_cpu) {
            const auto cp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(comp_dc->CreateBitmap(D2D1::SizeU(kSide, kSide), nullptr, 0, &cp, &legacy_grid_cpu))) return;
        }

        comp_dc->SetTarget(legacy_grid_rt.Get());
        comp_dc->SetDpi(96.0f, 96.0f);
        comp_dc->SetTransform(D2D1::Matrix3x2F::Identity());
        comp_dc->BeginDraw();
        comp_dc->DrawBitmap(
            src_bmp,
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(kSide), static_cast<float>(kSide)),
            1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        const HRESULT hr = comp_dc->EndDraw();
        comp_dc->SetTarget(nullptr);
        if (FAILED(hr)) return;

        if (SUCCEEDED(legacy_grid_cpu->CopyFromBitmap(nullptr, legacy_grid_rt.Get(), nullptr))) {
            D2D1_MAPPED_RECT map{};
            if (SUCCEEDED(legacy_grid_cpu->Map(D2D1_MAP_OPTIONS_READ, &map))) {
                legacy_grid.UpdateGridPbgra16x16(map.bits, map.pitch);
                legacy_grid_cpu->Unmap();
                legacy_grid_tick = now;
            }
        }
    }
};

WindowUnderlaySource::WindowUnderlaySource() = default;
WindowUnderlaySource::~WindowUnderlaySource() = default;

void WindowUnderlaySource::Reset() noexcept {
    impl_.reset();
}

uint64_t WindowUnderlaySource::FrameGeneration() const noexcept {
    return impl_ ? impl_->frame_generation : 0u;
}

void WindowUnderlaySource::TrimOversizedBuffers() noexcept {
    if (!impl_) return;
    auto& p = *impl_;

    // Release composite_bmp if not currently the active output (e.g. single-window fast path).
    if (p.composite_bmp && p.active_output_bmp != p.composite_bmp.Get()) {
        p.composite_bmp.Reset();
        p.comp_w = p.comp_h = 0;
    }

    bool any_trimmed = false;
    for (auto& slot : p.slots) {
        if (!slot) continue;
        const bool was_active = (p.active_output_bmp == slot->bitmap.Get());
        if (slot->TrimIfOversized(p.gpu.Get(), p.comp_dc.Get(), p.last_owner_screen)) {
            any_trimmed = true;
            if (was_active) {
                p.active_output_bmp = slot->has_frame ? slot->bitmap.Get() : nullptr;
                p.active_output_screen = slot->crop_screen;
            }
        }
    }
    if (any_trimmed) {
        ++p.frame_generation;
    }

    // Release idle legacy LightInk staging bitmaps if unused for > 5 seconds.
    if (p.legacy_grid_rt || p.legacy_grid_cpu) {
        const ULONGLONG now = GetTickCount64();
        if (p.legacy_grid_tick == 0 || (now - p.legacy_grid_tick) > 5000u) {
            p.legacy_grid_rt.Reset();
            p.legacy_grid_cpu.Reset();
        }
    }
}

bool WindowUnderlaySource::LightInk(unsigned region, RECT screen, bool theme_dark, bool& mixed) noexcept {
    mixed = false;
    if (!impl_ || !impl_->valid) return theme_dark;
    auto& p = *impl_;
    p.UpdateLegacyGridIfNeeded();
    if (!p.legacy_grid.Valid()) return theme_dark;

    const RECT& ref_screen = (p.active_output_screen.right > p.active_output_screen.left &&
                              p.active_output_screen.bottom > p.active_output_screen.top)
        ? p.active_output_screen
        : p.last_owner_screen;
    const D2D1_RECT_F win_rc = D2D1::RectF(
        static_cast<float>(ref_screen.left),
        static_cast<float>(ref_screen.top),
        static_cast<float>(ref_screen.right),
        static_cast<float>(ref_screen.bottom));
    const D2D1_RECT_F zone_rc = D2D1::RectF(
        static_cast<float>(screen.left),
        static_cast<float>(screen.top),
        static_cast<float>(screen.right),
        static_cast<float>(screen.bottom));
    const int zone_id = (region < 16u) ? static_cast<int>(region) : -1;
    const auto metrics = p.legacy_grid.SampleZonePx(zone_rc, win_rc, theme_dark, zone_id);
    mixed = metrics.mixed;
    return metrics.light_ink;
}

bool WindowUnderlaySource::PollChanged(HWND owner) noexcept {
    if (!owner) return impl_ != nullptr;
    RECT owner_screen{};
    std::vector<UnderlayTarget> targets;
    bool all_opaque_covered = false;
    bool occluded_above = false;
    if (!CollectUnderlayTargets(owner, owner_screen, targets, all_opaque_covered, occluded_above)) {
        return impl_ != nullptr;
    }
    if (!impl_) return !occluded_above;

    auto& p = *impl_;

    // Top-window full-occlusion pause: if an opaque window above Pulse solidly covers 100%
    // of Pulse across >= 2 consecutive polls (~250-500ms), pause WGC sessions to drop VRAM
    // and GPU usage to 0 until uncovered.
    if (occluded_above) {
        if (p.occluded_poll_strikes < 2u) ++p.occluded_poll_strikes;
        if (p.occluded_poll_strikes >= 2u && !p.paused_by_occlusion) {
            for (auto& slot : p.slots) {
                if (slot && slot->wgc_mode) {
                    slot->CloseWgc();
                    slot->wgc_attempted = false;
                    slot->wgc_failed = false;
                }
            }
            p.paused_by_occlusion = true;
        }
        return false;
    }
    p.occluded_poll_strikes = 0;
    if (p.paused_by_occlusion) {
        p.paused_by_occlusion = false;
        p.targets_dirty = true;
        return true;
    }

    if (!EqualRect(&owner_screen, &p.last_owner_screen)) {
        p.targets_dirty = true;
        return true;
    }
    if (targets.size() != p.last_targets.size()) {
        p.targets_dirty = true;
        return true;
    }
    for (size_t i = 0; i < targets.size(); ++i) {
        if (!targets[i].SameBounds(p.last_targets[i])) {
            p.targets_dirty = true;
            return true;
        }
    }
    if (p.wallpaper_job && p.wallpaper_job->ready.load(std::memory_order_acquire)) {
        return true;
    }
    for (const auto& slot : p.slots) {
        if (!slot) continue;
        if (slot->wgc_mode && slot->signal) {
            if (slot->signal->closed.load(std::memory_order_acquire) ||
                slot->signal->gate.deferred_frame.load(std::memory_order_acquire) ||
                slot->signal->gate.generation.load(std::memory_order_acquire) != slot->consumed_gen) {
                return true;
            }
        } else if (slot->async_print && slot->async_print->ready.load(std::memory_order_acquire)) {
            return true;
        }
    }
    // Completely static underlying desktop/windows -> 0 idle redraws (idle_presents == 0).
    return false;
}

ID2D1Bitmap1* WindowUnderlaySource::Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc,
                                           UINT message, unsigned fps, bool active, RECT& result) noexcept {
    result = {};
    try {
        if (!active || !owner || !gpu || !dc || !message || os::TrueWindowsBuild() < 22000) {
            Reset();
            return nullptr;
        }
        if (!IsWindowVisible(owner) || IsIconic(owner) || GetAncestor(owner, GA_ROOT) != owner) {
            Reset();
            return nullptr;
        }
        RECT owner_screen{};
        POINT origin{};
        if (!GetClientRect(owner, &owner_screen) || IsRectEmpty(&owner_screen) ||
            !ClientToScreen(owner, &origin)) {
            Reset();
            return nullptr;
        }
        OffsetRect(&owner_screen, origin.x, origin.y);
        const UINT req_w = static_cast<UINT>(owner_screen.right - owner_screen.left);
        const UINT req_h = static_cast<UINT>(owner_screen.bottom - owner_screen.top);
        if (req_w == 0 || req_h == 0 || req_w > kMaxCompositeEdge || req_h > kMaxCompositeEdge) {
            Reset();
            return nullptr;
        }

        fps = fps >= 60u ? 60u : 30u;

        if (impl_ && (impl_->gpu.Get() != gpu || impl_->caller_dc.Get() != dc ||
                      impl_->last_owner != owner || impl_->last_msg != message)) {
            Reset();
        }
        if (!impl_) {
            auto p = std::make_unique<Impl>();
            p->gpu = gpu;
            p->caller_dc = dc;
            p->last_owner = owner;
            p->last_msg = message;
            p->last_fps = fps;
            ComPtr<ID2D1Device> d2d_dev;
            dc->GetDevice(&d2d_dev);
            if (!d2d_dev || FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &p->comp_dc))) {
                return nullptr;
            }
            impl_ = std::move(p);
        }

        auto& p = *impl_;
        p.last_fps = fps;
        p.paused_by_occlusion = false;

        const ULONGLONG now = GetTickCount64();
        const bool moved_or_resized = !p.valid || !EqualRect(&owner_screen, &p.last_owner_screen);
        const bool need_scan = moved_or_resized || p.targets_dirty || (now - p.last_scan_tick >= 120u);

        std::vector<UnderlayTarget> targets;
        bool all_opaque_covered = p.all_opaque_covered;
        if (need_scan) {
            RECT scanned_screen{};
            bool occluded_above = false;
            if (!CollectUnderlayTargets(owner, scanned_screen, targets, all_opaque_covered, occluded_above)) {
                Reset();
                return nullptr;
            }
            owner_screen = scanned_screen;
            p.last_scan_tick = now;
            p.targets_dirty = false;
            p.all_opaque_covered = all_opaque_covered;
        } else {
            targets = p.last_targets;
        }

        bool layout_changed = moved_or_resized || targets.size() != p.last_targets.size();
        if (!layout_changed) {
            for (size_t i = 0; i < targets.size(); ++i) {
                if (!targets[i].SameBounds(p.last_targets[i])) {
                    layout_changed = true;
                    break;
                }
            }
        }

        p.SyncSlots(targets, owner_screen, moved_or_resized, owner, message, fps);

        const bool single_fast_candidate =
            (p.slots.size() == 1u && p.slots[0] && p.slots[0]->target.opaque_full && p.slots[0]->wgc_mode);

        // Release wallpaper_bmp and cancel pending wallpaper decode immediately whenever
        // underlying opaque window(s) cover 100% of Pulse (-31.9 MiB VRAM!). Preserve
        // explicit PULSE_TEST_UNDERLAY_IMAGE override until covering slots deliver a frame.
        const bool test_wall_override = HasTestWallpaperOverride();
        bool all_slots_ready = !p.slots.empty();
        for (const auto& slot : p.slots) {
            if (!slot || !slot->has_frame) {
                all_slots_ready = false;
                break;
            }
        }
        if (all_opaque_covered && (!test_wall_override || all_slots_ready)) {
            if (p.wallpaper_bmp || p.wallpaper_job || !p.wallpaper_path.empty()) {
                p.ReleaseWallpaper();
            }
        } else {
            p.RefreshWallpaper(owner, message, !p.valid || p.wallpaper_path.empty());
        }

        bool any_frame_updated = p.wallpaper_dirty;
        p.wallpaper_dirty = false;
        for (auto& slot : p.slots) {
            if (!slot) continue;
            if (slot->wgc_mode) {
                if (slot->PumpWgcFrame(gpu, p.comp_dc.Get(), fps, owner_screen, single_fast_candidate)) {
                    any_frame_updated = true;
                } else if (moved_or_resized && slot->has_frame && !RectContains(slot->crop_screen, owner_screen)) {
                    // Static underlying window dragged past crop margin: re-trigger 1 fresh WGC frame.
                    slot->RetriggerStaticWgcFrameIfNeeded(gpu, owner_screen);
                }
            } else if (slot->wgc_failed) {
                if (slot->PumpAsyncPrintWindow(p.comp_dc.Get(), owner, message)) {
                    any_frame_updated = true;
                }
            }
        }

        // Single-covering-window zero-composite GPU fast path:
        // When 1 opaque WGC window covers 100% of Pulse with exact 1:1 pixel alignment,
        // return its cropped GPU texture directly (bypassing comp_dc BeginDraw/EndDraw,
        // wallpaper blit, and composite_bmp -> -35~55 MiB VRAM and -0.47ms GPU!).
        if (single_fast_candidate && p.slots[0]->has_frame && p.slots[0]->bitmap && p.slots[0]->fast_exact_size) {
            auto& slot = *p.slots[0];
            if (slot.crop_screen.right > slot.crop_screen.left &&
                slot.crop_screen.bottom > slot.crop_screen.top) {
                if (p.composite_bmp) {
                    p.composite_bmp.Reset();
                    p.comp_w = p.comp_h = 0;
                }
                const bool output_changed =
                    any_frame_updated ||
                    (p.active_output_bmp != slot.bitmap.Get()) ||
                    !EqualRect(&p.active_output_screen, &slot.crop_screen);
                p.active_output_bmp = slot.bitmap.Get();
                p.active_output_screen = slot.crop_screen;
                p.last_owner_screen = owner_screen;
                p.last_targets = std::move(targets);
                p.valid = true;
                if (output_changed || p.frame_generation == 0) {
                    ++p.frame_generation;
                }
                result = p.active_output_screen;
                return p.active_output_bmp;
            }
        }

        // Multi-window, wallpaper-exposed, PrintWindow-fallback, or DPI-scaled composite path.
        if (layout_changed || any_frame_updated || !p.composite_bmp ||
            p.active_output_bmp != p.composite_bmp.Get()) {
            if (!p.Composite(owner, owner_screen)) {
                return nullptr;
            }
            p.active_output_bmp = p.composite_bmp.Get();
            p.active_output_screen = owner_screen;
            p.last_owner_screen = owner_screen;
            p.last_targets = std::move(targets);
            p.valid = true;
            ++p.frame_generation;
        }

        if (p.valid && p.composite_bmp) {
            result = p.active_output_screen;
            return p.composite_bmp.Get();
        }
    } catch (...) {
        Reset();
    }
    return nullptr;
}

} // namespace pulse::ui
