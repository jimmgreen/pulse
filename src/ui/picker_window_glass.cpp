#include "picker_window_glass.h"
#include "popup_glass_bridge.h"
#include "window_glass_backdrop.h"
#include "window_glass_surface.h"
#include "window_material.h"
#include "window_helpers.h"
#include "window_underlay_source.h"
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <roapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace pulse::ui {
namespace {
using Microsoft::WRL::ComPtr;

bool ResolveMajorityPolarityFrom16x16(const uint32_t pbgra[256], bool prev_light, bool has_prev,
                                     bool dark_fallback, const WindowGlassSettings& settings,
                                     uint16_t& prev_band_mask, bool& has_prev_bands) noexcept {
    GlassBackdropZoneMetrics bands[16]{};
    ComputePopupBandMetrics(pbgra, 16, dark_fallback, settings, bands, &prev_band_mask, has_prev_bands);
    has_prev_bands = true;
    int light_count = 0, dark_count = 0;
    for (const auto& band : bands) {
        if (!band.valid) continue;
        if (band.light_ink) ++light_count;
        else ++dark_count;
    }
    if (light_count > dark_count) return true;
    if (dark_count > light_count) return false;
    return has_prev ? prev_light : dark_fallback;
}

void Downsample32To16Box(const uint32_t src32[1024], uint32_t dst16[256]) noexcept {
    for (size_t y = 0; y < 16; ++y) {
        for (size_t x = 0; x < 16; ++x) {
            const size_t sx = x * 2;
            const size_t sy = y * 2;
            uint32_t sr = 0, sg = 0, sb = 0;
            for (size_t dy = 0; dy < 2; ++dy) {
                for (size_t dx = 0; dx < 2; ++dx) {
                    const uint32_t px = src32[(sy + dy) * 32 + (sx + dx)];
                    sb += px & 0xFFu;
                    sg += (px >> 8) & 0xFFu;
                    sr += (px >> 16) & 0xFFu;
                }
            }
            dst16[y * 16 + x] = ((sb + 2u) >> 2) | (((sg + 2u) >> 2) << 8) | (((sr + 2u) >> 2) << 16) | 0xFF000000u;
        }
    }
}

uint32_t MeanGridLuma255(const uint32_t pbgra[256]) noexcept {
    uint64_t sum = 0;
    for (size_t i = 0; i < 256; ++i) {
        const uint32_t px = pbgra[i];
        const uint32_t b = px & 0xFFu;
        const uint32_t g = (px >> 8) & 0xFFu;
        const uint32_t r = (px >> 16) & 0xFFu;
        sum += (r * 54u + g * 183u + b * 19u) >> 8;
    }
    return static_cast<uint32_t>(sum >> 8);
}

// Fast one-shot desktop snapshot beneath a still-hidden picker window.
// Returns false if the window becomes visible or the GDI blit fails.
bool CaptureScreenSeed32(HWND hwnd, const RECT& client_screen, uint32_t dst32[1024]) noexcept {
    const int src_w = client_screen.right - client_screen.left;
    const int src_h = client_screen.bottom - client_screen.top;
    if (!hwnd || !IsWindow(hwnd) || IsWindowVisible(hwnd) || src_w <= 0 || src_h <= 0) return false;

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
        ReleaseDC(nullptr, screen_dc);
        return false;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = 32;
    bi.bmiHeader.biHeight = -32; // top-down to match D3D11/D2D1 row order
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (dib && bits) {
        HGDIOBJ prev_bmp = SelectObject(mem_dc, dib);
        SetStretchBltMode(mem_dc, HALFTONE);
        SetBrushOrgEx(mem_dc, 0, 0, nullptr);
        if (StretchBlt(mem_dc, 0, 0, 32, 32, screen_dc,
                       client_screen.left, client_screen.top, src_w, src_h, SRCCOPY)) {
            GdiFlush();
            if (!IsWindowVisible(hwnd)) {
                const uint32_t* src = static_cast<const uint32_t*>(bits);
                for (size_t i = 0; i < 1024; ++i) dst32[i] = src[i] | 0xFF000000u;
                ok = true;
            }
        }
        SelectObject(mem_dc, prev_bmp);
    }
    if (dib) DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return ok;
}

class PickerLumaWorker {
public:
    ~PickerLumaWorker() { Stop(); }

    void SetLumaReadyMessage(UINT msg) noexcept {
        std::lock_guard lk(req_mtx_);
        luma_msg_ = msg;
    }

    void PrimeInitialSample(HWND hwnd, const RECT& client_screen, int rate, bool dark_fallback,
                            const WindowGlassSettings& settings) noexcept {
        if (!hwnd || !IsWindow(hwnd) || IsWindowVisible(hwnd)) return;
        if (client_screen.right <= client_screen.left || client_screen.bottom <= client_screen.top) return;
        {
            std::lock_guard lk(req_mtx_);
            if (target_hwnd_ == hwnd && EqualRect(&client_screen_, &client_screen) &&
                (seed_pending_ || seed_completed_for_rect_)) {
                return;
            }
            EnsureEvents();
            if (seed_done_) ResetEvent(seed_done_);
            target_hwnd_ = hwnd;
            client_screen_ = client_screen;
            rate_ = rate;
            dark_fallback_ = dark_fallback;
            settings_ = settings;
            dirty_ = true;
            seed_pending_ = true;
            seed_completed_for_rect_ = false;
        }
        EnsureStarted();
        if (wake_) SetEvent(wake_);
    }

    bool WaitForInitialSample(DWORD timeout_ms) noexcept {
        HANDLE ev = nullptr;
        {
            std::lock_guard lk(req_mtx_);
            if (!seed_pending_) {
                std::lock_guard plk(pub_mtx_);
                return published_.valid;
            }
            ev = seed_done_;
        }
        if (!ev) return false;
        WaitForSingleObject(ev, timeout_ms);
        std::lock_guard plk(pub_mtx_);
        return published_.valid;
    }

    void UpdateTarget(HWND hwnd, const RECT& client_screen, int rate, bool dark_fallback,
                      const WindowGlassSettings& settings) noexcept {
        const bool is_visible = hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd);
        {
            std::lock_guard lk(req_mtx_);
            if (thread_.joinable() && target_hwnd_ == hwnd && EqualRect(&client_screen_, &client_screen) &&
                rate_ == rate && dark_fallback_ == dark_fallback && settings_ == settings &&
                !(parked_invisible_ && is_visible)) {
                return;
            }
            target_hwnd_ = hwnd;
            client_screen_ = client_screen;
            rate_ = rate;
            dark_fallback_ = dark_fallback;
            settings_ = settings;
            dirty_ = true;
        }
        EnsureStarted();
        if (wake_) SetEvent(wake_);
    }

    void NotifyVisibilityChanged(HWND hwnd) noexcept {
        if (!hwnd || !IsWindow(hwnd)) return;
        RECT rc{};
        const bool has_rc = GetClientRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top;
        if (has_rc) {
            MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
        }
        {
            std::lock_guard lk(req_mtx_);
            if (target_hwnd_ != hwnd) return;
            if (has_rc) client_screen_ = rc;
            dirty_ = true;
        }
        if (wake_) SetEvent(wake_);
    }

    void NotifyWindowMoved(HWND hwnd) noexcept {
        if (!hwnd || !IsWindow(hwnd)) return;
        RECT rc{};
        if (!GetClientRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) return;
        MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
        const bool is_visible = IsWindowVisible(hwnd) && !IsIconic(hwnd);
        {
            std::lock_guard lk(req_mtx_);
            if (target_hwnd_ != hwnd) return;
            if (EqualRect(&client_screen_, &rc) && !(parked_invisible_ && is_visible)) return;
            client_screen_ = rc;
            dirty_ = true;
        }
        if (wake_) SetEvent(wake_);
    }

    void SetInteractiveDrag(bool dragging) noexcept {
        dragging_.store(dragging, std::memory_order_release);
        if (wake_) SetEvent(wake_);
    }

    void LumaNotificationConsumed() noexcept {
        luma_notification_pending_.store(false, std::memory_order_release);
    }

    bool CopySampled(PickerWindowGlass::SampledLuma& out) const noexcept {
        std::lock_guard lk(pub_mtx_);
        if (!published_.valid) return false;
        out = published_;
        return true;
    }

    void ClearTarget() noexcept {
        {
            std::lock_guard lk(req_mtx_);
            target_hwnd_ = nullptr;
            client_screen_ = {};
            dirty_ = true;
            seed_pending_ = false;
            seed_completed_for_rect_ = false;
        }
        {
            std::lock_guard lk(pub_mtx_);
            published_ = {};
        }
        if (seed_done_) SetEvent(seed_done_);
        if (wake_) SetEvent(wake_);
    }

    void Stop() noexcept {
        stop_.store(true, std::memory_order_release);
        if (seed_done_) SetEvent(seed_done_);
        if (wake_) SetEvent(wake_);
        if (thread_.joinable()) thread_.join();
        if (wake_) { CloseHandle(wake_); wake_ = nullptr; }
        if (seed_done_) { CloseHandle(seed_done_); seed_done_ = nullptr; }
    }

private:
    void EnsureEvents() noexcept {
        if (!wake_) wake_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        if (!seed_done_) seed_done_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    }

    void EnsureStarted() noexcept {
        if (thread_.joinable()) return;
        stop_.store(false, std::memory_order_release);
        EnsureEvents();
        try {
            thread_ = std::thread([this] { ThreadMain(); });
        } catch (...) {
            if (seed_done_) SetEvent(seed_done_);
        }
    }

    void ThreadMain() noexcept {
        const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
        const bool ro_owned = SUCCEEDED(ro_hr);

        ComPtr<ID3D11Device> d3d_dev;
        ComPtr<ID3D11DeviceContext> d3d_ctx;
        ComPtr<ID2D1Factory1> d2d_factory;
        ComPtr<ID2D1Device> d2d_dev;
        ComPtr<ID2D1DeviceContext> d2d_dc;
        ComPtr<ID3D11Texture2D> rt_tex;
        ComPtr<ID3D11Texture2D> staging_tex;
        ComPtr<ID2D1Bitmap1> rt_bmp;
        WindowUnderlaySource underlay;
        underlay.SetWakeEvent(wake_);

        auto ensure_gpu = [&]() -> bool {
            if (d3d_dev && d2d_dc && rt_bmp && staging_tex) return true;
            d3d_dev.Reset(); d3d_ctx.Reset(); d2d_factory.Reset(); d2d_dev.Reset();
            d2d_dc.Reset(); rt_tex.Reset(); staging_tex.Reset(); rt_bmp.Reset();
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                    D3D11_SDK_VERSION, &d3d_dev, nullptr, &d3d_ctx))) {
                return false;
            }
            ComPtr<IDXGIDevice> dxgi_dev;
            if (FAILED(d3d_dev.As(&dxgi_dev))) return false;
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_factory)))) return false;
            if (FAILED(d2d_factory->CreateDevice(dxgi_dev.Get(), &d2d_dev))) return false;
            if (FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_dc))) return false;

            D3D11_TEXTURE2D_DESC td{};
            td.Width = 32; td.Height = 32; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &rt_tex))) return false;

            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(d3d_dev->CreateTexture2D(&td, nullptr, &staging_tex))) return false;

            ComPtr<IDXGISurface> surf;
            if (FAILED(rt_tex.As(&surf))) return false;
            const auto bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(d2d_dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &rt_bmp))) return false;
            d2d_dc->SetTarget(rt_bmp.Get());
            return true;
        };

        uint16_t prev_band_mask = 0;
        bool has_prev_bands = false;
        bool prev_light = false;
        bool has_prev_light = false;
        bool seed_only_published = false;
        uint64_t last_coarse_mask = 0;
        bool has_last_coarse = false;
        uint32_t last_mean_luma = 0;
        RECT last_sampled_rc{};
        uint64_t pub_gen = 0;
        uint64_t last_underlay_gen = 0;

        auto publish_sample = [&](HWND hwnd, const RECT& client_screen, bool dark_fallback,
                                  const WindowGlassSettings& settings, UINT luma_msg,
                                  const uint32_t grid32[1024], bool from_seed) noexcept {
            PickerWindowGlass::SampledLuma next{};
            std::memcpy(next.grid32, grid32, sizeof(next.grid32));
            Downsample32To16Box(next.grid32, next.grid16);
            const bool light_ink = ResolveMajorityPolarityFrom16x16(
                next.grid16, prev_light, has_prev_light, dark_fallback, settings,
                prev_band_mask, has_prev_bands);
            const uint64_t coarse_mask = ComputeCoarsePolarityMask(next.grid16, 16);
            const uint32_t mean_luma = MeanGridLuma255(next.grid16);
            const bool first_frame = !has_prev_light;
            const bool rect_changed = !EqualRect(&last_sampled_rc, &client_screen);
            const bool visual_changed = first_frame || rect_changed ||
                (light_ink != prev_light) ||
                (!has_last_coarse || coarse_mask != last_coarse_mask) ||
                (std::abs(static_cast<int>(mean_luma) - static_cast<int>(last_mean_luma)) >= 4);

            prev_light = light_ink;
            has_prev_light = true;
            seed_only_published = from_seed;
            last_coarse_mask = coarse_mask;
            has_last_coarse = true;
            last_mean_luma = mean_luma;
            last_sampled_rc = client_screen;

            next.sampled_rect = client_screen;
            next.window_rect = client_screen;
            next.generation = ++pub_gen;
            next.resolved_light_ink = light_ink;
            next.valid = true;
            {
                std::lock_guard lk(pub_mtx_);
                published_ = next;
            }
            if (visual_changed && luma_msg && IsWindow(hwnd) &&
                !luma_notification_pending_.exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(hwnd, luma_msg, 0, 0)) LumaNotificationConsumed();
            }
        };

        while (!stop_.load(std::memory_order_acquire)) {
            if (wake_) ResetEvent(wake_);
            HWND hwnd = nullptr;
            RECT client_screen{};
            int rate = -1;
            bool dark_fallback = false;
            WindowGlassSettings settings{};
            UINT luma_msg = 0;
            bool dirty = false;
            bool seed_pending = false;
            {
                std::lock_guard lk(req_mtx_);
                hwnd = target_hwnd_;
                client_screen = client_screen_;
                rate = rate_;
                dark_fallback = dark_fallback_;
                settings = settings_;
                luma_msg = luma_msg_;
                dirty = dirty_;
                dirty_ = false;
                seed_pending = seed_pending_;
                seed_pending_ = false;
            }
            const bool valid_rect = client_screen.right > client_screen.left && client_screen.bottom > client_screen.top;
            if (seed_pending) {
                bool seeded = false;
                if (hwnd && IsWindow(hwnd) && !IsWindowVisible(hwnd) && valid_rect) {
                    uint32_t seed32[1024]{};
                    if (CaptureScreenSeed32(hwnd, client_screen, seed32)) {
                        publish_sample(hwnd, client_screen, dark_fallback, settings, luma_msg, seed32, true);
                        seeded = true;
                    }
                }
                {
                    std::lock_guard lk(req_mtx_);
                    if (target_hwnd_ == hwnd && EqualRect(&client_screen_, &client_screen)) {
                        seed_completed_for_rect_ = seeded;
                    }
                    if (!seed_pending_ && seed_done_) SetEvent(seed_done_);
                }
                // Pre-warm GPU resources while still hidden so first visible frame starts WGC immediately.
                if (hwnd && IsWindow(hwnd) && !IsWindowVisible(hwnd) && valid_rect &&
                    !stop_.load(std::memory_order_acquire)) {
                    (void)ensure_gpu();
                }
            }
            const bool visible = hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd) && valid_rect;
            if (!visible) {
                underlay.Reset();
                last_underlay_gen = 0;
                if (!seed_only_published || !EqualRect(&last_sampled_rc, &client_screen)) {
                    has_prev_bands = false;
                    has_prev_light = false;
                    seed_only_published = false;
                    has_last_coarse = false;
                }
                {
                    std::lock_guard lk(req_mtx_);
                    if (dirty_ || seed_pending_ || stop_.load(std::memory_order_acquire)) continue;
                    parked_invisible_ = true;
                }
                if (wake_) WaitForSingleObject(wake_, INFINITE);
                continue;
            }
            {
                std::lock_guard lk(req_mtx_);
                parked_invisible_ = false;
            }
            const bool drag_now = dragging_.load(std::memory_order_acquire);
            if (ensure_gpu()) {
                RECT source_rect{};
                const unsigned fps = rate == 0 ? 30u : static_cast<unsigned>(std::clamp(rate > 0 ? rate : 60, 15, 120));
                ID2D1Bitmap1* bmp = underlay.Update(
                    hwnd, d3d_dev.Get(), d2d_dc.Get(), 0u, fps, true,
                    source_rect, &client_screen, UnderlaySelfPolicy::CaptureOtherSelfWindows);
                const uint64_t ugen = underlay.FrameGeneration();
                RECT ov{};
                if (bmp && IntersectRect(&ov, &source_rect, &client_screen) &&
                    (dirty || seed_only_published || !has_prev_light || ugen != last_underlay_gen || !EqualRect(&client_screen, &last_sampled_rc))) {
                    last_underlay_gen = ugen;
                    const float sw = static_cast<float>((std::max)(1L, source_rect.right - source_rect.left));
                    const float sh = static_cast<float>((std::max)(1L, source_rect.bottom - source_rect.top));
                    const auto bsz = bmp->GetSize();
                    const D2D1_RECT_F src_r{
                        std::clamp(static_cast<float>(client_screen.left - source_rect.left) / sw * bsz.width, 0.0f, bsz.width),
                        std::clamp(static_cast<float>(client_screen.top - source_rect.top) / sh * bsz.height, 0.0f, bsz.height),
                        std::clamp(static_cast<float>(client_screen.right - source_rect.left) / sw * bsz.width, 0.0f, bsz.width),
                        std::clamp(static_cast<float>(client_screen.bottom - source_rect.top) / sh * bsz.height, 0.0f, bsz.height)
                    };
                    if (src_r.right > src_r.left + 0.5f && src_r.bottom > src_r.top + 0.5f) {
                        d2d_dc->BeginDraw();
                        d2d_dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
                        const D2D1_RECT_F dst_r{0.0f, 0.0f, 32.0f, 32.0f};
                        d2d_dc->DrawBitmap(bmp, &dst_r, 1.0f, D2D1_INTERPOLATION_MODE_MULTI_SAMPLE_LINEAR, &src_r);
                        if (SUCCEEDED(d2d_dc->EndDraw())) {
                            d3d_ctx->CopyResource(staging_tex.Get(), rt_tex.Get());
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            if (SUCCEEDED(d3d_ctx->Map(staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                                uint32_t live32[1024]{};
                                const uint8_t* rows = static_cast<const uint8_t*>(mapped.pData);
                                for (size_t y = 0; y < 32; ++y) {
                                    std::memcpy(&live32[y * 32], rows + y * mapped.RowPitch, 32u * sizeof(uint32_t));
                                }
                                d3d_ctx->Unmap(staging_tex.Get(), 0);
                                publish_sample(hwnd, client_screen, dark_fallback, settings, luma_msg, live32, false);
                            }
                        }
                    }
                }
            }
            const DWORD timeout_ms = (drag_now || underlay.HasPendingFirstFrame() || !has_prev_light || seed_only_published) ? 60u : 320u;
            if (!stop_.load(std::memory_order_acquire) && wake_) WaitForSingleObject(wake_, timeout_ms);
        }

        underlay.Reset();
        rt_bmp.Reset();
        staging_tex.Reset();
        rt_tex.Reset();
        d2d_dc.Reset();
        d2d_dev.Reset();
        d2d_factory.Reset();
        d3d_ctx.Reset();
        d3d_dev.Reset();
        if (ro_owned) RoUninitialize();
    }

    mutable std::mutex req_mtx_;
    mutable std::mutex pub_mtx_;
    HWND target_hwnd_ = nullptr;
    RECT client_screen_{};
    int rate_ = -1;
    bool dark_fallback_ = false;
    WindowGlassSettings settings_{};
    UINT luma_msg_ = 0;
    bool dirty_ = false;
    bool seed_pending_ = false;
    bool seed_completed_for_rect_ = false;
    bool parked_invisible_ = false;
    std::atomic<bool> dragging_{false};
    std::atomic<bool> luma_notification_pending_{false};
    std::atomic<bool> stop_{false};
    HANDLE wake_ = nullptr;
    HANDLE seed_done_ = nullptr;
    std::thread thread_;
    PickerWindowGlass::SampledLuma published_{};
};
} // namespace

struct PickerWindowGlass::Impl {
    PopupWindowLens live;
    Compositor* image_compositor = nullptr;
    WindowMaterial image;
    WindowGlassPlate plate;
    WindowGlassLumaGrid static_grid;
    PickerLumaWorker worker;
    PickerWindowGlass::SampledLuma static_luma{};
    std::wstring wallpaper;
    Mode mode = Mode::Solid;
    UINT luma_msg = 0;
    uint16_t static_band_mask = 0;
    bool static_has_bands = false;
    bool static_prev_light = false;
    bool static_has_prev = false;
    bool queried_wallpaper = false, system_allowed = false;
    ULONGLONG policy_at = 0, retry_live_at = 0;
    void ReleaseOther(Compositor& c, Mode target) {
        if (mode == Mode::Live && target != Mode::Live) {
            live.Reset(c);
            worker.ClearTarget();
        }
        if (mode == Mode::Static && target != Mode::Static) {
            image.ReleaseIfLoaded();
            plate.Reset();
            static_grid.Reset();
            static_luma = {};
        }
    }
};
PickerWindowGlass::PickerWindowGlass() = default;
PickerWindowGlass::~PickerWindowGlass() = default;
void PickerWindowGlass::Reset(Compositor& c) {
    if (impl_) {
        impl_->worker.Stop();
        impl_->live.Reset(c);
    }
    impl_.reset();
}
void PickerWindowGlass::SetLumaReadyMessage(UINT msg) noexcept {
    if (!impl_) impl_ = std::make_unique<Impl>();
    impl_->luma_msg = msg;
    impl_->worker.SetLumaReadyMessage(msg);
}
void PickerWindowGlass::LumaNotificationConsumed() noexcept {
    if (impl_) impl_->worker.LumaNotificationConsumed();
}
void PickerWindowGlass::PrimeInitialSample(HWND hwnd, const WindowGlassSettings& s, bool dark, bool high_contrast) noexcept {
    if (!hwnd || !IsWindow(hwnd) || IsWindowVisible(hwnd) || !s.menus || high_contrast) return;
    if (os::TrueWindowsBuild() < 22000u || !LiveGlassEnabled(s)) return;
    if (!impl_) impl_ = std::make_unique<Impl>();
    auto& p = *impl_;
    const auto now = GetTickCount64();
    if (!p.policy_at || now - p.policy_at >= 1000) { p.system_allowed = DialogTransparencyEnabled(); p.policy_at = now; }
    if (!p.system_allowed) return;
    RECT client_screen{};
    if (!GetClientRect(hwnd, &client_screen) || client_screen.right <= client_screen.left || client_screen.bottom <= client_screen.top) return;
    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&client_screen), 2);
    const WindowGlassSettings popup_s = FrostedPopupGlassSettings(s);
    p.worker.SetLumaReadyMessage(p.luma_msg);
    p.worker.PrimeInitialSample(hwnd, client_screen, popup_s.rate, dark, popup_s);
}
bool PickerWindowGlass::WaitForInitialSample(DWORD timeout_ms) noexcept {
    return impl_ ? impl_->worker.WaitForInitialSample(timeout_ms) : false;
}
void PickerWindowGlass::NotifyWindowMoved(HWND hwnd) noexcept {
    if (impl_ && impl_->mode == Mode::Live) impl_->worker.NotifyWindowMoved(hwnd);
}
void PickerWindowGlass::NotifyVisibilityChanged(HWND hwnd) noexcept {
    if (impl_ && impl_->mode == Mode::Live) impl_->worker.NotifyVisibilityChanged(hwnd);
}
void PickerWindowGlass::SetInteractiveDrag(bool dragging) noexcept {
    if (impl_) impl_->worker.SetInteractiveDrag(dragging);
}
bool PickerWindowGlass::CopySampledLuma(SampledLuma& out) const noexcept {
    if (!impl_) return false;
    if (impl_->mode == Mode::Live) return impl_->worker.CopySampled(out);
    if (impl_->mode == Mode::Static && impl_->static_luma.valid) {
        out = impl_->static_luma;
        return true;
    }
    return false;
}
PickerWindowGlass::Mode PickerWindowGlass::Draw(Compositor& c, const WindowGlassSettings& s,
        const std::wstring& image, float scale, bool dark, bool high_contrast, bool above_children) {
    if (!s.menus || high_contrast) { Reset(c); return Mode::Solid; }
    if (!impl_) impl_ = std::make_unique<Impl>();
    auto& p = *impl_;
    // SetCompositor invalidates the image's GPU copy, even when called with
    // the same object. Rebinding here each frame makes a loaded image vanish
    // on the next paint until the decoder finishes another request.
    if (p.image_compositor != &c) {
        p.image.SetCompositor(&c);
        p.image_compositor = &c;
    }
    const auto now = GetTickCount64();
    if (!p.policy_at || now - p.policy_at >= 1000) { p.system_allowed = DialogTransparencyEnabled(); p.policy_at = now; }
    if (!p.system_allowed) { p.ReleaseOther(c, Mode::Solid); return p.mode = Mode::Solid; }
    const float shell_radius_dip = WindowShellCornerRadiusDip(c.Hwnd());
    const WindowGlassSettings popup_s = FrostedPopupGlassSettings(s);
    RECT client_screen{};
    if (c.Hwnd() && GetClientRect(c.Hwnd(), &client_screen)) {
        MapWindowPoints(c.Hwnd(), nullptr, reinterpret_cast<POINT*>(&client_screen), 2);
    }
    if (os::TrueWindowsBuild() >= 22000u && LiveGlassEnabled(s)) {
        p.ReleaseOther(c, Mode::Live);
        if (now < p.retry_live_at) return p.mode = Mode::Solid;
        if (c.Hwnd() && client_screen.right > client_screen.left && client_screen.bottom > client_screen.top) {
            p.worker.SetLumaReadyMessage(p.luma_msg);
            p.worker.UpdateTarget(c.Hwnd(), client_screen, popup_s.rate, dark, popup_s);
        }
        SampledLuma live_luma{};
        const bool resolved_dark = (p.worker.CopySampled(live_luma) && live_luma.valid)
            ? live_luma.resolved_light_ink : dark;
        p.mode = p.live.Update(c, popup_s, scale, resolved_dark, shell_radius_dip * scale, above_children)
            ? Mode::Live : Mode::Solid;
        if (p.mode == Mode::Solid) {
            p.live.Reset(c);
            p.worker.ClearTarget();
            p.retry_live_at = now + 3000;
        } else {
            p.retry_live_at = 0;
        }
        return p.mode;
    }
    p.ReleaseOther(c, Mode::Static);
    if (image.empty() && !p.queried_wallpaper) {
        wchar_t path[MAX_PATH]{};
        SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
        p.wallpaper = path; p.queried_wallpaper = true;
    }
    const auto& path = image.empty() ? p.wallpaper : image;
    auto* source = path.empty() ? nullptr : p.image.SourceBitmap(path);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    const auto rect = D2D1::RectF(0, 0, static_cast<float>(c.Width()), static_cast<float>(c.Height()));
    p.mode = source && SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&bmp))) &&
        p.plate.DrawLayers(c.Hwnd(), c.Dc(), bmp.Get(), rect, {}, scale, dark, popup_s, &p.static_grid, shell_radius_dip)
        ? Mode::Static : Mode::Solid;
    if (p.mode == Mode::Static && p.static_grid.Valid()) {
        SampledLuma st{};
        p.static_grid.ExportGrid32Pbgra(st.grid32);
        p.static_grid.ExportGrid16Pbgra(st.grid16);
        st.sampled_rect = client_screen;
        st.window_rect = client_screen;
        st.generation = p.static_grid.Generation();
        st.resolved_light_ink = ResolveMajorityPolarityFrom16x16(
            st.grid16, p.static_prev_light, p.static_has_prev, dark, popup_s,
            p.static_band_mask, p.static_has_bands);
        p.static_prev_light = st.resolved_light_ink;
        p.static_has_prev = true;
        st.valid = true;
        p.static_luma = st;
    } else {
        p.static_luma = {};
    }
    return p.mode;
}
void PickerWindowGlass::ConfigureMenu(FluentMenu& menu, Compositor& c, const WindowGlassSettings& settings, bool dark) const {
    const auto mode = impl_ ? impl_->mode : Mode::Solid;
    SampledLuma luma{};
    const bool eff_dark = (CopySampledLuma(luma) && luma.valid) ? luma.resolved_light_ink : dark;
    menu.SetMaterialTracking({});
    menu.SetNativeAcrylic(false);
    menu.SetSolidBackdrop(mode == Mode::Solid);
    if (mode == Mode::Live) BindNativeMenuGlass(menu, settings, eff_dark);
    else if (mode == Mode::Static) local_menu_glass::ConfigureMaterial(menu, c, true, settings);
}
} // namespace pulse::ui
