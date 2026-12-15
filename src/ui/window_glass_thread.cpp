// window_glass_thread.cpp — Dedicated-thread DirectComposition Liquid Glass renderer.
#include "window_glass_thread.h"
#include "window_glass_sample_geometry.h"
#include "../common/os_version.h"
#include "glass_display_rate.h"
#include "window_glass_surface.h"
#include "window_underlay_source.h"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <wincodec.h>
#include <roapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace pulse::ui {
namespace {

using Microsoft::WRL::ComPtr;
using PfnDCompWaitClock = DWORD(WINAPI*)(UINT count, const HANDLE* handles, DWORD timeout_ms);

PfnDCompWaitClock ResolveDCompWaitClock() noexcept {
    static const PfnDCompWaitClock fn = []() noexcept -> PfnDCompWaitClock {
        HMODULE mod = GetModuleHandleW(L"dcomp.dll");
        if (!mod) mod = LoadLibraryW(L"dcomp.dll");
        return mod ? reinterpret_cast<PfnDCompWaitClock>(GetProcAddress(mod, "DCompositionWaitForCompositorClock")) : nullptr;
    }();
    return fn;
}

bool IsDeviceLostHr(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR || hr == D2DERR_RECREATE_TARGET;
}

int AlignGrow(int logical, int slack) noexcept {
    const int base = (std::max)(1, logical);
    return (std::min)(8192, ((base + slack + 63) / 64) * 64);
}

int64_t QpcNowUs() noexcept {
    static const int64_t freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 1000000LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (now.QuadPart * 1000000LL) / freq;
}

} // namespace

struct WindowGlassThread::Impl {
    // Lifecycle & sync primitives
    HWND hwnd = nullptr;
    UINT msg_swapchain_ready = 0;
    UINT msg_luma_ready = 0;
    HANDLE wake_event = nullptr;
    HANDLE stop_event = nullptr;
    std::thread worker;
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> paused_req{false};
    std::atomic<uint64_t> pause_req_epoch{0};
    std::atomic<uint64_t> pause_ack_epoch{0};
    std::atomic<bool> active{false};

    // Scene state (published from UI thread under scene_mutex)
    std::mutex scene_mutex;
    WindowGlassScene pending_scene{};
    bool has_scene = false;
    std::atomic<uint64_t> scene_seq{0};
    std::atomic<uint64_t> urgent_scene_seq{0};
    std::atomic<uint64_t> presented_scene_seq{0};
    std::condition_variable sync_cv;
    std::mutex sync_mutex;

    // Lock-free atomic hot notifications from UI thread (< 1 us)
    std::atomic<uint64_t> move_seq{0};
    std::atomic<int> move_x{0};
    std::atomic<int> move_y{0};
    std::atomic<bool> move_valid{false};
    std::atomic<uint64_t> pointer_seq{0};
    std::atomic<int> pointer_x{0};
    std::atomic<int> pointer_y{0};
    std::atomic<int> last_woke_pointer_x{INT_MIN};
    std::atomic<int> last_woke_pointer_y{INT_MIN};
    std::atomic<bool> interactive_drag{false};
    std::atomic<bool> pointer_deferred_during_drag{false};
    std::atomic<uint64_t> resize_seq{0};
    std::atomic<uint64_t> presented_resize_seq{0};
    std::atomic<int> presented_w{0};
    std::atomic<int> presented_h{0};
    std::atomic<int> req_w{1};
    std::atomic<int> req_h{1};
    std::atomic<float> req_scale{1.0f};
    std::atomic<uint64_t> wallpaper_epoch{0};

    // Shared swapchain reference (read on UI thread upon msg_swapchain_ready)
    mutable std::mutex swap_mutex;
    ComPtr<IDXGISwapChain1> published_swapchain;

    // Lock-free seqlock double buffer for 32x32 PBGRA luma grid
    std::atomic<uint64_t> luma_seq{0};
    uint32_t luma_pixels[WindowGlassLumaGrid::kGridPixels]{};
    std::atomic<uint64_t> luma_gen{0};

    // Lock-free 2-slot screen-space 16x16 popup luma sampler (slot 0 = root menu, slot 1 = active submenu).
    struct PopupReqSlot {
        RECT rect{};
        HWND target_hwnd = nullptr;
        uint64_t seq = 0;
    };
    mutable std::mutex popup_req_mutex;
    PopupReqSlot popup_req[WindowGlassThread::kPopupSampleSlots]{};
    std::atomic<uint64_t> popup_req_seq_total{0};
    std::atomic<bool> popup_any_active{false};

    struct PopupOutSlot {
        std::atomic<uint64_t> seq{0};
        std::atomic<uint64_t> clear_epoch{0};
        uint32_t pixels[WindowGlassThread::kPopupGridPixels]{};
        RECT rect{};
        uint64_t epoch = 0;
        std::atomic<uint64_t> gen{0};
    };
    PopupOutSlot popup_out[WindowGlassThread::kPopupSampleSlots]{};
    std::atomic<uint64_t> popup_luma_gen{0};

    // On-demand legacy shared texture for WS_CHILD native extension settings
    mutable std::mutex embedded_mutex;
    HANDLE embedded_handle = nullptr;
    RECT embedded_area{};
    uint64_t embedded_gen = 0;

    // Diagnostics counters
    std::atomic<uint64_t> frames_presented{0};
    std::atomic<uint64_t> rim_only_frames{0};
    std::atomic<uint64_t> rim_cache_bytes{0};
    std::atomic<uint64_t> device_recoveries{0};
    std::atomic<uint64_t> skipped_still_drawing{0};
    std::atomic<int> active_swap_effect{static_cast<int>(DXGI_SWAP_EFFECT_FLIP_DISCARD)};
    std::atomic<int> active_alpha_mode{static_cast<int>(DXGI_ALPHA_MODE_PREMULTIPLIED)};
    std::atomic<UINT> active_swapchain_flags{0};
    // Cumulative microseconds a full frame spent getting the underlay, drawing, and presenting.
    std::atomic<uint64_t> phase_us[3]{};
    void AddPhase(int i, int64_t since_us) noexcept {
        const int64_t d = QpcNowUs() - since_us;
        if (d > 0) phase_us[i].fetch_add(static_cast<uint64_t>(d), std::memory_order_relaxed);
    }

    // -------------------------------------------------------------------------
    // Worker-thread-only graphics & glass state (NEVER touched from UI thread)
    // -------------------------------------------------------------------------
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> d3d_ctx;
    ComPtr<IDXGIDevice1> dxgi_dev;
    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<ID2D1Device> d2d_dev;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<IDXGISwapChain1> swap_chain;
    ComPtr<ID2D1Bitmap1> target_bmp;
    ComPtr<IWICImagingFactory> wic;
    HANDLE latency_waitable = nullptr;
    bool latency_token_held = false;
    UINT swapchain_flags = 0;
    DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    DXGI_ALPHA_MODE swap_alpha_mode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    int backing_w = 0;
    int backing_h = 0;
    bool can_present_partial = false;

    // On-demand GPU-local cached interior surface for Rim-Only pointer hover (0 MB at idle / drag / live video).
    ComPtr<ID2D1Bitmap1> cached_rim_bmp;
    int cached_rim_w = 0;
    int cached_rim_h = 0;
    bool cached_rim_valid = false;
    bool last_rim_is_static = false;
    UINT last_rim_src_lw = 0;
    UINT last_rim_src_lh = 0;
    float last_rim_ox = 0.0f;
    float last_rim_oy = 0.0f;

    // Worker-thread 32x32 D3D11 non-blocking luma readback staging
    ComPtr<ID3D11Texture2D> luma_tex;
    ComPtr<ID3D11Texture2D> luma_stage[2];
    ComPtr<ID2D1Bitmap1> luma_rt;
    ComPtr<ID2D1DeviceContext> luma_dc;
    unsigned luma_slot = 0;
    bool luma_pending = false;
    bool luma_deferred = false;
    uint64_t luma_rb_tick = 0;
    uint64_t luma_sampled_gen = 0;
    uint64_t luma_seen_gen = 0;
    uint64_t luma_gen_tick = 0;
    bool luma_live_stream = false;
    D2D1_RECT_F luma_last_crop{};
    bool luma_ever_posted = false;
    bool luma_deferred_publish = false;
    uint64_t last_posted_ink_sig = 0;
    uint64_t last_posted_coarse_mask = 0;
    uint64_t last_drag_luma_post_ms = 0;
    uint32_t last_harvested_pbgra[WindowGlassLumaGrid::kGridPixels]{};
    bool has_harvested_pbgra = false;

    // On-demand worker-thread 16x16 popup luma staging (0 VRAM when no popup is open)
    ComPtr<ID3D11Texture2D> popup_luma_tex;
    ComPtr<ID3D11Texture2D> popup_luma_stage[WindowGlassThread::kPopupSampleSlots][2];
    ComPtr<ID2D1Bitmap1> popup_luma_rt;
    ComPtr<ID2D1DeviceContext> popup_luma_dc;
    struct PopupWorkerSlot {
        unsigned stage_slot = 0;
        bool pending = false;
        bool pending_live_first_frame = false;
        bool live_underlay_drawn = false;
        uint64_t sampled_req_seq = 0;
        uint64_t sampled_src_gen = 0;
        uint64_t last_rb_tick = 0;
        RECT sampled_rect{};
        RECT pending_rect{};
        bool ever_published = false;
        uint16_t last_band_mask = 0;
        uint64_t last_coarse_mask = 0;
    };
    PopupWorkerSlot popup_worker[WindowGlassThread::kPopupSampleSlots]{};
    std::unique_ptr<WindowUnderlaySource> popup_underlay;

    // Worker-thread ping-pong double-buffered embedded shared textures (CE-T2: zero cross-device tearing)
    ComPtr<ID3D11Texture2D> embedded_tex[2];
    unsigned embedded_slot = 0;
    uint32_t embedded_tex_w = 0;
    uint32_t embedded_tex_h = 0;
    RECT embedded_last_area{};

    // Worker-thread glass engines & static wallpaper cache
    std::unique_ptr<WindowUnderlaySource> underlay_source;
    detail::GlassLayerEngine eng;
    WindowGlassLumaGrid local_luma;
    ComPtr<ID2D1Bitmap1> wall_bmp;
    std::wstring wall_path;
    uint64_t wall_mat_gen = 0;
    uint64_t wall_epoch = 0;
    uint64_t wall_checked_ms = 0;
    uint64_t wall_release_ms = 0;
    std::wstring resolved_sys_wall;

    // Worker-thread last-frame state (for Rim-Only fast path; CE-T6: cached plan ensures 0 LSB seam)
    ComPtr<ID2D1Bitmap1> last_sharp_src;
    detail::GlassLayerPlan last_sharp_plan{};
    RECT last_sharp_scr{};
    POINT last_origin{};
    int last_lw = 0;
    int last_lh = 0;
    uint64_t last_sharp_gen = 0;
    uint64_t last_underlay_gen = 0;
    bool last_was_sharp_full = false;
    // Compact pre-minimize CPU underlay snapshot (0 MB VRAM while paused, <= 960x540 PBGRA <= 2 MB RAM).
    // Bridges multi-window WGC cold-start on restore so Frame 1 renders in <60 ms with zero flash.
    std::vector<uint8_t> resume_px;
    uint32_t resume_w = 0;
    uint32_t resume_h = 0;
    RECT resume_win_rect{};
    uint64_t resume_wall_epoch = 0;
    ComPtr<ID2D1Bitmap1> resume_bmp;
    uint64_t last_presented_scene_seq = 0;
    uint64_t last_presented_move_seq = 0;
    uint64_t last_presented_pointer_seq = 0;
    uint64_t last_presented_resize_seq = 0;
    int64_t last_present_us = 0;
    static constexpr DWORD kIdleTrimMs = 1500;
    uint64_t trim_due_ms = 0;
    uint64_t last_move_ms = 0;
    uint64_t last_resize_ms = 0;
    uint64_t last_scene_change_ms = 0;
    uint64_t last_poll_ms = 0;

    void SignalWake() noexcept {
        if (wake_event) SetEvent(wake_event);
    }

    void ClearPublishedSwapChain() noexcept {
        std::lock_guard<std::mutex> lock(swap_mutex);
        published_swapchain.Reset();
    }

    void ClearEmbeddedShared() noexcept {
        embedded_tex[0].Reset();
        embedded_tex[1].Reset();
        embedded_slot = 0;
        embedded_tex_w = 0;
        embedded_tex_h = 0;
        embedded_last_area = {};
        std::lock_guard<std::mutex> lock(embedded_mutex);
        embedded_handle = nullptr;
        embedded_area = {};
    }

    void ReleaseCachedRim() noexcept {
        cached_rim_bmp.Reset();
        rim_cache_bytes.store(0, std::memory_order_relaxed);
        cached_rim_w = 0;
        cached_rim_h = 0;
        cached_rim_valid = false;
    }

    D2D1_ALPHA_MODE TargetAlphaMode() const noexcept {
        return swap_alpha_mode == DXGI_ALPHA_MODE_IGNORE
            ? D2D1_ALPHA_MODE_IGNORE
            : D2D1_ALPHA_MODE_PREMULTIPLIED;
    }

    bool CaptureCachedRimFromBackbuffer(int lw, int lh) noexcept {
        if (!dc || !target_bmp || lw <= 0 || lh <= 0) {
            ReleaseCachedRim();
            return false;
        }
        const auto tsz = target_bmp->GetPixelSize();
        if (static_cast<UINT32>(lw) > tsz.width || static_cast<UINT32>(lh) > tsz.height) {
            ReleaseCachedRim();
            return false;
        }
        const D2D1_ALPHA_MODE target_am = TargetAlphaMode();
        if (!cached_rim_bmp || cached_rim_w != lw || cached_rim_h != lh ||
            cached_rim_bmp->GetPixelFormat().alphaMode != target_am) {
            cached_rim_bmp.Reset();
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, target_am),
                96.0f, 96.0f);
            if (FAILED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(lw), static_cast<UINT32>(lh)),
                                        nullptr, 0, &bp, &cached_rim_bmp)) || !cached_rim_bmp) {
                ReleaseCachedRim();
                return false;
            }
            cached_rim_w = lw;
            cached_rim_h = lh;
            rim_cache_bytes.store(uint64_t(lw) * lh * 4u, std::memory_order_relaxed);
        }
        const D2D1_POINT_2U dst_pt{0u, 0u};
        const D2D1_RECT_U src_u{0u, 0u, static_cast<UINT32>(lw), static_cast<UINT32>(lh)};
        if (FAILED(cached_rim_bmp->CopyFromBitmap(&dst_pt, target_bmp.Get(), &src_u))) {
            ReleaseCachedRim();
            return false;
        }
        cached_rim_valid = true;
        return true;
    }

    void CloseLatencyWaitable() noexcept {
        if (latency_waitable) {
            CloseHandle(latency_waitable);
            latency_waitable = nullptr;
        }
        latency_token_held = false;
        swapchain_flags = 0;
        active_swapchain_flags.store(0u, std::memory_order_relaxed);
    }

    void ReleasePopupLuma() noexcept {
        popup_luma_rt.Reset();
        popup_luma_dc.Reset();
        popup_luma_tex.Reset();
        if (popup_underlay) {
            popup_underlay->SetWakeEvent(nullptr);
            popup_underlay->Reset();
            popup_underlay.reset();
        }
        for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots; ++i) {
            popup_luma_stage[i][0].Reset();
            popup_luma_stage[i][1].Reset();
            popup_worker[i] = {};
        }
    }

    void ClearResumeSnapshot() noexcept {
        resume_bmp.Reset();
        resume_px.clear();
        resume_px.shrink_to_fit();
        resume_w = 0;
        resume_h = 0;
        resume_win_rect = {};
        resume_wall_epoch = 0;
    }

    // Downsample the window-cropped live underlay into compact CPU PBGRA (<= 960x540) before
    // freeing GPU resources on minimize; all temporary GPU resources are released immediately
    // so paused VRAM stays ~0 MB. When !last_was_sharp_full (e.g. rapid re-minimize while
    // resume_bmp is still bridging WGC warm-up), returns early preserving existing resume_px.
    void CaptureResumeSnapshot() noexcept {
        if (!d3d || !d3d_ctx || !d2d_dev || !last_was_sharp_full || last_rim_is_static ||
            !last_sharp_src || last_lw <= 0 || last_lh <= 0 ||
            last_sharp_scr.right <= last_sharp_scr.left ||
            last_sharp_scr.bottom <= last_sharp_scr.top) {
            return;
        }
        const auto src_sz = last_sharp_src->GetPixelSize();
        if (src_sz.width == 0 || src_sz.height == 0) return;

        const float slw = static_cast<float>(last_sharp_scr.right - last_sharp_scr.left);
        const float slh = static_cast<float>(last_sharp_scr.bottom - last_sharp_scr.top);
        const float ox = static_cast<float>(last_origin.x - last_sharp_scr.left);
        const float oy = static_cast<float>(last_origin.y - last_sharp_scr.top);
        const float sw = static_cast<float>(src_sz.width);
        const float sh = static_cast<float>(src_sz.height);
        const D2D1_RECT_F src_rc{
            std::clamp(ox / slw * sw, 0.0f, sw),
            std::clamp(oy / slh * sh, 0.0f, sh),
            std::clamp((ox + static_cast<float>(last_lw)) / slw * sw, 0.0f, sw),
            std::clamp((oy + static_cast<float>(last_lh)) / slh * sh, 0.0f, sh)
        };
        if (src_rc.right <= src_rc.left || src_rc.bottom <= src_rc.top) return;

        constexpr uint32_t kMaxW = 2560u;
        constexpr uint32_t kMaxH = 1600u;
        uint32_t tw = static_cast<uint32_t>(last_lw);
        uint32_t th = static_cast<uint32_t>(last_lh);
        if (tw > kMaxW || th > kMaxH) {
            const double sc = (std::min)(double(kMaxW) / double(tw), double(kMaxH) / double(th));
            tw = (std::max)(1u, static_cast<uint32_t>(std::lround(double(tw) * sc)));
            th = (std::max)(1u, static_cast<uint32_t>(std::lround(double(th) * sc)));
        }

        ComPtr<ID3D11Texture2D> rt_tex;
        D3D11_TEXTURE2D_DESC td{tw, th, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &rt_tex)) || !rt_tex) return;

        ComPtr<ID2D1DeviceContext> tmp_dc;
        if (FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &tmp_dc)) || !tmp_dc) return;
        ComPtr<IDXGISurface> rt_surf;
        ComPtr<ID2D1Bitmap1> tmp_rt;
        const auto bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(rt_tex.As(&rt_surf)) || !rt_surf ||
            FAILED(tmp_dc->CreateBitmapFromDxgiSurface(rt_surf.Get(), &bp, &tmp_rt)) || !tmp_rt) {
            return;
        }
        tmp_dc->SetTarget(tmp_rt.Get());
        tmp_dc->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
        tmp_dc->SetDpi(96.0f, 96.0f);
        tmp_dc->BeginDraw();
        tmp_dc->Clear(D2D1::ColorF(0, 0, 0, 1));
        const D2D1_RECT_F dst_rc{0.0f, 0.0f, static_cast<float>(tw), static_cast<float>(th)};
        tmp_dc->DrawBitmap(last_sharp_src.Get(), dst_rc, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &src_rc);
        if (FAILED(tmp_dc->EndDraw())) {
            tmp_dc->SetTarget(nullptr);
            return;
        }
        tmp_dc->SetTarget(nullptr);

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> stage_tex;
        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &stage_tex)) || !stage_tex) return;
        d3d_ctx->CopyResource(stage_tex.Get(), rt_tex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3d_ctx->Map(stage_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return;

        const size_t row_bytes = static_cast<size_t>(tw) * 4u;
        std::vector<uint8_t> px(row_bytes * static_cast<size_t>(th));
        const auto* src_bytes = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < th; ++y) {
            std::memcpy(px.data() + static_cast<size_t>(y) * row_bytes,
                        src_bytes + static_cast<size_t>(y) * mapped.RowPitch,
                        row_bytes);
        }
        d3d_ctx->Unmap(stage_tex.Get(), 0);

        resume_bmp.Reset();
        resume_px = std::move(px);
        resume_w = tw;
        resume_h = th;
        resume_win_rect = {last_origin.x, last_origin.y, last_origin.x + last_lw, last_origin.y + last_lh};
        resume_wall_epoch = wallpaper_epoch.load(std::memory_order_acquire);
    }

    ID2D1Bitmap1* EnsureResumeBitmap(const RECT& cur_win_rect) noexcept {
        if (resume_px.empty() || resume_w == 0 || resume_h == 0 || !dc) return nullptr;
        if (resume_wall_epoch != wallpaper_epoch.load(std::memory_order_acquire)) {
            ClearResumeSnapshot();
            return nullptr;
        }
        const auto abs_diff = [](LONG a, LONG b) noexcept -> LONG {
            return a >= b ? (a - b) : (b - a);
        };
        if (abs_diff(cur_win_rect.left, resume_win_rect.left) > 32L ||
            abs_diff(cur_win_rect.top, resume_win_rect.top) > 32L ||
            abs_diff(cur_win_rect.right, resume_win_rect.right) > 32L ||
            abs_diff(cur_win_rect.bottom, resume_win_rect.bottom) > 32L) {
            return nullptr;
        }
        if (!resume_bmp) {
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(dc->CreateBitmap(D2D1::SizeU(resume_w, resume_h),
                                        resume_px.data(), resume_w * 4u, &bp, &resume_bmp)) || !resume_bmp) {
                resume_bmp.Reset();
                return nullptr;
            }
        }
        return resume_bmp.Get();
    }

    // Lightweight minimize/pause release: frees swapchain, underlay, cached bitmaps, and trims
    // DXGI residency to near-zero VRAM while keeping D3D11/D2D1/WIC devices warm so restore
    // recreates the swapchain and renders Frame 1 in ~2-5 ms instead of a ~40-80 ms cold init.
    void ReleaseSurfacesForPause(bool capture_resume = true) noexcept {
        if (capture_resume) {
            CaptureResumeSnapshot();
        }
        resume_bmp.Reset();
        active.store(false, std::memory_order_release);
        ReleaseCachedRim();
        trim_due_ms = 0;
        if (!popup_any_active.load(std::memory_order_acquire)) {
            ReleasePopupLuma();
            for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots; ++i) {
                popup_out[i].clear_epoch.fetch_add(1u, std::memory_order_release);
            }
        }
        last_sharp_src.Reset();
        last_sharp_gen = 0;
        last_underlay_gen = 0;
        last_lw = 0;
        last_lh = 0;
        last_was_sharp_full = false;
        last_rim_is_static = false;
        can_present_partial = false;
        ClearEmbeddedShared();
        if (underlay_source) {
            underlay_source->SetWakeEvent(nullptr);
            underlay_source->Reset();
            underlay_source.reset();
        }
        eng.Reset();
        local_luma.Invalidate();
        wall_bmp.Reset();
        wall_path.clear();
        wall_release_ms = 0;
        luma_rt.Reset();
        luma_dc.Reset();
        luma_tex.Reset();
        luma_stage[0].Reset();
        luma_stage[1].Reset();
        luma_pending = false;
        luma_deferred = false;
        luma_deferred_publish = false;
        luma_live_stream = false;
        luma_seen_gen = luma_gen_tick = luma_sampled_gen = 0;
        luma_ever_posted = false;
        has_harvested_pbgra = false;
        last_posted_ink_sig = 0;
        last_posted_coarse_mask = 0;
        last_drag_luma_post_ms = 0;
        last_scene_change_ms = 0;
        last_present_us = 0;
        move_valid.store(false, std::memory_order_release);
        last_presented_move_seq = move_seq.load(std::memory_order_acquire);
        target_bmp.Reset();
        if (dc) dc->SetTarget(nullptr);
        ClearPublishedSwapChain();
        CloseLatencyWaitable();
        swap_chain.Reset();
        backing_w = 0;
        backing_h = 0;
        if (d3d_ctx) {
            d3d_ctx->ClearState();
            d3d_ctx->Flush();
        }
        if (d2d_dev) {
            d2d_dev->ClearResources(0);
        }
        if (dxgi_dev) {
            ComPtr<IDXGIDevice3> dxgi3;
            if (SUCCEEDED(dxgi_dev.As(&dxgi3)) && dxgi3) {
                dxgi3->Trim();
            }
        }
    }

    void ReleaseGraphics() noexcept {
        ReleaseSurfacesForPause(false);
        ClearResumeSnapshot();
        dc.Reset();
        d2d_dev.Reset();
        d2d_factory.Reset();
        dxgi_dev.Reset();
        d3d_ctx.Reset();
        d3d.Reset();
        wic.Reset();
    }

    bool InitDevice() noexcept {
        if (d3d && dc && d2d_factory && d2d_dev) return true;
        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, kLevels, ARRAYSIZE(kLevels),
            D3D11_SDK_VERSION, &d3d, nullptr, &d3d_ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, kLevels, ARRAYSIZE(kLevels),
                D3D11_SDK_VERSION, &d3d, nullptr, &d3d_ctx);
        }
        if (FAILED(hr) || !d3d || !d3d_ctx) return false;
        if (FAILED(d3d.As(&dxgi_dev)) || !dxgi_dev) return false;
        dxgi_dev->SetMaximumFrameLatency(2);

        D2D1_FACTORY_OPTIONS fopts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                     &fopts, reinterpret_cast<void**>(d2d_factory.GetAddressOf())))) return false;
        if (FAILED(d2d_factory->CreateDevice(dxgi_dev.Get(), &d2d_dev))) return false;
        if (FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return false;
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (!wic) {
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        }
        return true;
    }

    bool BindSwapChainTarget() noexcept {
        target_bmp.Reset();
        if (dc) dc->SetTarget(nullptr);
        if (!swap_chain || !dc) return false;
        ComPtr<IDXGISurface> surf;
        if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&surf))) || !surf) return false;
        const auto bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, TargetAlphaMode()),
            96.0f, 96.0f);
        if (FAILED(dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &target_bmp)) || !target_bmp) return false;
        dc->SetTarget(target_bmp.Get());
        return true;
    }

    bool EnsureSwapChain(int logical_w, int logical_h) noexcept {
        if (!InitDevice()) return false;
        const int lw = (std::max)(1, logical_w);
        const int lh = (std::max)(1, logical_h);
        if (!swap_chain) {
            CloseLatencyWaitable();
            ComPtr<IDXGIAdapter> adapter;
            ComPtr<IDXGIFactory2> factory;
            if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter ||
                FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || !factory) {
                return false;
            }
            const int bw = AlignGrow(lw, 64);
            const int bh = AlignGrow(lh, 64);
            const bool win11 = pulse::os::TrueWindowsBuild() >= 22000u;
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = static_cast<UINT>(bw);
            desc.Height = static_cast<UINT>(bh);
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            // Triple-buffered waitable FLIP_DISCARD mailbox swapchain: DWM can drop
            // superseded intermediate frames during 125 Hz SetWindowPos drags and rapid
            // hovers instead of blocking ~80 ms inside 2-buffer FLIP_SEQUENTIAL Present.
            desc.BufferCount = 3;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            // CreateSwapChainForComposition requires DXGI_SCALING_STRETCH; DComp renders 1:1
            // pixels clipped cleanly by Compositor::SetBackdropClip(logical_w, logical_h).
            desc.Scaling = DXGI_SCALING_STRETCH;
            // On Win11 DWMWCP_ROUND hardware-clips the 4 rounded corners, so an opaque
            // backdrop surface lets DWM skip alpha-blending behind backdropVisual_.
            desc.AlphaMode = win11 ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
            desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

            auto try_create_and_bind = [&](const DXGI_SWAP_CHAIN_DESC1& cand) noexcept -> bool {
                swap_chain.Reset();
                if (FAILED(factory->CreateSwapChainForComposition(d3d.Get(), &cand, nullptr, &swap_chain)) || !swap_chain) {
                    swap_chain.Reset();
                    return false;
                }
                swap_alpha_mode = cand.AlphaMode;
                if (!BindSwapChainTarget()) {
                    swap_chain.Reset();
                    return false;
                }
                swap_effect = cand.SwapEffect;
                swapchain_flags = cand.Flags;
                return true;
            };

            bool ok = try_create_and_bind(desc);
            if (!ok && desc.AlphaMode == DXGI_ALPHA_MODE_IGNORE) {
                desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
                ok = try_create_and_bind(desc);
            }
            if (!ok && desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) {
                desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                ok = try_create_and_bind(desc);
            }
            if (!ok && desc.Flags != 0u) {
                desc.Flags = 0u;
                desc.BufferCount = 2;
                ok = try_create_and_bind(desc);
            }
            if (!ok) {
                backing_w = backing_h = 0;
                return false;
            }

            if (swapchain_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
                ComPtr<IDXGISwapChain2> sc2;
                if (SUCCEEDED(swap_chain.As(&sc2)) && sc2) {
                    // FLIP_DISCARD mailbox drops superseded frames, so latency=3 matches BufferCount=3
                    // without adding display lag while preventing SetWindowPos retirement stalls.
                    sc2->SetMaximumFrameLatency(swap_effect == DXGI_SWAP_EFFECT_FLIP_DISCARD ? 3u : 2u);
                    latency_waitable = sc2->GetFrameLatencyWaitableObject();
                }
            }
            latency_token_held = false;
            backing_w = bw;
            backing_h = bh;
            can_present_partial = false;
            active_swap_effect.store(static_cast<int>(swap_effect), std::memory_order_relaxed);
            active_alpha_mode.store(static_cast<int>(swap_alpha_mode), std::memory_order_relaxed);
            active_swapchain_flags.store(swapchain_flags, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(swap_mutex);
                published_swapchain = swap_chain;
            }
            // Do NOT post msg_swapchain_ready here: the swapchain has not presented Frame 1 yet.
            // Posting only after the first Present() + luma publish prevents attaching a blank
            // or stale-fallback backdrop visual on cold start and minimize -> restore.
            return true;
        }
        // Grow-only resize: only call ResizeBuffers when logical dimensions exceed backing.
        if (lw > backing_w || lh > backing_h) {
            const int bw = (std::max)(backing_w, AlignGrow(lw, 128));
            const int bh = (std::max)(backing_h, AlignGrow(lh, 128));
            return ResizeSwapChainBuffers(bw, bh);
        }
        return target_bmp != nullptr || BindSwapChainTarget();
    }

    bool ResizeSwapChainBuffers(int bw, int bh) noexcept {
        if (!swap_chain || !dc || bw <= 0 || bh <= 0) return false;
        ReleaseCachedRim();
        target_bmp.Reset();
        dc->SetTarget(nullptr);
        if (d3d_ctx) d3d_ctx->Flush();
        const HRESULT hr = swap_chain->ResizeBuffers(0, static_cast<UINT>(bw), static_cast<UINT>(bh),
                                                     DXGI_FORMAT_UNKNOWN, swapchain_flags);
        if (FAILED(hr)) return false;
        backing_w = bw;
        backing_h = bh;
        can_present_partial = false;
        return BindSwapChainTarget();
    }

    bool EnsureLumaStaging() noexcept {
        if (luma_tex && luma_rt && luma_stage[0] && luma_stage[1] && luma_dc) return true;
        if (!d3d || !d2d_dev) return false;
        if (!luma_dc && FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &luma_dc))) return false;
        constexpr UINT kS = static_cast<UINT>(WindowGlassLumaGrid::kGridSide);
        D3D11_TEXTURE2D_DESC td{kS, kS, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &luma_tex)) || !luma_tex) return false;
        ComPtr<IDXGISurface> surf;
        const auto bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(luma_tex.As(&surf)) || FAILED(luma_dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &luma_rt))) {
            return false;
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(d3d->CreateTexture2D(&td, nullptr, &luma_stage[0])) ||
            FAILED(d3d->CreateTexture2D(&td, nullptr, &luma_stage[1]))) {
            return false;
        }
        return true;
    }

    void NoteLumaSource(uint64_t source_gen, uint64_t now) noexcept {
        if (source_gen && source_gen != luma_seen_gen) {
            luma_live_stream = luma_gen_tick != 0 && now - luma_gen_tick < 120u;
            luma_gen_tick = now;
            luma_seen_gen = source_gen;
        } else if (now - luma_gen_tick >= 180u) {
            luma_live_stream = false;
        }
    }

    void SampleLumaAsync(ID2D1Bitmap1* src_bmp, uint32_t sw, uint32_t sh,
                         const D2D1_RECT_F& crop_px, uint64_t source_gen, bool force_sync,
                         bool dark, ID2D1Bitmap1* fallback = nullptr,
                         const D2D1_RECT_F& fallback_crop = {}) noexcept {
        if (!src_bmp || !sw || !sh || !EnsureLumaStaging()) return;
        constexpr float kS = float(WindowGlassLumaGrid::kGridSide);
        const auto crop = detail::MapGlassLumaCrop(crop_px, float(sw), float(sh), kS);
        const auto fallback_size = fallback ? fallback->GetPixelSize() : D2D1_SIZE_U{};
        const auto fill = detail::MapGlassLumaCrop(fallback_crop, float(fallback_size.width),
                                                  float(fallback_size.height), kS);
        if (!crop.valid && !fill.valid) return;

        const uint64_t now = GetTickCount64();
        NoteLumaSource(source_gen, now);

        const bool crop_chg = std::fabs(crop_px.left - luma_last_crop.left) > 0.5f ||
                              std::fabs(crop_px.top - luma_last_crop.top) > 0.5f ||
                              std::fabs(crop_px.right - luma_last_crop.right) > 0.5f ||
                              std::fabs(crop_px.bottom - luma_last_crop.bottom) > 0.5f;
        const bool gen_chg = (source_gen == 0) || (source_gen != luma_sampled_gen);
        constexpr uint32_t kSide = static_cast<uint32_t>(WindowGlassLumaGrid::kGridSide);

        auto draw_grid = [&]() noexcept {
            return detail::DrawOnTarget(luma_dc.Get(), luma_rt.Get(), [&] {
                const bool full = crop.valid && crop.grid.left == 0.f && crop.grid.top == 0.f &&
                                  crop.grid.right == kS && crop.grid.bottom == kS;
                if (!full) {
                    luma_dc->Clear(dark ? D2D1::ColorF(0.08f, 0.09f, 0.12f)
                                        : D2D1::ColorF(0.96f, 0.97f, 0.99f));
                    if (fill.valid) luma_dc->DrawBitmap(fallback, &fill.grid, 1.f,
                        D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &fill.source);
                }
                if (crop.valid) luma_dc->DrawBitmap(src_bmp, &crop.grid, 1.f,
                    D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &crop.source);
            });
        };
        auto harvest_slot = [&](unsigned slot, UINT map_flags) noexcept -> bool {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(d3d_ctx->Map(luma_stage[slot].Get(), 0, D3D11_MAP_READ, map_flags, &m)) || !m.pData) {
                return false;
            }
            const auto* bytes = static_cast<const uint8_t*>(m.pData);
            for (uint32_t y = 0; y < kSide; ++y) {
                std::memcpy(last_harvested_pbgra + y * kSide, bytes + size_t(y) * m.RowPitch, kSide * 4u);
            }
            d3d_ctx->Unmap(luma_stage[slot].Get(), 0);
            has_harvested_pbgra = true;
            local_luma.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(last_harvested_pbgra), kSide * 4u, kSide);
            return true;
        };

        if (force_sync || !local_luma.Valid()) {
            luma_pending = false;
            luma_deferred = false;
            if (draw_grid()) {
                d3d_ctx->CopyResource(luma_stage[0].Get(), luma_tex.Get());
                if (harvest_slot(0, 0)) {
                    luma_rb_tick = now;
                    luma_sampled_gen = source_gen;
                    luma_last_crop = crop_px;
                }
            }
            return;
        }
        if (luma_pending && harvest_slot(luma_slot, D3D11_MAP_FLAG_DO_NOT_WAIT)) {
            luma_pending = false;
        }
        if (!luma_pending && (gen_chg || crop_chg || luma_deferred)) {
            if (now - luma_rb_tick >= 33u) {
                if (draw_grid()) {
                    luma_slot ^= 1u;
                    d3d_ctx->CopyResource(luma_stage[luma_slot].Get(), luma_tex.Get());
                    luma_pending = true;
                    luma_deferred = false;
                    luma_rb_tick = now;
                    luma_sampled_gen = source_gen;
                    luma_last_crop = crop_px;
                }
            } else {
                luma_deferred = true;
            }
        }
    }

    void MaybePublishLumaToUi(bool force_notify = false, bool dragging_now = false, bool fine_live_ink = false) noexcept {
        if (!has_harvested_pbgra || !local_luma.Valid()) return;
        const uint64_t now_ms = GetTickCount64();
        const uint64_t coarse_mask = local_luma.CoarsePolarityMask(last_posted_coarse_mask, luma_ever_posted);
        const bool coarse_flipped = !luma_ever_posted || (coarse_mask != last_posted_coarse_mask);
        const uint64_t sig = local_luma.ComputeInkSignature();

        // A single grid cell can cover a glyph, even if the coarse 8x8
        // mask and the tracked large zones do not change their ink.
        const bool fine_delta = fine_live_ink && luma_ever_posted && !coarse_flipped &&
            detail::GlassLumaCellChanged(luma_pixels, last_harvested_pbgra);
        if (luma_ever_posted && !force_notify) {
            if (!coarse_flipped && !fine_delta && ((!fine_live_ink && dragging_now) || sig == last_posted_ink_sig)) {
                if (!fine_live_ink && dragging_now) luma_deferred_publish = true;
                return;
            }
            if (!fine_live_ink && dragging_now) {
                constexpr uint64_t delay = 90u;
                if (last_drag_luma_post_ms != 0 && now_ms >= last_drag_luma_post_ms &&
                    (now_ms - last_drag_luma_post_ms) < delay) {
                    luma_deferred_publish = true;
                    return;
                }
                last_drag_luma_post_ms = now_ms;
            }
        }

        // Lock-free seqlock write (CE-T1: release fence after odd store orders memcpy after odd seq).
        const uint64_t s0 = luma_seq.load(std::memory_order_relaxed);
        luma_seq.store(s0 + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(luma_pixels, last_harvested_pbgra, sizeof(luma_pixels));
        luma_gen.fetch_add(1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        luma_seq.store(s0 + 2u, std::memory_order_relaxed);

        last_posted_ink_sig = sig;
        last_posted_coarse_mask = coarse_mask;
        luma_ever_posted = true;
        if (!dragging_now) luma_deferred_publish = false;
        if (hwnd && msg_luma_ready) {
            PostMessageW(hwnd, msg_luma_ready, 0, 0);
        }
    }

    bool EnsurePopupLumaStaging() noexcept {
        bool ready = (popup_luma_tex && popup_luma_rt && popup_luma_dc);
        for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots && ready; ++i) {
            ready = popup_luma_stage[i][0] && popup_luma_stage[i][1];
        }
        if (ready) return true;
        if (!d3d || !d2d_dev) return false;
        if (!popup_luma_dc && FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &popup_luma_dc))) {
            return false;
        }
        constexpr UINT kPS = static_cast<UINT>(WindowGlassThread::kPopupGridSide);
        D3D11_TEXTURE2D_DESC td{kPS, kPS, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (!popup_luma_tex && (FAILED(d3d->CreateTexture2D(&td, nullptr, &popup_luma_tex)) || !popup_luma_tex)) {
            return false;
        }
        if (!popup_luma_rt) {
            ComPtr<IDXGISurface> surf;
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(popup_luma_tex.As(&surf)) ||
                FAILED(popup_luma_dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &popup_luma_rt))) {
                return false;
            }
        }
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots; ++i) {
            for (size_t s = 0; s < 2; ++s) {
                if (!popup_luma_stage[i][s] &&
                    FAILED(d3d->CreateTexture2D(&td, nullptr, &popup_luma_stage[i][s]))) {
                    return false;
                }
            }
        }
        return true;
    }

    bool SamplePopupSlots(const WindowGlassScene& sc, uint64_t now_ms) noexcept {
        PopupReqSlot reqs[WindowGlassThread::kPopupSampleSlots]{};
        uint64_t req_epochs[WindowGlassThread::kPopupSampleSlots]{};
        bool any_req = false;
        bool any_target_hwnd = false;
        {
            std::lock_guard<std::mutex> lk(popup_req_mutex);
            for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots; ++i) {
                reqs[i] = popup_req[i];
                req_epochs[i] = popup_out[i].clear_epoch.load(std::memory_order_acquire);
                if (reqs[i].rect.right > reqs[i].rect.left && reqs[i].rect.bottom > reqs[i].rect.top) {
                    any_req = true;
                    if (reqs[i].target_hwnd && IsWindow(reqs[i].target_hwnd)) any_target_hwnd = true;
                }
            }
        }
        if (!any_req) {
            if (popup_luma_tex || popup_luma_rt || popup_luma_dc || popup_underlay) {
                ReleasePopupLuma();
            }
            return false;
        }
        if (!any_target_hwnd && popup_underlay) {
            popup_underlay->SetWakeEvent(nullptr);
            popup_underlay->Reset();
            popup_underlay.reset();
        }
        if (!InitDevice() || !EnsurePopupLumaStaging()) return false;

        WindowGlassSettings eff = sc.settings;
        eff.Normalize();
        const bool realtime = (eff.rate != 0) && !sc.battery_static;
        constexpr uint32_t kPS = static_cast<uint32_t>(WindowGlassThread::kPopupGridSide);
        bool notified = false;

        auto publish_slot = [&](size_t i, const uint32_t* pbgra, const RECT& rect, uint64_t epoch, bool force_post) noexcept {
            auto& ws = popup_worker[i];
            auto& out = popup_out[i];
            GlassBackdropZoneMetrics bands[16]{};
            uint16_t mask = ws.last_band_mask;
            ComputePopupBandMetrics(pbgra, int(kPS), sc.dark, eff, bands, &mask, ws.ever_published);
            const uint64_t coarse_mask = ComputeCoarsePolarityMask(
                pbgra, int(kPS), kGlassPolarityDarkThreshold, kGlassPolarityLightThreshold,
                ws.last_coarse_mask, ws.ever_published, sc.dark);
            const bool rect_changed = (rect.left != ws.sampled_rect.left || rect.top != ws.sampled_rect.top ||
                                       rect.right != ws.sampled_rect.right || rect.bottom != ws.sampled_rect.bottom);
            const bool flipped = !ws.ever_published || rect_changed || (mask != ws.last_band_mask) ||
                                 (coarse_mask != ws.last_coarse_mask);

            const uint64_t s0 = out.seq.load(std::memory_order_relaxed);
            out.seq.store(s0 + 1u, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            std::memcpy(out.pixels, pbgra, sizeof(out.pixels));
            out.rect = rect;
            out.epoch = epoch;
            out.gen.fetch_add(1u, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            out.seq.store(s0 + 2u, std::memory_order_relaxed);

            ws.sampled_rect = rect;
            ws.last_band_mask = mask;
            ws.last_coarse_mask = coarse_mask;
            ws.ever_published = true;
            if (flipped || force_post) {
                popup_luma_gen.fetch_add(1u, std::memory_order_release);
                notified = true;
            }
        };

        auto harvest_popup = [&](size_t i, unsigned st_slot, UINT map_flags, const RECT& rect, uint64_t epoch, bool force_post) noexcept -> bool {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(d3d_ctx->Map(popup_luma_stage[i][st_slot].Get(), 0, D3D11_MAP_READ, map_flags, &m)) || !m.pData) {
                return false;
            }
            uint32_t buf[WindowGlassThread::kPopupGridPixels]{};
            const auto* bytes = static_cast<const uint8_t*>(m.pData);
            for (uint32_t y = 0; y < kPS; ++y) {
                std::memcpy(buf + y * kPS, bytes + size_t(y) * m.RowPitch, kPS * 4u);
            }
            d3d_ctx->Unmap(popup_luma_stage[i][st_slot].Get(), 0);
            publish_slot(i, buf, rect, epoch, force_post);
            return true;
        };

        auto draw_popup_rect = [&](size_t i, const RECT& rc, HWND target_hwnd, uint64_t& out_src_gen,
                                   bool& out_pending_live, bool& out_live_ready) noexcept -> bool {
            out_pending_live = false;
            out_live_ready = false;
            const float rw = float(rc.right - rc.left);
            const float rh = float(rc.bottom - rc.top);
            if (rw <= 0.5f || rh <= 0.5f) return false;

            const bool have_main_live = realtime && last_sharp_src && !last_rim_is_static &&
                last_sharp_scr.right > last_sharp_scr.left && last_sharp_scr.bottom > last_sharp_scr.top;
            const bool main_covers_all = have_main_live &&
                rc.left >= last_sharp_scr.left && rc.top >= last_sharp_scr.top &&
                rc.right <= last_sharp_scr.right && rc.bottom <= last_sharp_scr.bottom;

            ID2D1Bitmap1* pop_bmp = nullptr;
            RECT pop_scr{};
            uint64_t pop_gen = 0;
            if (realtime && !main_covers_all && target_hwnd && IsWindow(target_hwnd)) {
                if (!popup_underlay) {
                    popup_underlay = std::make_unique<WindowUnderlaySource>();
                    popup_underlay->SetWakeEvent(wake_event);
                }
                pop_bmp = popup_underlay->Update(
                    target_hwnd, d3d.Get(), popup_luma_dc.Get(), 0u, 15u, true, pop_scr, &rc, true);
                pop_gen = popup_underlay->FrameGeneration();
                out_pending_live = (pop_bmp == nullptr) && popup_underlay->HasPendingFirstFrame();
                out_live_ready = (pop_bmp != nullptr);
            }
            out_src_gen = (realtime ? ((last_sharp_gen * 0x9e3779b97f4a7c15ULL) ^ pop_gen) : 0u);
            if (!out_src_gen) out_src_gen = 1u;

            const bool skip_wall = main_covers_all ||
                (pop_bmp != nullptr && pop_scr.right > pop_scr.left && pop_scr.bottom > pop_scr.top &&
                 rc.left >= pop_scr.left && rc.top >= pop_scr.top &&
                 rc.right <= pop_scr.right && rc.bottom <= pop_scr.bottom);
            ID2D1Bitmap1* wall = skip_wall ? nullptr : EnsureWallpaperBitmap(sc.background_image, sc.material_generation);
            (void)i;

            return detail::DrawOnTarget(popup_luma_dc.Get(), popup_luma_rt.Get(), [&] {
                const D2D1_RECT_F full_dst{0.f, 0.f, float(kPS), float(kPS)};
                bool base_drawn = false;
                if (wall) {
                    MONITORINFO mon{sizeof(mon)};
                    if (GetMonitorInfoW(MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST), &mon)) {
                        const auto wsz = wall->GetPixelSize();
                        const auto& mr = mon.rcMonitor;
                        const float mw = float((std::max)(1L, mr.right - mr.left));
                        const float mh = float((std::max)(1L, mr.bottom - mr.top));
                        if (wsz.width && wsz.height) {
                            const float cover = (std::max)(mw / float(wsz.width), mh / float(wsz.height));
                            const float cw = float(wsz.width) * cover;
                            const float ch = float(wsz.height) * cover;
                            const float ox = (cw - mw) * 0.5f;
                            const float oy = (ch - mh) * 0.5f;
                            const D2D1_RECT_F src{
                                std::clamp((float(rc.left - mr.left) + ox) / cover, 0.f, float(wsz.width)),
                                std::clamp((float(rc.top - mr.top) + oy) / cover, 0.f, float(wsz.height)),
                                std::clamp((float(rc.right - mr.left) + ox) / cover, 0.f, float(wsz.width)),
                                std::clamp((float(rc.bottom - mr.top) + oy) / cover, 0.f, float(wsz.height))
                            };
                            if (src.right > src.left + 0.5f && src.bottom > src.top + 0.5f) {
                                popup_luma_dc->DrawBitmap(wall, &full_dst, 1.f, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &src);
                                base_drawn = true;
                            }
                        }
                    }
                }
                if (!base_drawn && !skip_wall) {
                    popup_luma_dc->Clear(sc.dark ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 1.0f)
                                                 : D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
                }
                auto composite_live = [&](ID2D1Bitmap1* bmp, const RECT& scr) {
                    RECT ov{};
                    if (!bmp || scr.right <= scr.left || scr.bottom <= scr.top || !IntersectRect(&ov, &rc, &scr)) return;
                    const auto ssz = bmp->GetPixelSize();
                    const float slw = float(scr.right - scr.left);
                    const float slh = float(scr.bottom - scr.top);
                    if (ssz.width && ssz.height && slw > 0.5f && slh > 0.5f) {
                        const D2D1_RECT_F dst{
                            (float(ov.left - rc.left) / rw) * float(kPS),
                            (float(ov.top - rc.top) / rh) * float(kPS),
                            (float(ov.right - rc.left) / rw) * float(kPS),
                            (float(ov.bottom - rc.top) / rh) * float(kPS)
                        };
                        const D2D1_RECT_F src{
                            std::clamp(float(ov.left - scr.left) / slw * float(ssz.width), 0.f, float(ssz.width)),
                            std::clamp(float(ov.top - scr.top) / slh * float(ssz.height), 0.f, float(ssz.height)),
                            std::clamp(float(ov.right - scr.left) / slw * float(ssz.width), 0.f, float(ssz.width)),
                            std::clamp(float(ov.bottom - scr.top) / slh * float(ssz.height), 0.f, float(ssz.height))
                        };
                        if (dst.right > dst.left && dst.bottom > dst.top &&
                            src.right > src.left + 0.5f && src.bottom > src.top + 0.5f) {
                            popup_luma_dc->DrawBitmap(bmp, &dst, 1.f,
                                                      D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &src);
                        }
                    }
                };
                if (pop_bmp) composite_live(pop_bmp, pop_scr);
                else if (have_main_live) composite_live(last_sharp_src.Get(), last_sharp_scr);
            });
        };

        for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots; ++i) {
            const RECT& rc = reqs[i].rect;
            const HWND target_hwnd = reqs[i].target_hwnd;
            auto& ws = popup_worker[i];
            if (rc.right <= rc.left || rc.bottom <= rc.top) {
                ws = {};
                continue;
            }
            const bool new_req = (reqs[i].seq != ws.sampled_req_seq) || !ws.ever_published;
            if (new_req) {
                ws.pending = false;
                uint64_t next_gen = 0;
                bool pending_live = false, live_ready = false;
                if (draw_popup_rect(i, rc, target_hwnd, next_gen, pending_live, live_ready)) {
                    d3d_ctx->CopyResource(popup_luma_stage[i][0].Get(), popup_luma_tex.Get());
                    if (harvest_popup(i, 0u, 0u, rc, req_epochs[i], true)) {
                        ws.sampled_req_seq = reqs[i].seq;
                        ws.sampled_src_gen = next_gen;
                        ws.pending_live_first_frame = pending_live;
                        ws.live_underlay_drawn = live_ready;
                        ws.last_rb_tick = now_ms;
                    }
                }
                continue;
            }
            if (ws.pending && harvest_popup(i, ws.stage_slot, D3D11_MAP_FLAG_DO_NOT_WAIT, ws.pending_rect, req_epochs[i], false)) {
                ws.pending = false;
            }
            const bool live_upgrade_due = ws.pending_live_first_frame && !ws.live_underlay_drawn;
            const bool periodic_due = realtime &&
                (now_ms < ws.last_rb_tick || (now_ms - ws.last_rb_tick) >= (live_upgrade_due ? 16u : 55u));
            if (!ws.pending && periodic_due) {
                uint64_t next_gen = 0;
                bool pending_live = false, live_ready = false;
                if (draw_popup_rect(i, rc, target_hwnd, next_gen, pending_live, live_ready)) {
                    const bool force_upgrade = !ws.live_underlay_drawn && live_ready;
                    ws.pending_live_first_frame = pending_live;
                    if (live_ready) ws.live_underlay_drawn = true;
                    if (force_upgrade || next_gen != ws.sampled_src_gen ||
                        (target_hwnd && IsWindow(target_hwnd) && (now_ms < ws.last_rb_tick || (now_ms - ws.last_rb_tick) >= 110u))) {
                        ws.stage_slot ^= 1u;
                        d3d_ctx->CopyResource(popup_luma_stage[i][ws.stage_slot].Get(), popup_luma_tex.Get());
                        ws.pending = true;
                        ws.pending_rect = rc;
                        ws.sampled_src_gen = next_gen;
                        ws.last_rb_tick = now_ms;
                    }
                }
            }
        }
        if (notified && hwnd && msg_luma_ready) {
            PostMessageW(hwnd, msg_luma_ready, 0, 0);
        }
        return notified;
    }

    bool CaptureEmbeddedRegion(const RECT& req_rect, int lw, int lh, bool content_dirty) noexcept {
        if (req_rect.right <= req_rect.left || req_rect.bottom <= req_rect.top || lw <= 0 || lh <= 0) {
            if (embedded_tex[0] || embedded_tex[1]) ClearEmbeddedShared();
            return false;
        }
        RECT clamped{
            std::clamp<LONG>(req_rect.left, 0L, LONG(lw)),
            std::clamp<LONG>(req_rect.top, 0L, LONG(lh)),
            std::clamp<LONG>(req_rect.right, 0L, LONG(lw)),
            std::clamp<LONG>(req_rect.bottom, 0L, LONG(lh))
        };
        if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
            if (embedded_tex[0] || embedded_tex[1]) ClearEmbeddedShared();
            return false;
        }
        const uint32_t cw = static_cast<uint32_t>(clamped.right - clamped.left);
        const uint32_t ch = static_cast<uint32_t>(clamped.bottom - clamped.top);
        const bool size_changed = !embedded_tex[0] || !embedded_tex[1] || embedded_tex_w != cw || embedded_tex_h != ch;
        const bool area_moved = clamped.left != embedded_last_area.left || clamped.top != embedded_last_area.top ||
                                clamped.right != embedded_last_area.right || clamped.bottom != embedded_last_area.bottom;
        // CE-T2: skip rewriting the shared texture when stationary & unchanged; ping-pong on updates
        // so the UI device never samples a texture slot while CopySubresourceRegion writes to it.
        if (!size_changed && !area_moved && !content_dirty) {
            return true;
        }
        if (size_changed) {
            embedded_tex[0].Reset();
            embedded_tex[1].Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = cw;
            td.Height = ch;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            if (FAILED(d3d->CreateTexture2D(&td, nullptr, &embedded_tex[0])) || !embedded_tex[0] ||
                FAILED(d3d->CreateTexture2D(&td, nullptr, &embedded_tex[1])) || !embedded_tex[1]) {
                ClearEmbeddedShared();
                return false;
            }
            embedded_tex_w = cw;
            embedded_tex_h = ch;
            embedded_slot = 0;
        } else {
            embedded_slot ^= 1u;
        }
        ComPtr<ID3D11Texture2D> backbuf;
        if (!swap_chain || FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuf))) || !backbuf) {
            return false;
        }
        D3D11_BOX box{
            static_cast<UINT>(clamped.left), static_cast<UINT>(clamped.top), 0u,
            static_cast<UINT>(clamped.right), static_cast<UINT>(clamped.bottom), 1u
        };
        ID3D11Texture2D* dst_tex = embedded_tex[embedded_slot].Get();
        d3d_ctx->CopySubresourceRegion(dst_tex, 0, 0, 0, 0, backbuf.Get(), 0, &box);
        d3d_ctx->Flush();

        ComPtr<IDXGIResource> dxgi_res;
        HANDLE sh = nullptr;
        if (FAILED(dst_tex->QueryInterface(IID_PPV_ARGS(&dxgi_res))) || !dxgi_res ||
            FAILED(dxgi_res->GetSharedHandle(&sh)) || !sh) {
            return false;
        }
        embedded_last_area = clamped;
        {
            std::lock_guard<std::mutex> lock(embedded_mutex);
            embedded_handle = sh;
            embedded_area = clamped;
            ++embedded_gen;
        }
        if (hwnd && msg_luma_ready) {
            PostMessageW(hwnd, msg_luma_ready, 0, 0);
        }
        return true;
    }

    ID2D1Bitmap1* EnsureWallpaperBitmap(const std::wstring& requested, uint64_t mat_gen) noexcept {
        wall_release_ms = 0;
        const uint64_t epoch = wallpaper_epoch.load(std::memory_order_acquire);
        std::wstring path = requested;
        if (path.empty()) {
            const uint64_t now = GetTickCount64();
            if (resolved_sys_wall.empty() || wall_epoch != epoch ||
                now < wall_checked_ms || (now - wall_checked_ms) >= 3000u) {
                resolved_sys_wall = ResolveDesktopWallpaperPath();
                wall_checked_ms = now;
            }
            path = resolved_sys_wall;
        }
        if (path.empty()) {
            wall_bmp.Reset();
            wall_path.clear();
            return nullptr;
        }
        if (wall_bmp && wall_path == path && wall_mat_gen == mat_gen && wall_epoch == epoch) {
            return wall_bmp.Get();
        }
        wall_bmp.Reset();
        wall_path = path;
        wall_mat_gen = mat_gen;
        wall_epoch = epoch;
        if (!wic || !dc) return nullptr;

        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnLoad, &dec)) || !dec) return nullptr;
        if (FAILED(dec->GetFrame(0, &frame)) || !frame) return nullptr;
        if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) return nullptr;
        if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                    WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return nullptr;
        const auto bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(dc->CreateBitmapFromWicBitmap(conv.Get(), &bp, &wall_bmp))) {
            wall_bmp.Reset();
            return nullptr;
        }
        return wall_bmp.Get();
    }

    struct StaticPlateMeta {
        ID2D1Bitmap1* wall = nullptr;
        detail::GlassLayerPlan plan{};
        UINT src_lw = 0;
        UINT src_lh = 0;
        float ox = 0.0f;
        float oy = 0.0f;
    };

    bool RenderStaticPlate(const WindowGlassScene& sc, POINT origin, const D2D1_RECT_F& win_px,
                           std::span<const GlassPanelSpec> panels, const WindowGlassSettings& eff_settings,
                           bool opaque_copy_l0, bool sample_luma, StaticPlateMeta* out_meta = nullptr) noexcept {
        ID2D1Bitmap1* wall = EnsureWallpaperBitmap(sc.background_image, sc.material_generation);
        if (!wall) return false;
        MONITORINFO mon{sizeof(mon)};
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mon)) return false;
        const auto sz = wall->GetPixelSize();
        if (!sz.width || !sz.height) return false;

        const auto& m = mon.rcMonitor;
        const float cover = (std::max)(float(m.right - m.left) / sz.width, float(m.bottom - m.top) / sz.height);
        const LONG w = (std::max)(1L, std::lround(sz.width * cover));
        const LONG h = (std::max)(1L, std::lround(sz.height * cover));
        const LONG kx = origin.x - m.left + (w - (m.right - m.left)) / 2;
        const LONG ky = origin.y - m.top + (h - (m.bottom - m.top)) / 2;
        const float s = (std::max)(0.5f, sc.scale);

        const auto frost = eng.BakeIfNeeded(dc.Get(), wall, s, eff_settings, panels, false, 1u);
        if (sample_luma) {
            ID2D1Bitmap1* ls = frost.bitmap ? frost.bitmap : wall;
            const uint32_t sw = frost.bitmap ? frost.width : sz.width;
            const uint32_t sh = frost.bitmap ? frost.height : sz.height;
            const float u0 = float(kx) / float(w);
            const float v0 = float(ky) / float(h);
            const float u1 = float(kx + LONG(std::ceil(win_px.right))) / float(w);
            const float v1 = float(ky + LONG(std::ceil(win_px.bottom))) / float(h);
            SampleLumaAsync(ls, sw, sh, {u0 * sw, v0 * sh, u1 * sw, v1 * sh}, 1u, !local_luma.Valid(), sc.dark);
        }
        detail::SyncLumaPanels(&local_luma, eff_settings, panels);
        const auto plan = detail::ComputeGlassLayerPlan(win_px, s, sc.shell_radius_dip, sc.dark, panels, eff_settings, &local_luma);
        const detail::GlassLayerContext lctx{
            d2d_factory.Get(), dc.Get(), wall, sz.width, sz.height, uint32_t(w), uint32_t(h),
            float(kx), float(ky), origin, win_px, win_px, s, true, true, opaque_copy_l0, frost
        };
        const bool ok = detail::DrawGlassLayerPlan(eng.renderer, lctx, plan, eff_settings);
        if (ok && out_meta) {
            out_meta->wall = wall;
            out_meta->plan = plan;
            out_meta->src_lw = static_cast<UINT>(w);
            out_meta->src_lh = static_cast<UINT>(h);
            out_meta->ox = float(kx);
            out_meta->oy = float(ky);
        }
        return ok;
    }

    bool RenderOneFrame(const WindowGlassScene& sc, uint64_t cur_scene_seq, uint64_t cur_move_seq,
                        uint64_t cur_pointer_seq, uint64_t cur_resize_seq,
                        bool pointer_only_event, bool stream_only_wake) noexcept {
        if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return false;
        const int lw = (std::max)(1, sc.width > 0 ? sc.width : req_w.load(std::memory_order_acquire));
        const int lh = (std::max)(1, sc.height > 0 ? sc.height : req_h.load(std::memory_order_acquire));
        if (!EnsureSwapChain(lw, lh)) return false;
        if (latency_waitable && !latency_token_held &&
            WaitForSingleObject(latency_waitable, 0) == WAIT_OBJECT_0) {
            latency_token_held = true;
        }

        WindowGlassSettings eff = sc.settings;
        eff.Normalize();
        const bool realtime = (eff.rate != 0) && !sc.battery_static;
        if (sc.battery_static) {
            eff.custom = true;
            eff.dispersion = 0;
            eff.frost = (std::max)(eff.frost, 58);
        }
        const float s = (std::max)(0.5f, sc.scale);
        const D2D1_RECT_F win_px{0.0f, 0.0f, float(lw), float(lh)};
        const auto panels = std::span<const GlassPanelSpec>(
            sc.panels.data(), (std::min)(sc.panel_count, WindowGlassScene::kMaxPanels));
        const bool want_embedded = (sc.embedded_capture_rect.right > sc.embedded_capture_rect.left &&
                                    sc.embedded_capture_rect.bottom > sc.embedded_capture_rect.top);

        if (IsIconic(hwnd)) return false;

        POINT origin{};
        // Read one actual client point for both the underlay and luma crop.
        // A cached WM_MOVE from a different instant (or a torn x/y pair)
        // must never advance the sample ahead of the presented window.
        if (!ClientToScreen(hwnd, &origin)) return false;
        if ((origin.x <= -10000 || origin.y <= -10000) &&
            !(GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
            return false;
        }

        const uint64_t now_ms = GetTickCount64();
        if (cur_move_seq != last_presented_move_seq) {
            last_move_ms = now_ms;
        }
        if (cur_resize_seq != last_presented_resize_seq) {
            last_resize_ms = now_ms;
        }
        const bool resizing_now = (cur_resize_seq != last_presented_resize_seq) ||
            (last_resize_ms != 0 && now_ms >= last_resize_ms && (now_ms - last_resize_ms) < 120u);
        const bool dragging_now = (cur_move_seq != last_presented_move_seq) ||
            (last_move_ms != 0 && now_ms >= last_move_ms && (now_ms - last_move_ms) < 120u) ||
            resizing_now;
        local_luma.BeginFrame(now_ms, eff, dragging_now);

        // ---------------------------------------------------------------------
        // Fast Path A: Rim-Only Pointer Glare (0 interior pixel work, ~0.15ms GPU!)
        // Works for BOTH static (rate=0) and live stationary backgrounds under FLIP_DISCARD
        // via an on-demand GPU-local cached interior bitmap (freed at idle / drag / live video).
        // CE-T6: reuses cached last_sharp_plan so rim strips match interior with 0 LSB seam.
        // ---------------------------------------------------------------------
        const bool rim_src_fresh = last_rim_is_static
            ? (last_sharp_src && last_sharp_src.Get() == wall_bmp.Get())
            : (last_sharp_src && (!underlay_source || underlay_source->FrameGeneration() == last_sharp_gen));
        if (pointer_only_event && eff.pointer && last_was_sharp_full && rim_src_fresh &&
            !want_embedded && origin.x == last_origin.x && origin.y == last_origin.y &&
            cached_rim_valid && cached_rim_bmp && cached_rim_w == lw && cached_rim_h == lh && target_bmp) {
            const auto& plan = last_sharp_plan;
            RECT rim_dirty[16]{};
            const size_t cnt = detail::CollectGlassRimStripsPx(win_px, sc.shell_radius_dip, plan, s, win_px, rim_dirty, ARRAYSIZE(rim_dirty));
            if (cnt > 0 && cnt <= ARRAYSIZE(rim_dirty)) {
                const auto src_sz = last_sharp_src->GetPixelSize();
                const UINT slw = last_rim_src_lw;
                const UINT slh = last_rim_src_lh;
                if (src_sz.width && src_sz.height && slw && slh) {
                    const auto frost = eng.BakeIfNeeded(dc.Get(), last_sharp_src.Get(), s, eff, panels, false, last_sharp_gen);
                    const detail::GlassLayerContext lctx{
                        d2d_factory.Get(), dc.Get(), last_sharp_src.Get(), src_sz.width, src_sz.height,
                        slw, slh, last_rim_ox, last_rim_oy,
                        origin, win_px, win_px, s, true, false, false, frost
                    };
                    dc->SetTarget(cached_rim_bmp.Get());
                    dc->BeginDraw();
                    detail::ScopedDcState g(dc.Get());
                    g.SetPixels96();
                    bool ok = true;
                    for (size_t i = 0; i < cnt && ok; ++i) {
                        const D2D1_RECT_F rf{float(rim_dirty[i].left), float(rim_dirty[i].top),
                                             float(rim_dirty[i].right), float(rim_dirty[i].bottom)};
                        dc->PushAxisAlignedClip(rf, D2D1_ANTIALIAS_MODE_ALIASED);
                        dc->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
                        ok = detail::DrawGlassLayerPlan(eng.renderer, lctx, plan, eff, &rf);
                        dc->PopAxisAlignedClip();
                    }
                    const HRESULT end_hr = dc->EndDraw();
                    dc->SetTarget(target_bmp.Get());
                    if (IsDeviceLostHr(end_hr)) {
                        RecoverDevice();
                        return false;
                    }
                    if (ok && SUCCEEDED(end_hr)) {
                        const D2D1_POINT_2U dst_pt{0u, 0u};
                        const D2D1_RECT_U src_u{0u, 0u, static_cast<UINT32>(lw), static_cast<UINT32>(lh)};
                        const HRESULT cpy_hr = target_bmp->CopyFromBitmap(&dst_pt, cached_rim_bmp.Get(), &src_u);
                        if (SUCCEEDED(cpy_hr)) {
                            const HRESULT phr = swap_chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
                            if (phr == DXGI_ERROR_WAS_STILL_DRAWING) {
                                skipped_still_drawing.fetch_add(1u, std::memory_order_relaxed);
                                last_present_us = QpcNowUs();
                                return false;
                            }
                            if (IsDeviceLostHr(phr)) {
                                RecoverDevice();
                                return false;
                            }
                            if (SUCCEEDED(phr)) {
                                if (phr == S_OK) latency_token_held = false;
                                can_present_partial = (phr != DXGI_STATUS_OCCLUDED);
                                last_presented_pointer_seq = cur_pointer_seq;
                                last_present_us = QpcNowUs();
                                trim_due_ms = now_ms + kIdleTrimMs;
                                frames_presented.fetch_add(1u, std::memory_order_relaxed);
                                rim_only_frames.fetch_add(1u, std::memory_order_relaxed);
                                return true;
                            }
                        } else {
                            ReleaseCachedRim();
                        }
                    } else {
                        ReleaseCachedRim();
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // Full Frame Path (SharpWindow live WGC/video OR Static Wallpaper Plate)
        // ---------------------------------------------------------------------
        bool drawn = false;
        bool sharp_full = false;
        bool using_resume_bridge = false;
        bool deferred_underlay_start = false;
        ID2D1Bitmap1* sharp_bmp = nullptr;
        RECT source_screen{};
        uint64_t source_gen = 0;

        if (realtime) {
            const RECT override_rc{origin.x, origin.y, origin.x + lw, origin.y + lh};
            // Restore Frame 1 fast bridge (< 6 ms): when we already have a matching pre-minimize
            // CPU underlay snapshot, present Frame 1 immediately from resume_bmp BEFORE starting
            // WGC capture sessions so heavy 5-window WGC startup (~240 ms) runs asynchronously on
            // the very next ThreadMain iteration without blocking UI Present / sync_wait!
            if (!active.load(std::memory_order_relaxed)) {
                if (ID2D1Bitmap1* rbmp = EnsureResumeBitmap(override_rc)) {
                    sharp_bmp = rbmp;
                    source_screen = resume_win_rect;
                    source_gen = 0;
                    using_resume_bridge = true;
                    deferred_underlay_start = true;
                }
            }
            if (!using_resume_bridge) {
                if (!underlay_source) {
                    underlay_source = std::make_unique<WindowUnderlaySource>();
                    underlay_source->SetWakeEvent(wake_event);
                }
                const uint64_t settle_start_ms = GetTickCount64();
                const int64_t update_t0 = QpcNowUs();
                sharp_bmp = underlay_source->Update(
                    hwnd, d3d.Get(), dc.Get(), 0u,
                    GlassDisplayRate(hwnd, eff.rate), true, source_screen, &override_rc);
                if (!sharp_bmp && !active.load(std::memory_order_relaxed) &&
                    underlay_source->HasPendingFirstFrame()) {
                    // Cold-start first-frame settle (<= 45 ms total incl. first Update): fast
                    // SharedVideo or 1-2 light windows deliver live Frame 1 immediately; heavy
                    // multi-window WGC never blows past Frame 1's 95 ms UI sync budget.
                    constexpr uint64_t kFirstFrameSettleMs = 45u;
                    const uint64_t deadline_ms = settle_start_ms + kFirstFrameSettleMs;
                    HANDLE handles[2] = {stop_event, wake_event};
                    while (!sharp_bmp && !stop_requested.load(std::memory_order_acquire) &&
                           !paused_req.load(std::memory_order_acquire) &&
                           underlay_source->HasPendingFirstFrame()) {
                        const uint64_t cur_ms = GetTickCount64();
                        if (cur_ms >= deadline_ms) break;
                        const DWORD slice_ms = static_cast<DWORD>((std::min<uint64_t>)(8u, deadline_ms - cur_ms));
                        const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, slice_ms);
                        if (wr == WAIT_OBJECT_0 || stop_requested.load(std::memory_order_acquire) ||
                            paused_req.load(std::memory_order_acquire)) {
                            return false;
                        }
                        sharp_bmp = underlay_source->Update(
                            hwnd, d3d.Get(), dc.Get(), 0u,
                            GlassDisplayRate(hwnd, eff.rate), true, source_screen, &override_rc);
                    }
                }
                AddPhase(0, update_t0);
                source_gen = underlay_source->FrameGeneration();
                if (sharp_bmp) {
                    if (resume_bmp || !resume_px.empty()) {
                        ClearResumeSnapshot();
                    }
                } else {
                    // Keep the first present while waiting, including the solid fallback
                    // used when the wallpaper is missing or outside the monitor.
                    if (stream_only_wake && active.load(std::memory_order_relaxed) &&
                        (resume_bmp || ((last_rim_is_static || !last_sharp_src) && underlay_source->HasPendingFirstFrame()))) {
                        return false;
                    }
                    if (ID2D1Bitmap1* rbmp = EnsureResumeBitmap(override_rc)) {
                        sharp_bmp = rbmp;
                        source_screen = resume_win_rect;
                        source_gen = 0;
                        using_resume_bridge = true;
                    }
                }
                // Spurious wake on unchanged live frame: skip redundant 4K shader + Present.
                if (!using_resume_bridge && stream_only_wake && sharp_bmp && last_was_sharp_full && !last_rim_is_static &&
                    source_gen != 0 && source_gen == last_sharp_gen &&
                    origin.x == last_origin.x && origin.y == last_origin.y &&
                    source_screen.left == last_sharp_scr.left && source_screen.top == last_sharp_scr.top &&
                    source_screen.right == last_sharp_scr.right && source_screen.bottom == last_sharp_scr.bottom) {
                    return false;
                }
            }
        } else {
            if (resume_bmp || !resume_px.empty()) ClearResumeSnapshot();
            if (underlay_source) {
                underlay_source->SetWakeEvent(nullptr);
                underlay_source->Reset();
                underlay_source.reset();
            }
        }

        const int64_t draw_t0 = QpcNowUs();
        dc->BeginDraw();
        const uint64_t prev_sharp_gen = last_rim_is_static ? 0 : last_sharp_gen;
        if (sharp_bmp) {
            // The static plate and the first live frame can both be generation 1.
            if (last_rim_is_static) luma_sampled_gen = 0;
            const auto clip = WindowRefractedUnderlay::Coverage(source_screen, origin, win_px);
            const bool full = (clip.left == win_px.left && clip.top == win_px.top &&
                               clip.right == win_px.right && clip.bottom == win_px.bottom);
            StaticPlateMeta overhang{};
            if (!full) {
                // Paint static plate beneath non-captured overhang pixels so edges never stretch.
                if (!RenderStaticPlate(sc, origin, win_px, panels, eff, true, false, &overhang)) {
                    dc->Clear(sc.dark ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.80f)
                                      : D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.80f));
                }
            }
            const auto src_sz = sharp_bmp->GetPixelSize();
            const UINT slw = static_cast<UINT>(source_screen.right - source_screen.left);
            const UINT slh = static_cast<UINT>(source_screen.bottom - source_screen.top);
            if (src_sz.width && src_sz.height && slw && slh && clip.right > clip.left && clip.bottom > clip.top) {
                const float ox = float(origin.x - source_screen.left);
                const float oy = float(origin.y - source_screen.top);
                const auto frost = eng.BakeIfNeeded(dc.Get(), sharp_bmp, s, eff, panels, source_gen == 0, source_gen);
                ID2D1Bitmap1* ls = frost.bitmap ? frost.bitmap : sharp_bmp;
                const uint32_t sw = frost.bitmap ? frost.width : src_sz.width;
                const uint32_t sh = frost.bitmap ? frost.height : src_sz.height;
                D2D1_RECT_F wall_crop{};
                if (overhang.wall && overhang.src_lw && overhang.src_lh) {
                    const auto sz = overhang.wall->GetPixelSize();
                    const float wx = float(sz.width) / overhang.src_lw;
                    const float wy = float(sz.height) / overhang.src_lh;
                    wall_crop = {overhang.ox * wx, overhang.oy * wy,
                                 (overhang.ox + lw) * wx, (overhang.oy + lh) * wy};
                }
                // Describe the entire client in source coordinates. The crop
                // helper clips both ends together so a partial WGC footprint
                // cannot stretch the black/white boundary across the window.
                const RECT client{origin.x, origin.y, origin.x + lw, origin.y + lh};
                if (full && !frost.bitmap && !using_resume_bridge && underlay_source &&
                    underlay_source->CopyWallpaperGrid(sharp_bmp, client, last_harvested_pbgra,
                                                       std::size(last_harvested_pbgra))) {
                    // The uploaded crop and its grid describe the same frame. Retire
                    // any readback left over from a previously visible WGC window.
                    luma_pending = luma_deferred = false;
                    luma_sampled_gen = 0;
                    NoteLumaSource(source_gen, now_ms);
                    has_harvested_pbgra = true;
                    local_luma.UpdateGridPbgra(reinterpret_cast<const uint8_t*>(last_harvested_pbgra),
                                               WindowGlassLumaGrid::kGridSide * 4u);
                } else {
                    SampleLumaAsync(ls, sw, sh,
                                    {ox / float(slw) * sw, oy / float(slh) * sh,
                                     (float(lw) + ox) / float(slw) * sw, (float(lh) + oy) / float(slh) * sh},
                                    source_gen, !local_luma.Valid(), sc.dark, overhang.wall, wall_crop);
                }
                detail::SyncLumaPanels(&local_luma, eff, panels);
                const auto plan = detail::ComputeGlassLayerPlan(win_px, s, sc.shell_radius_dip, sc.dark, panels, eff, &local_luma);

                detail::ScopedDcState g(dc.Get());
                g.SetPixels96();
                dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
                const detail::GlassLayerContext lctx{
                    d2d_factory.Get(), dc.Get(), sharp_bmp, src_sz.width, src_sz.height,
                    slw, slh, ox, oy, origin, win_px, clip, s, true, true, full, frost
                };
                drawn = detail::DrawGlassLayerPlan(eng.renderer, lctx, plan, eff);
                dc->PopAxisAlignedClip();
                if (drawn && full && !using_resume_bridge) {
                    sharp_full = true;
                    last_sharp_src = sharp_bmp;
                    last_sharp_plan = plan;
                    last_sharp_scr = source_screen;
                    last_rim_is_static = false;
                    last_rim_src_lw = slw;
                    last_rim_src_lh = slh;
                    last_rim_ox = ox;
                    last_rim_oy = oy;
                    last_origin = origin;
                    last_lw = lw;
                    last_lh = lh;
                    last_sharp_gen = source_gen;
                }
            }
        }
        if (!drawn) {
            StaticPlateMeta sp_meta{};
            drawn = RenderStaticPlate(sc, origin, win_px, panels, eff, true, true, &sp_meta);
            if (drawn && sp_meta.wall) {
                last_sharp_src = sp_meta.wall;
                last_sharp_plan = sp_meta.plan;
                last_rim_is_static = true;
                last_rim_src_lw = sp_meta.src_lw;
                last_rim_src_lh = sp_meta.src_lh;
                last_rim_ox = sp_meta.ox;
                last_rim_oy = sp_meta.oy;
                last_origin = origin;
                last_sharp_gen = 1u;
                last_was_sharp_full = true;
            } else {
                last_sharp_src.Reset();
                last_was_sharp_full = false;
                last_rim_is_static = false;
                if (!drawn) {
                    dc->Clear(sc.dark ? D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.85f)
                                      : D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.85f));
                    drawn = true;
                }
            }
        } else {
            last_was_sharp_full = sharp_full;
        }

        const HRESULT end_hr = dc->EndDraw();
        AddPhase(1, draw_t0);
        if (IsDeviceLostHr(end_hr)) {
            RecoverDevice();
            return false;
        }
        if (FAILED(end_hr)) return false;

        const bool is_scene_update = (cur_scene_seq != last_presented_scene_seq);
        const bool streaming_scene = is_scene_update && last_scene_change_ms != 0 &&
            now_ms >= last_scene_change_ms && (now_ms - last_scene_change_ms) < 150u;
        if (is_scene_update) {
            last_scene_change_ms = now_ms;
        }
        const bool drag_active = dragging_now || streaming_scene ||
            interactive_drag.load(std::memory_order_acquire);

        // Populate on-demand GPU-local Rim-Only cache ONLY when stationary & pointer glare active
        // (0 MB VRAM during live 60 Hz video, window/panel/marquee drags, or idle > 1.5s).
        if (last_was_sharp_full && eff.pointer && !want_embedded && !luma_live_stream && !drag_active) {
            CaptureCachedRimFromBackbuffer(lw, lh);
        } else if (cached_rim_bmp || cached_rim_valid) {
            ReleaseCachedRim();
        }

        // Capture stationary native extension settings backdrop (0 MB VRAM outside native settings).
        if (want_embedded) {
            const bool content_dirty = is_scene_update ||
                                       (cur_resize_seq != last_presented_resize_seq) ||
                                       (cur_move_seq != last_presented_move_seq) ||
                                       (source_gen != 0 && source_gen != prev_sharp_gen);
            CaptureEmbeddedRegion(sc.embedded_capture_rect, lw, lh, content_dirty);
        } else if (embedded_tex[0] || embedded_tex[1]) {
            ClearEmbeddedShared();
        }

        const bool was_active = active.load(std::memory_order_relaxed);
        const bool is_urgent_scene = !was_active || (is_scene_update &&
            (cur_scene_seq <= urgent_scene_seq.load(std::memory_order_acquire) || last_presented_scene_seq == 0));
        const int64_t present_t0 = QpcNowUs();
        const HRESULT phr = swap_chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
        AddPhase(2, present_t0);
        if (phr == DXGI_ERROR_WAS_STILL_DRAWING) {
            skipped_still_drawing.fetch_add(1u, std::memory_order_relaxed);
            if (!is_urgent_scene) {
                last_present_us = QpcNowUs();
            } else {
                WaitForSingleObject(stop_event, 1);
            }
            return false;
        }
        if (IsDeviceLostHr(phr)) {
            RecoverDevice();
            return false;
        }
        if (FAILED(phr)) return false;

        if (phr == S_OK) latency_token_held = false;
        can_present_partial = (phr != DXGI_STATUS_OCCLUDED);
        last_presented_scene_seq = cur_scene_seq;
        last_presented_move_seq = cur_move_seq;
        last_presented_pointer_seq = cur_pointer_seq;
        last_presented_resize_seq = cur_resize_seq;
        last_underlay_gen = source_gen;
        last_present_us = QpcNowUs();
        trim_due_ms = now_ms + kIdleTrimMs;
        // Once the live source covers the whole client, the cold-start plate can
        // retain a full monitor texture per window. Continuous frames never go idle.
        if (!sharp_full || drag_active) wall_release_ms = 0;
        else if (wall_bmp && !wall_release_ms) wall_release_ms = trim_due_ms;
        frames_presented.fetch_add(1u, std::memory_order_relaxed);

        // Publish updated 32x32 luma grid to UI thread BEFORE marking active / waking sync_wait
        // so Frame 1 after cold start or minimize -> restore attaches with fresh WCAG ink polarity
        // in the same atomic DComp Commit() (zero 1-frame background or ink flash).
        MaybePublishLumaToUi(!was_active, dragging_now, realtime);
        if (popup_any_active.load(std::memory_order_acquire)) {
            SamplePopupSlots(sc, now_ms);
        }

        const bool resize_synced = (presented_resize_seq.load(std::memory_order_acquire) < cur_resize_seq) ||
            (presented_w.load(std::memory_order_acquire) != lw) ||
            (presented_h.load(std::memory_order_acquire) != lh);
        const bool need_sync_wake = !was_active ||
            (presented_scene_seq.load(std::memory_order_acquire) < cur_scene_seq) ||
            resize_synced;
        if (need_sync_wake) {
            {
                std::lock_guard<std::mutex> lk(sync_mutex);
                active.store(true, std::memory_order_release);
                if (presented_scene_seq.load(std::memory_order_acquire) < cur_scene_seq) {
                    presented_scene_seq.store(cur_scene_seq, std::memory_order_release);
                }
                if (presented_resize_seq.load(std::memory_order_acquire) < cur_resize_seq) {
                    presented_resize_seq.store(cur_resize_seq, std::memory_order_release);
                }
                presented_w.store(lw, std::memory_order_release);
                presented_h.store(lh, std::memory_order_release);
            }
            sync_cv.notify_all();
        } else {
            active.store(true, std::memory_order_release);
        }
        if (!was_active && hwnd && msg_swapchain_ready) {
            PostMessageW(hwnd, msg_swapchain_ready, 0, 0);
        }
        // Frame 1 fast-bridged via resume_bmp before starting WGC: wake ThreadMain immediately
        // so the very next iteration kicks off asynchronous WGC capture off the UI thread.
        if (deferred_underlay_start) {
            SignalWake();
        }
        return true;
    }

    void RecoverDevice() noexcept {
        device_recoveries.fetch_add(1u, std::memory_order_relaxed);
        ReleaseGraphics();
        Sleep(40);
    }

    void ThreadMain() {
        const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
        struct RoGuard {
            bool ok;
            ~RoGuard() { if (ok) RoUninitialize(); }
        } ro_guard{SUCCEEDED(ro_hr)};

        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        const PfnDCompWaitClock wait_clock = ResolveDCompWaitClock();
        WindowGlassScene cur_scene{};
        uint64_t cached_scene_seq = 0;
        uint64_t last_resume_poll_ms = 0;
        bool wake_signaled = false;

        while (!stop_requested.load(std::memory_order_acquire)) {
            // Handle pause cleanly -> release swapchain/surfaces + trim DXGI residency to near-zero
            // VRAM while keeping D3D11/D2D1 devices warm for instant post-minimize resume.
            if (paused_req.load(std::memory_order_acquire)) {
                const uint64_t req_ep = pause_req_epoch.load(std::memory_order_acquire);
                if (swap_chain || underlay_source || target_bmp || wall_bmp || luma_tex ||
                    cached_rim_bmp || embedded_tex[0] || embedded_tex[1] || resume_bmp ||
                    active.load(std::memory_order_relaxed)) {
                    ReleaseSurfacesForPause();
                }
                last_resume_poll_ms = 0;
                if (pause_ack_epoch.load(std::memory_order_acquire) < req_ep) {
                    {
                        std::lock_guard<std::mutex> lk(sync_mutex);
                        pause_ack_epoch.store(req_ep, std::memory_order_release);
                    }
                    sync_cv.notify_all();
                }
                if (popup_any_active.load(std::memory_order_acquire) || popup_luma_tex || popup_underlay) {
                    SamplePopupSlots(cur_scene, GetTickCount64());
                }
                bool popup_pending_any = false;
                for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots && !popup_pending_any; ++i) {
                    popup_pending_any = popup_worker[i].pending || popup_worker[i].pending_live_first_frame;
                }
                const DWORD paused_wait = popup_pending_any ? 16u
                    : popup_any_active.load(std::memory_order_acquire) ? 120u : INFINITE;
                HANDLE handles[2] = {stop_event, wake_event};
                WaitForMultipleObjects(2, handles, FALSE, paused_wait);
                continue;
            }

            // Snapshot latest scene if changed.
            const uint64_t s_seq = scene_seq.load(std::memory_order_acquire);
            if (s_seq != cached_scene_seq) {
                std::lock_guard<std::mutex> lk(scene_mutex);
                if (has_scene) {
                    cur_scene = pending_scene;
                    cached_scene_seq = s_seq;
                }
            }
            if (cached_scene_seq == 0) {
                if (popup_any_active.load(std::memory_order_acquire) || popup_luma_tex || popup_underlay) {
                    SamplePopupSlots(cur_scene, GetTickCount64());
                }
                // Create initial swapchain promptly once Start() runs so UI can bind backdropVisual_ early.
                if (!swap_chain) {
                    EnsureSwapChain(req_w.load(std::memory_order_acquire), req_h.load(std::memory_order_acquire));
                }
                HANDLE handles[2] = {stop_event, wake_event};
                WaitForMultipleObjects(2, handles, FALSE, popup_any_active.load(std::memory_order_acquire) ? 20u : 100u);
                continue;
            }

            const uint64_t m_seq = move_seq.load(std::memory_order_acquire);
            const uint64_t p_seq = pointer_seq.load(std::memory_order_acquire);
            const uint64_t r_seq = resize_seq.load(std::memory_order_acquire);
            if (r_seq != last_presented_resize_seq) {
                cur_scene.width = req_w.load(std::memory_order_acquire);
                cur_scene.height = req_h.load(std::memory_order_acquire);
                cur_scene.scale = req_scale.load(std::memory_order_acquire);
            }

            const bool scene_dirty = (cached_scene_seq != last_presented_scene_seq);
            const bool move_dirty = (m_seq != last_presented_move_seq);
            const bool resize_dirty = (r_seq != last_presented_resize_seq);
            const bool pointer_dirty = (p_seq != last_presented_pointer_seq) && cur_scene.settings.pointer;
            const bool realtime = (cur_scene.settings.rate != 0) && !cur_scene.battery_static;

            bool underlay_dirty = false;
            const uint64_t now_ms = GetTickCount64();
            if (luma_deferred_publish &&
                (last_move_ms == 0 || now_ms < last_move_ms || (now_ms - last_move_ms) >= 120u)) {
                luma_deferred_publish = false;
                MaybePublishLumaToUi(false, false, cur_scene.settings.rate != 0 && !cur_scene.battery_static);
            }
            if (popup_any_active.load(std::memory_order_acquire) || popup_luma_tex) {
                SamplePopupSlots(cur_scene, now_ms);
            }
            if (wall_release_ms && now_ms >= wall_release_ms && realtime && !scene_dirty &&
                !move_dirty && !resize_dirty && !interactive_drag.load(std::memory_order_acquire) &&
                !popup_any_active.load(std::memory_order_acquire) && last_was_sharp_full &&
                !last_rim_is_static && last_sharp_src && last_sharp_src.Get() != wall_bmp.Get()) {
                wall_bmp.Reset();
                wall_path.clear();
                wall_release_ms = 0;
            }
            if (realtime && underlay_source && (now_ms - last_poll_ms >= 220u || luma_pending || luma_deferred)) {
                last_poll_ms = now_ms;
                const RECT ov{
                    move_valid.load(std::memory_order_relaxed) ? move_x.load(std::memory_order_relaxed) : last_origin.x,
                    move_valid.load(std::memory_order_relaxed) ? move_y.load(std::memory_order_relaxed) : last_origin.y,
                    (move_valid.load(std::memory_order_relaxed) ? move_x.load(std::memory_order_relaxed) : last_origin.x) + (std::max)(1, cur_scene.width),
                    (move_valid.load(std::memory_order_relaxed) ? move_y.load(std::memory_order_relaxed) : last_origin.y) + (std::max)(1, cur_scene.height)
                };
                if (underlay_source->PollChanged(hwnd, move_valid.load(std::memory_order_relaxed) ? &ov : nullptr)) {
                    underlay_dirty = true;
                }
            }
            // A last asynchronous readback must be harvested even if the
            // preceding captures were streaming and no new window frame arrives.
            if (luma_live_stream && now_ms - luma_gen_tick >= 180u) luma_live_stream = false;
            const bool luma_settle_due = luma_pending || (luma_deferred && now_ms - luma_rb_tick >= 33u) ||
                (!luma_live_stream && local_luma.HasUnconvergedPolarity());
            const bool resume_bridge_pending = realtime &&
                ((resume_bmp != nullptr && (!underlay_source || underlay_source->HasPendingFirstFrame())) ||
                 (underlay_source && !last_was_sharp_full && underlay_source->HasPendingFirstFrame()));
            const bool resume_poll_due = resume_bridge_pending &&
                (wake_signaled || !underlay_source || last_resume_poll_ms == 0 || now_ms < last_resume_poll_ms ||
                 (now_ms - last_resume_poll_ms) >= 20u);
            if (resume_poll_due) last_resume_poll_ms = now_ms;
            const bool stream_wake = (wake_signaled || resume_poll_due) && realtime &&
                !scene_dirty && !move_dirty && !resize_dirty && !pointer_dirty;
            // A static fallback has its own rim generation. Comparing it to the
            // not-yet-ready stream keeps presenting the same plate every VBlank.
            const bool woke_for_stream = stream_wake || (realtime && underlay_source &&
                (underlay_source->FrameGeneration() != last_underlay_gen || !active.load(std::memory_order_relaxed)));
            wake_signaled = false;

            const bool any_work = scene_dirty || move_dirty || resize_dirty || pointer_dirty ||
                                  underlay_dirty || luma_settle_due || woke_for_stream || !swap_chain;
            if (any_work) {
                // Only bypass VBlank pacing for structural sync_wait scenes (Settings/Details open
                // or Frame 1); continuous sidebar/details/splitter/slider PublishScene drags are
                // cleanly VBlank-paced so they never flood the GPU or starve uiSwapChain_.
                const bool scene_urgent = !swap_chain || !active.load(std::memory_order_relaxed) ||
                    resize_dirty ||
                    (scene_dirty &&
                     (cached_scene_seq <= urgent_scene_seq.load(std::memory_order_acquire) ||
                      last_presented_scene_seq == 0));
                // Pace rapid bursts cleanly to display refresh so we submit at most 1 crisp
                // frame per VBlank. For static mode (rate == 0), still pace drag/hover at full
                // monitor Hz instead of clamping to 30 Hz.
                if (last_present_us != 0 && !scene_urgent) {
                    const unsigned hz = (cur_scene.settings.rate == 0)
                        ? WindowDisplayRate(hwnd)
                        : GlassDisplayRate(hwnd, cur_scene.settings.rate);
                    const int64_t min_gap_us = (std::max)(2500LL, 800000LL / static_cast<int64_t>((std::max)(30u, hz)));
                    const int64_t since_us = QpcNowUs() - last_present_us;
                    if (since_us >= 0 && since_us < min_gap_us) {
                        if (wait_clock) {
                            wait_clock(1, &stop_event, static_cast<DWORD>((min_gap_us - since_us) / 1000LL + 1LL));
                        } else {
                            WaitForSingleObject(stop_event, 1);
                        }
                        if (stop_requested.load(std::memory_order_acquire)) break;
                    }
                }
                // Wait outside Present() on the DXGI frame latency waitable object so DWM
                // backpressure never blocks Present() or starves uiSwapChain_. Do NOT double-sleep
                // with a second wait_clock on timeout: WaitForMultipleObjects already paced cleanly.
                if (latency_waitable && !latency_token_held) {
                    HANDLE lhandles[2] = {stop_event, latency_waitable};
                    const DWORD lwr = WaitForMultipleObjects(2, lhandles, FALSE, scene_urgent ? 8u : 12u);
                    if (lwr == WAIT_OBJECT_0) break;
                    if (lwr == WAIT_OBJECT_0 + 1u) {
                        latency_token_held = true;
                    } else if (!scene_urgent) {
                        // No frame was consumed. Keep a one-shot wallpaper wake
                        // across DXGI backpressure instead of losing it until
                        // the next idle poll if the source has stopped moving.
                        wake_signaled = stream_wake || underlay_dirty;
                        continue;
                    }
                }
                // Re-read freshest scene/move/pointer/resize sequences AFTER waiting so we
                // always render the exact latest window position & cursor (zero 1-frame lag).
                const uint64_t fresh_s_seq = scene_seq.load(std::memory_order_acquire);
                if (fresh_s_seq != cached_scene_seq) {
                    std::lock_guard<std::mutex> lk(scene_mutex);
                    if (has_scene) {
                        cur_scene = pending_scene;
                        cached_scene_seq = fresh_s_seq;
                    }
                }
                const uint64_t fresh_m_seq = move_seq.load(std::memory_order_acquire);
                const uint64_t fresh_p_seq = pointer_seq.load(std::memory_order_acquire);
                const uint64_t fresh_r_seq = resize_seq.load(std::memory_order_acquire);
                if (fresh_r_seq != last_presented_resize_seq) {
                    cur_scene.width = req_w.load(std::memory_order_acquire);
                    cur_scene.height = req_h.load(std::memory_order_acquire);
                    cur_scene.scale = req_scale.load(std::memory_order_acquire);
                }
                const bool fresh_scene_dirty = (cached_scene_seq != last_presented_scene_seq);
                const bool fresh_move_dirty = (fresh_m_seq != last_presented_move_seq);
                const bool fresh_resize_dirty = (fresh_r_seq != last_presented_resize_seq);
                const bool fresh_pointer_dirty = (fresh_p_seq != last_presented_pointer_seq) && cur_scene.settings.pointer;
                const bool pointer_only = fresh_pointer_dirty && !fresh_scene_dirty && !fresh_move_dirty &&
                                          !fresh_resize_dirty && !underlay_dirty && !luma_settle_due && !woke_for_stream;
                RenderOneFrame(cur_scene, cached_scene_seq, fresh_m_seq, fresh_p_seq, fresh_r_seq, pointer_only,
                               stream_wake && !fresh_scene_dirty && !fresh_move_dirty && !fresh_resize_dirty &&
                               !fresh_pointer_dirty && !underlay_dirty && !luma_settle_due);
                continue;
            }

            // Idle trimming of oversized grow-only swapchain / frost / Rim-Only buffers after 1.5s quiet.
            if (trim_due_ms && now_ms >= trim_due_ms) {
                trim_due_ms = 0;
                ReleaseCachedRim();
                const int lw = (std::max)(1, cur_scene.width);
                const int lh = (std::max)(1, cur_scene.height);
                if (underlay_source) underlay_source->TrimOversizedBuffers();
                eng.TrimCaches(static_cast<uint32_t>(lw), static_cast<uint32_t>(lh), true);
                if (swap_chain && uint64_t(backing_w) * backing_h * 2u > uint64_t(lw) * lh * 3u) {
                    ResizeSwapChainBuffers(AlignGrow(lw, 64), AlignGrow(lh, 64));
                }
            }

            // Sleep at 0.00% CPU until wake_event_ (WGC / SharedVideo / UI move / pointer / scene) or stop_event_.
            bool popup_pending_any = false;
            for (size_t i = 0; i < WindowGlassThread::kPopupSampleSlots && !popup_pending_any; ++i) {
                popup_pending_any = popup_worker[i].pending || popup_worker[i].pending_live_first_frame;
            }
            DWORD idle_timeout = (luma_pending || popup_pending_any || resume_bridge_pending) ? 20u
                : luma_deferred_publish ? 60u
                : (luma_deferred && !luma_live_stream) ? 35u
                : realtime ? 250u : INFINITE;
            // A static wallpaper has no periodic poll. Wake once to trim, then sleep indefinitely.
            if (trim_due_ms > now_ms)
                idle_timeout = (std::min)(idle_timeout, static_cast<DWORD>(trim_due_ms - now_ms));
            HANDLE handles[2] = {stop_event, wake_event};
            const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, idle_timeout);
            if (wr == WAIT_OBJECT_0) break;
            if (wr == WAIT_OBJECT_0 + 1u && !stop_requested.load(std::memory_order_acquire)) {
                wake_signaled = true;
            }
        }

        ReleaseGraphics();
        running.store(false, std::memory_order_release);
        sync_cv.notify_all();
    }
};

WindowGlassThread::WindowGlassThread() : impl_(std::make_unique<Impl>()) {}
WindowGlassThread::~WindowGlassThread() { Stop(); }

bool WindowGlassThread::Start(HWND hwnd, int w, int h, float scale,
                              UINT msg_swapchain_ready, UINT msg_luma_ready) {
    if (!hwnd) return false;
    if (impl_->running.load(std::memory_order_acquire)) {
        if (impl_->hwnd == hwnd) {
            NotifyResize(w, h, scale);
            SetPaused(false);
            return true;
        }
        Stop();
    }
    impl_->hwnd = hwnd;
    impl_->msg_swapchain_ready = msg_swapchain_ready;
    impl_->msg_luma_ready = msg_luma_ready;
    impl_->req_w.store((std::max)(1, w), std::memory_order_relaxed);
    impl_->req_h.store((std::max)(1, h), std::memory_order_relaxed);
    impl_->req_scale.store(scale > 0.f ? scale : 1.0f, std::memory_order_relaxed);
    impl_->stop_requested.store(false, std::memory_order_relaxed);
    impl_->paused_req.store(false, std::memory_order_relaxed);
    impl_->pause_req_epoch.store(0, std::memory_order_relaxed);
    impl_->pause_ack_epoch.store(0, std::memory_order_relaxed);
    impl_->active.store(false, std::memory_order_relaxed);
    impl_->wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->wake_event || !impl_->stop_event) {
        if (impl_->wake_event) { CloseHandle(impl_->wake_event); impl_->wake_event = nullptr; }
        if (impl_->stop_event) { CloseHandle(impl_->stop_event); impl_->stop_event = nullptr; }
        return false;
    }
    impl_->running.store(true, std::memory_order_release);
    try {
        impl_->worker = std::thread([p = impl_.get()] { p->ThreadMain(); });
    } catch (...) {
        impl_->running.store(false, std::memory_order_release);
        CloseHandle(impl_->wake_event); impl_->wake_event = nullptr;
        CloseHandle(impl_->stop_event); impl_->stop_event = nullptr;
        return false;
    }
    impl_->SignalWake();
    return true;
}

void WindowGlassThread::PublishScene(const WindowGlassScene& scene, bool sync_wait, uint32_t sync_timeout_ms) {
    uint64_t target_seq = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->scene_mutex);
        impl_->pending_scene = scene;
        impl_->has_scene = true;
        target_seq = impl_->scene_seq.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        if (sync_wait || target_seq == 1u) {
            impl_->urgent_scene_seq.store(target_seq, std::memory_order_release);
        }
    }
    impl_->req_w.store((std::max)(1, scene.width), std::memory_order_relaxed);
    impl_->req_h.store((std::max)(1, scene.height), std::memory_order_relaxed);
    impl_->req_scale.store(scene.scale > 0.f ? scene.scale : 1.0f, std::memory_order_relaxed);
    impl_->SignalWake();

    if (sync_wait && impl_->running.load(std::memory_order_acquire) &&
        !impl_->paused_req.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(impl_->sync_mutex);
        impl_->sync_cv.wait_for(lk, std::chrono::milliseconds(sync_timeout_ms), [&] {
            return impl_->presented_scene_seq.load(std::memory_order_acquire) >= target_seq ||
                   impl_->stop_requested.load(std::memory_order_acquire) ||
                   impl_->paused_req.load(std::memory_order_acquire);
        });
    }
}

void WindowGlassThread::NotifyWindowMoved(int client_origin_x, int client_origin_y) noexcept {
    impl_->move_x.store(client_origin_x, std::memory_order_relaxed);
    impl_->move_y.store(client_origin_y, std::memory_order_relaxed);
    impl_->move_valid.store(true, std::memory_order_release);
    impl_->move_seq.fetch_add(1u, std::memory_order_release);
    impl_->SignalWake();
}

void WindowGlassThread::NotifyPointerMoved(int screen_x, int screen_y) noexcept {
    impl_->pointer_x.store(screen_x, std::memory_order_relaxed);
    impl_->pointer_y.store(screen_y, std::memory_order_relaxed);
    if (impl_->interactive_drag.load(std::memory_order_acquire)) {
        impl_->pointer_deferred_during_drag.store(true, std::memory_order_release);
        return;
    }
    const int prev_x = impl_->last_woke_pointer_x.load(std::memory_order_relaxed);
    const int prev_y = impl_->last_woke_pointer_y.load(std::memory_order_relaxed);
    if (prev_x != INT_MIN &&
        (std::abs(screen_x - prev_x) + std::abs(screen_y - prev_y)) < 4) {
        return;
    }
    impl_->last_woke_pointer_x.store(screen_x, std::memory_order_relaxed);
    impl_->last_woke_pointer_y.store(screen_y, std::memory_order_relaxed);
    impl_->pointer_seq.fetch_add(1u, std::memory_order_release);
    impl_->SignalWake();
}

void WindowGlassThread::SetInteractiveDrag(bool active) noexcept {
    const bool prev = impl_->interactive_drag.exchange(active, std::memory_order_acq_rel);
    if (prev && !active &&
        impl_->pointer_deferred_during_drag.exchange(false, std::memory_order_acq_rel)) {
        impl_->last_woke_pointer_x.store(impl_->pointer_x.load(std::memory_order_relaxed), std::memory_order_relaxed);
        impl_->last_woke_pointer_y.store(impl_->pointer_y.load(std::memory_order_relaxed), std::memory_order_relaxed);
        impl_->pointer_seq.fetch_add(1u, std::memory_order_release);
        impl_->SignalWake();
    }
}

void WindowGlassThread::NotifyResize(int w, int h, float scale) noexcept {
    impl_->req_w.store((std::max)(1, w), std::memory_order_relaxed);
    impl_->req_h.store((std::max)(1, h), std::memory_order_relaxed);
    if (scale > 0.f) impl_->req_scale.store(scale, std::memory_order_relaxed);
    impl_->resize_seq.fetch_add(1u, std::memory_order_release);
    impl_->SignalWake();
}

void WindowGlassThread::SetPaused(bool paused) {
    uint64_t target_epoch = 0;
    if (paused) {
        target_epoch = impl_->pause_req_epoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        impl_->paused_req.store(true, std::memory_order_release);
        impl_->active.store(false, std::memory_order_release);
    } else {
        impl_->paused_req.store(false, std::memory_order_release);
    }
    impl_->SignalWake();
    if (paused && impl_->running.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(impl_->sync_mutex);
        impl_->sync_cv.wait_for(lk, std::chrono::milliseconds(50), [&] {
            return impl_->pause_ack_epoch.load(std::memory_order_acquire) >= target_epoch ||
                   impl_->stop_requested.load(std::memory_order_acquire);
        });
    }
}

void WindowGlassThread::InvalidateWallpaper() noexcept {
    impl_->wallpaper_epoch.fetch_add(1u, std::memory_order_release);
    impl_->SignalWake();
}

void WindowGlassThread::Stop() {
    impl_->stop_requested.store(true, std::memory_order_release);
    if (impl_->stop_event) SetEvent(impl_->stop_event);
    impl_->SignalWake();
    impl_->sync_cv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->wake_event) { CloseHandle(impl_->wake_event); impl_->wake_event = nullptr; }
    if (impl_->stop_event) { CloseHandle(impl_->stop_event); impl_->stop_event = nullptr; }
    impl_->running.store(false, std::memory_order_release);
    impl_->active.store(false, std::memory_order_release);
    impl_->presented_w.store(0, std::memory_order_release);
    impl_->presented_h.store(0, std::memory_order_release);
    impl_->ClearPublishedSwapChain();
    impl_->ClearEmbeddedShared();
}

bool WindowGlassThread::Running() const noexcept { return impl_->running.load(std::memory_order_acquire); }
bool WindowGlassThread::Paused() const noexcept { return impl_->paused_req.load(std::memory_order_acquire); }
bool WindowGlassThread::Active() const noexcept { return impl_->active.load(std::memory_order_acquire); }

bool WindowGlassThread::WaitForActive(uint32_t timeout_ms) noexcept {
    if (!impl_->running.load(std::memory_order_acquire) ||
        impl_->paused_req.load(std::memory_order_acquire)) {
        return false;
    }
    if (impl_->active.load(std::memory_order_acquire)) return true;
    if (timeout_ms == 0) return false;
    std::unique_lock<std::mutex> lk(impl_->sync_mutex);
    impl_->sync_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return impl_->active.load(std::memory_order_acquire) ||
               impl_->stop_requested.load(std::memory_order_acquire) ||
               impl_->paused_req.load(std::memory_order_acquire);
    });
    return impl_->active.load(std::memory_order_acquire);
}

bool WindowGlassThread::WaitForResizePresented(int w, int h, uint32_t timeout_ms) noexcept {
    if (!impl_->running.load(std::memory_order_acquire) ||
        impl_->paused_req.load(std::memory_order_acquire) || w <= 0 || h <= 0) {
        return false;
    }
    const uint64_t target_seq = impl_->resize_seq.load(std::memory_order_acquire);
    auto satisfied = [&]() noexcept {
        return impl_->presented_resize_seq.load(std::memory_order_acquire) >= target_seq &&
               impl_->presented_w.load(std::memory_order_acquire) == w &&
               impl_->presented_h.load(std::memory_order_acquire) == h;
    };
    if (satisfied()) return true;
    if (timeout_ms == 0) return false;
    std::unique_lock<std::mutex> lk(impl_->sync_mutex);
    impl_->sync_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return satisfied() ||
               impl_->stop_requested.load(std::memory_order_acquire) ||
               impl_->paused_req.load(std::memory_order_acquire);
    });
    return satisfied();
}

IDXGISwapChain1* WindowGlassThread::SwapChain() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->swap_mutex);
    return impl_->published_swapchain.Get();
}

bool WindowGlassThread::CopySwapChain(Microsoft::WRL::ComPtr<IDXGISwapChain1>& out) const noexcept {
    std::lock_guard<std::mutex> lock(impl_->swap_mutex);
    out = impl_->published_swapchain;
    return out != nullptr;
}

bool WindowGlassThread::CopyLatestLumaGrid(uint32_t (&out_pbgra)[WindowGlassLumaGrid::kGridPixels], uint64_t& out_gen) const noexcept {
    for (int tries = 0; tries < 8; ++tries) {
        const uint64_t s1 = impl_->luma_seq.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0) return false;
        std::memcpy(out_pbgra, impl_->luma_pixels, WindowGlassLumaGrid::kGridPixels * sizeof(uint32_t));
        out_gen = impl_->luma_gen.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (impl_->luma_seq.load(std::memory_order_acquire) == s1) return true;
    }
    return false;
}

void WindowGlassThread::SetPopupSampleRect(size_t slot, const RECT& screen_rect, HWND target_hwnd) noexcept {
    if (slot >= kPopupSampleSlots) return;
    const bool valid = screen_rect.right > screen_rect.left && screen_rect.bottom > screen_rect.top;
    const RECT norm = valid ? screen_rect : RECT{};
    const HWND norm_hwnd = valid ? target_hwnd : nullptr;
    bool changed = false;
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(impl_->popup_req_mutex);
        auto& s = impl_->popup_req[slot];
        if (!valid) {
            impl_->popup_out[slot].clear_epoch.fetch_add(1u, std::memory_order_release);
        }
        if (s.rect.left != norm.left || s.rect.top != norm.top ||
            s.rect.right != norm.right || s.rect.bottom != norm.bottom ||
            s.target_hwnd != norm_hwnd) {
            s.rect = norm;
            s.target_hwnd = norm_hwnd;
            ++s.seq;
            changed = true;
        }
        for (size_t i = 0; i < kPopupSampleSlots; ++i) {
            if (impl_->popup_req[i].rect.right > impl_->popup_req[i].rect.left &&
                impl_->popup_req[i].rect.bottom > impl_->popup_req[i].rect.top) {
                any = true;
            }
        }
    }
    impl_->popup_any_active.store(any, std::memory_order_release);
    if (changed) {
        impl_->popup_req_seq_total.fetch_add(1u, std::memory_order_release);
        impl_->SignalWake();
    }
}

void WindowGlassThread::ClearPopupSampleRects() noexcept {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(impl_->popup_req_mutex);
        for (size_t i = 0; i < kPopupSampleSlots; ++i) {
            impl_->popup_out[i].clear_epoch.fetch_add(1u, std::memory_order_release);
            auto& s = impl_->popup_req[i];
            if (s.rect.left || s.rect.top || s.rect.right || s.rect.bottom || s.target_hwnd) {
                s.rect = {};
                s.target_hwnd = nullptr;
                ++s.seq;
                changed = true;
            }
        }
    }
    impl_->popup_any_active.store(false, std::memory_order_release);
    if (changed) {
        impl_->popup_req_seq_total.fetch_add(1u, std::memory_order_release);
        impl_->SignalWake();
    }
}

bool WindowGlassThread::CopyPopupLumaGrid(size_t slot, uint32_t (&out_pbgra)[kPopupGridPixels], RECT& out_rect, uint64_t& out_gen) const noexcept {
    if (slot >= kPopupSampleSlots) return false;
    const auto& out = impl_->popup_out[slot];
    const uint64_t cur_epoch = out.clear_epoch.load(std::memory_order_acquire);
    for (int tries = 0; tries < 8; ++tries) {
        const uint64_t s1 = out.seq.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0) return false;
        std::memcpy(out_pbgra, out.pixels, kPopupGridPixels * sizeof(uint32_t));
        out_rect = out.rect;
        const uint64_t read_epoch = out.epoch;
        out_gen = out.gen.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (out.seq.load(std::memory_order_acquire) == s1) {
            if (read_epoch != cur_epoch || read_epoch != out.clear_epoch.load(std::memory_order_acquire)) {
                return false;
            }
            return true;
        }
    }
    return false;
}

uint64_t WindowGlassThread::PopupLumaGeneration() const noexcept {
    return impl_->popup_luma_gen.load(std::memory_order_acquire);
}

bool WindowGlassThread::CopyEmbeddedBackdropHandle(HANDLE& out_shared_handle, RECT& out_area, uint64_t& out_gen) const noexcept {
    std::lock_guard<std::mutex> lock(impl_->embedded_mutex);
    if (!impl_->embedded_handle ||
        impl_->embedded_area.right <= impl_->embedded_area.left ||
        impl_->embedded_area.bottom <= impl_->embedded_area.top) {
        out_shared_handle = nullptr;
        out_area = {};
        out_gen = 0;
        return false;
    }
    out_shared_handle = impl_->embedded_handle;
    out_area = impl_->embedded_area;
    out_gen = impl_->embedded_gen;
    return true;
}

uint64_t WindowGlassThread::FramesPresented() const noexcept { return impl_->frames_presented.load(std::memory_order_relaxed); }
uint64_t WindowGlassThread::RimOnlyFramesPresented() const noexcept { return impl_->rim_only_frames.load(std::memory_order_relaxed); }
uint64_t WindowGlassThread::RimCacheBytes() const noexcept { return impl_->rim_cache_bytes.load(std::memory_order_relaxed); }
uint64_t WindowGlassThread::DeviceRecoveries() const noexcept { return impl_->device_recoveries.load(std::memory_order_relaxed); }
uint64_t WindowGlassThread::SkippedStillDrawingFrames() const noexcept { return impl_->skipped_still_drawing.load(std::memory_order_relaxed); }
DXGI_SWAP_EFFECT WindowGlassThread::ActiveSwapEffect() const noexcept { return static_cast<DXGI_SWAP_EFFECT>(impl_->active_swap_effect.load(std::memory_order_relaxed)); }
DXGI_ALPHA_MODE WindowGlassThread::ActiveAlphaMode() const noexcept { return static_cast<DXGI_ALPHA_MODE>(impl_->active_alpha_mode.load(std::memory_order_relaxed)); }
UINT WindowGlassThread::ActiveSwapChainFlags() const noexcept { return impl_->active_swapchain_flags.load(std::memory_order_relaxed); }
void WindowGlassThread::PhaseMicros(uint64_t out[3]) const noexcept {
    for (int i = 0; i < 3; ++i) out[i] = impl_->phase_us[i].load(std::memory_order_relaxed);
}

} // namespace pulse::ui
