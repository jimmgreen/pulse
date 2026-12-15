#pragma once
#include <d2d1.h>
#include <functional>

namespace pulse::ui {
struct Theme;
// Draw the backdrop only; on success the surface theme carries its readable ink.
using FlyoutPlatePainter = std::function<bool(const D2D1_RECT_F&, float radius, Theme&, float opacity)>;
}
