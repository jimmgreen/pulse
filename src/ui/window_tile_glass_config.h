#pragma once
#include "host/render/tile_liquid_glass.h"
#include "window_glass_settings.h"
#include <array>

namespace pulse::ui {

using GlassPanelBounds = std::array<D2D1_RECT_F, 2>;

inline desktop::render::TileGlassConfig WindowTileGlassConfig(const WindowGlassSettings& settings,
                                                            float scale, bool dark) {
    auto s = settings;
    s.Normalize();
    desktop::model::BeautifySettings optics{};
    desktop::model::ApplyGlassPreset(static_cast<uint8_t>(s.preset), optics);
    optics.dark_mode = dark;
    if (s.custom) {
        optics.glass_reference = false;
        optics.glass_preset = 4;
        optics.glass_thickness = static_cast<uint8_t>(s.thickness);
        optics.glass_ior_x100 = static_cast<uint16_t>(std::lround(s.ior * 100));
        optics.glass_dispersion = static_cast<uint8_t>(s.dispersion);
        optics.glass_glare = static_cast<uint8_t>(s.glare);
        optics.glass_frost = static_cast<uint8_t>(s.frost);
    }
    auto config = desktop::render::MakeTileGlassConfig(optics, 8.f);
    config.enable_drop_shadow = false;
    config.sharp_sampling = s.frost == 0 || (!s.custom && s.preset == 5);
    config.corner_radius_dip *= scale;
    config.bezel_min_dip = config.bezel_min_dip * scale;
    config.bezel_max_dip = config.bezel_max_dip * scale;
    config.max_displacement_dip = config.max_displacement_dip * scale;
    // Change only body tint, not global alpha: the refracted frame must
    // replace the underlying pixels even at opacity zero.
    const float opacity = static_cast<float>(s.opacity) / 100.f;
    config.tint.a = opacity * opacity;
    config.white_veil_alpha *= opacity;
    config.dither_noise_alpha *= opacity;

    return config;
}

} // namespace pulse::ui
