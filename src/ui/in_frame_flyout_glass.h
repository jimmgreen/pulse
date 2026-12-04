#pragma once
#include "menu_flyout_glass.h"
#include "window_live_glass.h"

namespace pulse::ui {
// A late-painted overlay must refract the already drawn view, not last frame's popup.
// Copy only the footprint plus the blur bezel, to a drawable GPU bitmap.
class InFrameFlyoutGlass {
    MenuFlyoutGlass optics_;
    WindowGlassFrostCache foreground_frost_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> crop_;
    uint64_t serial_ = 0;
public:
    bool Draw(ID2D1DeviceContext* dc, ID3D11Device* gpu, const D2D1_RECT_F& card, float radius,
              float scale, bool dark, const WindowGlassSettings& settings, bool& light, float opacity, WindowGlassOverlay* native = nullptr) {
        Microsoft::WRL::ComPtr<ID2D1Image> target;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        dc->GetTarget(&target);
        if (!target || FAILED(target.As(&bitmap))) return false;
        D2D1_MATRIX_3X2_F transform;
        dc->GetTransform(&transform);
        // The tab/window switchers scale around their centre and the group picker slides.
        // Sample in target pixels so the texture stays fixed behind the moving panel.
        if (transform._12 != 0 || transform._21 != 0 || transform._11 <= 0 ||
            transform._11 != transform._22) return false;
        const auto r = D2D1::RectF(card.left*transform._11 + transform._31, card.top*transform._22 + transform._32,
                                   card.right*transform._11 + transform._31, card.bottom*transform._22 + transform._32);
        const auto size = bitmap->GetPixelSize();
        if (r.left < 0 || r.top < 0 || r.right > size.width || r.bottom > size.height ||
            r.left >= r.right || r.top >= r.bottom) return false;
        const float pad = std::ceil(24 * scale);
        const D2D1_RECT_U box{
            static_cast<UINT>(std::max(0.0f, std::floor(r.left-pad))),
            static_cast<UINT>(std::max(0.0f, std::floor(r.top-pad))),
            static_cast<UINT>(std::min(static_cast<float>(size.width), std::ceil(r.right+pad))),
            static_cast<UINT>(std::min(static_cast<float>(size.height), std::ceil(r.bottom+pad)))};
        const auto needed = D2D1::SizeU(box.right-box.left, box.bottom-box.top);
        const auto cached = crop_ ? crop_->GetPixelSize() : D2D1::SizeU();
        if (!crop_ || cached.width != needed.width || cached.height != needed.height) {
            const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, bitmap->GetPixelFormat());
            if (FAILED(dc->CreateBitmap(needed, nullptr, 0, &props, crop_.ReleaseAndGetAddressOf()))) return false;
        }
        if (FAILED(dc->Flush()) || FAILED(crop_->CopyFromBitmap(nullptr, bitmap.Get(), &box))) return false;
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        if (native) {
            // This texture contains *only* premultiplied UI ink. Preserve its alpha:
            // replacing it with the normal opaque tile would hide the live WUC lens.
            const auto blur = foreground_frost_.Bake(dc, crop_.Get(), WindowGlassQuarterBlurSigma(settings, scale), true, ++serial_);
            Microsoft::WRL::ComPtr<ID2D1BitmapBrush1> brush;
            const auto extend = D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                              D2D1_INTERPOLATION_MODE_LINEAR);
            if (!blur.bitmap || !blur.width || !blur.height ||
                FAILED(dc->CreateBitmapBrush(blur.bitmap, &extend, nullptr, &brush))) {
                dc->SetTransform(transform);
                return false;
            }
            brush->SetTransform(D2D1::Matrix3x2F::Scale(static_cast<float>(needed.width) / blur.width,
                                 static_cast<float>(needed.height) / blur.height) *
                                 D2D1::Matrix3x2F::Translation(static_cast<float>(box.left), static_cast<float>(box.top)));
            const float bevel = radius * transform._11;
            const auto blend = dc->GetPrimitiveBlend();
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            dc->FillRoundedRectangle(D2D1::RoundedRect(r, bevel, bevel), brush.Get());
            dc->SetPrimitiveBlend(blend);
            dc->SetTransform(transform);
            *native = {r.left, r.top, r.right, r.bottom, bevel, opacity};
            return true;
        }
        const bool ok = optics_.Draw(dc, gpu, crop_.Get(), ++serial_,
                            POINT{static_cast<LONG>(box.left), static_cast<LONG>(box.top)}, POINT{},
                            r, radius * transform._11, scale, dark, settings, light, opacity);
        dc->SetTransform(transform);
        return ok;
    }
};
} // namespace pulse::ui
