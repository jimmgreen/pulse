// Sample the shipping host's state machine at deterministic display intervals. No user
// windows, clocks or preferences are touched. Values describe simulation time, not Present.
#define main DesktopPluginEntryForMotionTest
#include "host/host_main.cpp"
#undef main
#include <cstdio>

namespace {
struct DesktopPreviewHostTestPeer {
    int errors = 0;
    void Check(bool ok, const char* message) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
        if (!ok) ++errors;
    }

    void PillMotion() {
        pulse::desktop::render::LiquidDockBarState dock;
        decltype(dock)::FlowPill pill;
        pill.rect = {-120.0f, 15.0f, -20.0f, 41.0f};
        dock.OpenFlowPills(L"app", {pill}, 100);
        dock.flow_pills_clip = {-140.0f, 10.0f, -130.0f, 46.0f};
        const auto closed = dock.GlassPillReveal(pill);
        bool steady = closed.alpha == 0 && closed.text_alpha == 0;
        auto previous = closed;
        for (int i = 0; i <= 100; ++i) {
            dock.flow_pills_clip.right = pill.rect.left + static_cast<float>(i);
            const auto frame = dock.GlassPillReveal(pill);
            steady &= frame.alpha >= previous.alpha && frame.scale >= previous.scale &&
                      frame.text_alpha >= previous.text_alpha && frame.text_alpha <= frame.alpha + 0.0001f;
            previous = frame;
        }
        Check(steady && previous.alpha == 1 && previous.scale == 1 && previous.text_alpha == 1,
              "glass pill follows the actual clip on a negative-origin monitor, text never leads the lens");
        dock.flow_pills_clip.right = -52.0f;
        const auto visible = dock.GlassPillReveal(pill);
        dock.CloseFlowPills();
        const auto closing = dock.GlassPillReveal(pill);
        dock.OpenFlowPills(L"app", {pill}, 220);
        const auto reversed = dock.GlassPillReveal(pill);
        Check(visible.alpha > 0 && visible.alpha < 1 && closing.alpha == visible.alpha &&
              reversed.alpha == visible.alpha && reversed.text_alpha == visible.text_alpha,
              "reversing a partial fold preserves the lens and label phase");
    }

    void Run(int hz, bool flow, bool vertical) {
        DesktopHostSession host({}, 0);
        auto& s = host.state_.settings;
        auto& dock = host.live_data_.dock;
        s.dock_enabled = true;
        s.dock_position = vertical ? 1 : 0;
        s.dock_style = flow ? 1 : 0;
        s.dock_system_area = false;
        s.dock_magnification = true;
        s.dock_icon_size = 48;
        s.dock_max_scale_x100 = 152;
        host.dock_bar_reveal_ = 1;
        host.dock_bar_should_hide_ = false;
        host.interaction_.dock_bar_reveal = 1;
        host.interaction_.external_dock_name_tip = false;
        host.state_.monitors = {{L"test", {0,0,1920,1080}, {0,0,1920,1040}, 96, true}};
        dock.BuildDemoItems(true);
        double now = 1000;
        host.last_motion_ms_ = now;
        const double frame = 1000.0 / hz;
        const auto advance = [&] {
            // StartAnimClock stamps the time at wake. Time spent parked is never
            // offered to the first frame of a new pointer move.
            const bool active = host.HasActiveDockMotion(now);
            if (!active) host.last_motion_ms_ = now + frame;
            now += frame;
            if (active) host.TickMotionAnimations(now);
        };
        dock.ComputeGeometry(host.DockWorkAreaClient(), s, -1, 0, now);
        if (dock.items.size() < 4) { Check(false, "demo fixture ready"); return; }
        auto axis = [&](int i) { return vertical ? dock.items[i].rest_cy : dock.items[i].rest_cx; };
        const float origin = axis(1);
        const float dest = axis(3);
        const float range = dest - origin;
        host.dock_bar_pointer_inside_ = true;
        host.dock_bar_hovered_idx_ = 1;
        host.dock_bar_target_x_ = host.dock_bar_smooth_x_ = origin;
        int enter = 0;
        for (int i = 0; i < hz; ++i) {
            advance();
            if (!enter && host.dock_bar_hover_presence_ >= .95f) enter = i+1;
        }
        const bool idle = !host.HasActiveDockMotion(now);
        host.last_motion_ms_ = now;
        host.dock_bar_target_x_ = dest;
        host.dock_bar_hovered_idx_ = 3;
        int follow = 0;
        bool monotone = true;
        float last = origin;
        for (int i = 1; i <= hz; ++i) {
            advance();
            const float x = host.dock_bar_smooth_x_;
            if (x < last - .001f || x > dest + .001f || !std::isfinite(x)) monotone = false;
            if (!follow && x >= dest - range * .05f) follow = i;
            last = x;
        }
        const bool resting = !host.HasActiveDockMotion(now);
        double max_error = 0.0;
        for (int i = 0; i < hz; ++i) {
            const float goal = origin + range * .5f * (1.f + static_cast<float>(std::cos(4.0 * 3.141592653589793 * i / hz)));
            host.dock_bar_target_x_ = goal;
            advance();
            max_error = std::max(max_error, std::fabs(static_cast<double>(goal - host.dock_bar_smooth_x_)));
        }
        host.dock_bar_sys_hover_ = true;
        host.dock_bar_hovered_idx_ = -1;
        for (int i = 0; i < hz; ++i) advance();
        const bool system_idle = !host.HasActiveDockMotion(now);
        host.dock_bar_sys_hover_ = false;
        host.dock_bar_pointer_inside_ = false;
        for (int i = 0; i < hz; ++i) advance();
        std::printf("hz=%d style=%s axis=%s enter95_ms=%.2f track95_ms=%.2f max_lag_dip=%.3f hover_idle=%d moved_idle=%d sys_idle=%d\n",
                    hz, flow ? "flow" : "dock", vertical ? "y" : "x", enter * frame, follow * frame, max_error,
                    idle, resting, system_idle);
        Check(range > 30 && enter && enter * frame <= 150 && follow && follow * frame >= 30 &&
              follow * frame <= 70 && max_error < 16 && monotone,
              "pointer tracks each axis promptly without overshooting the selected icon");
        Check(idle && resting && system_idle, "stationary app and system hovers stop requesting frames");
        Check(!host.HasActiveDockMotion(now) && host.dock_bar_hover_presence_ == 0 &&
              host.interaction_.dock_bar_tooltip_alpha == 0, "leave clears magnification and label without polling");

        host.dock_bar_pointer_inside_ = true;
        host.dock_bar_target_x_ = host.dock_bar_smooth_x_ = -240;
        host.dock_bar_hovered_idx_ = 2;
        for (int i = 0; i < hz; ++i) advance();
        host.dock_bar_target_x_ = -120;
        host.last_motion_ms_ = now;
        now += 85;
        advance();
        Check(host.dock_bar_smooth_x_ > -240 && host.dock_bar_smooth_x_ <= -120, "negative monitor coordinates track across a delayed frame");
        host.dock_bar_should_hide_ = true;
        host.dock_bar_pointer_inside_ = false;
        for (int i = 0; i < hz; ++i) advance();
        Check(host.dock_bar_reveal_ == 0 && !host.HasActiveDockMotion(now), "auto-hide reaches exact rest");
        host.dock_bar_should_hide_ = false;
        for (int i = 0; i < hz; ++i) advance();
        Check(host.dock_bar_reveal_ == 1 && !host.HasActiveDockMotion(now), "edge reveal restarts and reaches exact rest");
    }

    void Tiles() {
        DesktopHostSession host({}, 0);
        host.state_.settings.dock_enabled = false;
        host.dock_bar_reveal_ = 0;
        host.dock_target_hover_ = true;
        host.dock_target_tile_id_ = "qa-tile";
        host.dock_target_cursor_x_ = 240;
        host.dock_target_cursor_y_ = 120;
        host.dock_target_hovered_idx_ = 0;
        for (int i = 0; i < 120; ++i) host.TickMotionAnimations(2000.0 + 10.0*i);
        Check(!host.HasActiveDockMotion(3200), "settled app tile is idle");
        host.dock_target_hovered_idx_ = 1;
        Check(host.HasActiveDockMotion(3200), "changing hovered cell restarts the tile clock");
        host.TickMotionAnimations(3210);
        Check(host.interaction_.dock_tooltip_index == 1, "new tile selection is reflected in the tooltip");
        host.dock_target_hover_ = false;
        for (int i = 0; i < 120; ++i) host.TickMotionAnimations(3220.0 + 10.0*i);
        Check(!host.HasActiveDockMotion(4500) && host.interaction_.dock_anim_tile_id.empty(), "leaving settles and clears the tile");
    }
};
}

int main() {
    DesktopPreviewHostTestPeer check;
    for (int hz : {60, 120, 144, 240}) {
        check.Run(hz, false, false);
        check.Run(hz, false, true);
        check.Run(hz, true, false);
    }
    check.PillMotion();
    check.Tiles();
    return check.errors ? 1 : 0;
}
