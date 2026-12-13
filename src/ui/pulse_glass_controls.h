#pragma once

#ifdef PULSE_NATIVE_GLASS_UI
#include <d2d1_3.h>
#include "pulse_glass_style.h"
#include <lg/GlassHost.h>

namespace pulse::ui {

// Retained LiquidGlassUI controls, reused by Pulse's immediate-mode painter.
// The containing GlassHost outlives this adapter.
class PulseGlassControls {
public:
    explicit PulseGlassControls(lg::StackPanel& owner);
    ~PulseGlassControls();
    bool Paint(lg::Painter& painter, const lg::Theme& theme, const lg::Material& material,
               GlassWidget kind, lg::Rect bounds, const fluent::ControlState& state,
               lg::Color color, float position, int stops, std::wstring_view label);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace pulse::ui
#endif
