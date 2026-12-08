#pragma once
#include "window_glass_surface.h"
#include "window_live_glass.h"

namespace pulse::ui {
// Copies only the overlay footprint plus blur bezel into a reusable GPU bitmap
// so late-painted panels refract the already-drawn view without feedback.
class InFrameFlyoutGlass {
    template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    MenuFlyoutGlass optics_;
    WindowGlassFrostCache foreground_frost_;
    ComPtr<ID2D1Bitmap1> crop_;
    uint64_t serial_ = 0;
public:
    bool Draw(ID2D1DeviceContext* dc, ID3D11Device* gpu, const D2D1_RECT_F& card, float radius,
              float scale, bool dark, const WindowGlassSettings& settings, bool& light,
              float opacity, WindowGlassOverlay* native = nullptr) {
        ComPtr<ID2D1Image> target;
        ComPtr<ID2D1Bitmap1> bmp;
        dc->GetTarget(&target);
        D2D1_MATRIX_3X2_F xf{};
        dc->GetTransform(&xf);
        if (!target || FAILED(target.As(&bmp)) || xf._12 != 0 || xf._21 != 0 || xf._11 <= 0 || xf._11 != xf._22)
            return false;
        const auto r = D2D1::RectF(card.left * xf._11 + xf._31, card.top * xf._22 + xf._32,
                                   card.right * xf._11 + xf._31, card.bottom * xf._22 + xf._32);
        const auto sz = bmp->GetPixelSize();
        if (r.left < 0 || r.top < 0 || r.right > sz.width || r.bottom > sz.height ||
            r.left >= r.right || r.top >= r.bottom) return false;
        const float pad = std::ceil(24.0f * scale);
        const D2D1_RECT_U box{
            static_cast<UINT>((std::max)(0.0f, std::floor(r.left - pad))),
            static_cast<UINT>((std::max)(0.0f, std::floor(r.top - pad))),
            static_cast<UINT>((std::min)(static_cast<float>(sz.width), std::ceil(r.right + pad))),
            static_cast<UINT>((std::min)(static_cast<float>(sz.height), std::ceil(r.bottom + pad)))};
        const auto needed = D2D1::SizeU(box.right - box.left, box.bottom - box.top);
        const auto cached = crop_ ? crop_->GetPixelSize() : D2D1::SizeU();
        if (!crop_ || cached.width != needed.width || cached.height != needed.height) {
            const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, bmp->GetPixelFormat());
            if (FAILED(dc->CreateBitmap(needed, nullptr, 0, &props, crop_.ReleaseAndGetAddressOf()))) return false;
        }
        if (FAILED(dc->Flush()) || FAILED(crop_->CopyFromBitmap(nullptr, bmp.Get(), &box))) return false;
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        bool ok = false;
        const float bevel = radius * xf._11;
        if (native) {
            const auto blur = foreground_frost_.Bake(dc, crop_.Get(), WindowGlassQuarterBlurSigma(settings, scale), true, ++serial_);
            const auto ext = D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR);
            ComPtr<ID2D1BitmapBrush1> brush;
            if (blur.bitmap && blur.width && blur.height && SUCCEEDED(dc->CreateBitmapBrush(blur.bitmap, &ext, nullptr, &brush))) {
                brush->SetTransform(
                    D2D1::Matrix3x2F::Scale(static_cast<float>(needed.width) / blur.width, static_cast<float>(needed.height) / blur.height) *
                    D2D1::Matrix3x2F::Translation(static_cast<float>(box.left), static_cast<float>(box.top)));
                const auto blend = dc->GetPrimitiveBlend();
                dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, bevel, bevel), brush.Get());
                dc->SetPrimitiveBlend(blend);
                *native = {r.left, r.top, r.right, r.bottom, bevel, opacity};
                ok = true;
            }
        } else {
            ok = optics_.Draw(dc, gpu, crop_.Get(), ++serial_,
                              POINT{static_cast<LONG>(box.left), static_cast<LONG>(box.top)}, POINT{},
                              r, bevel, scale, dark, settings, light, opacity);
        }
        dc->SetTransform(xf);
        return ok;
    }
};
} // namespace pulse::ui
