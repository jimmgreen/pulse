#pragma once

#include <d2d1_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>

namespace pulse::desktop::render {

// One vector outline and a fixed set of gradients per Dock device. The outline
// stays in local coordinates so the pointer animation never creates new paths.
struct DockIconTile {
    static constexpr float side = 64.f;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> shape;
    std::array<Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush>, 8> faces;
    Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> sheen;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> shade, rim;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> edge;

    bool Paint(ID2D1DeviceContext* dc, const D2D1_RECT_F& r, size_t index) noexcept {
        if (!shape || !faces[index] || !sheen || !shade || !rim || !edge) return false;
        const float w = r.right - r.left;
        const float rim_w = std::max(.8f, w * .014f);
        const float inset = .5f * rim_w + std::max(.35f, w * .004f);
        const float edge_w = std::max(.5f, w * .006f);
        if (w <= 2.f * inset || r.bottom <= r.top + 2.f * inset) return false;

        D2D1_MATRIX_3X2_F saved{};
        dc->GetTransform(&saved);
        const auto place = [&](float border) {
            const float sx = (w - 2.f * border) / side;
            const float sy = (r.bottom - r.top - 2.f * border) / side;
            dc->SetTransform(D2D1::Matrix3x2F(sx, 0, 0, sy, r.left + border, r.top + border) * saved);
            return sx;
        };
        place(0.f);
        dc->FillGeometry(shape.Get(), faces[index].Get());
        dc->FillGeometry(shape.Get(), sheen.Get());
        dc->FillGeometry(shape.Get(), shade.Get());

        // Keep the rim aligned to the original lighting and its thickness in DIPs.
        const float inner = place(inset);
        rim->SetStartPoint({0.f, -inset / inner});
        rim->SetEndPoint({0.f, (w - inset) / inner});
        dc->DrawGeometry(shape.Get(), rim.Get(), rim_w / inner);
        const float outer = place(.5f * edge_w);
        dc->DrawGeometry(shape.Get(), edge.Get(), edge_w / outer);
        dc->SetTransform(saved);
        return true;
    }
};

} // namespace pulse::desktop::render
