#pragma once
#include "local_menu_glass_link.h"
#include "main_live_glass.h"
#include "window_glass_surface.h"
#include "../common/os_version.h"
#include "../common/windows_compat.h"
#include <memory>
#include <vector>

namespace pulse::ui {
inline constexpr float WindowShellCornerRadiusDipForBuild(uint32_t windows_build, bool zoomed) noexcept {
    return (zoomed || windows_build < 22000u) ? 0.0f : 8.0f;
}
inline float WindowShellCornerRadiusDip(HWND hwnd) noexcept {
    return WindowShellCornerRadiusDipForBuild(os::TrueWindowsBuild(), hwnd && IsZoomed(hwnd) != FALSE);
}
inline bool LiveGlassEnabled(const WindowGlassSettings& s) noexcept {
    return s.rate != 0 && !MainLiveGlass::IsBatteryStatic(s.battery);
}
inline void BindNativeMenuGlass(FluentMenu& menu, const WindowGlassSettings& settings, bool dark) {
    const WindowGlassSettings popup_settings = FrostedPopupGlassSettings(settings);
    menu.SetGlassSurface(true);
    menu.SetNativeAcrylic(true, [popup_settings, dark](HWND hwnd) -> std::unique_ptr<NativeMenuBackdrop> {
        struct Lens final : NativeMenuBackdrop {
            HWND hwnd; bool dark; WindowGlassSettings settings; WindowLiveGlass optics;
            Lens(HWND w, bool d, const WindowGlassSettings& s) : hwnd(w), dark(d), settings(s) {}
            bool Update(UINT, UINT, float radius) noexcept override {
                auto opts = LiveGlassOptions(settings, static_cast<float>(compat::WindowDpi(hwnd)) / 96.0f);
                opts.corner_radius_px = radius;
                return optics.Apply(hwnd, opts, dark);
            }
            bool PaintForeground(ID2D1DeviceContext*, const D2D1_RECT_F&, float, bool) noexcept override { return true; }
        };
        auto lens = std::make_unique<Lens>(hwnd, dark, popup_settings);
        return lens->Update(0, 0, 0) ? std::move(lens) : nullptr;
    });
}
// Preserves child-plane order: pickers painting native child edits use WUC below the foreground swapchain.
class PopupWindowLens {
    MainLiveGlass foreground_;
    WindowLiveGlass below_;
    bool below_attached_ = false;
public:
    bool Update(Compositor& c, const WindowGlassSettings& settings, float scale, bool dark,
                float radius_px, bool composition_above_children) {
        if (!c.UsesTransparentComposition()) return false;
        if (!composition_above_children) {
            if (below_attached_) { below_.Reset(); below_attached_ = false; }
            return foreground_.Update(c, settings, scale, dark, nullptr, radius_px) && foreground_.Active();
        }
        foreground_.Detach(c);
        auto opts = LiveGlassOptions(settings, scale);
        opts.corner_radius_px = radius_px;
        below_attached_ = below_.Apply(c.Hwnd(), opts, dark);
        return below_attached_ && below_.Active();
    }
    void Reset(Compositor& c) {
        if (below_attached_) { below_.Reset(); below_attached_ = false; }
        foreground_.Detach(c);
    }
};
namespace local_menu_glass {
inline void ConfigureMaterial(FluentMenu& menu, Compositor& source, bool complete, const WindowGlassSettings& settings) {
    const WindowGlassSettings popup_settings = FrostedPopupGlassSettings(settings);
    const HWND window = source.Hwnd();
    struct State {
        FluentMenu& menu;
        Compositor& source;
        uint64_t seen = 0;
        std::vector<std::unique_ptr<MenuFlyoutGlass>> levels;
        static LRESULT CALLBACK Observe(HWND w, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
            const auto res = DefSubclassProc(w, msg, wp, lp);
            DWORD_PTR ref{};
            if (GetWindowSubclass(w, Observe, id, &ref)) {
                auto& st = *reinterpret_cast<State*>(ref);
                if (const uint64_t s = st.source.FrameCopySerial(); s != st.seen) {
                    st.seen = s; st.menu.NotifyMaterialFrame();
                }
            }
            return res;
        }
        static bool ChildOverlaps(HWND parent, const RECT& area) {
            struct Probe { RECT area; bool hit = false; } p{area};
            EnumChildWindows(parent, [](HWND child, LPARAM u) -> BOOL {
                auto& pr = *reinterpret_cast<Probe*>(u);
                RECT rc{}, ov{};
                if (!IsWindowVisible(child) || !GetWindowRect(child, &rc) || !IntersectRect(&ov, &rc, &pr.area)) return TRUE;
                pr.hit = true;
                return FALSE;
            }, reinterpret_cast<LPARAM>(&p));
            return p.hit;
        }
    };
    auto cache = std::make_shared<State>(State{menu, source, 0, {}});
    menu.SetMaterialTracking([&menu, &source, window, complete, popup_settings, cache](bool begin) {
        const auto id = reinterpret_cast<UINT_PTR>(cache.get());
        if (!begin) {
            RemoveWindowSubclass(window, State::Observe, id);
            menu.SetMaterialPainter({});
            cache->levels.clear();
            source.TrackFlyoutFrames(false);
            return;
        }
        source.TrackFlyoutFrames(true);
        SetWindowSubclass(window, State::Observe, id, id);
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        menu.SetMaterialPainter([&menu, &source, window, complete, popup_settings, cache](
            ID2D1DeviceContext* dc, const D2D1_RECT_F& card, POINT popup, float radius, bool dark) {
            POINT origin{};
            if ((!complete && !dialog_glass::HasCompleteFrame(window)) || !ClientToScreen(window, &origin)) return false;
            const RECT area = dialog_glass::FloorCeilRect(card, popup.x, popup.y);
            const HWND popup_window = menu.MaterialWindow();
            const HWND menu_root = menu.MaterialLevel() ? GetWindow(popup_window, GW_OWNER) : nullptr;
            if ((dialog_glass::HasOpticalPixels(window) && !dialog_glass::HasCompleteFrame(window)) ||
                Compositor::FrameSourceUnder(popup_window, area, menu_root) != &source ||
                (GetWindow(window, GW_CHILD) && State::ChildOverlaps(window, area))) return false;
            const auto level = menu.MaterialLevel();
            if (cache->levels.size() <= level) cache->levels.resize(level + 1);
            auto& mat = cache->levels[level];
            if (!mat) mat = std::make_unique<MenuFlyoutGlass>();
            bool light{};
            GlassBackdropZoneMetrics bands[FluentMenu::kPopupInkBands]{};
            if (!mat->Draw(dc, source.GlassSourceDevice(), source.FrameCopy(), source.FrameCopySerial(),
                           origin, popup, card, radius, menu.Scale(), dark, popup_settings, light, 1.0f, bands)) return false;
            FluentMenu::PopupBandInk out_bands[FluentMenu::kPopupInkBands]{};
            for (size_t b = 0; b < FluentMenu::kPopupInkBands; ++b) {
                out_bands[b] = {bands[b].valid, bands[b].light_ink, bands[b].recommended_veil_alpha};
            }
            menu.SetMaterialInk(light);
            menu.SetMaterialInkBands(out_bands);
            if (mat->NeedsSettle()) menu.RequestMaterialRefresh();
            return true;
        });
    });
}
} // namespace local_menu_glass
} // namespace pulse::ui
