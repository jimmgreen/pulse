#pragma once

#ifdef PULSE_NATIVE_GLASS_UI
#include <cstdint>
#include <memory>

struct ID2D1DeviceContext;

namespace pulse::ui {

// One live LiquidGlassUI tree per popup. Coordinates inside the tree are DIPs.
class PulseGlassColorPicker {
public:
    static constexpr float kWidth = 280, kHeight = 376;
    enum class Decision { Continue, Accept, Cancel };

    PulseGlassColorPicker(uint32_t argb, bool dark, bool animated);
    ~PulseGlassColorPicker();
    bool Paint(ID2D1DeviceContext* dc, float inset, float scale, float radius);
    void Down(float x, float y);
    void Move(float x, float y);
    void Up(float x, float y);
    void Leave();
    Decision Key(uint32_t vk);
    bool Character(wchar_t ch);
    bool Tick(float seconds);
    uint32_t Value() const;
    uint32_t Commit();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::ui
#endif
