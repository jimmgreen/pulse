#pragma once

#include "command_icons.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdint>

namespace pulse::ui::settings_scene_art {

struct Paint {
    uint32_t rgb, end;
    float opacity;
    constexpr Paint(uint32_t color = 0, uint32_t gradient_end = 0, float alpha = 1.0f)
        : rgb(color), end(gradient_end), opacity(alpha) {}
};

struct Layer {
    int scene;
    const char* path;
    Paint fill;
    Paint line{};
    float width = 1.0f;
    float angle = 0.0f;
    D2D1_POINT_2F pivot{};
};

// settings_discovery_mockup.html uses a 72 x 64 canvas. Quadratic segments
// are written here as cubic curves for the shared command icon parser.
inline constexpr Layer kLayers[] = {
    // Browse files
    {0, "M8 18c0-3 2-5 5-5h14l6 6h24c4 0 6 2 6 6v24c0 4-2 6-6 6H14c-4 0-6-2-6-6Z",
        {0xffac31, 0xee7f20}},
    {0, "M22 10h26a5 5 0 0 1 5 5v25a5 5 0 0 1-5 5H22a5 5 0 0 1-5-5V15a5 5 0 0 1 5-5Z",
        0xffe8a0, {}, 1, -9, {35, 28}},
    {0, "M22 14h29a4 4 0 0 1 4 4v24a4 4 0 0 1-4 4H22a4 4 0 0 1-4-4V18a4 4 0 0 1 4-4Z",
        0xffffff, {}, 1, -5, {36, 30}},
    {0, "M23 20l21-2", {}, 0xf1dbb5, 2.3f},
    {0, "M9 27.5a4 4 0 0 1 4-4h47c3.333 0 4.833 1.667 4.5 5l-3 22c-.4 3.333-2.4 5-6 5"
        "H16c-3.333 0-5.167-1.667-5.5-5Z", {0xffdf78, 0xffab32}, 0xfff4bd},
    {0, "M13 25h46", {}, 0xfff9dc, 1.2f},
    {0, "M44 46a11 11 0 1 1 22 0a11 11 0 1 1-22 0Z",
        {0x79c7ff, 0x3375ec}, {0xffffff, 0, .85f}, 1.6f},
    {0, "M50 46l3.2 3.1 6.5-6.9", {}, 0xffffff, 2.7f},

    // Manage tabs
    {1, "M15 10h32a6 6 0 0 1 6 6v22a6 6 0 0 1-6 6H15a6 6 0 0 1-6-6V16a6 6 0 0 1 6-6Z",
        {0x6e9bf9, 0x3344ce}, {0xffffff, 0, .85f}, 1, -8, {34, 28}},
    {1, "M14 16h12", {}, 0xc1e0ff, 2.5f, -8, {34, 28}},
    {1, "M23 16h34a6 6 0 0 1 6 6v24a6 6 0 0 1-6 6H23a6 6 0 0 1-6-6V22a6 6 0 0 1 6-6Z",
        0xc0daff, 0xffffff, 1.3f},
    {1, "M19 22h36a6 6 0 0 1 6 6v22a6 6 0 0 1-6 6H19a6 6 0 0 1-6-6V28a6 6 0 0 1 6-6Z",
        {0x8edbff, 0x387af1}, 0xffffff, 1.2f},
    {1, "M17 34v-5c0-2 1-3 3-3h10c2 0 3 1 3 3v2h21a3 3 0 0 1 3 3v15a3 3 0 0 1-3 3"
        "H20a3 3 0 0 1-3-3Z", 0xf3faff},
    {1, "M39 28h9", {}, 0xcdf3ff, 2.6f},
    {1, "M21.8 35h6.4a1.8 1.8 0 0 1 1.8 1.8v10.4a1.8 1.8 0 0 1-1.8 1.8h-6.4"
        "a1.8 1.8 0 0 1-1.8-1.8V36.8a1.8 1.8 0 0 1 1.8-1.8Z", 0xbfd6ff},
    {1, "M35 37h16M35 42h12", {}, 0x86b3fa, 2.3f},

    // Find files
    {2, "M16.5 12h26a5.5 5.5 0 0 1 5.5 5.5v32a5.5 5.5 0 0 1-5.5 5.5h-26"
        "a5.5 5.5 0 0 1-5.5-5.5v-32a5.5 5.5 0 0 1 5.5-5.5Z",
        {0xc7b3ff, 0x8358f2}, 0xeee7ff, 1, -9, {30, 30}},
    {2, "M20 10h26a5 5 0 0 1 5 5v32a5 5 0 0 1-5 5H20a5 5 0 0 1-5-5V15a5 5 0 0 1 5-5Z",
        0xffffff, 0xd5c5ff, 1.6f, -9, {30, 30}},
    {2, "M22 19h18M22 26h15M22 33h8M22 40h13", {}, 0xc2a6ff, 3, -9, {30, 30}},
    {2, "M51 42l12 12", {}, 0x6842d1, 8},
    {2, "M53 42l10 10", {}, 0xab91ff, 3},
    {2, "M26 32a15 15 0 1 1 30 0a15 15 0 1 1-30 0Z",
        {0xeceaff, 0, .8f}, {0xb385fb, 0x5b3ed5}, 5.5f},
    {2, "M33 31c.667-4 3-6.333 7-7", {}, 0xffffff, 3.7f},

    // Open and save
    {3, "M14 39L20 22c.667-2 2.333-3 5-3h24c2.667 0 4.333 1 5 3l6 17v12H14Z",
        {0x55d5bf, 0x158884}},
    {3, "M22 40V12a4 4 0 0 1 4-4h20l9 10v22Z", 0xffffff, 0xa0e4dd, 1.2f, 7, {39, 28}},
    {3, "M45 8v7c0 2.667 1.333 4 4 4h6Z", 0xb3eeea, {}, 1, 7, {39, 28}},
    {3, "M36 16v15m-6-6 6 6 6-6", {}, 0x18ad9e, 3.7f, 7, {39, 28}},
    {3, "M10 36h16l4 6h13l4-6h16v14c0 4-2 6-6 6H16c-4 0-6-2-6-6Z",
        {0x6fe5cc, 0x12aa9a}, 0xbafdf2, 1.5f},
    {3, "M49 49h7", {}, 0xcefff3, 3},

    // Remaining scenes use 24-unit white glyphs inside a coloured tile.
    {4, "M4 4h16a1.5 1.5 0 0 1 1.5 1.5v10A1.5 1.5 0 0 1 20 17H4a1.5 1.5 0 0 1-1.5-1.5"
        "v-10A1.5 1.5 0 0 1 4 4ZM8 21h8M12 17v4", {}, 0xffffff, 1.7f},
    {5, "M12 2.5C8 5 5.5 5 4 5.2v6.3c0 5.4 5 9.1 8 10 3-.9 8-4.6 8-10V5.2C18.5 5 16 5 12 2.5Z"
        "m-3.5 9 2.5 2.6 4.8-5", {}, 0xffffff, 1.7f},
    {6, "M4 14V6a2 2 0 0 1 2-2h12a2 2 0 0 1 2 2v8M3 18h6l1.5 2h3L15 18h6M9 10l3 3 3-3M12 7v6",
        {}, 0xffffff, 1.7f},
    {7, "M5 3.5h14a2 2 0 0 1 2 2v13a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-13a2 2 0 0 1 2-2ZM3 9h18M9 9v11",
        {}, 0xffffff, 1.7f},
    {8, "M5 4h14a2 2 0 0 1 2 2v12a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V6a2 2 0 0 1 2-2Zm5 4.5 5 3.5-5 3.5Z",
        {}, 0xffffff, 1.7f},
    {9, "M12 2l9 5v10l-9 5-9-5V7ZM3 7l9 5 9-5M12 12v10M7.5 4.5l9 5", {}, 0xffffff, 1.7f},
};

inline constexpr uint32_t kTones[] = {
    0xffab32, 0x387af1, 0x8358f2, 0x12aa9a, 0x5386e6,
    0x419685, 0x9671da, 0x6c86bd, 0x4284ae, 0xde8750
};

struct CachedLayer {
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geometry;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradient;

    // At most one paint per layer is a gradient. Its coordinates are relative
    // to the unrotated path bounds, just like the SVG objectBoundingBox.
    ID2D1Brush* Brush(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* solid, Paint paint) {
        if (paint.end && !gradient) {
            D2D1_RECT_F box{};
            const D2D1_GRADIENT_STOP stops[] = {
                {0, D2D1::ColorF(paint.rgb)}, {1, D2D1::ColorF(paint.end)}
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> colors;
            const auto props = D2D1::LinearGradientBrushProperties({0, 0}, {.45f, 1});
            if (SUCCEEDED(geometry->GetBounds(nullptr, &box)) &&
                SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, colors.GetAddressOf())) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(props, colors.Get(), gradient.GetAddressOf()))) {
                gradient->SetTransform(D2D1::Matrix3x2F::Scale(box.right - box.left, box.bottom - box.top) *
                                       D2D1::Matrix3x2F::Translation(box.left, box.top));
            }
        }
        if (paint.end && gradient) {
            gradient->SetOpacity(solid->GetOpacity() * paint.opacity);
            return gradient.Get();
        }
        solid->SetColor(D2D1::ColorF(paint.rgb, paint.opacity));
        return solid;
    }
};

struct Cache {
    Microsoft::WRL::ComPtr<ID2D1Device> device;
    Microsoft::WRL::ComPtr<ID2D1Factory> factory;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> round;
    std::array<CachedLayer, std::size(kLayers)> layers;

    bool Bind(ID2D1DeviceContext* dc) {
        Microsoft::WRL::ComPtr<ID2D1Device> current;
        dc->GetDevice(current.GetAddressOf());
        if (!current) return false;
        if (device.Get() != current.Get()) {
            *this = Cache{};
            device = current;
            dc->GetFactory(factory.GetAddressOf());
        }
        if (!factory) return false;
        if (!round) {
            const auto props = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                           D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
            factory->CreateStrokeStyle(props, nullptr, 0, round.GetAddressOf());
        }
        return true;
    }
};

} // namespace pulse::ui::settings_scene_art

namespace pulse::ui {

inline void DrawSettingsSceneArt(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush,
                                 const D2D1_RECT_F& bounds, int index) {
    namespace art = settings_scene_art;
    using Matrix = D2D1::Matrix3x2F;
    if (!dc || !brush || index < 0 || index >= static_cast<int>(std::size(art::kTones))) return;
    const float scale = (std::min)((bounds.right - bounds.left) / 72, (bounds.bottom - bounds.top) / 64);
    static thread_local art::Cache cache;
    if (scale <= 0 || !cache.Bind(dc)) return;

    D2D1_MATRIX_3X2_F saved;
    dc->GetTransform(&saved);
    const auto color = brush->GetColor();
    auto canvas = Matrix::Scale(scale, scale) *
        Matrix::Translation((bounds.left + bounds.right) * .5f - 36 * scale,
                            (bounds.top + bounds.bottom) * .5f - 32 * scale) * saved;
    dc->SetTransform(canvas);

    // Feather the contact shadow in place, without intermediate effects or bitmaps.
    constexpr D2D1_RECT_F bases[] = {{10, 23, 63, 56}, {13, 22, 61, 56}, {13, 19, 53, 55}, {10, 36, 63, 56}};
    const bool tile = index >= 4;
    const auto base = tile ? D2D1::RectF(11, 9, 58, 56) : bases[index];
    const float radius = tile ? 15.0f : 6.0f;
    const auto tone = art::kTones[index];
    brush->SetColor(D2D1::ColorF(tone, .045f));
    for (float pad : {4.0f, 2.0f, 0.0f, -2.0f}) {
        const auto rect = D2D1::RectF(base.left - pad, base.top + 3 - pad, base.right + pad, base.bottom + 3 + pad);
        dc->FillRoundedRectangle(D2D1::RoundedRect(rect, radius + pad, radius + pad), brush);
    }
    if (tile) {
        brush->SetColor(D2D1::ColorF(tone, .87f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(base, radius, radius), brush);
        canvas = Matrix::Scale(1.15f, 1.15f) * Matrix::Translation(21, 19) * canvas;
    }

    for (size_t i = 0; i < std::size(art::kLayers); ++i) {
        const auto& layer = art::kLayers[i];
        if (layer.scene != index) continue;
        auto& cached = cache.layers[i];
        if (!cached.geometry) {
            const command_icons::DesignPart part{layer.path, command_icons::kFill};
            cached.geometry.Attach(command_icons::BuildDesignLayer(cache.factory.Get(), &part, 1,
                                                                    command_icons::kInkFill));
            if (!cached.geometry) continue;
        }
        dc->SetTransform(layer.angle ? Matrix::Rotation(layer.angle, layer.pivot) * canvas : canvas);
        if (layer.fill.rgb)
            dc->FillGeometry(cached.geometry.Get(), cached.Brush(dc, brush, layer.fill));
        if (layer.line.rgb)
            dc->DrawGeometry(cached.geometry.Get(), cached.Brush(dc, brush, layer.line), layer.width, cache.round.Get());
    }
    brush->SetColor(color);
    dc->SetTransform(saved);
}

} // namespace pulse::ui
