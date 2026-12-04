#pragma once
#include "local_menu_glass_link.h"
#include "menu_flyout_glass.h"

namespace pulse::ui::local_menu_glass {
inline void ConfigureMaterial(FluentMenu& menu, Compositor& source, bool complete, const WindowGlassSettings& settings) {
    const HWND window = source.Hwnd();
    struct LocalSource {
        ui::FluentMenu& menu;
        ui::Compositor& source;
        uint64_t seen = 0;
        std::vector<std::unique_ptr<ui::MenuFlyoutGlass>> levels;
        static LRESULT CALLBACK Observe(HWND w, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
            const auto result = DefSubclassProc(w,msg,wp,lp);
            DWORD_PTR ref{};
            if (GetWindowSubclass(w,Observe,id,&ref)) {
                auto& state = *reinterpret_cast<LocalSource*>(ref);
                const uint64_t serial = state.source.FrameCopySerial();
                if (serial != state.seen) { state.seen = serial; state.menu.NotifyMaterialFrame(); }
            }
            return result;
        }
        struct Coverage { RECT area; bool clear = true; };
        static BOOL CALLBACK NoChildOverlap(HWND child, LPARAM user) {
            auto& check = *reinterpret_cast<Coverage*>(user);
            RECT bounds{}, overlap{};
            if (IsWindowVisible(child) && GetWindowRect(child,&bounds) && IntersectRect(&overlap,&bounds,&check.area)) {
                check.clear = false;
                return FALSE;
            }
            return TRUE;
        }
    };
    menu.SetMaterialTracking([&menu, &source, window, complete, settings,
                              cache=std::make_shared<LocalSource>(LocalSource{menu,source,0,{}})](bool begin) {
        if (!begin) {
            RemoveWindowSubclass(window,LocalSource::Observe,reinterpret_cast<UINT_PTR>(cache.get()));
            menu.SetMaterialPainter({});
            cache->levels.clear();
            source.TrackFlyoutFrames(false);
            return;
        }
        source.TrackFlyoutFrames(true);
        SetWindowSubclass(window,LocalSource::Observe,reinterpret_cast<UINT_PTR>(cache.get()),reinterpret_cast<DWORD_PTR>(cache.get()));
        RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        menu.SetMaterialPainter([&menu,&source,window,complete,settings,cache](
            ID2D1DeviceContext* dc,const D2D1_RECT_F& card,POINT popup,float radius,bool dark) {
            POINT origin{};
            if ((!complete && !ui::dialog_glass::HasCompleteFrame(window)) || !ClientToScreen(window,&origin)) return false;
            RECT area{popup.x+LONG(std::floor(card.left)),popup.y+LONG(std::floor(card.top)),
                      popup.x+LONG(std::ceil(card.right)),popup.y+LONG(std::ceil(card.bottom))};
            if (ui::dialog_glass::HasOpticalPixels(window) && !ui::dialog_glass::HasCompleteFrame(window)) return false;
            if (ui::Compositor::FrameSourceUnder(menu.MaterialWindow(), area) != &source) return false;
            if (GetWindow(window,GW_CHILD)) {
                LocalSource::Coverage check{area};
                EnumChildWindows(window,LocalSource::NoChildOverlap,reinterpret_cast<LPARAM>(&check));
                if (!check.clear) return false;
            }
            const auto level = menu.MaterialLevel();
            if (cache->levels.size() <= level) cache->levels.resize(level+1);
            auto& material = cache->levels[level];
            if (!material) material = std::make_unique<ui::MenuFlyoutGlass>();
            bool light{};
            if (!material->Draw(dc,source.GlassSourceDevice(),source.FrameCopy(),source.FrameCopySerial(),
                    origin,popup,card,radius,menu.Scale(),dark,settings,light)) return false;
            menu.SetMaterialInk(light);
            if (material->NeedsSettle()) menu.RequestMaterialRefresh();
            return true;
        });
    });
}
}
