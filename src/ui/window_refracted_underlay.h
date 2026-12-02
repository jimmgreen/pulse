#pragma once
#include "window_tile_glass_config.h"

namespace pulse::ui {

// Screen positions and bounds are physical pixels. sharp is the current capture frame,
// not a cached wallpaper or a pre-blurred thumbnail. The caller owns BeginDraw/EndDraw.
class WindowRefractedUnderlay {
    desktop::render::TileLiquidGlassRenderer renderer_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> context_;

public:
    static D2D1_RECT_F Coverage(RECT source_screen, POINT origin, D2D1_RECT_F bounds) noexcept {
        return {std::max(bounds.left, static_cast<float>(source_screen.left-origin.x)),
                std::max(bounds.top, static_cast<float>(source_screen.top-origin.y)),
                std::min(bounds.right, static_cast<float>(source_screen.right-origin.x)),
                std::min(bounds.bottom, static_cast<float>(source_screen.bottom-origin.y))};
    }

    bool DrawPanels(ID2D1DeviceContext* dc, ID2D1Bitmap1* source, RECT screen, POINT origin,
                    D2D1_RECT_F window, const GlassPanelBounds& panels, float scale, bool dark,
                    const WindowGlassSettings& settings) {
        const auto clip = Coverage(screen, origin, window);
        if (!source || clip.left >= clip.right || clip.top >= clip.bottom) return false;
        const auto dest = D2D1::RectF(float(screen.left-origin.x), float(screen.top-origin.y),
                                      float(screen.right-origin.x), float(screen.bottom-origin.y));
        dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        dc->DrawBitmap(source, dest, 1.f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        bool painted = false;
        for (const auto& panel : panels)
            if (panel.right > panel.left && panel.bottom > panel.top)
                painted |= Draw(dc, source, screen, origin, panel, scale, dark, settings);
        dc->PopAxisAlignedClip();
        return painted;
    }

    void Reset() noexcept {
        renderer_.Reset();
        context_.Reset();
    }

    bool Draw(ID2D1DeviceContext* dc, ID2D1Bitmap1* sharp, RECT source_screen,
              POINT client_origin, D2D1_RECT_F bounds, float scale, bool dark,
              const WindowGlassSettings& settings) {
        if (!dc || !sharp || !(scale > 0) || bounds.right <= bounds.left ||
            bounds.bottom <= bounds.top || source_screen.right <= source_screen.left ||
            source_screen.bottom <= source_screen.top) return false;
        if (context_.Get() != dc) {
            Reset();
            context_ = dc;
        }
        Microsoft::WRL::ComPtr<ID2D1Factory> base;
        Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
        dc->GetFactory(&base);
        if (FAILED(base.As(&factory))) return false;

        const auto config = WindowTileGlassConfig(settings, scale, dark);
        float lx = -1.f, ly = -1.f;
        const float width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        if (settings.angle != -45) {
            const float radians = static_cast<float>(settings.angle - 90) * 0.01745329252f;
            const float radius = 0.48f * std::min(width, height);
            lx = .5f + radius * std::cos(radians) / width;
            ly = .5f + radius * std::sin(radians) / height;
        }
        POINT pointer{};
        if (settings.pointer && GetCursorPos(&pointer)) {
            const float x = static_cast<float>(pointer.x - client_origin.x) - bounds.left;
            const float y = static_cast<float>(pointer.y - client_origin.y) - bounds.top;
            if (x >= 0 && x < width && y >= 0 && y < height) { lx = x / width; ly = y / height; }
        }
        const auto pixels = sharp->GetPixelSize();
        const auto clip=Coverage(source_screen,client_origin,bounds);
        if (clip.left>=clip.right || clip.top>=clip.bottom ||
            pixels.width!=static_cast<UINT>(source_screen.right-source_screen.left) ||
            pixels.height!=static_cast<UINT>(source_screen.bottom-source_screen.top)) return false;
        // Keep the optical shape and source transform anchored to the whole window;
        // clipping the output, not resizing the tile, preserves 1:1 source pixels.
        dc->PushAxisAlignedClip(clip,D2D1_ANTIALIAS_MODE_ALIASED);
        renderer_.BeginFrame();
        const bool ok = renderer_.DrawTile(factory.Get(), dc, sharp, pixels.width, pixels.height,
            static_cast<UINT>(source_screen.right - source_screen.left),
            static_cast<UINT>(source_screen.bottom - source_screen.top),
            static_cast<float>(client_origin.x - source_screen.left),
            static_cast<float>(client_origin.y - source_screen.top), 1.f, bounds, config, 1.f, true, lx, ly);
        renderer_.EndFrame();
        dc->PopAxisAlignedClip();
        return ok;
    }
};

} // namespace pulse::ui
