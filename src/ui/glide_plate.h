#pragma once
// 悬停镜片（液态）：一行按钮共用一枚镜片，在指针下的按钮之间按弹簧滑动，
// 两端淡入淡出。滑动时按中心速度沿运动方向拉长、垂直方向收窄（体积近似守恒），
// 停下时回弹成原形，像一滴液体被拖过去；静止后不再请求帧（零成本）。
// 工具栏（导航、地址栏分段、命令行）与标题栏窗口按钮共用。
#include "ui_motion.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pulse::ui {

inline constexpr float kPlateFadeInMs = 90.0f, kPlateFadeOutMs = 120.0f;
// 拉伸强度：速度（每毫秒移动的自身宽度）× 该系数 = 拉长比例，上限 kPlateStretchMax。
inline constexpr float kPlateStretchGain = 26.0f;
inline constexpr float kPlateStretchMax = 0.40f;

// 液态形变：跟随弹簧给出的矩形，按中心速度沿运动方向拉长（前缘 70%、后缘 30%），
// 另一方向收窄短边的一小部分；停下后几帧内平滑回弹成原形。侧栏悬停镜片也用它。
struct LiquidShape {
    D2D1_RECT_F raw{};
    float vx = 0.0f, vy = 0.0f;
    bool has_raw = false;

    bool Moving() const noexcept { return vx != 0.0f || vy != 0.0f; }
    void Reset() noexcept {
        vx = vy = 0.0f;
        has_raw = false;
    }
    D2D1_RECT_F Shape(const D2D1_RECT_F& next, float dt, bool animations) {
        if (!animations || !has_raw || dt <= 0.0f) {
            vx = vy = 0.0f;
        } else {
            vx = Smooth(vx, ((next.left + next.right) - (raw.left + raw.right)) * 0.5f / dt);
            vy = Smooth(vy, ((next.top + next.bottom) - (raw.top + raw.bottom)) * 0.5f / dt);
        }
        raw = next;
        has_raw = true;
        D2D1_RECT_F rect = raw;
        const float w = raw.right - raw.left, h = raw.bottom - raw.top;
        if (w <= 0.0f || h <= 0.0f) return rect;
        const float short_side = (std::min)(w, h);
        const float sx = (std::min)(kPlateStretchMax, std::fabs(vx) / w * kPlateStretchGain);
        if (sx > 0.0f) {
            const float ext = w * sx;
            if (vx > 0.0f) { rect.right += ext * 0.7f; rect.left -= ext * 0.3f; }
            else { rect.left -= ext * 0.7f; rect.right += ext * 0.3f; }
            const float squeeze = short_side * sx * 0.12f;
            rect.top += squeeze;
            rect.bottom -= squeeze;
        }
        const float sy = (std::min)(kPlateStretchMax, std::fabs(vy) / h * kPlateStretchGain);
        if (sy > 0.0f) {
            const float ext = h * sy;
            if (vy > 0.0f) { rect.bottom += ext * 0.7f; rect.top -= ext * 0.3f; }
            else { rect.top -= ext * 0.7f; rect.bottom += ext * 0.3f; }
            const float squeeze = short_side * sy * 0.12f;
            rect.left += squeeze;
            rect.right -= squeeze;
        }
        return rect;
    }

private:
    static float Smooth(float v, float raw_v) noexcept {
        const float out = v * 0.45f + raw_v * 0.55f;
        return std::fabs(out) < 1e-3f ? 0.0f : out;
    }
};

struct GlidePlate {
    motion::SpringRectMotion spring;
    uint64_t context = 0;
    uint64_t last = 0;
    int64_t key = -1;
    float alpha = 0.0f;
    float radius = 0.0f;
    D2D1_RECT_F rect{}, target{};
    LiquidShape liquid;   // rect 是形变后的镜片

    // hot: the hovered button's rect (nullptr: nothing hovered). Returns true
    // while the plate still moves, fades or springs back into shape.
    bool Step(int64_t hot_key, const D2D1_RECT_F* hot, float hot_radius, uint64_t frame, uint64_t now,
              bool animations) {
        const float dt = static_cast<float>((std::min<uint64_t>)(now - last, 64));
        last = now;
        spring.SetAnimationsEnabled(animations);
        if (hot) {
            // Coming from nothing, the plate appears at the button (no glide
            // from wherever it was last) - and without a velocity jump.
            if (alpha <= 0.0f) {
                ++context;
                liquid.Reset();
            }
            key = hot_key;
            target = *hot;
            radius = hot_radius;
            rect = liquid.Shape(spring.Update(context, key, target, frame, now, motion::spring::Plate), dt, animations);
            alpha = animations ? (std::min)(1.0f, alpha + dt / kPlateFadeInMs) : 1.0f;
        } else {
            // Fades out where it was; a pointer coming back mid-fade glides on.
            alpha = animations ? (std::max)(0.0f, alpha - dt / kPlateFadeOutMs) : 0.0f;
            if (alpha > 0.0f) {
                rect = liquid.Shape(spring.Update(context, key, target, frame, now, motion::spring::Plate), dt,
                                    animations);
            } else {
                spring.Hide();
                liquid.Reset();
            }
        }
        return spring.Active(now) || (alpha > 0.0f && alpha < 1.0f) || liquid.Moving();
    }
    void Reset() noexcept {
        alpha = 0.0f;
        liquid.Reset();
        spring.Hide();
    }
};

}  // namespace pulse::ui
