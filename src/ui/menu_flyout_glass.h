#pragma once
#include "window_tile_glass_config.h"

namespace pulse::ui {
// A popup-local L1 optical pass. Pixels in the source are coherent owner-client
// pixels, not screen capture or the popup's previous frame.
class MenuFlyoutGlass {
    desktop::render::TileLiquidGlassRenderer optics_;
    WindowGlassFrostCache frost_;
    WindowGlassLumaGrid luma_;
    uint64_t serial_ = 0;
    unsigned settle_frames_ = 0;
public:
    // Harvest the last asynchronous 16x16 sample if the source stops changing.
    // A device failure never creates a permanent timer on a static page.
    bool NeedsSettle() { return frost_.LumaPending(serial_) && settle_frames_++ < 8; }
    bool Draw(ID2D1DeviceContext* dc, ID3D11Device* gpu, ID2D1Bitmap1* source, uint64_t serial,
              POINT owner, POINT popup, const D2D1_RECT_F& card, float radius, float scale,
              bool dark, const WindowGlassSettings& settings, bool& light_ink, float opacity = 1.0f) {
        if (!dc || !source || scale <= 0) return false;
        const auto size = source->GetPixelSize();
        const float dx = static_cast<float>(popup.x - owner.x), dy = static_cast<float>(popup.y - owner.y);
        const auto box = D2D1::RectF(card.left + dx, card.top + dy, card.right + dx, card.bottom + dy);
        // Do not replicate the owner's edge texel over other windows or read outside it.
        if (box.left < 0 || box.top < 0 || box.right > size.width || box.bottom > size.height) return false;
        const auto blurred = frost_.Bake(dc, source, WindowGlassQuarterBlurSigma(settings, scale), false, serial);
        if (!blurred.bitmap) return false;
        const float fx = static_cast<float>(blurred.width) / size.width;
        const float fy = static_cast<float>(blurred.height) / size.height;
        if (serial_ != serial) { serial_ = serial; settle_frames_ = 0; }
        luma_.BeginFrame(GetTickCount64(), settings);
        frost_.SampleLumaGrid(luma_, {box.left*fx,box.top*fy,box.right*fx,box.bottom*fy},
                              true, gpu, nullptr, 0, serial);
        const auto panel = ResolveGlassPanelSpec(MakeL1FloatingGlassPanelPx(card, scale,
            GlassZoneId::FloatingPill, radius / scale), settings);
        const auto metrics = luma_.SampleZone({0,0,1,1}, {1,1}, dark, -1, panel.min_veil_alpha, panel.max_veil_alpha);
        auto config = WindowTileGlassPanelConfig(settings, metrics, panel);
        config.enable_drop_shadow = false;
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory1;
        dc->GetFactory(&factory);
        if (!factory || FAILED(factory.As(&factory1))) return false;
        float old_x, old_y;
        dc->GetDpi(&old_x, &old_y);
        dc->SetDpi(96 * scale, 96 * scale);
        optics_.BeginFrame();
        const bool ok = optics_.DrawTile(factory1.Get(), dc, source, size.width, size.height,
            size.width, size.height, dx, dy, scale, panel.rect_dip, config, opacity, true,
            -1, -1, blurred.bitmap, blurred.width, blurred.height);
        dc->SetDpi(old_x, old_y);
        light_ink = metrics.light_ink;
        return ok;
    }
};
}
