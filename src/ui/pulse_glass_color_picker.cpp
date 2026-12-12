#include "pulse_glass_color_picker.h"

#ifdef PULSE_NATIVE_GLASS_UI
#include <d2d1_3.h>
#include <wrl/client.h>
#include <lg/ColorPicker.h>
#include <lg/GlassHost.h>
#include <lg/Shader.h>
#include <algorithm>
#include <cmath>

namespace pulse::ui {
namespace {
constexpr lg::Rect kFrame{0, 0, PulseGlassColorPicker::kWidth, PulseGlassColorPicker::kHeight};

struct Picker final : lg::ColorPicker {
    using lg::ColorPicker::OnChar;
    using lg::ColorPicker::OnKey;
    using lg::ColorPicker::TickMotion;
    void Place() { Arrange({(kFrame.w - 36) * 0.5f, 9, 36, 36}); }
    void SetFocused(bool value) {
        if (focused_ == value) return;
        focused_ = value;
        OnFocusChanged(value);
    }
};

struct PickerScene final : lg::GlassHost {
    using lg::GlassHost::OnMouseDown;
    using lg::GlassHost::OnMouseLeave;
    using lg::GlassHost::OnMouseMove;
    using lg::GlassHost::OnMouseUp;
    void Layout(Picker& picker) {
        Arrange(kFrame);
        picker.Place();
    }
    void Render(lg::Painter& painter, const lg::Theme& theme) {
        Prepare(painter, theme);
        Draw(painter, theme);
        DrawOverlay(painter, theme);
    }
};
} // namespace

struct PulseGlassColorPicker::Impl final : lg::rt::Host {
    lg::Theme theme;
    lg::Painter painter;
    PickerScene scene;
    Picker& picker = scene.Add<Picker>();
    bool keyboard = false;
    bool pressed = false;

    Impl(uint32_t argb, bool dark, bool animated) : theme(lg::rt::MakeGlassTheme(dark)) {
        if (!animated) theme.motion_scale = 0;
        scene.BackdropColor(theme.bg).BackdropShader(lg::WorkspaceBackdrop(dark));
        lg::Control::BindHostRecursive(&scene, this);
        auto initial = lg::Color::Hex(argb & 0x00ffffffu);
        initial.a = static_cast<float>(argb >> 24) / 255.0f;
        picker.Value(initial).Alpha(true);
        scene.Layout(picker);
        picker.Open();
    }
    ~Impl() override {
        picker.Close();
        lg::Control::BindHostRecursive(&scene, nullptr);
    }
    // The popup owns the timer, capture, and invalidation for this single focus target.
    void HostInvalidate(const lg::Rect&) override {}
    void HostAnimate(lg::Control*) override {}
    void HostRelayout() override {}
    void HostSetFocus(lg::Control* control) override { picker.SetFocused(control == &picker); }
    lg::Control* HostFocused() const noexcept override { return picker.HasFocus() ? &picker : nullptr; }
    bool HostKeyboardFocus() const noexcept override { return keyboard; }
    const lg::Theme& HostTheme() const noexcept override { return theme; }
    void HostForget(lg::Control*) override {}
};

PulseGlassColorPicker::PulseGlassColorPicker(uint32_t argb, bool dark, bool animated)
    : impl_(std::make_unique<Impl>(argb, dark, animated)) {}
PulseGlassColorPicker::~PulseGlassColorPicker() = default;

bool PulseGlassColorPicker::Paint(ID2D1DeviceContext* dc, float inset, float scale, float radius) {
    Microsoft::WRL::ComPtr<ID2D1DeviceContext2> dc2;
    if (!dc || FAILED(dc->QueryInterface(IID_PPV_ARGS(&dc2)))) return false;
    auto& s = *impl_;
    D2D1_MATRIX_3X2_F previous{};
    dc->GetTransform(&previous);
    const auto mode = dc->GetTextAntialiasMode();
    s.painter.BeginFrame(dc2.Get(), scale);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) *
                     D2D1::Matrix3x2F::Translation(inset, inset) * previous);
    s.painter.PushRoundedClip(kFrame, radius / scale);
    s.scene.Render(s.painter, s.theme);
    s.painter.PopRoundedClip();
    s.painter.EndFrame();
    dc->SetTransform(previous);
    dc->SetTextAntialiasMode(mode);
    return true;
}

void PulseGlassColorPicker::Down(float x, float y) {
    auto& s = *impl_;
    s.keyboard = false;
    s.pressed = true;
    s.scene.OnMouseDown({x, y}, MK_LBUTTON);
    // A preset normally dismisses the library flyout. Pulse keeps its draft
    // visible until the user explicitly confirms or cancels the popup.
    if (!s.picker.IsOpen()) s.picker.Open();
}
void PulseGlassColorPicker::Move(float x, float y) {
    impl_->scene.OnMouseMove({x, y}, impl_->pressed ? MK_LBUTTON : 0);
}
void PulseGlassColorPicker::Up(float x, float y) {
    if (impl_->pressed) impl_->scene.OnMouseUp({x, y}, 0);
    impl_->pressed = false;
}
void PulseGlassColorPicker::Leave() { impl_->scene.OnMouseLeave(); }

PulseGlassColorPicker::Decision PulseGlassColorPicker::Key(uint32_t vk) {
    impl_->keyboard = true;
    impl_->picker.OnKey(vk);
    if (impl_->picker.IsOpen()) return Decision::Continue;
    return vk == VK_RETURN ? Decision::Accept : Decision::Cancel;
}
bool PulseGlassColorPicker::Character(wchar_t ch) { return impl_->picker.OnChar(ch); }
bool PulseGlassColorPicker::Tick(float seconds) { return impl_->picker.TickMotion(seconds); }

uint32_t PulseGlassColorPicker::Value() const {
    const auto color = impl_->picker.Value();
    auto byte = [](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
    return (byte(color.a) << 24) | (byte(color.r) << 16) | (byte(color.g) << 8) | byte(color.b);
}
uint32_t PulseGlassColorPicker::Commit() {
    impl_->picker.Close();
    return Value();
}
} // namespace pulse::ui
#endif
