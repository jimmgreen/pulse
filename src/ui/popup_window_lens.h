#pragma once
#include "main_live_glass.h"

namespace pulse::ui {
// Preserve the HWND's child-plane order: a picker that normally paints native
// edit glyphs itself uses a DComp foreground above children, with WUC below it.
class PopupWindowLens {
    MainLiveGlass foreground_;
    WindowLiveGlass below_;
    bool below_attached_ = false;
public:
    bool Update(Compositor& c, const WindowGlassSettings& settings, float scale, bool dark,
                float radius_px, bool composition_above_children) {
        if (!c.UsesTransparentComposition()) return false;
        if (!composition_above_children)
            return foreground_.Update(c, settings, scale, dark, nullptr, radius_px) && foreground_.Refracting();
        auto optics = LiveGlassOptions(settings, scale);
        optics.corner_radius_px = radius_px;
        below_attached_ = below_.Apply(c.Hwnd(), optics, dark);
        return below_attached_ && below_.Refracting();
    }
    void Reset(Compositor& c) {
        if (below_attached_) below_.Reset();
        below_attached_ = false;
        foreground_.Detach(c);
    }
};
}
