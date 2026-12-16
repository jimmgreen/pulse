#include "pulse_glass_controls.h"

#ifdef PULSE_NATIVE_GLASS_UI
#include "glass_painter.h"
#include "../common/windows_compat.h"
#include <lg/Badge.h>
#include <lg/Button.h>
#include <lg/Chip.h>
#include <lg/Divider.h>
#include <lg/Search.h>
#include <lg/Card.h>
#include <lg/Checkbox.h>
#include <lg/ColorPicker.h>
#include <lg/Input.h>
#include <lg/Draw.h>
#include <lg/FrostedOverlay.h>
#include <lg/Progress.h>
#include <lg/RadioGroup.h>
#include <lg/Segmented.h>
#include <lg/Slider.h>
#include <lg/Switch.h>
#include <lg/SplitButton.h>
#include <lg/InfoBar.h>
#include <lg/ActionButton.h>
#include <lg/runtime/Theme.h>
#include <algorithm>
#include <cmath>
#include <type_traits>
#include <chrono>
#include <vector>

namespace pulse::ui {
namespace {

// The host arranges children once to establish the sampling source. Pulse
// supplies the final rectangles and input snapshots in its own z-order.
class GlassSheet final : public lg::Card {
public:
    void Render(lg::Painter& painter, const lg::Theme& theme, const lg::Material& material,
                lg::Rect bounds, float radius, float opacity) {
        Material(material).Radius(radius).Coverage(opacity);
        Arrange(bounds);
        lg::Card::Draw(painter, theme);
    }
private:
    void Draw(lg::Painter&, const lg::Theme&) override {}
};

template<class T>
class Hosted final : public T {
public:
    void Render(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect,
                const glass::ControlState& state) {
        this->Enabled(state.enabled);
        if constexpr (std::is_same_v<T, lg::RadioGroup>) {
            this->SingleChecked(state.checked);
            const auto extent = T::Measure({rect.w, rect.h}, theme);
            rect.x -= (extent.w - rect.w) * 0.5f;
            rect.y -= (extent.h - rect.h) * 0.5f;
            rect.w = extent.w;
            rect.h = extent.h;
        }
        T::Arrange(rect);
        if constexpr (std::is_same_v<T, lg::Divider> || std::is_same_v<T, lg::Chip>) {
            T::Measure({rect.w, rect.h}, theme);
        }
        if constexpr (!std::is_same_v<T, lg::Input> && !std::is_same_v<T, lg::Search>
                      && !std::is_same_v<T, lg::Divider> && !std::is_same_v<T, lg::Badge>) {
            this->hovered_ = state.enabled && state.hovered;
            this->pressed_ = state.enabled && state.pressed;
            this->pointer_ = {rect.w * 0.5f, rect.h * 0.5f};
            // Snap the library's internal spring to this specific row. Pulse
            // already owns the animation clock, including reduced motion.
            T::TickMotion(0.0f);
            this->hover_x_.Snap(this->hovered_ ? 0.45f : 0.0f);
            this->hover_y_.Snap(this->hovered_ ? 0.45f : 0.0f);
            this->press_.Snap(this->pressed_ ? 0.75f : 0.0f);
        }
        T::Prepare(painter, theme);
        T::Draw(painter, theme);
    }
    // The library advances busy indicators only after a draw. Prime once under
    // an empty clip, then advance to Pulse's absolute phase, including wrap.
    void RenderCycle(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect,
                     float progress, float period) {
        T::Arrange(rect);
        T::Prepare(painter, theme);
        if (!started_) {
            painter.PushClip({0, 0, 0, 0}, false);
            T::Draw(painter, theme);
            painter.PopClip();
            started_ = true;
        }
        const float turn = progress - std::floor(progress);
        const float delta = turn - last_cycle_;
        T::TickMotion((delta < 0.0f ? 1.0f + delta : delta) * period);
        last_cycle_ = turn;
        T::Draw(painter, theme);
    }
private:
    bool started_ = false;
    float last_cycle_ = 0.0f;
protected:
    void Prepare(lg::Painter&, const lg::Theme&) override {}
    void Draw(lg::Painter&, const lg::Theme&) override {}
};

// The library's split button: Pulse owns layout, hit tests and the menu, so
// the hovered half is replayed as a pointer move and the springs snap
// (motion_scale is 0 here). Label and icon stay Pulse's own text and glyph.
class HostedSplit final : public lg::SplitButton {
public:
    // accent.a > 0: the library's accent glass in that colour. The height follows
    // the host's rect (the library's compact heights, 24..44).
    void Render(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect, bool enabled, int hot, lg::Color accent) {
        Enabled(enabled);
        Accent(accent.a > 0.0f);
        AccentColor(accent);
        Height(rect.h);
        lg::SplitButton::Arrange(rect);
        const float h = std::clamp(rect.h, 24.0f, 44.0f);
        constexpr float neck = 3.0f;
        if (enabled && hot == 0) lg::SplitButton::OnMouseMove({std::max(1.0f, (rect.w - h - neck) * 0.5f), h * 0.5f}, 0);
        else if (enabled && hot == 1) lg::SplitButton::OnMouseMove({rect.w - h * 0.5f, h * 0.5f}, 0);
        else lg::SplitButton::OnMouseLeave();
        lg::SplitButton::TickMotion(0.0f);
        lg::SplitButton::Prepare(painter, theme);
        lg::SplitButton::Draw(painter, theme);
    }
protected:
    void Prepare(lg::Painter&, const lg::Theme&) override {}
    void Draw(lg::Painter&, const lg::Theme&) override {}
};

// The library's InfoBar without text, action or close: the frosted panel, the
// wash of the type colour on the left and the solid glass type bead. Pulse
// draws its own title, message, actions and close on top (its hit tests).
// The library's ActionButton. Pulse owns the work and the clicks: the wanted
// state (idle / pending / success) is replayed into the button, the springs
// snap (motion_scale 0); only the pending ring turns with Pulse's clock.
class HostedAction final : public lg::ActionButton {
public:
    HostedAction() {
        SizeClass(lg::GlassSize::Small);
        OnAction([this](Settle settle) { settle_ = std::move(settle); });
    }
    void Render(lg::Painter& painter, lg::Theme& theme, lg::Rect rect, const glass::ControlState& state,
                int want, std::wstring_view label, int icon, const lg::Material& material) {
        Material(material);
        Icon(icon == 1 ? lg::Icon::KitSparkle : lg::Icon::None);
        Enabled(true);
        // 每个状态的文字都由 Pulse 给（已本地化），先放好再换状态，宽度按新文字量。
        const std::wstring text(label);
        const bool changed = text != text_now_;
        text_now_ = text;
        if (want == 1) PendingLabel(text);
        else if (want == 2) SuccessLabel(text);
        else if (changed) Text(text);
        if (want == 0 && State() != lg::ActionState::Idle) Reset();
        else if (want == 1 && State() == lg::ActionState::Success) Reset();
        if (want >= 1 && State() == lg::ActionState::Idle) AutomationInvoke();
        if (want == 2 && State() == lg::ActionState::Pending && settle_) {
            auto settle = std::move(settle_);
            settle_ = nullptr;
            settle(true);
        }
        // 空闲时文字变了（例如数量）：库只在换状态时量文字宽度，来回一次让它量新文字。
        if (changed && want == 0 && State() == lg::ActionState::Idle) {
            AutomationInvoke();
            Reset();
            settle_ = nullptr;
        }
        Enabled(state.enabled);
        lg::ActionButton::Measure({rect.w, rect.h}, theme);
        lg::ActionButton::Arrange(rect);
        hovered_ = state.enabled && state.hovered;
        pressed_ = state.enabled && state.pressed;
        pointer_ = {rect.w * 0.5f, rect.h * 0.5f};
        lg::ActionButton::TickMotion(0.0f);
        hover_x_.Snap(hovered_ ? 0.45f : 0.0f);
        hover_y_.Snap(hovered_ ? 0.45f : 0.0f);
        press_.Snap(pressed_ ? 0.75f : 0.0f);
        if (State() == lg::ActionState::Pending) {
            // 进行中的圈跟着 Pulse 的时钟转（Pulse 只在忙时重画，静止零开销）。
            const ULONGLONG now = GetTickCount64();
            const float dt = last_ms_ ? std::min(0.05f, static_cast<float>(now - last_ms_) / 1000.0f) : 0.0f;
            last_ms_ = now;
            const float keep = theme.motion_scale;
            theme.motion_scale = 1.0f;
            lg::ActionButton::TickMotion(dt);
            theme.motion_scale = keep;
            lg::ActionButton::TickMotion(0.0f);
        } else {
            last_ms_ = 0;
        }
        lg::ActionButton::Prepare(painter, theme);
        lg::ActionButton::Draw(painter, theme);
    }
private:
    Settle settle_;
    std::wstring text_now_;
    ULONGLONG last_ms_ = 0;
protected:
    void Prepare(lg::Painter&, const lg::Theme&) override {}
    void Draw(lg::Painter&, const lg::Theme&) override {}
};

class HostedInfo final : public lg::InfoBar {
public:
    HostedInfo() { Closable(false); Compact(true); }
    void Render(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect, int severity) {
        Severity(static_cast<lg::InfoSeverity>(std::clamp(severity, 0, 3)));
        lg::InfoBar::Arrange(rect);
        lg::InfoBar::Prepare(painter, theme);
        lg::InfoBar::Draw(painter, theme);
    }
protected:
    void Prepare(lg::Painter&, const lg::Theme&) override {}
    void Draw(lg::Painter&, const lg::Theme&) override {}
};

lg::Color Opacity(lg::Color c, float a) {
    c.a = a;
    return c;
}

lg::Color Fade(lg::Color c, float a) {
    c.a *= a;
    return c;
}

lg::Color MixRgb(lg::Color a, lg::Color b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a};
}

// 精修玻璃按钮：细发丝边 + 柔和投影 + 上亮下透的霜面 + 一弯顶缘高光，不再是厚斜面白胶囊。
// colored：实色（主按钮 / 危险）——颜色压低饱和、上浅下深，顶部一层薄光泽。
[[maybe_unused]] void PaintRefinedButton(lg::Painter& painter, lg::Rect r, const glass::ControlState& state, bool dark,
                        lg::Color color, bool colored) {
    // 不可用的主按钮 / 危险按钮不留一块灰色实底：退成同一层中性细玻璃，只是变淡。
    if (!state.enabled) colored = false;
    const auto white = lg::Color::Hex(0xffffff);
    const auto shade = lg::Color{0.02f, 0.04f, 0.10f, 1.0f};
    const bool on = state.enabled;
    const bool hot = on && state.hovered && !state.pressed;
    const bool down = on && state.pressed;
    const float rad = std::min(r.w, r.h) * 0.5f;
    painter.PushOpacity(on ? 1.0f : 0.48f);
    if (!down) {
        lg::DrawBoxShadow(painter, r, rad, hot ? 2.0f : 1.2f, hot ? 7.0f : 5.0f,
                          Opacity(shade, dark ? (hot ? 0.42f : 0.32f) : (hot ? 0.13f : 0.09f)));
    }
    painter.PushRoundedClip(r, rad);
    if (colored) {
        // 去掉刺眼的纯红 / 纯蓝：往灰里收一点，再做上浅下深。
        const float lum = color.r * 0.299f + color.g * 0.587f + color.b * 0.114f;
        lg::Color base = MixRgb(color, {lum, lum, lum, 1.0f}, 0.12f);
        base.a = 1.0f;
        const lg::Color top = MixRgb(base, white, down ? 0.02f : hot ? 0.20f : 0.13f);
        const lg::Color low = MixRgb(base, {0, 0, 0, 1}, down ? 0.16f : 0.07f);
        painter.FillRoundedRectLinear(r, rad, top, low);
        // 顶部半截薄光泽。
        painter.FillRoundedRectLinear({r.x, r.y, r.w, r.h * 0.52f}, rad, Opacity(white, down ? 0.04f : 0.16f),
                                      Opacity(white, 0.0f));
    } else {
        float t = dark ? 0.115f : 0.80f, b = dark ? 0.055f : 0.56f;
        if (hot) { t += dark ? 0.05f : 0.14f; b += dark ? 0.035f : 0.16f; }
        if (down) { t = dark ? 0.05f : 0.50f; b = dark ? 0.08f : 0.62f; }
        painter.FillRoundedRectLinear(r, rad, Opacity(white, t), Opacity(white, b));
    }
    // 底缘一弯回光：玻璃把下方的光折上来。
    painter.FillRoundedRectRadial(r, rad, {r.x + r.w * 0.5f, r.y + r.h + rad * 0.6f}, std::max(r.w, r.h) * 0.6f,
                                  Opacity(white, colored ? 0.10f : (dark ? 0.05f : 0.22f)), Opacity(white, 0.0f),
                                  0.5f);
    painter.PopRoundedClip();
    if (!down) {
        painter.DrawInnerLight(r, rad, Opacity(white, colored ? 0.42f : (dark ? 0.22f : 0.95f)),
                               Opacity(shade, colored ? 0.18f : (dark ? 0.30f : 0.05f)));
    }
    const lg::Color hair = colored ? Opacity(MixRgb(color, {0, 0, 0, 1}, 0.35f), 0.55f)
                         : dark ? Opacity(white, hot ? 0.16f : 0.11f)
                                : Opacity(shade, hot ? 0.14f : 0.105f);
    painter.StrokeRoundedRect({r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f}, rad - 0.5f, hair, 1.0f);
    painter.PopOpacity();
}

// 精修复选框：5 DIP 圆角的小玻璃片；勾上时是上浅下深的强调色片 + 白勾。
void PaintRefinedCheck(lg::Painter& painter, lg::Rect r, const glass::ControlState& state, bool dark,
                       lg::Color accent) {
    const auto white = lg::Color::Hex(0xffffff);
    const auto shade = lg::Color{0.02f, 0.04f, 0.10f, 1.0f};
    const bool on = state.enabled;
    const bool hot = on && state.hovered;
    const bool down = on && state.pressed;
    const float side = std::min(r.w, r.h);
    r = {r.x + (r.w - side) * 0.5f, r.y + (r.h - side) * 0.5f, side, side};
    const float rad = std::min(5.0f, side * 0.3f);
    painter.PushOpacity(on ? 1.0f : 0.45f);
    if (state.checked) {
        if (hot && !down) painter.DrawGlow(r, rad, Opacity(accent, 0.22f), 0.45f);
        lg::DrawBoxShadow(painter, r, rad, 1.0f, 3.0f, Opacity(MixRgb(accent, {0, 0, 0, 1}, 0.4f), dark ? 0.45f : 0.28f));
        lg::Color base = accent;
        base.a = 1.0f;
        painter.FillRoundedRectLinear(r, rad, MixRgb(base, white, down ? 0.0f : hot ? 0.22f : 0.14f),
                                      MixRgb(base, {0, 0, 0, 1}, down ? 0.18f : 0.08f));
        painter.DrawInnerLight(r, rad, Opacity(white, 0.45f), Opacity(shade, 0.18f));
        painter.StrokeRoundedRect({r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f}, rad - 0.5f,
                                  Opacity(MixRgb(base, {0, 0, 0, 1}, 0.35f), 0.5f), 1.0f);
        const float ic = side * 0.72f;
        lg::DrawIcon(painter, lg::Icon::Check, {r.x + (side - ic) * 0.5f, r.y + (side - ic) * 0.5f, ic, ic}, white,
                     2.2f);
    } else {
        // 凹进去的小井：上缘内影、下缘回光，而不是灰色实心方块。
        const float t = dark ? (hot ? 0.10f : 0.05f) : (hot ? 0.78f : 0.62f);
        const float b = dark ? (hot ? 0.14f : 0.09f) : (hot ? 0.95f : 0.86f);
        painter.FillRoundedRectLinear(r, rad, dark ? Opacity(white, t) : Opacity(white, t),
                                      dark ? Opacity(white, b) : Opacity(white, b));
        painter.DrawInnerLight(r, rad, Opacity(shade, dark ? 0.40f : 0.10f), Opacity(white, dark ? 0.10f : 0.9f));
        const lg::Color edge = dark ? Opacity(white, hot ? 0.36f : 0.24f)
                                    : Opacity(shade, hot ? 0.34f : 0.22f);
        painter.StrokeRoundedRect({r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f}, rad - 0.5f,
                                  hot ? MixRgb(edge, accent, 0.45f) : edge, 1.0f);
    }
    painter.PopOpacity();
}

// Lower half of a rounded rectangle (left middle -> bottom -> right middle),
// shifted down by dy: the keycap skirt outline, as LiquidGlassUI's Kbd draws it.
int KeyLowerOutline(const lg::Rect& r, float radius, float dy, lg::Point* out, bool reverse) {
    constexpr int kArc = 7;
    lg::Point pts[2 * kArc + 4];
    int n = 0;
    const float cy = r.y + r.h * 0.5f + dy, by = r.y + r.h - radius + dy;
    pts[n++] = {r.x, cy};
    for (int i = 0; i <= kArc; ++i) {
        const float a = 3.14159265f * (1.0f - 0.5f * i / kArc);
        pts[n++] = {r.x + radius + radius * std::cos(a), by + radius * std::sin(a)};
    }
    for (int i = 0; i <= kArc; ++i) {
        const float a = 3.14159265f * (0.5f - 0.5f * i / kArc);
        pts[n++] = {r.x + r.w - radius + radius * std::cos(a), by + radius * std::sin(a)};
    }
    pts[n++] = {r.x + r.w, cy};
    for (int i = 0; i < n; ++i) out[i] = pts[reverse ? n - 1 - i : i];
    return n;
}

// During a Pulse-driven toggle the row supplies an eased fraction. The
// retained switch owns both endpoints. Use the kit's travelling lens between
// them so a second row cannot inherit the previous row's velocity.
void DrawTravellingSwitch(lg::Painter& painter, lg::Control& owner, lg::Rect rect,
                          const lg::Material& finish, lg::Color accent, bool dark, float t) {
    const float unit = rect.w / 137.0f;
    const float cy = rect.y + rect.h * 0.5f;
    const lg::Rect track{rect.x, cy - 30 * unit, rect.w, 60 * unit};
    const auto base = lg::Color::Hex(dark ? 0x505f74 : 0xb3c5dd);
    const lg::GlassOverlay layers[] = {
        {lg::OverlayKind::Rect, track, 30 * unit, base},
        {lg::OverlayKind::Rect, track, 30 * unit, Opacity(accent, t)}
    };
    for (const auto& layer : layers)
        painter.FillRoundedRect(layer.rect, layer.radius, layer.color);
    const float press = 4 * t * (1 - t);
    auto optics = lg::kit::ScaleOptics(lg::kit::SliderOptics(), 51.0f * 1.55f / 120.0f);
    optics.refraction = 26.0f;
    optics.corner_radius = 999.0f;
    auto lens = lg::kit::PressedLens(press, 81, 51, 81 * 1.55f, 51 * 1.55f, 1.0f, optics);
    lens.unit = unit;
    lens.frost_center = {1, 1, 1};
    lens.frost_edge = {0.914f, 0.922f, 0.937f};
    const float cx = track.x + (45 + 47 * t) * unit;
    const lg::Rect knob{cx - lens.hx * unit, cy - lens.hy * unit, 2 * lens.hx * unit, 2 * lens.hy * unit};
    lg::GlassPaint glass;
    glass.shape = {knob, knob.h * 0.5f};
    glass.material = finish;
    glass.material.optics = lg::GlassOptics::Kit;
    glass.mode = lg::KitMode::Refract;
    glass.has_lens = true;
    glass.lens = lens;
    glass.press = press;
    glass.dark = dark;
    glass.overlays = layers;
    glass.overlay_count = 2;
    lg::PaintGlass(painter, owner, glass);
}
} // namespace

// ---- 活的库按钮 ----
// 按钮就是 LiquidGlassUI 的 lg::Button 本身（画廊里那一颗），不再是 Pulse 手画的近似：
// 玻璃折射与边缘光、悬停时宽高两根欠阻尼弹簧错相鼓起、边缘光跟着指针倾斜、按下时
// 放大 + 光从按点涌进玻璃（GLOW）再扩散淡去、按住拖动时玻璃跟手拉长（PULL）、安静钮
// 的玻璃从中心凝出（0.72 → 1，带回弹）、选中色（关闭珠的红）用库的 chosen 弹簧渐变。
// Pulse 以前把这些弹簧每帧钉死在一个固定值上（Hosted::Render），所以是“死”的。现在悬停 /
// 按下 / 正在回弹的按钮各占一颗常驻的库按钮：真实的指针事件原样喂给它，弹簧按真实时间
// 推进，帧泵在动画期间请宿主窗口重画。点击仍由 Pulse 自己的命中测试处理。
class LiveButton final : public lg::Button {
public:
    // 回到静止（新占用一个槽时）。宿主此时 motion_scale = 0，库的弹簧全部 Snap。
    void Reset(lg::Rect rect) {
        if (pressed_) EndPress();
        if (hovered_) OnMouseLeave();
        Arrange(rect);
        TickMotion(0.0f);
    }
    // 喂入这一帧的悬停 / 按下 / 指针（相对按钮，DIP），推进 dt 秒，画出来。返回是否还在动。
    bool Frame(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect, const glass::ControlState& state,
               bool has_pointer, lg::Point pointer, float dt) {
        Enabled(state.enabled);
        Arrange(rect);
        const lg::Point local = has_pointer ? lg::Point{pointer.x - rect.x, pointer.y - rect.y}
                                            : lg::Point{rect.w * 0.5f, rect.h * 0.5f};
        const bool hov = state.enabled && (state.hovered || state.pressed);
        const bool prs = state.enabled && state.pressed;
        if (hov && !hovered_) OnMouseEnter();
        if (hov) OnMouseMove(local, prs ? 1u : 0u);
        if (prs && !pressed_) OnMouseDown(local, 1u);
        if (!prs && pressed_) EndPress();
        if (!hov && hovered_) OnMouseLeave();
        const bool moving = TickMotion(dt);
        lg::Button::Prepare(painter, theme);
        lg::Button::Draw(painter, theme);
        return moving;
    }
};

// 库的 lg::Segmented，带它自己的标签（库的字、字色随液滴覆盖过渡、悬停提亮）。宿主仍管
// 命中测试与选中值；这里把指针悬停 / 按下原样喂给控件，选中值变了就在新项上补一次按下
// 松开，让液滴按库的弹簧“流”过去（前沿先到、后沿跟上），而不是瞬移。
class LiveSegmented final : public lg::Segmented {
public:
    std::wstring labels;   // 宿主给的全文（含宽度权重、禁用位）
    std::wstring key;      // 只含各项文字与图标：同一组分段换了宽度或禁用位仍是同一个控件
    static std::wstring KeyOf(std::wstring_view joined) {
        std::wstring k;
        size_t from = 0;
        while (from <= joined.size()) {
            const size_t at = joined.find(L'\n', from);
            const size_t end = at == std::wstring_view::npos ? joined.size() : at;
            const auto f = Fields(joined.substr(from, end - from));
            k.append(f[0]);
            if (f.size() > 2) { k += L'\t'; k.append(f[2]); }
            k += L'\n';
            if (at == std::wstring_view::npos) break;
            from = at + 1;
        }
        return k;
    }
    // 同一组分段：只更新各项宽度权重和禁用位，不重建（液滴、悬停都不丢）。
    void Refresh(std::wstring_view joined) {
        if (labels == joined) return;
        labels.assign(joined);
        Parse(false);
    }
    void Reset(std::wstring_view joined, int position, lg::Rect rect) {
        if (hovering_ || holding_) OnMouseLeave();
        hovering_ = holding_ = false;
        Clear();
        labels.assign(joined);
        key = KeyOf(joined);
        Parse(true);
        Select(position);
        Arrange(rect);
        TickMotion(0.0f);
    }
    // 一项内以 \t 分隔的各字段。
    static std::vector<std::wstring_view> Fields(std::wstring_view entry) {
        std::vector<std::wstring_view> f;
        size_t from = 0;
        for (;;) {
            const size_t at = entry.find(L'\t', from);
            f.push_back(entry.substr(from, at == std::wstring_view::npos ? std::wstring_view::npos : at - from));
            if (at == std::wstring_view::npos) break;
            from = at + 1;
        }
        return f;
    }
    static lg::Color HexInk(std::wstring_view hex) {
        if (hex.empty()) return {0, 0, 0, 0};
        const std::wstring h(hex);
        return lg::Color::Hex(static_cast<uint32_t>(wcstoul(h.c_str(), nullptr, 16)), 1.0f);
    }
    void Parse(bool rebuild) {
        // 每项以 \n 分隔；一项内以 \t 分隔：文字 [宽度权重 [lg::Icon 编号 [0 = 禁用 [提示色 RRGGBB
        // [计数小珠 [小珠色 RRGGBB]]]]]]（见 glass_segments.h）。
        size_t from = 0;
        int index = 0;
        while (from <= labels.size()) {
            const size_t at = labels.find(L'\n', from);
            const size_t end = at == std::wstring::npos ? labels.size() : at;
            const auto f = Fields(std::wstring_view(labels).substr(from, end - from));
            const auto field = [&](size_t i) { return i < f.size() ? f[i] : std::wstring_view{}; };
            const std::wstring_view text = field(0);
            const float weight = f.size() > 1 ? static_cast<float>(_wtof(std::wstring(field(1)).c_str())) : 0.0f;
            const int icon = f.size() > 2 ? _wtoi(std::wstring(field(2)).c_str()) : 0;
            const bool item_enabled = f.size() <= 3 || field(3) != L"0";
            const auto glyph = icon > 0 && icon < static_cast<int>(lg::Icon::Count) ? static_cast<lg::Icon>(icon) : lg::Icon::None;
            if (rebuild && text.empty() && glyph != lg::Icon::None) IconItem(glyph, text);
            else if (rebuild) Item(text, glyph);
            ItemWeight(index, weight > 0.0f ? weight : 1.0f);
            ItemEnabled(index, item_enabled);
            ItemInk(index, HexInk(field(4)));
            ItemBadge(index, field(5), HexInk(field(6)));
            ++index;
            if (at == std::wstring::npos) break;
            from = at + 1;
        }
    }
    // 返回 1 = 弹簧还在动，2 = 静止但指针在上面（指针动了要重画）。
    int Frame(lg::Painter& painter, const lg::Theme& theme, lg::Rect rect, bool enabled, int position,
              bool has_pointer, lg::Point pointer, bool button_down, float font, float dt) {
        Enabled(enabled);
        LabelSize(font);
        Measure({rect.w, rect.h}, theme);
        Arrange(rect);
        const lg::Point local{pointer.x - rect.x, pointer.y - rect.y};
        const bool inside = has_pointer && enabled && local.x >= 0.0f && local.y >= 0.0f &&
                            local.x < rect.w && local.y < rect.h;
        if (inside) {
            hovering_ = true;
            OnMouseMove(local, button_down ? 1u : 0u);
            // 真实的按下 / 松开：库的液滴按下就鼓起并开始流向这一项（与画廊一致）。
            if (button_down && !was_down_ && !holding_) { OnMouseDown(local, 1u); holding_ = true; }
            if (!button_down && holding_) { OnMouseUp(local, 0u); holding_ = false; }
        } else if (hovering_) {
            OnMouseLeave();
            hovering_ = holding_ = false;
        }
        was_down_ = button_down;
        if (!holding_ && position != Selected()) {
            // 宿主换了选中项（键盘、设置同步，或点击落在别处才提交）：库自己按弹簧演过去。
            Glide(position);
        }
        const bool moving = TickMotion(dt);
        lg::Segmented::Prepare(painter, theme);
        lg::Segmented::Draw(painter, theme);
        return moving ? 1 : hovering_ ? 2 : 0;
    }
private:
    bool hovering_ = false, holding_ = false, was_down_ = false;
};

// 帧泵：动画中的窗口每 15 ms 重画一次；只是悬停（弹簧已落定）时只盯着指针，指针动了才重画。
struct FramePump {
    struct Entry {
        HWND hwnd;
        bool moving;
        POINT cursor;
        ULONGLONG since;
    };
    std::vector<Entry> entries;
    UINT_PTR timer = 0;
};
thread_local FramePump g_pump;

void CALLBACK PumpTick(HWND, UINT, UINT_PTR, DWORD) {
    auto& p = g_pump;
    POINT cur{};
    GetCursorPos(&cur);
    const ULONGLONG now = GetTickCount64();
    std::vector<FramePump::Entry> keep;
    for (const auto& e : p.entries) {
        if (!IsWindow(e.hwnd)) continue;
        if (e.moving || cur.x != e.cursor.x || cur.y != e.cursor.y) {
            InvalidateRect(e.hwnd, nullptr, FALSE);   // 重画时还在动的按钮会再登记
            continue;
        }
        if (now - e.since < 3000) keep.push_back(e);
    }
    p.entries.swap(keep);
    if (p.entries.empty() && p.timer) {
        KillTimer(nullptr, p.timer);
        p.timer = 0;
    }
}

void RequestFrame(HWND hwnd, bool moving) {
    if (!hwnd) return;
    auto& p = g_pump;
    POINT cur{};
    GetCursorPos(&cur);
    const ULONGLONG now = GetTickCount64();
    bool found = false;
    for (auto& e : p.entries) {
        if (e.hwnd != hwnd) continue;
        e.moving = e.moving || moving;
        e.cursor = cur;
        e.since = now;
        found = true;
    }
    if (!found) p.entries.push_back({hwnd, moving, cur, now});
    if (!p.timer) p.timer = SetTimer(nullptr, 0, 15, PumpTick);
}

// 指针在当前绘制单位里的位置（宿主把 rect 按 painter.Scale() 换成单位）。指针下的窗口
// 一并返回，供帧泵重画。
bool PointerUnits(lg::Painter& painter, HWND* root, lg::Point* units) {
    POINT pt{};
    if (!GetCursorPos(&pt)) return false;
    const HWND under = WindowFromPoint(pt);
    if (!under) return false;
    // 正在画的就是指针下的那个窗口（悬停的按钮总在指针下）；子窗口宿主自带绘制面。
    const HWND top = under;
    if (!ScreenToClient(top, &pt)) return false;
    const float k = painter.Scale() > 0.0f ? painter.Scale() : 1.0f;
    *root = top;
    *units = {static_cast<float>(pt.x) / k, static_cast<float>(pt.y) / k};
    return true;
}

double NowSeconds() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

float SystemMotion() {
    static ULONGLONG checked = 0;
    static float motion = 1.0f;
    const ULONGLONG now = GetTickCount64();
    if (checked == 0 || now - checked > 2000) {
        BOOL on = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) motion = on ? 1.0f : 0.0f;
        checked = now;
    }
    return motion;
}

// 库的 lg::Badge：一滴着色玻璃，文字在玻璃下面、被边缘折弯，背后的东西柔和地透出来；
// 文字静止居中（不循环滚动）。浅淡的中性底色时用页面的中性玻璃色、正文墨色。
void PaintTagBadge(Hosted<lg::Badge>& badge, lg::Painter& painter, const lg::Theme& theme, lg::Rect rect,
                   const glass::ControlState& state, lg::Color color, std::wstring_view label, bool dark) {
    const float lum = color.r * 0.299f + color.g * 0.587f + color.b * 0.114f;
    const float sat = std::max({color.r, color.g, color.b}) - std::min({color.r, color.g, color.b});
    const bool neutral = sat < 0.12f;
    const lg::Color white = lg::Color::Hex(0xffffff);
    // 暗页的中性徽标（键帽、计数）：按钮同一种烟灰玻璃，覆盖率低一些，不是一块黑胶囊。
    const lg::Color paint = neutral ? (dark ? lg::Color{0.42f, 0.46f, 0.54f, 1.0f} : white) : lg::Color{color.r, color.g, color.b, 1.0f};
    const lg::Color ink = neutral ? (dark ? white : lg::Color::Hex(0x0b0b0c))
                                  : (lum > 0.72f ? lg::Color::Hex(0x0b0b0c) : white);
    badge.Speed(0.0f).Coverage(neutral ? (dark ? 0.42f : 0.62f) : 0.84f).Paint(paint).Ink(ink).Text(label);
    badge.Render(painter, theme, rect, state);
}

// 窗口排列的小示意图：一块玻璃“屏幕”上摆着几扇玻璃小窗——当前窗是强调色的实色玻璃
// （库会把它的颜色映到相邻小窗朝向它的边上），其余是中性的清透玻璃；悬停时玻璃微微
// 鼓起（按压量 0.35），按下再压一点。布局与 window_layout_diagram.h 的 9 种一致。
void PaintArrangeDiagram(lg::Painter& painter, const lg::Control& owner, const lg::Material& base, lg::Rect tile,
                         const glass::ControlState& state, lg::Color accent, int layout, bool dark) {
    const float alpha = state.enabled ? 1.0f : 0.45f;
    const float lift = !state.enabled ? 0.0f : state.pressed ? 0.75f : state.hovered ? 0.35f : 0.0f;
    const lg::Color white = lg::Color::Hex(0xffffff);
    const lg::Color ink = dark ? white : lg::Color::Hex(0x0b0b0c);
    auto glass = [&](lg::Rect r, float rad, const lg::Material& m, lg::Color fallback) {
        lg::GlassPaint g;
        g.shape = {r, rad};
        g.material = m;
        g.dark = dark;
        g.alpha = alpha;
        g.press = lift;
        g.rest_height = std::max(r.h, 14.0f);
        if (!lg::PaintGlass(painter, owner, g)) painter.FillRoundedRect(r, rad, Opacity(fallback, fallback.a * alpha));
    };
    // 屏幕：一层薄玻璃（暗页烟灰，亮页白），细影。
    const lg::Rect screen{tile.x + tile.w * 0.5f - 29.0f, tile.y + 5.0f, 58.0f, 36.0f};
    lg::Material frame = base;
    frame.optics = lg::GlassOptics::Kit;
    frame.tinted = false;
    frame.color = dark ? lg::Color{0.42f, 0.46f, 0.54f, 1.0f} : white;
    frame.tint = dark ? 0.36f : 0.55f;
    frame.shadow *= 0.5f;
    glass(screen, 7.0f, frame, dark ? lg::Color{1, 1, 1, 0.08f} : lg::Color{1, 1, 1, 0.7f});
    // 小窗。
    lg::Material lit = lg::Material::Tinted(accent);
    lit.shadow *= 0.4f;
    lg::Material plain = base;
    plain.optics = lg::GlassOptics::Kit;
    plain.tinted = false;
    plain.color = dark ? lg::Color{0.62f, 0.66f, 0.74f, 1.0f} : lg::Color::Hex(0xb8beca);
    plain.tint = dark ? 0.42f : 0.62f;
    plain.shadow *= 0.3f;
    const float inset = 3.5f, gap = 2.5f;
    const float iw = screen.w - 2.0f * inset + gap, ih = screen.h - 2.0f * inset + gap;
    int index = 0;
    auto window = [&](float x, float y, float w, float h) {
        const lg::Rect r{screen.x + inset + x * iw, screen.y + inset + y * ih, w * iw - gap, h * ih - gap};
        const bool current = layout == 5 ? index == 2 : index == 0;
        glass(r, 3.0f, current ? lit : plain, current ? accent : Opacity(ink, 0.22f));
        ++index;
        return r;
    };
    switch (layout) {
    case 0: window(0, 0, .5f, 1); window(.5f, 0, .5f, 1); break;
    case 1: window(0, 0, 1, .5f); window(0, .5f, 1, .5f); break;
    case 2: for (int i = 0; i < 3; ++i) window(i / 3.0f, 0, 1 / 3.0f, 1); break;
    case 3: for (int i = 0; i < 4; ++i) window((i % 2) * .5f, (i / 2) * .5f, .5f, .5f); break;
    case 4: window(0, 0, .6f, 1); window(.6f, 0, .4f, .5f); window(.6f, .5f, .4f, .5f); break;
    case 5: for (int i = 0; i < 3; ++i) window(i * .16f, i * .16f, .68f, .68f); break;
    case 6: window(.4f, 0, .6f, 1); window(0, 0, .4f, .5f); window(0, .5f, .4f, .5f); break;
    case 7: window(0, 0, 1, .6f); window(0, .6f, .5f, .4f); window(.5f, .6f, .5f, .4f); break;
    // 布局面板的三种起点（当前窗 = 内容区）：专注只有内容；标准是侧栏 + 内容；
    // 工作台是顶上一条命令栏、侧栏、内容、右侧详情。
    case 9: window(0, 0, 1, 1); break;
    case 10: window(.3f, 0, .7f, 1); window(0, 0, .3f, 1); break;
    case 11:
        window(.26f, .22f, .48f, .78f); window(0, 0, 1, .22f); window(0, .22f, .26f, .78f); window(.74f, .22f, .26f, .78f);
        break;
    default: {
        // 合并窗口：一扇大窗，顶上一排标签。
        const lg::Rect r = window(0, 0, 1, 1);
        const lg::Color line = Opacity(white, 0.78f * alpha);
        const float y = r.y + 8.0f;
        painter.FillRect({r.x + 2.0f, y, r.w - 4.0f, 1.0f}, line);
        for (int t = 1; t < 3; ++t) painter.FillRect({r.x + r.w * t / 3.0f, r.y + 2.0f, 1.0f, 6.0f}, line);
        break;
    }
    }
}

struct PulseGlassControls::Impl final : lg::rt::Host {
    lg::Theme theme{};
    lg::StackPanel& root;
    GlassSheet& sheet = root.Add<GlassSheet>();
    Hosted<lg::Button>& button = root.Add<Hosted<lg::Button>>();
    Hosted<lg::Checkbox>& check = root.Add<Hosted<lg::Checkbox>>();
    Hosted<lg::ColorPicker>& swatch = root.Add<Hosted<lg::ColorPicker>>();
    Hosted<lg::RadioGroup>& radio = root.Add<Hosted<lg::RadioGroup>>();
    Hosted<lg::Switch>& toggle = root.Add<Hosted<lg::Switch>>();
    Hosted<lg::Slider>& slider = root.Add<Hosted<lg::Slider>>();
    Hosted<lg::Input>& input = root.Add<Hosted<lg::Input>>();
    Hosted<lg::Progress>& progress = root.Add<Hosted<lg::Progress>>();
    Hosted<lg::Progress>& activity = root.Add<Hosted<lg::Progress>>();
    Hosted<lg::Spinner>& spinner = root.Add<Hosted<lg::Spinner>>();
    Hosted<lg::Chip>& chip = root.Add<Hosted<lg::Chip>>();
    Hosted<lg::Divider>& divider = root.Add<Hosted<lg::Divider>>();
    Hosted<lg::Badge>& count = root.Add<Hosted<lg::Badge>>();
    Hosted<lg::Badge>& tag = root.Add<Hosted<lg::Badge>>();
    Hosted<lg::Search>& search = root.Add<Hosted<lg::Search>>();
    Hosted<lg::Segmented>& pair = root.Add<Hosted<lg::Segmented>>();
    Hosted<lg::Segmented>& quad = root.Add<Hosted<lg::Segmented>>();
    Hosted<lg::Segmented>& triple = root.Add<Hosted<lg::Segmented>>();
    Hosted<lg::Segmented>& segment = root.Add<Hosted<lg::Segmented>>();
    HostedSplit& split = root.Add<HostedSplit>();
    HostedInfo& info = root.Add<HostedInfo>();
    HostedAction& action = root.Add<HostedAction>();

    static constexpr int kLive = 12;
    struct LiveSlot {
        LiveButton* button = nullptr;
        lg::Rect rect{};
        bool used = false;
        double t = 0.0;
        HWND hwnd = nullptr;
    };
    LiveSlot live[kLive];

    static constexpr int kSegs = 16;
    struct SegSlot {
        LiveSegmented* control = nullptr;
        lg::Rect rect{};
        bool used = false;
        double t = 0.0;
        HWND hwnd = nullptr;
    };
    SegSlot segs[kSegs];
    int FindSeg(const lg::Rect& r, const std::wstring& key) const {
        int best = -1;
        float best_d = 1e9f;
        for (int i = 0; i < kSegs; ++i) {
            if (!segs[i].used || segs[i].control->key != key) continue;
            const lg::Rect& o = segs[i].rect;
            const float dx = o.x - r.x, dy = o.y - r.y;
            if (std::fabs(dx) > 6.0f || std::fabs(dy) > 6.0f || std::fabs(o.w - r.w) > 12.0f) continue;
            const float d = dx * dx + dy * dy;
            if (d < best_d) { best_d = d; best = i; }
        }
        return best;
    }
    int AllocSeg() {
        int pick = 0;
        for (int i = 0; i < kSegs; ++i) {
            if (!segs[i].used) return i;
            if (segs[i].t < segs[pick].t) pick = i;
        }
        return pick;
    }

    int FindLive(const lg::Rect& r) const {
        int best = -1;
        float best_d = 1e9f;
        for (int i = 0; i < kLive; ++i) {
            if (!live[i].used) continue;
            const lg::Rect& o = live[i].rect;
            const float dx = (o.x + o.w * 0.5f) - (r.x + r.w * 0.5f);
            const float dy = (o.y + o.h * 0.5f) - (r.y + r.h * 0.5f);
            const float tol = std::max(2.0f, 0.3f * std::min(o.h, r.h));
            if (std::fabs(dx) > tol || std::fabs(dy) > tol) continue;
            if (std::fabs(o.h - r.h) > 0.4f * std::max(o.h, r.h)) continue;
            const float d = dx * dx + dy * dy;
            if (d < best_d) { best_d = d; best = i; }
        }
        return best;
    }
    int AllocLive() {
        int pick = -1;
        for (int i = 0; i < kLive; ++i) if (!live[i].used) { pick = i; break; }
        if (pick < 0) {
            pick = 0;
            for (int i = 1; i < kLive; ++i) if (live[i].t < live[pick].t) pick = i;
        }
        return pick;
    }

    explicit Impl(lg::StackPanel& owner) : root(owner) {
        for (auto& slot : live) slot.button = &root.Add<LiveButton>();
        for (auto& slot : segs) {
            slot.control = &root.Add<LiveSegmented>();
            slot.control->SizeClass(lg::GlassSize::Medium).FillWidth(true);
        }
        check.SizeClass(lg::CheckboxSize::Small);
        radio.Item(L"").SizeClass(lg::CheckboxSize::Small);
        toggle.SizeClass(lg::SwitchSize::Small);
        slider.SizeClass(lg::SliderSize::Small).ShowValue(false).Range(0.0f, 1.0f);
        input.SizeClass(lg::InputSize::Small).Clearable(false);
        progress.ShowValue(false);
        activity.ShowValue(false).Indeterminate(true);
        spinner.SizeClass(lg::SpinnerSize::Large);
        chip.SizeClass(lg::GlassSize::Small).Selectable(false);
        count.Speed(0.0f);
        search.Placeholder(L"");
        pair.Item(L"").Item(L"").SizeClass(lg::GlassSize::Medium).FillWidth(true);
        quad.Item(L"").Item(L"").Item(L"").Item(L"").SizeClass(lg::GlassSize::Medium).FillWidth(true);
        triple.Item(L"").Item(L"").Item(L"").SizeClass(lg::GlassSize::Medium).FillWidth(true);
        segment.Item(L"").SizeClass(lg::GlassSize::Small).FillWidth(true);
        lg::Control::BindHostRecursive(&root, this);
    }
    ~Impl() override { lg::Control::BindHostRecursive(&root, nullptr); }

    // Input, accessibility, focus and invalidation stay on the original HWND.
    void HostInvalidate(const lg::Rect&) override {}
    void HostAnimate(lg::Control*) override {}
    void HostRelayout() override {}
    void HostSetFocus(lg::Control*) override {}
    lg::Control* HostFocused() const noexcept override { return nullptr; }
    bool HostKeyboardFocus() const noexcept override { return false; }
    const lg::Theme& HostTheme() const noexcept override { return theme; }
    void HostForget(lg::Control*) override {}
};

PulseGlassControls::PulseGlassControls(lg::StackPanel& owner) : impl_(std::make_unique<Impl>(owner)) {}
PulseGlassControls::~PulseGlassControls() = default;

bool PulseGlassControls::Paint(lg::Painter& painter, const lg::Theme& theme, const lg::Material& material,
                               GlassWidget kind, lg::Rect rect, const glass::ControlState& state,
                               lg::Color color, float position, int stops, std::wstring_view label) {
    if (rect.w < 1.0f || rect.h < 1.0f) return false;
    auto& c = *impl_;
    c.theme = theme;
    c.theme.motion_scale = 0;
    const bool dark = theme.bg.g < 0.5f;
    const bool active = state.enabled && (state.hovered || state.pressed || state.focused);
    const float cy = rect.y + rect.h * 0.5f;
    const float radius = std::min(rect.w, rect.h) * 0.5f;
    const auto white = lg::Color::Hex(0xffffff);
    // LiquidGlassUI 页面色：中性墨色与 List 选中胶囊的实色，不带蓝调。
    const auto ink = dark ? white : lg::Color::Hex(0x0b0b0c);
    const auto neutral = dark ? lg::Color::Hex(0x3c3c3e) : white;
    const auto accent = color.a > 0.0f ? color : lg::Color::Hex(0x237ff4);
    if (kind == GlassWidget::Lens && label == L"arrange") {
        // 格子本身是库的安静钮（lg::Button Quiet）：悬停时一滴玻璃从中心凝出、放大、边缘光跟着指针，
        // 按下有 GLOW，离开时缩回去——与画廊同一套弹簧；示意图画在它上面。
        Paint(painter, theme, material, GlassWidget::Quiet, rect, state, {}, 0.0f, 0, {});
        PaintArrangeDiagram(painter, c.root, material, rect, state, accent, static_cast<int>(std::lround(position)) - 1, dark);
        return true;
    }
    switch (kind) {
    case GlassWidget::Action: {
        auto lens = material;
        lens.shadow *= 0.46f;
        if (color.a > 0.0f) {
            lens = lg::Material::Tinted(color);
            lens.shadow *= 0.35f;
        }
        c.action.Render(painter, c.theme, rect, state, static_cast<int>(std::lround(position)), label, stops, lens);
        return true;
    }
    case GlassWidget::Lens: {
        // LiquidGlassUI Carousel::PaintLens 的同一组值。珠子底下本来就是画面，不取样页面背景
        // （那会把珠子染成页面的黑）：软影 → 霜（上亮下透）→ 底缘聚光 → 内凹高光 + 细亮边。
        lg::Rect r = rect;
        if (state.enabled && state.pressed) r = {r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, r.h - 2.0f};
        const float rad = std::min(r.w, r.h) * 0.5f;
        // position > 0：整颗珠子的透明度（画廊的翻页珠随指针淡入淡出）。
        const float a = (state.enabled ? 1.0f : 0.45f) * (position > 0.0f ? std::min(position, 1.0f) : 1.0f);
        const float lift = state.enabled && state.hovered ? 0.08f : 0.0f;
        const auto shade = lg::Color{0.0f, 0.02f, 0.06f, 1.0f};
        painter.FillRoundedRect({r.x - 0.5f, r.y + 1.5f, r.w + 1.0f, r.h + 1.0f}, rad + 0.5f, Opacity(shade, 0.16f * a));
        painter.PushOpacity(a);
        painter.PushRoundedClip(r, rad);
        if (color.a > 0.0f) painter.FillRoundedRect(r, rad, Opacity(color, 0.86f));
        painter.FillRoundedRectLinear(r, rad, Opacity(white, 0.30f + lift), Opacity(white, 0.10f + lift * 0.5f));
        // 底缘聚光：中心压在下沿外，只留一弯柔光（小珠上 Carousel 的 0.2 内停会缩成一个亮点）。
        painter.FillRoundedRectRadial(r, rad, {r.x + r.w * 0.5f, r.y + r.h + rad * 0.25f}, rad * 1.2f,
                                      Opacity(white, 0.16f), Opacity(white, 0.0f), 0.55f);
        painter.PopRoundedClip();
        painter.DrawInnerLight(r, rad, Opacity(white, 0.75f), Opacity(shade, 0.22f));
        painter.StrokeRoundedRect(r, rad, Opacity(white, 0.30f), 1.0f);
        painter.PopOpacity();
        return true;
    }
    case GlassWidget::Check:
        PaintRefinedCheck(painter, rect, state, dark, accent);
        return true;
    case GlassWidget::Radio:
        c.radio.AccentColor(accent);
        c.radio.Render(painter, theme, rect, state);
        if (!state.checked) {
            const auto edge = Opacity(active ? accent : ink, active ? 0.66f : state.enabled ? 0.32f : 0.17f);
            painter.StrokeRoundedRect(rect, radius, edge, 1.0f);
        }
        return true;
    case GlassWidget::Switch: {
        const float t = state.check_progress;
        if (state.enabled && t > 0.0f && t < 1.0f) {
            DrawTravellingSwitch(painter, c.root, rect, material, accent, dark, t);
        } else {
            c.toggle.On(t < 0 ? state.checked : t >= 0.5f).AccentColor(accent);
            c.toggle.Render(painter, theme, rect, state);
        }
        const lg::Rect track{rect.x, cy - 11.0f, rect.w, 22.0f};
        painter.DrawInnerLight(track, 11.0f, Opacity(white, active ? 0.72f : 0.38f), Opacity(ink, 0.17f));
        return true;
    }
    case GlassWidget::Slider:
        if (rect.w < 32.0f) return false;
        rect.y = cy - 12.5f;
        rect.h = 25.0f;
        // Keep the centre of the thumb over the same logical stop as hit testing.
        c.slider.Value((16.5f + std::max(0.0f, rect.w - 33.0f) *
                        std::clamp(position, 0.0f, 1.0f)) / rect.w).AccentColor(accent);
        c.slider.Render(painter, theme, rect, state);
        if (stops > 2) {
            for (int i = 0; i < stops; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(stops - 1);
                if (std::abs(t - position) * rect.w < 18.0f) continue;
                const float x = rect.x + 15.0f + (rect.w - 30.0f) * t;
                painter.FillRoundedRect({x - 1.3f, cy - 1.3f, 2.6f, 2.6f}, 1.3f,
                                        Opacity(t < position ? white : ink, 0.68f));
            }
        }
        return true;
    case GlassWidget::Progress:
        if (rect.w < 24.0f) return false;
        c.progress.AccentColor(accent).Value(std::clamp(position, 0.0f, 1.0f));
        c.progress.Render(painter, theme, rect, state);
        return true;
    // motion_scale=0 uses the library's slow periods. The phase is still
    // supplied by Pulse so its reduced-motion and pause policies win.
    case GlassWidget::Activity:
        if (rect.w < 24.0f) return false;
        c.activity.AccentColor(accent);
        c.activity.RenderCycle(painter, theme, rect, position, 1.6f * 3.0f);
        return true;
    case GlassWidget::Spinner:
        c.spinner.Color(accent);
        c.spinner.RenderCycle(painter, theme, rect, position, 0.9f * 3.0f);
        return true;
    case GlassWidget::Tag:
        c.swatch.Material(material);
        c.swatch.Value(color);
        c.swatch.Render(painter, theme, rect, state);
        return true;
    case GlassWidget::Search:
        // lg::Search 自己画悬停和按压；聚焦不再补一圈强调色描边（那是 Fluent 的焦点线），
        // 光标和库的玻璃本身就说明它在编辑。
        c.search.Render(painter, theme, rect, state);
        return true;
    case GlassWidget::Count:
        // 计数徽标与标签（分支 / 标记 / 键帽）：库的 lg::Badge。
        PaintTagBadge(c.count, painter, c.theme, rect, state, color.a > 0.0f ? color : accent, label, dark);
        return true;
    case GlassWidget::Chip:
        c.chip.Material(material);
        c.chip.Text(label);
        c.chip.Render(painter, theme, rect, state);
        return true;
    case GlassWidget::Divider:
        // Taller than wide: a vertical seam (column headers, toolbars).
        c.divider.Text(label).Vertical(rect.h > rect.w);
        c.divider.Render(painter, theme, rect, state);
        return true;
    case GlassWidget::Segmented: {
        // 带标签：任意 1..16 项，position = -1 表示都不选（没有液滴）。
        if (!label.empty() && (stops < 1 || stops > 16 || position < -1.0f || position >= static_cast<float>(stops)))
            return false;
        if (label.empty() && (stops < 2 || stops > 4 || position < 0.0f || position >= static_cast<float>(stops))) return false;
        if (!label.empty()) {
            // 带标签：整只库控件（玻璃液滴、库的字与字色、悬停、流动动画）都由库来画，
            // 宿主不再在上面叠自己的字和悬停块。label 是以 \n 分隔的各段文字。
            const lg::Rect box{rect.x - 4.0f, rect.y - 4.0f, rect.w + 8.0f, rect.h + 8.0f};
            const std::wstring key = LiveSegmented::KeyOf(label);
            int slot = c.FindSeg(box, key);
            const double now = NowSeconds();
            if (slot < 0) {
                slot = c.AllocSeg();
                c.segs[slot].used = true;
                c.theme.motion_scale = 0.0f;
                c.segs[slot].control->Material(material);
                c.segs[slot].control->Reset(label, static_cast<int>(position), box);
                c.segs[slot].t = now;
            }
            auto& sl = c.segs[slot];
            sl.control->Refresh(label);
            const float dt = static_cast<float>(std::clamp(now - sl.t, 0.0, 0.05));
            sl.t = now;
            sl.rect = box;
            lg::Point ptr{};
            HWND top = nullptr;
            const bool has_ptr = PointerUnits(painter, &top, &ptr);
            if (has_ptr) sl.hwnd = top;
            // 宿主把 Segmented 统一缩放成 36 单位高：标签按真实 12.5 DIP 换算回单位。
            static const float ws = (std::max)(1.0f, static_cast<float>(pulse::compat::MonitorDpi(
                                        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY))) / 96.0f);
            const float k = painter.Scale() > 0.0f ? painter.Scale() / ws : 1.0f;
            const bool down = (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
            sl.control->Material(material);
            c.theme.motion_scale = SystemMotion();
            const int live_state = sl.control->Frame(painter, c.theme, box, state.enabled, static_cast<int>(position),
                                                     has_ptr, ptr, down, 12.5f / k, dt);
            c.theme.motion_scale = 0.0f;
            if (live_state) RequestFrame(sl.hwnd, live_state == 1);
            return true;
        }
        auto& control = stops == 2 ? c.pair : stops == 3 ? c.triple : c.quad;
        control.Material(material);
        // The kit reserves 4 DIP around its track. Pulse hit tests use the track itself.
        control.Select(static_cast<int>(position));
        control.Render(painter, theme, {rect.x - 4.0f, rect.y - 4.0f, rect.w + 8.0f, rect.h + 8.0f}, state);
        return true;
    }
    case GlassWidget::Field: {
        if (rect.w < 32.0f) return false;
        // 精修输入框：浅浅凹下去的一片玻璃（上缘内影、下缘回光、发丝边），
        // 深色里是透亮的薄片，不再是 lg::Input 采样出来的黑底；浅色里不是刺白的实底。
        const auto shade = lg::Color{0.02f, 0.04f, 0.10f, 1.0f};
        const bool hot = state.enabled && state.hovered;
        const bool focus = state.enabled && state.focused;
        // 宿主把 Field 统一缩放成 32 单位高（scale = h / 32）：换算回真实 DIP，
        // 才能分清单行（胶囊）与多行（12 DIP 圆角片），并让发丝边保持 1 DIP。
        static const float ws = (std::max)(1.0f, static_cast<float>(pulse::compat::MonitorDpi(
                                    MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY))) / 96.0f);
        const float k = painter.Scale() > 0.0f ? painter.Scale() / ws : 1.0f;   // 1 单位 = k DIP
        const bool multiline = rect.h * k > 44.0f;
        const float rad = multiline ? 12.0f / k : radius;
        const float lw = 1.0f / k;
        painter.PushOpacity(state.enabled ? 1.0f : 0.5f);
        if (dark) {
            painter.FillRoundedRectLinear(rect, rad, Opacity(white, focus ? 0.075f : hot ? 0.07f : 0.05f),
                                          Opacity(white, focus ? 0.10f : hot ? 0.095f : 0.075f));
        } else {
            painter.FillRoundedRectLinear(rect, rad, Opacity(white, focus ? 0.78f : hot ? 0.66f : 0.52f),
                                          Opacity(white, focus ? 0.90f : hot ? 0.82f : 0.72f));
        }
        painter.DrawInnerLight(rect, rad, Opacity(shade, dark ? 0.32f : 0.07f), Opacity(white, dark ? 0.08f : 0.85f));
        const lg::Color edge = focus ? Opacity(accent, 0.85f)
                             : dark ? Opacity(white, hot ? 0.18f : 0.12f) : Opacity(shade, hot ? 0.16f : 0.11f);
        painter.StrokeRoundedRect({rect.x + 0.5f * lw, rect.y + 0.5f * lw, rect.w - lw, rect.h - lw}, rad - 0.5f * lw,
                                  edge, (focus ? 1.4f : 1.0f) * lw);
        if (focus) painter.DrawGlow(rect, rad, Opacity(accent, 0.16f), 0.35f / k);
        painter.PopOpacity();
        return true;
    }
    case GlassWidget::Sheet: {
        auto finish = material;
        finish.shadow *= 0.36f;
        c.sheet.Render(painter, theme, finish, rect, std::min(21.0f, radius), dark ? 0.58f : 0.68f);
        return true;
    }
    case GlassWidget::Track:
        if (label == L"gauge" || label == L"step" || label == L"groove") {
            // LiquidGlassUI Gauge / Steps 的凹槽、液体和实色玻璃珠（gauge.cpp / steps.cpp 的同一组值）。
            // Track 是板内允许的平面件，所以借它的名字走。color = 液体色（a = 0 用强调色）。
            //   gauge：rect 是环的外框，position = 0..1 的值；270° 凹槽，液体从左下流到当前值，前头一颗珠。
            //   step：rect 是珠位，stops = 0 未到（淡凹坑）、1 当前（实色珠 + 柔光）、2 完成（实色珠 + ✓）。
            //   groove：rect 是珠与珠之间的凹槽（横竖都行），position = 0..1 从起点流进去的液体。
            const float a = state.enabled ? 1.0f : 0.4f;
            const lg::Color well = dark ? lg::Color{1, 1, 1, 0.08f} : lg::Color{0.10f, 0.14f, 0.24f, 0.07f};
            const lg::Color spec = dark ? lg::Color{1, 1, 1, 0.07f} : lg::Color{1, 1, 1, 0.85f};
            const lg::Color shade = dark ? lg::Color{0, 0, 0, 0.45f} : lg::Color{0.10f, 0.14f, 0.24f, 0.10f};
            const auto bead = [&](lg::Rect b, lg::Color tone, float rest) {
                const float br = std::min(b.w, b.h) * 0.5f;
                painter.FillRoundedRect(b, br, Fade(tone, a));
                lg::GlassPaint g;
                g.shape = {b, br};
                g.material = lg::Material::Tinted(tone);
                g.rest_height = rest;
                g.dark = dark;
                g.surface = theme.bg;
                g.alpha = a;
                lg::PaintGlass(painter, c.root, g);
            };
            if (label == L"gauge") {
                constexpr float kStart = 135.0f, kSweep = 270.0f, kPi = 3.14159265f;
                const float T = std::clamp(rect.w * 0.11f, 4.0f, 14.0f);
                const lg::Point ctr{rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f};
                const float r = std::min(rect.w, rect.h) * 0.5f - T * 0.5f - 3.0f;
                painter.DrawArc(ctr, r, kStart, kSweep, Fade(well, a), T);
                painter.DrawArc(ctr, r - T * 0.5f + 1.0f, kStart, kSweep, Fade(shade, a), 1.4f);
                painter.DrawArc(ctr, r + T * 0.5f - 0.8f, kStart, kSweep, Fade(spec, a), 1.2f);
                const float v = std::clamp(position, 0.0f, 1.0f);
                if (v > 0.0005f) painter.DrawArc(ctr, r, kStart, kSweep * v, Fade(accent, a), std::max(2.0f, T - 4.0f));
                const float ang = (kStart + kSweep * v) * kPi / 180.0f;
                const float br = T * 0.5f + 2.0f;
                bead({ctr.x + r * std::cos(ang) - br, ctr.y + r * std::sin(ang) - br, br * 2.0f, br * 2.0f}, accent, T * 2.0f + 6.0f);
                return true;
            }
            if (label == L"groove") {
                const bool vertical = rect.h > rect.w;
                const float gr = std::min(rect.w, rect.h) * 0.5f;
                painter.FillRoundedRect(rect, gr, Fade(well, a));
                painter.DrawInnerLight(rect, gr, Fade(spec, a), Fade(shade, a));
                const float v = std::clamp(position, 0.0f, 1.0f);
                if (v > 0.01f) {
                    const lg::Rect liquid = vertical ? lg::Rect{rect.x, rect.y, rect.w, rect.h * v}
                                                     : lg::Rect{rect.x, rect.y, rect.w * v, rect.h};
                    painter.FillRoundedRect(liquid, gr, Fade(accent, a));
                }
                return true;
            }
            const float R = std::min(rect.w, rect.h) * 0.5f;
            const lg::Rect node{rect.x + rect.w * 0.5f - R, rect.y + rect.h * 0.5f - R, R * 2.0f, R * 2.0f};
            if (stops <= 0) {
                painter.FillRoundedRect(node, R, Fade(well, a));
                painter.DrawInnerLight(node, R, Fade(spec, a), Fade(shade, a));
                return true;
            }
            if (stops == 1) painter.DrawGlow(node, R, Fade(accent, 0.30f * a), 0.6f);
            bead(node, accent, 28.0f);
            if (stops >= 2) {
                const float ic = R * 1.1f;
                lg::DrawIcon(painter, lg::Icon::Check, {node.x + R - ic * 0.5f, node.y + R - ic * 0.5f, ic, ic},
                             Fade(white, a), 2.2f);
            }
            return true;
        }
        if (label == L"swatch") {
            // 取色盘的一颗色珠：LiquidGlassUI ColorPicker 的实色玻璃珠（实色底 + Tinted 玻璃只加光）。
            //   color = 色，position = 选中环 0..1（白环 + 同色柔光），state.pressed 按下。
            const float br = std::min(rect.w, rect.h) * 0.5f;
            const lg::Color tone = color.a > 0.0f ? color : accent;
            const float ring = std::clamp(position, 0.0f, 1.0f);
            const auto deep = lg::Color{0.0f, 0.02f, 0.06f, 1.0f};
            painter.FillRoundedRect({rect.x, rect.y + 0.8f, rect.w, rect.h}, br, Opacity(deep, dark ? 0.40f : 0.16f));
            // 实色珠：上亮下沉的体积 + 顶部一弯镜面高光 + 内沿光，保持原色饱和（不叠会发灰的 Tinted 层）。
            const auto lift = [&](float k) {
                return lg::Color{tone.r + (1.0f - tone.r) * k, tone.g + (1.0f - tone.g) * k, tone.b + (1.0f - tone.b) * k, 1.0f};
            };
            const lg::Color low{tone.r * 0.86f, tone.g * 0.86f, tone.b * 0.86f, 1.0f};
            painter.FillRoundedRectLinear(rect, br, lift(0.22f), low);
            painter.FillRoundedRectLinear({rect.x + rect.w * 0.2f, rect.y + rect.h * 0.07f, rect.w * 0.6f, rect.h * 0.4f},
                                          rect.h * 0.2f, Opacity(white, 0.70f), Opacity(white, 0.0f));
            painter.DrawInnerLight(rect, br, Opacity(white, 0.55f), Opacity(deep, 0.22f));
            if (state.pressed) painter.FillRoundedRect(rect, br, Opacity(deep, 0.12f));
            if (ring > 0.01f) {
                const float w = 1.5f, o = w * 1.4f;
                painter.StrokeRoundedRect({rect.x - o, rect.y - o, rect.w + o * 2.0f, rect.h + o * 2.0f}, br + o,
                                          Opacity(white, ring), w);
            }
            return true;
        }
        if (label == L"well") {
            // 取色盘的底：一口浅浅的玻璃凹盆（上沿暗、下沿亮，与 Gauge / Slider 的凹槽同一套颜色）。
            const float R = std::min(rect.w, rect.h) * 0.5f;
            const auto deep = dark ? lg::Color{0, 0, 0, 1} : lg::Color{0.10f, 0.14f, 0.24f, 1};
            painter.FillRoundedRect(rect, R, dark ? lg::Color{1, 1, 1, 0.05f} : lg::Color{0.10f, 0.14f, 0.24f, 0.05f});
            painter.DrawInnerLight(rect, R, Opacity(deep, dark ? 0.55f : 0.14f), Opacity(white, dark ? 0.10f : 0.95f));
            painter.StrokeRoundedRect(rect, R, dark ? Opacity(white, 0.09f) : Opacity(white, 0.9f), 1.0f);
            return true;
        }
        if (label == L"emptyart") {
            // 空状态插图，按液态玻璃重画。rect = 插图框，color = 强调色，position = 整体不透明度。
            //   stops 0：空文件夹（512:360）——强调色玻璃背板 + 一张纸 + 清透玻璃前袋，旁边浮几颗水珠。
            //   stops 1：详情面板「未选择」（320:240）——强调色玻璃文件块 + 一张清透玻璃信息卡（三行属性）。
            const float a = position > 0.0f ? std::min(position, 1.0f) : 1.0f;
            const float u = rect.h / 125.0f;
            const float cx = rect.x + rect.w * 0.5f;
            const lg::Color tone = color.a > 0.0f ? lg::Color{color.r, color.g, color.b, 1.0f} : lg::Color::Hex(0x237ff4);
            const auto deep = lg::Color{0.0f, 0.02f, 0.06f, 1.0f};
            const auto slate = lg::Color{0.10f, 0.14f, 0.24f, 1.0f};
            const lg::Color paper = dark ? lg::Color::Hex(0xe9edf5) : white;
            const auto lift = [&](float k) {
                return lg::Color{tone.r + (1.0f - tone.r) * k, tone.g + (1.0f - tone.g) * k, tone.b + (1.0f - tone.b) * k, 1.0f};
            };
            // 强调色实色玻璃块（上亮下沉 + Tinted 玻璃只加光）
            const auto tinted = [&](lg::Rect r, float rad) {
                painter.FillRoundedRectLinear(r, rad, lift(0.45f), lift(0.08f));
                lg::GlassPaint g;
                g.shape = {r, rad};
                g.material = lg::Material::Tinted(tone);
                g.rest_height = std::min(r.h, 48.0f);
                g.dark = dark;
                g.surface = theme.bg;
                lg::PaintGlass(painter, c.root, g);
            };
            // 清透玻璃片：不再用会糊成奶白的磨砂材质，身后的东西直接透出来，只罩一层很薄的亮面 + 内沿光 + 发丝边
            const auto clear = [&](lg::Rect r, float rad) {
                painter.FillRoundedRect({r.x, r.y + 2.0f * u, r.w, r.h}, rad, Opacity(deep, dark ? 0.22f : 0.06f));
                painter.FillRoundedRectLinear(r, rad, Opacity(white, dark ? 0.16f : 0.42f), Opacity(white, dark ? 0.05f : 0.14f));
                painter.FillRoundedRectLinear({r.x + 2.0f * u, r.y + 1.5f * u, r.w - 4.0f * u, std::min(r.h * 0.42f, 18.0f * u)},
                                              std::max(1.0f, rad - 2.0f * u), Opacity(white, dark ? 0.16f : 0.55f), Opacity(white, 0.0f));
                painter.DrawInnerLight(r, rad, Opacity(white, dark ? 0.45f : 1.0f), Opacity(deep, dark ? 0.30f : 0.08f));
                painter.StrokeRoundedRect(r, rad, dark ? Opacity(white, 0.22f) : Opacity(white, 0.95f), 1.0f);
            };
            const auto drop = [&](float x, float y, float d, bool accent_drop) {
                const lg::Rect r{x - d * 0.5f, y - d * 0.5f, d, d};
                const float rad = d * 0.5f;
                painter.FillRoundedRect({r.x, r.y + 1.2f * u, r.w, r.h}, rad, Opacity(deep, dark ? 0.30f : 0.08f));
                if (accent_drop) {
                    tinted(r, rad);
                    return;
                }
                painter.FillRoundedRectLinear(r, rad, Opacity(white, dark ? 0.20f : 0.80f), Opacity(white, dark ? 0.05f : 0.30f));
                painter.DrawInnerLight(r, rad, Opacity(white, dark ? 0.50f : 1.0f), Opacity(deep, dark ? 0.30f : 0.10f));
                painter.StrokeRoundedRect(r, rad, dark ? Opacity(white, 0.16f) : Opacity(slate, 0.10f), 0.75f);
            };
            const lg::Color line = Opacity(slate, 0.16f);
            painter.PushOpacity(a);
            if (stops == 1) {
                const float bw = 50.0f * u, bh = 62.0f * u;           // 文件块
                const float cw = 96.0f * u, ch = 62.0f * u;           // 信息卡
                const float total = bw * 0.62f + cw;
                const float bx = cx - total * 0.5f, by = rect.y + 18.0f * u;
                const lg::Rect block{bx, by, bw, bh};
                const lg::Rect card{bx + bw * 0.62f, by + 26.0f * u, cw, ch};
                painter.FillRoundedRectRadial({bx - 6.0f * u, card.y + ch - 6.0f * u, total + 12.0f * u, 14.0f * u}, 7.0f * u,
                                              {cx, card.y + ch + 1.0f * u}, total * 0.55f,
                                              Opacity(deep, dark ? 0.42f : 0.12f), Opacity(deep, 0.0f), 0.0f);
                tinted(block, 12.0f * u);
                // 文件块上的折角与两道白线
                painter.FillRoundedRect({block.x + bw - 16.0f * u, block.y + 5.0f * u, 11.0f * u, 11.0f * u}, 3.5f * u, Opacity(white, 0.55f));
                painter.FillRoundedRect({block.x + 9.0f * u, block.y + 12.0f * u, bw * 0.38f, 4.0f * u}, 2.0f * u, Opacity(white, 0.75f));
                painter.FillRoundedRect({block.x + 9.0f * u, block.y + 21.0f * u, bw * 0.24f, 4.0f * u}, 2.0f * u, Opacity(white, 0.55f));
                clear(card, 14.0f * u);
                for (int row = 0; row < 3; ++row) {
                    const float y = card.y + 14.0f * u + row * 15.0f * u;
                    const lg::Rect dot{card.x + 12.0f * u, y - 1.5f * u, 7.0f * u, 7.0f * u};
                    if (row == 0) tinted(dot, 3.5f * u);
                    else painter.FillRoundedRect(dot, 3.5f * u, Opacity(dark ? white : slate, dark ? 0.30f : 0.18f));
                    const lg::Color l = dark ? Opacity(white, row == 0 ? 0.55f : 0.30f) : Opacity(slate, row == 0 ? 0.30f : 0.16f);
                    painter.FillRoundedRect({card.x + 25.0f * u, y, cw * (row == 0 ? 0.50f : row == 1 ? 0.62f : 0.40f), 4.0f * u}, 2.0f * u, l);
                }
                drop(card.x + cw + 8.0f * u, card.y - 10.0f * u, 12.0f * u, false);
                drop(card.x + cw + 16.0f * u, card.y + 8.0f * u, 7.0f * u, true);
                drop(block.x - 7.0f * u, block.y + 6.0f * u, 6.0f * u, false);
                painter.PopOpacity();
                return true;
            }
            const float fw = 104.0f * u, fh = 78.0f * u;
            const float fx = cx - fw * 0.5f - 10.0f * u, fy = rect.y + 20.0f * u;
            const lg::Rect tab{fx, fy, 40.0f * u, 18.0f * u};
            const lg::Rect back{fx, fy + 8.0f * u, fw, fh - 8.0f * u};
            const lg::Rect sheet{fx + 12.0f * u, fy + 1.0f * u, fw - 30.0f * u, 46.0f * u};
            const lg::Rect front{fx - 3.0f * u, fy + 32.0f * u, fw + 6.0f * u, fh - 30.0f * u};
            painter.FillRoundedRectRadial({fx - 8.0f * u, fy + fh - 2.0f * u, fw + 16.0f * u, 14.0f * u}, 7.0f * u,
                                          {cx - 10.0f * u, fy + fh + 5.0f * u}, fw * 0.55f,
                                          Opacity(deep, dark ? 0.45f : 0.14f), Opacity(deep, 0.0f), 0.0f);
            painter.FillRoundedRect(tab, 7.0f * u, lift(0.45f));
            tinted(back, 12.0f * u);
            painter.FillRoundedRect({sheet.x, sheet.y + 1.5f * u, sheet.w, sheet.h}, 6.0f * u, Opacity(deep, 0.14f));
            painter.FillRoundedRect(sheet, 6.0f * u, paper);
            painter.FillRoundedRect({sheet.x + 10.0f * u, sheet.y + 10.0f * u, sheet.w * 0.55f, 4.0f * u}, 2.0f * u, line);
            painter.FillRoundedRect({sheet.x + 10.0f * u, sheet.y + 19.0f * u, sheet.w * 0.36f, 4.0f * u}, 2.0f * u, line);
            clear(front, 14.0f * u);
            drop(fx + fw + 12.0f * u, fy + 4.0f * u, 16.0f * u, false);
            drop(fx + fw + 22.0f * u, fy + 26.0f * u, 9.0f * u, true);
            drop(fx + fw + 1.0f * u, fy - 9.0f * u, 6.0f * u, false);
            drop(fx - 4.0f * u, fy - 4.0f * u, 6.0f * u, false);
            painter.PopOpacity();
            return true;
        }
        if (label == L"tip") {
            // LiquidGlassUI TeachingTip（teaching_tip.cpp Draw）：强调色实色玻璃小珠（d 12）贴在气泡下沿，
            // 和磨砂面板之间留一道液体细颈（smooth-min 融合，k = 24 × 0.9，颈宽 12 × 2.12）。面板本身由
            // Pulse 的浮层玻璃画，所以分两遍：stops 0 = 只画细颈（面板之前，按颈带裁剪的融合磨砂），
            // stops 1 = 珠子（面板之后）。rect = 气泡，position = 珠心离气泡左缘（DIP），color = 强调色。
            constexpr float kBead = 12.0f, kGap = 3.0f, kPanelR = 20.0f;
            const float bx = rect.x + std::clamp(position, kPanelR + kBead, rect.w - kPanelR - kBead);
            const lg::Rect bead{bx - kBead * 0.5f, rect.y + rect.h + kGap, kBead, kBead};
            const lg::GlassShape bead_shape{bead, kBead * 0.5f};
            const lg::GlassShape panel_shape{rect, kPanelR};
            const float k = 24.0f * 0.9f, neck_w = kBead * 2.12f;
            if (stops == 0) {
                lg::Material base = material;
                base.tint = 0.6f;
                base.tinted = false;
                base.color = {dark ? 0.0f : 1.0f, dark ? 0.0f : 1.0f, dark ? 0.0f : 1.0f, 0.0f};
                base.saturation = 1.5f;
                base.dispersion = 0.0f;
                base.cursor_light = false;
                base.line = dark ? lg::Color{1, 1, 1, 0.79f * 0.3f} : lg::Color{0, 0, 0, 0.08f * 0.3f};
                lg::GlassPaint p;
                p.shape = panel_shape;
                p.material = base;
                p.dark = dark;
                p.surface = theme.bg;
                p.has_lens = true;
                p.neighbors = &bead_shape;
                p.neighbor_count = 1;
                p.smooth_k = k;
                p.neck_x = bx;
                p.neck_w = neck_w;
                lg::kit::LayerLook look;
                look.tint = 0.6f;
                look.refraction = base.refraction;
                look.dispersion = 0.0f;
                look.light = 0.0f;
                look.shadow = 0.0f;
                p.lens = lg::kit::LayerLens(48.0f, 0.0f, look);
                p.lens.blur_center = 0.89f * base.frost_lod;
                p.lens.blur_edge = std::min(1.0f, 0.89f * 1.15f) * base.frost_lod;
                p.lens.bend_curve = 12.0f;
                p.lens.bend_depth = 0.7f;
                p.lens.shadow_opacity = 0.0f;
                // 只要颈：面板下沿往上一点到珠子中线，面板自己随后盖上。
                const lg::Rect band{bx - neck_w, rect.y + rect.h - 2.0f, neck_w * 2.0f, kGap + kBead * 0.5f + 2.0f};
                painter.PushRoundedClip(band, 0.0f);
                const bool ok = lg::PaintGlass(painter, c.root, p);
                painter.PopRoundedClip();
                return ok;
            }
            const float rad = kBead * 0.5f;
            painter.FillRoundedRect(bead, rad, accent);   // 实色底：玻璃只加光，不洗白
            lg::GlassPaint g;
            g.shape = bead_shape;
            g.material = material;
            g.material.optics = lg::GlassOptics::Kit;
            g.material.tinted = true;
            g.material.color = accent;
            g.rest_height = kBead * 2.0f;
            g.dark = dark;
            g.surface = theme.bg;
            lg::kit::LayerLook look;
            look.tint = g.material.tint;
            look.refraction = g.material.refraction;
            look.dispersion = g.material.dispersion;
            look.magnify = g.material.magnify;
            look.light = g.material.light;
            look.shadow = g.material.shadow;
            look.clear_blur = g.material.clear_blur;
            look.clear_blur_edge = g.material.clear_blur_edge;
            g.has_lens = true;
            g.lens = lg::kit::LayerLens(g.rest_height, 0.0f, look);
            lg::PaintGlass(painter, c.root, g);
            return true;
        }
        if (label == L"crumb" || label == L"bead") {
            // bead：LiquidGlassUI IconView 的 Bead（空状态的徽记，position = 1），同一套外观。
            // LiquidGlassUI Breadcrumb 的清透玻璃胶囊（breadcrumb.cpp Draw）。悬停胶囊落在地址栏的玻璃
            // 字段里，那里不再叠一层取样玻璃，所以只画胶囊的光学外观：软影 → 霜 → 内凹高光 + 细亮边。
            //   position = 出现程度 0..1（水珠 → 横向展开到字宽，k = 0.55 + 0.45 g）；滑动的拉长由 Pulse 的
            //   GlidePlate 给出（rect 已经形变）。state.pressed：膨胀 1.18 倍（按住）。
            const float g = std::clamp(position, 0.0f, 1.0f);
            if (g <= 0.01f) return true;
            const float k = 0.55f + 0.45f * g;
            const float swell = state.pressed ? 1.06f : 1.0f;
            const float h = rect.h * k * swell;
            const float w = std::max(h, rect.w * k * swell);
            const lg::Rect r{rect.x + (rect.w - w) * 0.5f, cy - h * 0.5f, w, h};
            const float rad = h * 0.5f;
            const float a = (state.enabled ? 1.0f : 0.4f) * g;
            const auto shade = dark ? lg::Color{0, 0, 0, 1} : lg::Color{0.10f, 0.14f, 0.24f, 1};
            painter.FillRoundedRect({r.x, r.y + 1.0f, r.w, r.h}, rad, Opacity(shade, (dark ? 0.30f : 0.07f) * a));
            painter.PushOpacity(a);
            painter.PushRoundedClip(r, rad);
            painter.FillRoundedRectLinear(r, rad, Opacity(white, dark ? 0.16f : 0.62f), Opacity(white, dark ? 0.06f : 0.30f));
            painter.FillRoundedRectRadial(r, rad, {r.x + r.w * 0.5f, r.y + r.h + rad * 0.3f}, std::max(r.w * 0.6f, rad * 1.4f),
                                          Opacity(white, dark ? 0.10f : 0.35f), Opacity(white, 0.0f), 0.55f);
            painter.PopRoundedClip();
            painter.DrawInnerLight(r, rad, Opacity(white, dark ? 0.40f : 0.95f), Opacity(shade, dark ? 0.35f : 0.10f));
            painter.StrokeRoundedRect(r, rad, dark ? Opacity(white, 0.16f) : Opacity(shade, 0.09f), 0.75f);
            painter.PopOpacity();
            return true;
        }
        if (label == L"lens") {
            // LiquidGlassUI Tabs 的透镜（tabs.cpp Draw）：静止是平的高亮（Pulse 自己画），换选时高亮
            // 离开原位膨胀成清透玻璃（宽 +12%、高 +35%），落位后变回平的高亮并闪一下光。
            //   rect = 高亮此刻的位置，position = 张开程度 pc 0..1，color.a = 落位闪光 0..1（pc = 0 时）。
            const float pc = std::clamp(position, 0.0f, 1.0f);
            const float corner0 = std::min(12.0f, rect.h * 0.5f);
            if (pc <= 0.02f) {
                if (color.a <= 0.0f) return false;
                const float f = std::clamp(color.a, 0.0f, 1.0f);
                painter.FillRoundedRect(rect, corner0, Opacity(white, (dark ? 0.10f : 0.55f) * f));
                painter.DrawInnerLight(rect, corner0, Opacity(white, (dark ? 0.55f : 1.0f) * f), lg::Color{0, 0, 0, 0});
                return true;
            }
            const auto lerp = [](float x, float y, float t) { return x + (y - x) * t; };
            const float hx = rect.w * 0.5f * (1.0f + 0.12f * pc), hy = rect.h * 0.5f * (1.0f + 0.35f * pc);
            const lg::Rect lr{rect.x + rect.w * 0.5f - hx, cy - hy, hx * 2.0f, hy * 2.0f};
            const float corner = std::min(corner0 * (1.0f + 0.35f * pc), std::min(lr.w, lr.h) * 0.5f);
            constexpr float kOptionUnits = 80.0f, kOptics = kOptionUnits * 1.35f / 120.0f;
            const float frost = 1.0f - pc;
            const float bevel = lerp(kOptionUnits * 0.42f, 62.0f * kOptics, pc);
            lg::kit::Lens l;
            l.unit = rect.h / kOptionUnits;
            l.hx = lr.w * 0.5f / std::max(l.unit, 1e-3f);
            l.hy = lr.h * 0.5f / std::max(l.unit, 1e-3f);
            l.bevel = std::min(bevel, corner / std::max(l.unit, 1e-3f) * 1.2f);
            l.band = bevel * 0.35f;
            l.refract = lerp(6.0f, 37.0f, pc) * kOptics * lerp(0.06f, 1.0f, pc);
            l.mag = 0.12f * pc;
            l.disp = 0.12f * pc;
            l.blur_center = lerp(0.35f, 4.0f, frost);
            l.blur_edge = lerp(2.2f, 4.0f, frost);
            l.frost = frost;
            l.shadow_opacity = 0.12f * lerp(0.55f, 1.0f, pc);
            l.shadow_softness = 34.0f * kOptics * lerp(0.6f, 1.0f, pc);
            l.shadow_offset = 22.0f * kOptics * lerp(0.5f, 1.0f, pc);
            l.rim = 0.55f * pc;
            l.caustic = 0.08f * pc;
            l.inner = 0.1f * pc;
            l.top_refl = 0.3f * pc;
            l.top_base = 0.02f * pc;
            l.fresnel = 0.02f;
            l.edge_clear = 0.0f;
            l.runtime_palette = false;
            const lg::Color hl = dark ? lg::Color{0.251f, 0.251f, 0.251f, 1.0f} : lg::Color{1, 1, 1, 1};
            lg::GlassPaint g;
            g.shape = {lr, corner};
            g.material = material;
            g.material.optics = lg::GlassOptics::Kit;
            g.material.tinted = false;
            g.material.color = hl;
            g.has_lens = true;
            g.lens = l;
            g.mode = lg::KitMode::Refract;
            g.press = pc;
            g.dark = dark;
            g.surface = theme.bg;
            if (!lg::PaintGlass(painter, c.root, g)) {
                painter.FillRoundedRect(lr, corner, Opacity(hl, dark ? 0.75f : 0.85f));
                painter.DrawInnerLight(lr, corner, Opacity(white, dark ? 0.30f : 0.9f), Opacity(lg::Color{0, 0, 0, 1}, 0.10f));
            }
            return true;
        }
        if (label == L"basin") {
            // LiquidGlassUI DropZone 的盆（drop_zone.cpp Draw 第 1–4 步）。Track 是板内允许的平面件，
            // 所以拖放区借它的名字走：position = 液面 0..1，check_progress = 描边 / 柔光 0..1，
            // stops = 圆角（0.1 DIP），color = 液体色。静止：浅凹的盆（上沿暗、下沿亮）+ 虚线；
            // 拖进：强调色液体涌上来，波浪液面上一道沿波走的光，虚线收成实线强调色描边。
            const float rim = std::clamp(state.check_progress, 0.0f, 1.0f);
            const float level = std::max(0.0f, position);
            const float rad = std::min(stops > 0 ? static_cast<float>(stops) * 0.1f : 22.0f, radius);
            const float a = state.enabled ? 1.0f : 0.4f;
            if (rim > 0.01f) painter.DrawGlow(rect, rad, Fade(accent, (dark ? 0.26f : 0.20f) * rim * a), 0.8f);
            const lg::Color well = dark ? lg::Color{1, 1, 1, 0.035f} : lg::Color{0.10f, 0.14f, 0.24f, 0.045f};
            painter.FillRoundedRect(rect, rad, Fade(well, a));
            if (rim > 0.01f) painter.FillRoundedRect(rect, rad, Fade(accent, 0.05f * rim * a));
            const lg::Color lip_dark = dark ? lg::Color{0, 0, 0, 0.42f} : lg::Color{0.10f, 0.14f, 0.24f, 0.10f};
            const lg::Color lip_light = dark ? lg::Color{1, 1, 1, 0.08f} : lg::Color{1, 1, 1, 0.85f};
            painter.DrawInnerLight(rect, rad, Fade(lip_dark, a), Fade(lip_light, a));
            if (level > 0.003f) {
                // 波相位按时钟走（Pulse 只在拖动时重画，静止零开销）。
                const float phase = static_cast<float>(GetTickCount64() % 2617994ull) * 0.0024f;
                painter.PushRoundedClip(rect, rad);
                const float surface = rect.y + rect.h - std::min(level, 1.2f) * rect.h;
                const float amp = std::min(3.6f, rect.h * 0.07f) *
                    std::clamp(level / 0.12f, 0.0f, 1.0f) * (1.0f - 0.6f * std::clamp((level - 0.9f) / 0.18f, 0.0f, 1.0f));
                constexpr int kN = 40;
                lg::Point pts[kN + 3];
                for (int i = 0; i <= kN; ++i) {
                    const float x = rect.x - 2.0f + (rect.w + 4.0f) * static_cast<float>(i) / kN;
                    const float u = (x - rect.x) / 160.0f * 6.2831853f;
                    pts[i] = {x, surface + amp * (std::sin(u + phase) * 0.7f + std::sin(u * 1.9f - phase * 1.3f) * 0.3f)};
                }
                pts[kN + 1] = {rect.x + rect.w + 2.0f, rect.y + rect.h + 2.0f};
                pts[kN + 2] = {rect.x - 2.0f, rect.y + rect.h + 2.0f};
                painter.FillPolygonLinear(pts, kN + 3, Fade(accent, (dark ? 0.30f : 0.26f) * a), Fade(accent, 0.08f * a),
                                          surface - amp, rect.y + rect.h);
                const lg::Color shine = dark ? lg::Color{0.80f, 0.86f, 1.0f, 1.0f} : white;
                painter.StrokeOpenPolyline(pts, kN + 1, Fade(shine, (dark ? 0.55f : 0.85f) * a), 1.3f);
                painter.PopRoundedClip();
            }
            const lg::Rect edge{rect.x + 0.75f, rect.y + 0.75f, rect.w - 1.5f, rect.h - 1.5f};
            const lg::Color dash = dark ? lg::Color{1, 1, 1, 0.22f} : lg::Color{0.10f, 0.14f, 0.24f, 0.24f};
            if (rim < 0.99f) painter.StrokeDashedRoundedRect(edge, rad - 0.75f, Fade(dash, (1.0f - rim) * a), 1.5f);
            if (rim > 0.01f) painter.StrokeRoundedRect(edge, rad - 0.75f, Fade(accent, 0.85f * rim * a), 1.5f);
            return true;
        }
        painter.FillRoundedRect(rect, radius, Opacity(ink, dark ? 0.12f : 0.08f));
        painter.StrokeRoundedRect(rect, radius, Opacity(white, dark ? 0.17f : 0.45f), 0.85f);
        return true;
    case GlassWidget::Segment:
        if (!state.selected && !state.checked && !active) return true;
        if (state.selected || state.checked) {
            c.segment.Material(material);
            c.segment.Render(painter, theme, {rect.x - 7.0f, cy - 20.0f, rect.w + 14.0f, 40.0f}, state);
            return true;
        }
        break;
    case GlassWidget::Menu:
    case GlassWidget::Tooltip:
    case GlassWidget::Card:
    case GlassWidget::MenuItem: {
        if (kind == GlassWidget::MenuItem && !active && !state.selected && !state.checked) return true;
        const bool panel = kind == GlassWidget::Menu || kind == GlassWidget::Tooltip;
        const float r = std::min(radius, panel ? (position > 0 ? position :
            kind == GlassWidget::Tooltip ? 8.0f : 14.0f) :
            kind == GlassWidget::Card && position > 0 ? position : 10.0f);
        const bool item = kind == GlassWidget::MenuItem;
        const bool toned = kind == GlassWidget::Card && color.a > 0;
        const auto tint = (item || toned) && color.a > 0 ? color : neutral;
        if (panel) {
            // lg::Popup 的弹出面：pane 玻璃（60% 中性色、磨砂、0.3px 细线），没有自己的光、没有内高光。
            const bool composited = kind == GlassWidget::Menu && state.selected;
            const lg::Color hair = dark ? lg::Color{1, 1, 1, 0.20f} : lg::Color{0, 0, 0, 0.075f};
            const lg::Rect edge{rect.x + 0.25f, rect.y + 0.25f, rect.w - 0.5f, rect.h - 0.5f};
            bool glass = false;
            if (!composited) {
                lg::Material m = material;
                m.optics = lg::GlassOptics::Kit;
                m.tint = 0.6f;
                m.tinted = false;
                // 暗页不用自动的黑（Pulse 的暗窗透着深蓝灰的壁纸，60% 黑会压成一块黑板）：用菜单
                // 合成底同一种石墨灰 #1c1c1e 一系，略提亮，弹出面在窗口里和独立菜单看起来是一样的。
                m.color = dark ? lg::Color{0.13f, 0.135f, 0.155f, 1.0f} : lg::Color{1.0f, 1.0f, 1.0f, 0.0f};
                m.saturation = 1.5f;
                m.dispersion = 0.0f;
                m.cursor_light = false;
                m.line = dark ? lg::Color{1, 1, 1, 0.79f * 0.3f} : lg::Color{0, 0, 0, 0.08f * 0.3f};
                lg::GlassPaint g;
                g.shape = {rect, r};
                g.material = m;
                g.dark = dark;
                g.surface = theme.bg;
                g.has_lens = true;
                lg::kit::LayerLook look;
                look.tint = 0.6f;
                look.refraction = m.refraction;
                look.dispersion = 0.0f;
                look.light = 0.0f;
                look.shadow = 0.0f;
                g.lens = lg::kit::LayerLens(48.0f, 0.0f, look);
                g.lens.blur_center = 0.89f * m.frost_lod;
                g.lens.blur_edge = std::min(1.0f, 0.89f * 1.15f) * m.frost_lod;
                g.lens.bend_curve = 12.0f;
                g.lens.bend_depth = 0.7f;
                g.lens.shadow_opacity = 0.0f;
                glass = lg::PaintGlass(painter, c.root, g);
            }
            if (!glass) {
                // 合成器已经给了磨砂底（或没有可取样的背景）：只铺中性色和细线。
                const lg::Color base = dark ? lg::Color::Hex(0x1c1c1e) : lg::Color::Hex(0xffffff);
                const float a = !composited ? 0.97f : color.a > 0 ? color.a : (dark ? 0.72f : 0.66f);
                painter.FillRoundedRectLinear(rect, r, Opacity(base, a), Opacity(base, a * 0.96f));
            }
            painter.StrokeRoundedRect(edge, std::max(0.0f, r - 0.25f), hair, 0.5f);
            return true;
        }
        if (item && !(color.a > 0)) {
            // List 的行：悬停是很淡的一层，选中 / 勾选是静止的实色胶囊（细投影 + 0.5px 边）。
            if (state.selected || state.checked) {
                lg::DrawBoxShadow(painter, rect, r, 2.0f, 8.0f, {0.0f, 0.0f, 0.0f, dark ? 0.35f : 0.10f});
                painter.FillRoundedRect(rect, r, neutral);
                painter.StrokeRoundedRect(rect, r, dark ? lg::Color{1, 1, 1, 0.10f} : lg::Color{0, 0, 0, 0.05f}, 0.5f);
            }
            // 悬停：lg::Menu 的高亮——正文色 10%（按下 14%）。
            if (active && !state.selected && !state.checked)
                painter.FillRoundedRect(rect, r, dark ? lg::Color{1, 1, 1, state.pressed ? 0.14f : 0.10f}
                                                      : lg::Color{0, 0, 0, state.pressed ? 0.12f : 0.085f});
            return true;
        }
        const lg::Rect edge{rect.x + 0.25f, rect.y + 0.25f, rect.w - 0.5f, rect.h - 0.5f};
        const float er = std::max(0.0f, r - 0.25f);
        if (item) {
            // lg::Popup 的着色行：上浅下深的一层色，选中再加一道 0.85px 的色环；没有白边和内高光。
            const bool on = state.selected || state.checked;
            const float strength = on ? (dark ? 0.32f : 0.18f) * (state.pressed ? 1.25f : 1.0f)
                                      : state.pressed ? (dark ? 0.22f : 0.14f)
                                      : state.hovered ? (dark ? 0.16f : 0.11f) : (dark ? 0.10f : 0.07f);
            painter.FillRoundedRectLinear(rect, r, Opacity(tint, strength * 0.65f), Opacity(tint, strength));
            if (on) painter.StrokeRoundedRect(edge, er, Opacity(tint, 0.38f), 0.85f);
            return true;
        }
        if (toned) {
            // 有色卡片：实色面 + 细线。
            painter.FillRoundedRectLinear(rect, r, Opacity(tint, 0.87f), Opacity(tint, 0.87f * 0.94f));
            painter.StrokeRoundedRect(edge, er, dark ? lg::Color{1, 1, 1, 0.10f} : lg::Color{0, 0, 0, 0.06f}, 0.5f);
            return true;
        }
        // 玻璃上的卡片：页面 muted 色的一层浅底 + 0.5px 细线（LiquidGlassUI kLightPage / kDarkPage）。
        painter.FillRoundedRect(rect, r, dark ? lg::Color{1, 1, 1, state.hovered ? 0.075f : 0.05f}
                                              : lg::Color{1, 1, 1, state.hovered ? 0.72f : 0.55f});
        painter.StrokeRoundedRect(edge, er, dark ? lg::Color{1, 1, 1, 0.08f} : lg::Color{0, 0, 0, 0.06f}, 0.5f);
        return true;
    }
    case GlassWidget::ScrollThumb:
        painter.FillRoundedRectLinear(rect, radius, color, Opacity(color, color.a * 0.83f));
        painter.StrokeRoundedRect(rect, radius, Opacity(white, color.a * 0.65f), 0.85f);
        return true;
    case GlassWidget::Split:
        if (rect.w < 2.0f * rect.h) return false;
        c.split.Render(painter, theme, rect, state.enabled, position < -0.5f ? -1 : position < 0.5f ? 0 : 1,
                       label == L"accent" && color.a > 0.0f ? color : lg::Color{0.0f, 0.0f, 0.0f, 0.0f});   // accent glass is opt-in
        return true;
    case GlassWidget::InfoBar:
        if (rect.w < 2.0f * rect.h) return false;
        if (stops == 4) {
            // Neutral: the InfoBar's frosted panel (radius 18) and a clear glass
            // bead where the type bead sits, both in the zone's polarity.
            const bool zone_dark = position > 0.5f;
            lg::Theme zone = lg::rt::MakeGlassTheme(zone_dark);
            zone.motion_scale = 0;
            const float r = std::min(18.0f, rect.h * 0.5f);
            lg::GlassPaint glass;
            glass.material = lg::Material::Frosted();
            glass.shape = {rect, r};
            glass.dark = zone_dark;
            glass.alpha = 0.93f;
            lg::PaintGlass(painter, c.root, glass);
            lg::PaintFrostedOverlay(painter, {rect, r}, zone_dark, lg::DefaultFrostedTint(zone_dark));
            const float d = std::min(28.0f, rect.h - 8.0f);
            const lg::Rect bead{rect.x + 26.0f - d * 0.5f, cy - d * 0.5f, d, d};
            auto lens = material;
            lens.shadow *= 0.46f;
            glass::ControlState rest = state;
            rest.enabled = true;
            rest.hovered = rest.pressed = rest.focused = false;
            c.button.Material(lens);
            c.button.Render(painter, zone, bead, rest);
            painter.FillRoundedRect(bead, d * 0.5f, Opacity(zone_dark ? lg::Color::Hex(0x3c3c3e) : white, 0.28f));
            return true;
        }
        // The panel takes the zone's ink polarity (position 1 = dark), like the
        // text Pulse draws on it, so a dark theme over a light wallpaper stays light.
        if ((position > 0.5f) != dark) {
            lg::Theme zone = lg::rt::MakeGlassTheme(position > 0.5f);
            zone.motion_scale = 0;
            c.info.Render(painter, zone, rect, stops);
        } else {
            c.info.Render(painter, theme, rect, stops);
        }
        return true;
    case GlassWidget::Key: {
        // Kbd (Small) recipe: the skirt crescent shows below the face and is
        // covered when the cap sinks; a faint accent glow while hovered.
        const float r = std::min(6.0f, rect.h * 0.3f), skirt = 2.5f;
        const float alpha = state.enabled ? 1.0f : 0.4f;
        const float p = state.enabled && state.pressed ? 1.0f : 0.0f;
        const lg::Rect cap{rect.x, rect.y + 2.1f * p, rect.w, rect.h};
        const lg::Color skirt_top = dark ? lg::Color{1, 1, 1, 0.13f} : lg::Color{0.10f, 0.14f, 0.24f, 0.22f};
        const lg::Color skirt_low = dark ? lg::Color{1, 1, 1, 0.04f} : lg::Color{0.10f, 0.14f, 0.24f, 0.08f};
        const lg::Color face = dark ? lg::Color{1, 1, 1, 0.03f} : lg::Color{1, 1, 1, 0.30f};
        const lg::Color hair = dark ? lg::Color{1, 1, 1, 0.10f} : lg::Color{0.10f, 0.14f, 0.24f, 0.10f};
        const float show = rect.y + skirt - cap.y;
        if (show > 0.15f) {
            lg::Point pts[64];
            int n = KeyLowerOutline(cap, r, show, pts, false);
            n += KeyLowerOutline(cap, r, 0.0f, pts + n, true);
            painter.FillPolygonLinear(pts, n, Fade(skirt_top, alpha), Fade(skirt_low, alpha),
                                      cap.y + cap.h - 1.0f, cap.y + cap.h + show);
        }
        if (state.enabled && state.hovered) painter.DrawGlow(cap, r, Fade(accent, 0.22f), 0.7f);
        painter.FillRoundedRect(cap, r, Fade(face, alpha));
        lg::GlassPaint g;
        g.shape = {cap, r};
        g.material = material;
        // 深色里自动覆盖色是黑，键帽会成一颗黑豆（冲突对话框的 R / S / K）：
        // 与深色按钮同一片烟灰透镜色。
        if (dark && !g.material.tinted && g.material.color.a <= 0.0f) g.material.color = {0.42f, 0.46f, 0.54f, 1.0f};
        g.rest_height = 20.0f;
        g.press = p;
        g.dark = dark;
        g.alpha = alpha;
        lg::PaintGlass(painter, c.root, g);
        painter.StrokeRoundedRect(cap, r, Fade(hair, alpha), 1.0f);
        return true;
    }
    case GlassWidget::Badge:
    case GlassWidget::Button:
    case GlassWidget::Quiet:
    case GlassWidget::Accent:
        break;
    }
    if (kind == GlassWidget::Badge && !label.empty() && color.a > 0.0f) {
        PaintTagBadge(c.tag, painter, c.theme, rect, state, color, label, dark);
        return true;
    }
    if (kind == GlassWidget::Badge) {
        // 精修徽标 / 键帽：给定的色片 + 顶缘薄光 + 发丝边；不再用着色玻璃按钮（深色里会成黑胶囊）。
        const auto shade = lg::Color{0.02f, 0.04f, 0.10f, 1.0f};
        const float rad = std::min(rect.w, rect.h) * 0.5f;
        if (!dark) painter.FillRoundedRect({rect.x, rect.y + 0.8f, rect.w, rect.h}, rad, Opacity(shade, 0.06f));
        painter.FillRoundedRect(rect, rad, color);
        painter.PushRoundedClip(rect, rad);
        painter.FillRoundedRectLinear({rect.x, rect.y, rect.w, rect.h * 0.55f}, rad, Opacity(white, dark ? 0.08f : 0.30f),
                                      Opacity(white, 0.0f));
        painter.PopRoundedClip();
        painter.DrawInnerLight(rect, rad, Opacity(white, dark ? 0.16f : 0.70f), Opacity(shade, dark ? 0.20f : 0.05f));
        painter.StrokeRoundedRect({rect.x + 0.5f, rect.y + 0.5f, rect.w - 1.0f, rect.h - 1.0f}, rad - 0.5f,
                                  dark ? Opacity(white, 0.13f) : Opacity(shade, 0.09f), 1.0f);
        return true;
    }
    // 库的 lg::Button（见 LiveButton）：
    //   Button：常驻的玻璃胶囊；Quiet：静止无玻璃，悬停时一滴玻璃凝出；
    //   Accent：着色玻璃（色 a ≥ 0.5）；只有一层悬停淡色（a < 0.5，主窗口标题栏工具钮）时按
    //   安静钮处理，选中的淡强调色交给库的 Selected；
    //   label "caption"：标题栏三颗珠，常驻；悬停时关闭珠用库的 Selected 渐变成给定的红。
    const bool caption = label == L"caption";
    bool quiet = kind == GlassWidget::Quiet;
    auto lens = material;
    lens.shadow *= 0.46f;
    if (dark) {
        // 库的覆盖色在暗页自动取黑（画廊的暗台是近黑的 #121315）；Pulse 的暗窗是透着壁纸的
        // 深蓝灰，黑色覆盖会把玻璃变成一个个黑洞。暗页改用画廊暗色胶囊的烟灰（#3c3c3e 一系，
        // 略带冷调），覆盖率降低，让背后的颜色透过玻璃。
        lens.color = lg::Color{0.42f, 0.46f, 0.54f, 1.0f};
        lens.tint = std::min(lens.tint, 0.42f);
    }
    if (kind == GlassWidget::Accent && !caption) {
        if (color.a >= 0.5f) {
            lens = lg::Material::Tinted(color);
            lens.shadow *= 0.35f;
        } else {
            quiet = true;
        }
    }
    const bool hot = state.enabled && (state.hovered || state.pressed);
    const bool chosen = caption ? hot && color.a > 0.0f : quiet && (state.selected || state.checked);
    lg::Color chosen_tint{0.0f, 0.0f, 0.0f, 0.0f};
    if (chosen && color.a > 0.0f) chosen_tint = {color.r, color.g, color.b, caption ? 1.0f : std::max(color.a, 0.6f)};
    const float motion = SystemMotion();
    lg::Point ptr{};
    HWND top = nullptr;
    const bool has_ptr = PointerUnits(painter, &top, &ptr);
    const float reach = std::max(rect.h, 12.0f);
    const bool in_reach = has_ptr && ptr.x >= rect.x - reach && ptr.x <= rect.x + rect.w + reach &&
                          ptr.y >= rect.y - reach && ptr.y <= rect.y + rect.h + reach;
    int slot = c.FindLive(rect);
    const bool fresh = slot < 0 && motion > 0.0f && hot && has_ptr;
    if (fresh) slot = c.AllocLive();
    if (slot < 0) {
        // 静止的按钮共用一颗（弹簧落定的样子与画廊静止时相同）。
        c.button.Quiet(quiet).Selected(chosen, chosen_tint).Material(lens);
        if (quiet && !hot && !chosen) return true;
        c.button.Render(painter, c.theme, rect, state);
        return true;
    }
    auto& sl = c.live[slot];
    LiveButton& b = *sl.button;
    const double now = NowSeconds();
    b.Quiet(quiet).Selected(chosen, chosen_tint).Material(lens);
    float dt = 0.0f;
    // 新占用的槽、或很久没画过的槽（宿主停画了它）：从静止开始演，不从半路的旧状态接着演。
    if (fresh || now - sl.t > 0.25) {
        sl.used = true;
        c.theme.motion_scale = 0.0f;
        b.Reset(rect);
    } else {
        dt = static_cast<float>(std::clamp(now - sl.t, 0.0, 0.05));
    }
    if (has_ptr && hot) sl.hwnd = top;
    sl.t = now;
    sl.rect = rect;
    c.theme.motion_scale = motion;
    const bool moving = b.Frame(painter, c.theme, rect, state, in_reach, ptr, dt);
    c.theme.motion_scale = 0.0f;
    if (moving) RequestFrame(sl.hwnd, true);
    else if (hot && in_reach) RequestFrame(sl.hwnd, false);   // 边缘光跟着指针：指针动就重画
    if (!moving && !hot) sl.used = false;
    return true;
}
} // namespace pulse::ui
#endif
