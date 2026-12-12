#pragma once

#include "../../../../src/ui/fluent_components.h"
#include "../../../../src/ui/high_contrast_state.h"
#include <algorithm>

namespace pulse::desktop::overlays {

// Desktop overlays draw in DIPs, sometimes on a translated composite target.
// Reuse their own painter, never the main window's backdrop or device.
inline ui::PulseGlassStyle& BeginDesktopControls(ui::fluent::Painter& painter,
                                                 ID2D1DeviceContext* dc, bool light_ink) {
    auto& glass = painter.Glass();
#ifdef PULSE_NATIVE_GLASS_UI
    glass.BeginControls(dc, light_ink, 1.0f, ui::IsHighContrast());
#else
    (void)dc;
    (void)light_ink;
#endif
    return glass;
}

inline bool DesktopRow(ui::PulseGlassStyle& glass, D2D1_RECT_F bounds, bool hot, bool selected = false) {
    return (hot || selected) && glass.Draw(selected ? ui::GlassPart::File : ui::GlassPart::Hover,
                                           bounds, hot);
}

inline bool DesktopMeter(ui::PulseGlassStyle& glass, D2D1_RECT_F bounds, uint32_t color, float value) {
    const auto fill = D2D1::ColorF(color & 0xffffffu, static_cast<float>(color >> 24) / 255.0f);
    return glass.Widget(ui::GlassWidget::Progress, bounds, {}, fill, std::clamp(value, 0.0f, 1.0f));
}

} // namespace pulse::desktop::overlays
