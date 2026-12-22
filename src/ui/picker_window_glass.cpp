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
#include <utility>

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

RECT ClientScreenRect(HWND hwnd) noexcept {
    RECT rc{};
    if (!hwnd || !GetClientRect(hwnd, &rc) || IsRectEmpty(&rc)) return {};
    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&rc), 2);
    return rc;
}

class PickerLumaWorker {
    struct Target {
        HWND hwnd = nullptr;
        RECT client_screen{};
        bool theme_dark = false;
        WindowGlassSettings settings{};

        bool operator==(const Target& other) const noexcept {
            return hwnd == other.hwnd && EqualRect(&client_screen, &other.client_screen) &&
                theme_dark == other.theme_dark && settings == other.settings;
        }
    };

public:
    explicit PickerLumaWorker(UINT msg) : luma_msg_(msg) {}
    ~PickerLumaWorker() { Stop(); }

    void UpdateTarget(HWND hwnd, bool dark, const WindowGlassSettings& settings) noexcept {
        dark_ = dark;
        settings_ = settings;
        NotifyWindowChanged(hwnd);
    }

    void NotifyWindowChanged(HWND hwnd) noexcept {
        // A hidden HWND has no reliable underlay. Use the theme until its client area is visible.
        Target next{};
        if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
            const RECT rc = ClientScreenRect(hwnd);
            if (!IsRectEmpty(&rc)) next = {hwnd, rc, dark_, settings_};
        }
        {
            std::lock_guard lk(mutex_);
            if (target_ == next && (!next.hwnd || thread_.joinable())) return;
            target_ = next;
            dirty_ = true;
            if (!next.hwnd || !dragging_.load(std::memory_order_relaxed)) published_ = {};
        }
        if (next.hwnd) EnsureStarted();
        if (wake_) SetEvent(wake_);
    }

    void SetInteractiveDrag(bool dragging) noexcept {
        dragging_.store(dragging, std::memory_order_release);
        if (!dragging) {
            std::lock_guard lk(mutex_);
            if (!EqualRect(&published_.sampled_rect, &target_.client_screen)) published_ = {};
        }
        if (wake_) SetEvent(wake_);
    }

    void LumaNotificationConsumed() noexcept {
        luma_notification_pending_.store(false, std::memory_order_release);
    }

    bool CopySampled(PickerWindowGlass::SampledLuma& out) const noexcept {
        std::lock_guard lk(mutex_);
        if (!published_.valid) return false;
        out = published_;
        out.window_rect = target_.client_screen;
        return true;
    }

    void Stop() noexcept {
        stop_.store(true, std::memory_order_release);
        if (wake_) SetEvent(wake_);
        if (thread_.joinable()) thread_.join();
        if (wake_) { CloseHandle(wake_); wake_ = nullptr; }
    }

private:
    void EnsureStarted() noexcept {
        if (thread_.joinable()) return;
        if (!wake_) wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wake_) return;
        try {
            thread_ = std::thread([this] { ThreadMain(); });
        } catch (...) {
            CloseHandle(wake_);
            wake_ = nullptr;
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
        unsigned first_frame_polls = 0;
        uint64_t last_coarse_mask = 0;
        uint32_t last_mean_luma = 0;
        RECT last_sampled_rc{};
        uint64_t pub_gen = 0;
        uint64_t last_underlay_gen = 0;

        auto publish_sample = [&](const Target& target, const uint32_t grid32[1024]) noexcept {
            const auto& [hwnd, client_screen, theme_dark, settings] = target;
            PickerWindowGlass::SampledLuma next{};
            std::memcpy(next.grid32, grid32, sizeof(next.grid32));
            Downsample32To16Box(next.grid32, next.grid16);
            uint16_t band_mask = prev_band_mask;
            bool has_bands = has_prev_bands;
            // The dark picker owns its material tint. A bright capture may
            // change local contrast, but must not turn the entire lens white.
            const bool light_ink = theme_dark || ResolveMajorityPolarityFrom16x16(
                next.grid16, prev_light, has_prev_light, theme_dark, settings,
                band_mask, has_bands);
            const uint64_t coarse_mask = ComputeCoarsePolarityMask(next.grid16, 16);
            const uint32_t mean_luma = MeanGridLuma255(next.grid16);
            const bool first_frame = !has_prev_light;
            const bool rect_changed = !EqualRect(&last_sampled_rc, &client_screen);
            bool visual_changed = first_frame || rect_changed ||
                (light_ink != prev_light) ||
                coarse_mask != last_coarse_mask ||
                (std::abs(static_cast<int>(mean_luma) - static_cast<int>(last_mean_luma)) >= 4);

            next.sampled_rect = client_screen;
            next.window_rect = client_screen;
            next.generation = ++pub_gen;
            next.resolved_light_ink = light_ink;
            next.valid = true;
            {
                std::lock_guard lk(mutex_);
                if (target_ != target) return;
                visual_changed |= !published_.valid;
                published_ = next;
            }
            prev_band_mask = band_mask;
            has_prev_bands = has_bands;
            prev_light = light_ink;
            has_prev_light = true;
            last_coarse_mask = coarse_mask;
            last_mean_luma = mean_luma;
            last_sampled_rc = client_screen;
            if (visual_changed && IsWindow(hwnd) &&
                !luma_notification_pending_.exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(hwnd, luma_msg_, 0, 0)) LumaNotificationConsumed();
            }
        };

        while (!stop_.load(std::memory_order_acquire)) {
            Target target;
            bool dirty;
            {
                std::lock_guard lk(mutex_);
                target = target_;
                dirty = std::exchange(dirty_, false);
            }
            const HWND hwnd = target.hwnd;
            const auto& client_screen = target.client_screen;
            if (dirty) first_frame_polls = 0;
            if (!hwnd) {
                underlay.Reset();
                last_underlay_gen = 0;
                has_prev_bands = has_prev_light = false;
                WaitForSingleObject(wake_, INFINITE);
                continue;
            }
            const bool drag_now = dragging_.load(std::memory_order_acquire);
            if (ensure_gpu()) {
                RECT source_rect{};
                const int rate = target.settings.rate;
                const unsigned fps = rate == 0 ? 30u : static_cast<unsigned>(std::clamp(rate > 0 ? rate : 60, 15, 120));
                ID2D1Bitmap1* bmp = underlay.Update(
                    hwnd, d3d_dev.Get(), d2d_dc.Get(), 0u, fps, true,
                    source_rect, &client_screen, UnderlaySelfPolicy::CaptureOtherSelfWindows);
                const uint64_t ugen = underlay.FrameGeneration();
                RECT ov{};
                if (bmp && IntersectRect(&ov, &source_rect, &client_screen) &&
                    (dirty || !has_prev_light || ugen != last_underlay_gen || !EqualRect(&client_screen, &last_sampled_rc))) {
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
                                publish_sample(target, live32);
                            }
                        }
                    }
                }
            }
            // Frame callbacks wake us immediately. Bound fast polling when capture stalls.
            constexpr unsigned kFirstFramePolls = 10;
            const bool starting = (!has_prev_light || underlay.HasPendingFirstFrame()) &&
                first_frame_polls < kFirstFramePolls;
            if (starting) ++first_frame_polls;
            WaitForSingleObject(wake_, (drag_now || starting) ? 60u : 320u);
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

    const UINT luma_msg_;
    // Only the UI thread reads these defaults when showing or moving the window.
    bool dark_ = false;
    WindowGlassSettings settings_{};
    mutable std::mutex mutex_;
    Target target_{};
    bool dirty_ = false;
    std::atomic<bool> dragging_{false};
    std::atomic<bool> luma_notification_pending_{false};
    std::atomic<bool> stop_{false};
    HANDLE wake_ = nullptr;
    std::thread thread_;
    PickerWindowGlass::SampledLuma published_{};
};
} // namespace

struct PickerWindowGlass::Impl {
    explicit Impl(UINT msg) : worker(msg) {}
    PopupWindowLens live;
    Compositor* image_compositor = nullptr;
    WindowMaterial image;
    WindowGlassPlate plate;
    WindowGlassLumaGrid static_grid;
    PickerLumaWorker worker;
    PickerWindowGlass::SampledLuma frame_luma{};
    std::wstring wallpaper;
    Mode mode = Mode::Solid;
    uint16_t static_band_mask = 0;
    bool static_has_bands = false;
    bool static_prev_light = false;
    bool static_has_prev = false;
    bool queried_wallpaper = false, system_allowed = false;
    ULONGLONG policy_at = 0, retry_live_at = 0;
    void ReleaseOther(Compositor& c, Mode target) {
        if (mode == Mode::Live && target != Mode::Live) {
            live.Reset(c);
            worker.NotifyWindowChanged(nullptr);
        }
        if (mode == Mode::Static && target != Mode::Static) {
            image.ReleaseIfLoaded();
            plate.Reset();
            static_grid.Reset();
        }
    }
};
PickerWindowGlass::PickerWindowGlass(UINT luma_msg) : luma_msg_(luma_msg) {}
PickerWindowGlass::~PickerWindowGlass() = default;
void PickerWindowGlass::Reset(Compositor& c) {
    if (impl_) {
        impl_->worker.Stop();
        impl_->live.Reset(c);
    }
    impl_.reset();
}
void PickerWindowGlass::LumaNotificationConsumed() noexcept {
    if (impl_) impl_->worker.LumaNotificationConsumed();
}
void PickerWindowGlass::NotifyWindowChanged(HWND hwnd) noexcept {
    if (impl_ && impl_->mode == Mode::Live) impl_->worker.NotifyWindowChanged(hwnd);
}
void PickerWindowGlass::SetInteractiveDrag(bool dragging) noexcept {
    if (impl_) impl_->worker.SetInteractiveDrag(dragging);
}
const PickerWindowGlass::SampledLuma* PickerWindowGlass::FrameLuma() const noexcept {
    return impl_ && impl_->frame_luma.valid ? &impl_->frame_luma : nullptr;
}
PickerWindowGlass::Mode PickerWindowGlass::Draw(Compositor& c, const WindowGlassSettings& s,
        const std::wstring& image, float scale, bool dark, bool high_contrast, bool above_children) {
    if (!s.menus || high_contrast) { Reset(c); return Mode::Solid; }
    if (!impl_) impl_ = std::make_unique<Impl>(luma_msg_);
    auto& p = *impl_;
    p.frame_luma.valid = false;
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
    if (os::TrueWindowsBuild() >= 22000u && LiveGlassEnabled(s)) {
        p.ReleaseOther(c, Mode::Live);
        if (now < p.retry_live_at) return p.mode = Mode::Solid;
        p.worker.UpdateTarget(c.Hwnd(), dark, popup_s);
        // Freeze a single sample for the lens, list and chrome until the next draw.
        const bool resolved_dark = p.worker.CopySampled(p.frame_luma) ? p.frame_luma.resolved_light_ink : dark;
        p.mode = p.live.Update(c, popup_s, scale, resolved_dark, shell_radius_dip * scale, above_children)
            ? Mode::Live : Mode::Solid;
        if (p.mode == Mode::Solid) {
            p.frame_luma.valid = false;
            p.live.Reset(c);
            p.worker.NotifyWindowChanged(nullptr);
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
        auto& st = p.frame_luma;
        p.static_grid.ExportGrid32Pbgra(st.grid32);
        p.static_grid.ExportGrid16Pbgra(st.grid16);
        st.sampled_rect = st.window_rect = ClientScreenRect(c.Hwnd());
        st.generation = p.static_grid.Generation();
        st.resolved_light_ink = ResolveMajorityPolarityFrom16x16(
            st.grid16, p.static_prev_light, p.static_has_prev, dark, popup_s,
            p.static_band_mask, p.static_has_bands);
        p.static_prev_light = st.resolved_light_ink;
        p.static_has_prev = true;
        st.valid = true;
    }
    return p.mode;
}
void PickerWindowGlass::ConfigureMenu(FluentMenu& menu, Compositor& c, const WindowGlassSettings& settings, bool dark) const {
    const auto mode = impl_ ? impl_->mode : Mode::Solid;
    const auto* luma = FrameLuma();
    const bool eff_dark = luma ? luma->resolved_light_ink : dark;
    menu.SetMaterialTracking({});
    menu.SetNativeAcrylic(false);
    menu.SetSolidBackdrop(mode == Mode::Solid);
    if (mode == Mode::Live) BindNativeMenuGlass(menu, settings, eff_dark);
    else if (mode == Mode::Static) local_menu_glass::ConfigureMaterial(menu, c, true, settings);
}
} // namespace pulse::ui
