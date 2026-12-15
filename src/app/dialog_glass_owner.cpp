#include "app_internal.h"
#include "../ui/ui_renderer.h"
#include "../ui/window_material.h"
#include "theme_packs.h"
#include "../ui/dialog_glass_link.h"
#include <dwmapi.h>
#ifdef PULSE_WINDOW_GLASS
#include "../ui/popup_glass_bridge.h"
#include "../ui/standalone_popup_surface.h"
#include "../ui/window_glass_backdrop.h"
#endif

namespace pulse {
#ifdef PULSE_WINDOW_GLASS
namespace {
struct LivePopupAttachment {
    ui::MainLiveGlass live;
    ui::Compositor* attached = nullptr;
    ~LivePopupAttachment() { Detach(); }
    void Detach() { if (attached) { live.Detach(*attached); attached = nullptr; } }
    bool Update(ui::Compositor& dst, const ui::WindowGlassSettings& s, const D2D1_RECT_F& area,
                float scale, bool dark, float radius, bool& light) {
        attached = &dst; light = dark;
        if (const HWND hwnd = dst.Hwnd(); hwnd && dst.UsesTransparentComposition()) {
            const DWORD none = 1 /* DWMSBT_NONE */;
            DwmSetWindowAttribute(hwnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &none, sizeof(none));
            const MARGINS zero{};
            DwmExtendFrameIntoClientArea(hwnd, &zero);
        }
        return live.Update(dst, s, scale, dark, &area, radius) && live.Active();
    }
};

inline bool ResolvePopupPolarityFromBands(
        const ui::GlassBackdropZoneMetrics (&bands)[ui::WindowGlassThread::kPopupGridSide],
        bool prev_light, bool has_prev, bool default_dark, uint16_t* out_mask = nullptr) noexcept {
    int light_count = 0, dark_count = 0;
    uint16_t mask = 0;
    for (size_t i = 0; i < ui::WindowGlassThread::kPopupGridSide; ++i) {
        if (!bands[i].valid) continue;
        if (bands[i].light_ink) {
            ++light_count;
            mask |= static_cast<uint16_t>(1u << i);
        } else {
            ++dark_count;
        }
    }
    if (out_mask) *out_mask = mask;
    if (light_count > dark_count) return true;
    if (dark_count > light_count) return false;
    return has_prev ? prev_light : default_dark;
}
ui::dialog_glass::Policy PopupGlassPolicy(const AppState& app, bool cached) {
    using ui::dialog_glass::Policy;
    if (app.safeMode || EffectiveWindowEffect(app.appPrefs) != ui::WindowEffect::LiquidGlass) return Policy::Default;
    bool allowed = false;
    if (cached) {
        static thread_local ULONGLONG at = 0;
        static thread_local bool ok = false;
        if (const auto now = GetTickCount64(); !at || now - at >= 1000) { ok = ui::SystemAllowsPopupAcrylic(); at = now; }
        allowed = ok;
    } else {
        allowed = ui::SystemAllowsPopupAcrylic();
    }
    return (!allowed || app.shot_high_contrast || ui::IsHighContrast() || !EffectiveWindowGlass(app.appPrefs).menus)
        ? Policy::Solid : Policy::Optical;
}
} // namespace
#endif

void RegisterDialogGlassOwner(AppState& s) {
#ifdef PULSE_WINDOW_GLASS
    using namespace ui::dialog_glass;
    ui::local_menu_glass::binder = [](ui::FluentMenu& menu, ui::Compositor& source, HWND anchor, bool complete) {
        menu.SetNativeAcrylic(false);
        const HWND window = source.Hwnd();
        const auto* host = FindHost(window, GetAncestor(anchor ? anchor : window, GA_ROOT));
        const auto* app = host ? static_cast<AppState*>(host->context) : nullptr;
        if (!app || PopupGlassPolicy(*app, false) != Policy::Optical) { menu.SetMaterialTracking({}); return; }
        const auto settings = ui::FrostedPopupGlassSettings(EffectiveWindowGlass(app->appPrefs));
        if (ui::LiveGlassEnabled(settings)) ui::BindNativeMenuGlass(menu, settings, app->darkMode);
        ui::local_menu_glass::ConfigureMaterial(menu, source, complete, settings);
    };
    ui::standalone_popup_factory = [](const ui::WindowGlassSettings& settings) -> std::unique_ptr<Session> {
        struct StandaloneSession final : Session {
            ui::WindowGlassSettings settings;
            LivePopupAttachment live;
            explicit StandaloneSession(const ui::WindowGlassSettings& s)
                : settings(ui::FrostedPopupGlassSettings(s)) {}
            bool Draw(ui::Compositor& dst, const D2D1_RECT_F& area, float scale, bool dark, bool& light) override {
                if (!ui::SystemAllowsPopupAcrylic() || ui::MainLiveGlass::IsBatteryStatic(settings.battery) ||
                    !dst.UsesTransparentComposition()) { live.Detach(); return false; }
                return live.Update(dst, settings, area, scale, dark, radius_px >= 0.0f ? radius_px : 0.0f, light);
            }
        };
        return std::make_unique<StandaloneSession>(settings);
    };
    struct OpticalSession final : Session {
        AppState& state;
        HWND window;
        ui::MenuFlyoutGlass material;
        LivePopupAttachment native;
        bool complete = false;
        bool tracked_flyout = false;
        bool sampled_slot = false;
        uint16_t prev_band_mask = 0;
        bool has_prev_bands = false;
        bool prev_light = false;
        SampledGrid last_grid_{};
        bool CompleteFrame() const override { return complete; }
        bool CopySampledGrid(SampledGrid& out) const override {
            if (!last_grid_.valid) return false;
            out = last_grid_;
            return true;
        }
        OpticalSession(AppState& owner, HWND popup) : state(owner), window(popup) {
            const bool external_live = ui::LiveGlassEnabled(EffectiveWindowGlass(owner.appPrefs)) &&
                owner.renderer.ExternalGlassBackdrop();
            if (!external_live) {
                tracked_flyout = true;
                state.compositor.TrackFlyoutFrames(true);
                state.uiDirty = true;
                InvalidateRect(state.hwnd, nullptr, FALSE);
            }
        }
        ~OpticalSession() override {
            native.Detach();
            if (sampled_slot) {
                state.glassThread.SetPopupSampleRect(2u, RECT{});
                sampled_slot = false;
            }
            if (tracked_flyout) {
                state.compositor.TrackFlyoutFrames(false);
                if (state.renderer.ExternalGlassBackdrop() && !state.compositor.TrackingFlyoutFrames()) {
                    state.compositor.ForceFullFrame();
                    InvalidateRect(state.hwnd, nullptr, FALSE);
                }
                tracked_flyout = false;
            }
        }
        bool Draw(ui::Compositor& dst, const D2D1_RECT_F& area, float scale, bool dark, bool& light) override {
            const auto settings = ui::FrostedPopupGlassSettings(EffectiveWindowGlass(state.appPrefs));
            POINT origin{}, popup{};
            RECT screen = FloorCeilRect(area);
            MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&screen), 2);
            const float r = radius_px >= 0.0f ? radius_px : 8.0f * scale;
            complete = state.renderer.HasFlyoutBackdropPixels() &&
                ui::Compositor::FrameSourceUnder(window, screen) == &state.compositor &&
                ClientToScreen(state.hwnd, &origin) && ClientToScreen(window, &popup) &&
                material.Draw(dst.Dc(), state.compositor.GlassSourceDevice(), state.compositor.FrameCopy(),
                              state.compositor.FrameCopySerial(), origin, popup, area, r, scale, dark, settings, light);
            if (complete) {
                native.Detach();
                if (sampled_slot) {
                    state.glassThread.SetPopupSampleRect(2u, RECT{}, nullptr);
                    sampled_slot = false;
                }
                const auto live_opt = ui::LiveGlassOptions(settings, scale);
                const bool frosted = live_opt.frost_px > 0.0f;
                SampledGrid g{};
                if (material.CopyGrid16(g.pixels)) {
                    g.sampled_rect = screen;
                    g.window_rect = screen;
                    g.generation = state.compositor.FrameCopySerial();
                    g.saturation = frosted ? live_opt.saturation : 1.0f;
                    g.glass_tint = ui::TintGlass(
                        light ? D2D1::ColorF(20 / 255.f, 23 / 255.f, 31 / 255.f)
                              : D2D1::ColorF(251 / 255.f, 253 / 255.f, 1.f),
                        light);
                    g.glass_tint.a = light ? (std::min)(0.46f, live_opt.tint_opacity * 1.45f) : live_opt.tint_opacity;
                    g.frosted = frosted;
                    g.valid = true;
                    last_grid_ = g;
                }
                if (material.NeedsSettle()) InvalidateRect(window, nullptr, FALSE);
                return true;
            }
            if (dst.Hwnd() != window || !ui::LiveGlassEnabled(settings)) {
                native.Detach();
                if (sampled_slot) {
                    state.glassThread.SetPopupSampleRect(2u, RECT{}, nullptr);
                    sampled_slot = false;
                }
                return false;
            }
            if (!state.glassThread.Running() && state.hwnd && ui::SystemAllowsPopupAcrylic()) {
                const int mw = (std::max)(1, state.compositor.Width());
                const int mh = (std::max)(1, state.compositor.Height());
                if (state.glassThread.Start(state.hwnd, mw, mh, state.scale, WM_APP + 0x61e, WM_APP + 0x61f)) {
                    ui::WindowGlassScene init_sc{};
                    init_sc.width = mw;
                    init_sc.height = mh;
                    init_sc.scale = state.scale;
                    init_sc.dark = state.darkMode;
                    init_sc.settings = EffectiveWindowGlass(state.appPrefs);
                    init_sc.settings.Normalize();
                    init_sc.background_image = state.appPrefs.background_image;
                    state.glassThread.PublishScene(init_sc, false, 0);
                    if (!IsWindowVisible(state.hwnd) || IsIconic(state.hwnd)) {
                        state.glassThread.SetPaused(true);
                    }
                }
            }
            // Real-time screen-space 16x16 popup luma adaptation (slot 2) so dialogs & flyouts
            // resolve 2D ink & frosted WUC tint consistently over live video/apps/wallpaper,
            // even when Pulse's own main window is minimized or hidden.
            bool resolved_light = has_prev_bands ? prev_light : dark;
            bool resolved_from_luma = false;
            const auto live_opt = ui::LiveGlassOptions(settings, scale);
            const bool frosted = live_opt.frost_px > 0.0f;
            if (state.glassThread.Running() &&
                screen.right > screen.left && screen.bottom > screen.top) {
                state.glassThread.SetPopupSampleRect(2u, screen, window);
                sampled_slot = true;
                uint32_t pbgra[ui::WindowGlassThread::kPopupGridPixels]{};
                RECT sampled_rc{}, ov{};
                uint64_t gen = 0;
                if (state.glassThread.CopyPopupLumaGrid(2u, pbgra, sampled_rc, gen) &&
                    gen != 0 && IntersectRect(&ov, &sampled_rc, &screen)) {
                    ui::GlassBackdropZoneMetrics bands[ui::WindowGlassThread::kPopupGridSide]{};
                    ui::ComputePopupBandMetrics(
                        pbgra, static_cast<int>(ui::WindowGlassThread::kPopupGridSide),
                        dark, settings, bands, &prev_band_mask, has_prev_bands);
                    resolved_light = ResolvePopupPolarityFromBands(bands, prev_light, has_prev_bands, dark);
                    prev_light = resolved_light;
                    has_prev_bands = true;
                    resolved_from_luma = true;

                    SampledGrid g{};
                    std::memcpy(g.pixels, pbgra, sizeof(g.pixels));
                    g.sampled_rect = sampled_rc;
                    g.window_rect = screen;
                    g.generation = gen;
                    g.saturation = frosted ? live_opt.saturation : 1.0f;
                    g.glass_tint = ui::TintGlass(
                        resolved_light ? D2D1::ColorF(20 / 255.f, 23 / 255.f, 31 / 255.f)
                                       : D2D1::ColorF(251 / 255.f, 253 / 255.f, 1.f),
                        resolved_light);
                    g.glass_tint.a = resolved_light ? (std::min)(0.46f, live_opt.tint_opacity * 1.45f)
                                                    : live_opt.tint_opacity;
                    g.frosted = frosted;
                    g.valid = true;
                    last_grid_ = g;
                }
            }
            if (!resolved_from_luma) {
                // Frame-1 instant seed from MainRenderer's 32x32 luma grid before slot 2 finishes first sample.
                RECT client{};
                if (GetClientRect(state.hwnd, &client) && ClientToScreen(state.hwnd, &origin)) {
                    const RECT win_screen{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom};
                    ui::GlassBackdropZoneMetrics bands[ui::WindowGlassThread::kPopupGridSide]{};
                    if (state.renderer.SampleScreenRectBands(win_screen, screen, dark, settings, bands)) {
                        uint16_t seed_mask = 0;
                        resolved_light = ResolvePopupPolarityFromBands(bands, prev_light, has_prev_bands, dark, &seed_mask);
                        prev_band_mask = seed_mask;
                        prev_light = resolved_light;
                        has_prev_bands = true;
                    }
                }
            }
            if (!native.Update(dst, settings, area, scale, resolved_light, r, light)) {
                if (sampled_slot) {
                    state.glassThread.SetPopupSampleRect(2u, RECT{}, nullptr);
                    sampled_slot = false;
                }
                return false;
            }
            light = resolved_light;
            return true;
        }
    };
    hosts[s.hwnd] = {&s,
        [](void* ctx) { return PopupGlassPolicy(*static_cast<AppState*>(ctx), true); },
        [](void* ctx, HWND popup) -> std::unique_ptr<Session> {
            return std::make_unique<OpticalSession>(*static_cast<AppState*>(ctx), popup);
        },
        [](void* ctx) { return ui::LiveGlassEnabled(EffectiveWindowGlass(static_cast<AppState*>(ctx)->appPrefs)); }};
#else
    (void)s;
#endif
}
} // namespace pulse
