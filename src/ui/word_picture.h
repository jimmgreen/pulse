#pragma once

#include <algorithm>
#include <cmath>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <wrl/client.h>

namespace pulse::ui::word {

struct Picture {
    float left = 0, top = 0, source_w = 1, source_h = 1;
    float cosine = 1, sine = 0;
    bool flip_h = false, flip_v = false, clip = false;
    float placed_w = 0, placed_h = 0;

    Picture(int l, int t, int r, int b, int rotation, int flips) {
        if (l >= 100000 || r >= 100000 || l + r >= 100000) l = r = 0;
        if (t >= 100000 || b >= 100000 || t + b >= 100000) t = b = 0;
        left = l / 100000.f;
        top = t / 100000.f;
        source_w = (100000 - l - r) / 100000.f;
        source_h = (100000 - t - b) / 100000.f;
        clip = (std::max)({l, t, r, b}) > 0;
        flip_h = (flips & 1) != 0;
        flip_v = (flips & 2) != 0;
        constexpr int quarter = 90 * 60000;
        if (rotation % quarter == 0) {
            constexpr float directions[] = {1, 0, -1, 0};
            const auto index = static_cast<unsigned>(rotation / quarter) & 3;
            cosine = directions[index];
            sine = directions[(index + 3) & 3];
        } else {
            const double radians = rotation * (3.14159265358979323846 / (180.0 * 60000));
            cosine = static_cast<float>(std::cos(radians));
            sine = static_cast<float>(std::sin(radians));
        }
    }

    // The shape rotates around its centre. Reserve its full visible bounds,
    // but retain the unrotated dimensions for stretching the selected pixels.
    void Fit(float w, float h, float room_w, float room_h, float& box_w, float& box_h) {
        const float x = std::abs(cosine) * w + std::abs(sine) * h;
        const float y = std::abs(sine) * w + std::abs(cosine) * h;
        const float scale = (std::min)({1.f, room_w / x, room_h / y});
        placed_w = w * scale;
        placed_h = h * scale;
        box_w = x * scale;
        box_h = y * scale;
    }

    float DecodeEdge() const {
        return (std::max)(placed_w / source_w, placed_h / source_h);
    }
};

// ThumbnailCache aspect-fits the supplied rectangle. Draw it in native
// pixel proportions, transforming that rectangle into the Word placement.
class PictureMapping {
public:
    PictureMapping(ID2D1DeviceContext* dc, const D2D1_RECT_F& box, float aspect, const Picture* picture)
        : dc_(dc) {
        dc_->GetTransform(&previous_);
        const float w = box.right - box.left, h = box.bottom - box.top;
        const float native_w = (std::max)({1.f, w, 1.f / aspect});
        const float native_h = native_w * aspect;
        destination = D2D1::RectF(0, 0, native_w, native_h);
        using Matrix = D2D1::Matrix3x2F;
        if (!picture) {
            dc_->SetTransform(Matrix::Scale(w / native_w, h / native_h) *
                              Matrix::Translation(box.left, box.top) * previous_);
            return;
        }
        const auto& p = *picture;
        const float sign_x = p.flip_h ? -1.f : 1.f, sign_y = p.flip_v ? -1.f : 1.f;
        const Matrix rotation(p.cosine * sign_x, p.sine * sign_x, -p.sine * sign_y, p.cosine * sign_y,
                              box.left + w * .5f, box.top + h * .5f);
        const auto placement = rotation * previous_;
        const float x = -p.placed_w * .5f, y = -p.placed_h * .5f;
        if (p.clip) {
            dc_->SetTransform(placement);
            const auto bounds = D2D1::RectF(x, y, -x, -y);
            // An axis-aligned clip on a diagonal rectangle would let the
            // discarded parts bleed through its four corners.
            if (p.sine && p.cosine) {
                Microsoft::WRL::ComPtr<ID2D1Factory> factory;
                Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> mask;
                dc_->GetFactory(factory.GetAddressOf());
                if (factory && SUCCEEDED(factory->CreateRectangleGeometry(bounds, mask.GetAddressOf()))) {
                    dc_->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), mask.Get()), nullptr);
                    layer_ = true;
                } else {
                    // Never show excluded pixels if the crop mask is unavailable.
                    destination = {};
                    return;
                }
            } else {
                dc_->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);
                clip_ = true;
            }
        }
        const float full_w = p.placed_w / p.source_w, full_h = p.placed_h / p.source_h;
        const float offset_x = x - p.left * full_w, offset_y = y - p.top * full_h;
        dc_->SetTransform(Matrix::Scale(full_w / native_w, full_h / native_h) *
                          Matrix::Translation(offset_x, offset_y) * placement);
    }

    PictureMapping(const PictureMapping&) = delete;
    PictureMapping& operator=(const PictureMapping&) = delete;
    ~PictureMapping() {
        if (layer_) dc_->PopLayer();
        if (clip_) dc_->PopAxisAlignedClip();
        dc_->SetTransform(previous_);
    }

    D2D1_RECT_F destination{};

private:
    ID2D1DeviceContext* dc_;
    D2D1::Matrix3x2F previous_;
    bool layer_ = false, clip_ = false;
};

}  // namespace pulse::ui::word
