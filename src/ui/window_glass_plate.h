#pragma once

#include "window_tile_glass_config.h"

namespace pulse::ui {

// Only the material is cached: foreground text and input always draw at native resolution.
// A moving window draws directly; bake on the second stationary paint, not on every move.
class WindowGlassPlate {
    using Renderer = desktop::render::TileLiquidGlassRenderer;
    struct Key {
        ID2D1Bitmap1* bitmap;
        LONG x, y, w, h;
        UINT width, height;
        std::array<float,8> panels;
        float scale;
        bool dark;
        WindowGlassSettings settings;
        bool operator==(const Key&) const = default;
    };
    Renderer live_, bake_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> cache_dc_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> cached_, source_;
    Key last_{};
    bool valid_ = false;

public:
    bool Draw(HWND hwnd, ID2D1DeviceContext* dc, ID2D1Bitmap1* source,
              const D2D1_RECT_F& rect, const GlassPanelBounds& panels, float scale, bool dark, const WindowGlassSettings& settings) {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        POINT origin{};
        if (!ClientToScreen(hwnd, &origin) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
        const auto& m = monitor.rcMonitor;
        const auto size = source->GetPixelSize();
        if (!size.width || !size.height || rect.left != 0 || rect.top != 0 ||
            rect.right <= 0 || rect.bottom <= 0) return false;
        const float cover = std::max(static_cast<float>(m.right - m.left) / size.width,
                                     static_cast<float>(m.bottom - m.top) / size.height);
        const LONG w = std::max(1L, std::lround(size.width * cover));
        const LONG h = std::max(1L, std::lround(size.height * cover));
        const Key key{source, origin.x - m.left + (w - (m.right - m.left)) / 2,
            origin.y - m.top + (h - (m.bottom - m.top)) / 2, w, h,
            static_cast<UINT>(std::ceil(rect.right)), static_cast<UINT>(std::ceil(rect.bottom)),
            {panels[0].left, panels[0].top, panels[0].right, panels[0].bottom,
             panels[1].left, panels[1].top, panels[1].right, panels[1].bottom}, scale, dark, settings};
        const bool stationary = key == last_;
        if (!stationary) {
            valid_ = false;
            last_ = key;
            source_ = source;
        }
        const auto paint = [&](Renderer& renderer, ID2D1DeviceContext* target) {
            Microsoft::WRL::ComPtr<ID2D1Factory> base;
            Microsoft::WRL::ComPtr<ID2D1Factory1> factory;
            target->GetFactory(base.GetAddressOf());
            if (FAILED(base.As(&factory))) return false;
            const auto config = WindowTileGlassConfig(settings, scale, dark);
            renderer.BeginFrame();
            const auto dest = D2D1::RectF(float(-key.x),float(-key.y),float(w-key.x),float(h-key.y));
            target->DrawBitmap(source,dest);
            bool ok = true;
            for (const auto& panel : panels) if (panel.right > panel.left && panel.bottom > panel.top)
                ok &= renderer.DrawTile(factory.Get(), target, source, size.width, size.height,
                w, h, static_cast<float>(key.x), static_cast<float>(key.y), 1.0f, panel, config);
            renderer.EndFrame();
            return ok;
        };
        if (!stationary || static_cast<uint64_t>(key.width) * key.height > 4096ULL * 2160)
            return paint(live_, dc);
        if (!valid_) {
            if (!cache_dc_) {
                Microsoft::WRL::ComPtr<ID2D1Device> device;
                dc->GetDevice(device.GetAddressOf());
                if (FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &cache_dc_)))
                    return paint(live_, dc);
            }
            if (!cached_ || cached_->GetPixelSize().width != key.width ||
                cached_->GetPixelSize().height != key.height) {
                cached_.Reset();
                const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (FAILED(cache_dc_->CreateBitmap(D2D1::SizeU(key.width, key.height), nullptr, 0,
                    props, &cached_))) return paint(live_, dc);
            }
            cache_dc_->SetTarget(cached_.Get());
            cache_dc_->BeginDraw();
            cache_dc_->Clear(D2D1::ColorF(0, 0.0f));
            const bool painted = paint(bake_, cache_dc_.Get());
            const HRESULT hr = cache_dc_->EndDraw();
            cache_dc_->SetTarget(nullptr);
            valid_ = painted && SUCCEEDED(hr);
            if (!valid_) return paint(live_, dc);
        }
        dc->DrawBitmap(cached_.Get(), rect);
        return true;
    }
};

} // namespace pulse::ui
