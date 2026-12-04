#pragma once
#include "window_glass_settings.h"
#include <memory>
#include <string>
namespace pulse::ui {
class Compositor;
class FluentMenu;
class PickerWindowGlass {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    enum class Mode { Solid, Live, Static };
    PickerWindowGlass();
    ~PickerWindowGlass();
    Mode Draw(Compositor&, const WindowGlassSettings&, const std::wstring& image,
              float scale, bool dark, bool high_contrast, bool above_children);
    void ConfigureMenu(FluentMenu&, Compositor&, const WindowGlassSettings&, bool dark) const;
    void Reset(Compositor&);
};
}
