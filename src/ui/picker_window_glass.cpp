#include "picker_window_glass.h"
#include "popup_window_lens.h"
#include "popup_live_glass.h"
#include "local_menu_glass_material.h"
#include "window_glass_plate.h"
#include "window_material.h"
#include "window_helpers.h"

namespace pulse::ui {
struct PickerWindowGlass::Impl {
    PopupWindowLens live;
    WindowMaterial image;
    WindowGlassPlate plate;
    std::wstring wallpaper;
    Mode mode = Mode::Solid;
    bool queried_wallpaper = false;
    ULONGLONG policy_at = 0, retry_live_at = 0;
    bool system_allowed = false;
};

PickerWindowGlass::PickerWindowGlass() = default;
PickerWindowGlass::~PickerWindowGlass() = default;
void PickerWindowGlass::Reset(Compositor& c) {
    if (impl_) impl_->live.Reset(c);
    impl_.reset();
}

PickerWindowGlass::Mode PickerWindowGlass::Draw(Compositor& c, const WindowGlassSettings& s,
        const std::wstring& image, float scale, bool dark, bool high_contrast, bool above_children) {
    if (!s.menus || high_contrast) { Reset(c); return Mode::Solid; }
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
        impl_->image.SetCompositor(&c);
    }
    auto& p = *impl_;
    const auto now = GetTickCount64();
    if (!p.policy_at || now - p.policy_at >= 1000) {
        p.system_allowed = DialogTransparencyEnabled();
        p.policy_at = now;
    }
    if (!p.system_allowed) {
        if (p.mode == Mode::Live) p.live.Reset(c);
        if (p.mode == Mode::Static) { p.image.ReleaseIfLoaded(); p.plate.Reset(); }
        return p.mode = Mode::Solid;
    }
    if (s.rate != 0 && !MainLiveGlass::IsBatteryStatic(s.battery)) {
        if (p.mode == Mode::Static) { p.image.ReleaseIfLoaded(); p.plate.Reset(); }
        if (now < p.retry_live_at) return p.mode = Mode::Solid;
        p.mode = p.live.Update(c, s, scale, dark, 8*scale, above_children) ? Mode::Live : Mode::Solid;
        if (p.mode == Mode::Solid) {
            p.live.Reset(c);
            p.retry_live_at = now + 3000;
        } else p.retry_live_at = 0;
        return p.mode;
    }
    if (p.mode == Mode::Live) p.live.Reset(c);
    if (image.empty() && !p.queried_wallpaper) {
        wchar_t path[MAX_PATH]{};
        SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
        p.wallpaper = path; p.queried_wallpaper = true;
    }
    const auto& path = image.empty() ? p.wallpaper : image;
    auto* source = path.empty() ? nullptr : p.image.SourceBitmap(path);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
    const auto rect = D2D1::RectF(0,0,static_cast<float>(c.Width()),static_cast<float>(c.Height()));
    p.mode = source && SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&bmp))) &&
        p.plate.DrawLayers(c.Hwnd(), c.Dc(), bmp.Get(), rect, {}, scale, dark, s) ? Mode::Static : Mode::Solid;
    return p.mode;
}

void PickerWindowGlass::ConfigureMenu(FluentMenu& menu, Compositor& c, const WindowGlassSettings& settings, bool dark) const {
    const auto mode = impl_ ? impl_->mode : Mode::Solid;
    menu.SetMaterialTracking({});
    menu.SetNativeAcrylic(false);
    menu.SetSolidBackdrop(mode == Mode::Solid);
    if (mode == Mode::Live) BindNativeMenuGlass(menu, settings, dark);
    else if (mode == Mode::Static) local_menu_glass::ConfigureMaterial(menu,c,true,settings);
}
}
