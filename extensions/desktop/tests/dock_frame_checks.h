#pragma once

bool DesktopPreviewHostTestPeer::FrameChecks(DesktopHostSession& host, const model::RectI& work) {
    auto& cfg = host.state_.settings;
    auto& dock = host.live_data_.dock;
    auto& in = host.interaction_;
    auto& renderer = host.renderer_;
    const auto check = [](bool ok, const char* message) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
        return ok;
    };
    const auto draw = [&] {
        return renderer.Tick(host.state_, {}, {}, host.live_data_, in);
    };

    cfg.dock_style = 0;
    cfg.dock_magnification = true;
    host.dock_bar_pointer_inside_ = in.dock_bar_hovered = true;
    host.dock_bar_hovered_idx_ = in.dock_bar_tooltip_index = 3;
    host.dock_bar_hover_presence_ = 1.f;
    in.dock_bar_tooltip_alpha = .2f;
    host.last_motion_ms_ = 1000.;
    dock.ComputeGeometry(work, cfg, -1, 0, 900.);
    const float origin = dock.items[3].rest_cx;
    host.dock_bar_target_x_ = host.dock_bar_smooth_x_ = origin;
    dock.ComputeGeometry(work, cfg, origin, 1, 1000.);
    renderer.InvalidateAll();
    if (!draw() || !renderer.CanClipDockMotion(true)) return false;
    const auto before = renderer.Metrics().total_presents;
    host.TickMotionAnimations(1016.);
    if (!check(in.dock_bar_tooltip_alpha > .2f && !renderer.HasDirtyWork() &&
               renderer.Metrics().total_presents == before, "external tip fades without dirtying the bar")) return false;
    in.external_dock_name_tip = false;
    host.TickMotionAnimations(1032.);
    if (!check(renderer.HasDirtyWork() && draw(), "inline tip still repaints the bar")) return false;

    in.external_dock_name_tip = true;
    in.dock_bar_tooltip_alpha = 1.f;
    cfg.dock_magnification = false;
    dock.ComputeGeometry(work, cfg, origin, 1, 1032.);
    renderer.InvalidateAll();
    if (!draw()) return false;
    host.dock_bar_target_x_ = origin + 15;
    host.TickMotionAnimations(1048.);
    if (!check(host.dock_bar_smooth_x_ > origin && !renderer.HasDirtyWork(),
               "static icons track the pointer without a redundant frame")) return false;
    cfg.dock_magnification = true;
    host.dock_bar_pointer_inside_ = in.dock_bar_hovered = false;
    host.dock_bar_hovered_idx_ = -1;
    host.TickMotionAnimations(1650.);
    if (!check(host.dock_bar_hover_presence_ == 0 && in.dock_bar_tooltip_alpha == 0 &&
               in.dock_bar_tooltip_index == -1 && renderer.HasDirtyWork() && draw(),
               "a delayed leave still paints the final resting frame")) return false;

    cfg.dock_style = 1;
    host.dock_bar_hover_presence_ = in.dock_bar_tooltip_alpha = 1.f;
    host.dock_bar_pointer_inside_ = in.dock_bar_hovered = true;
    host.dock_bar_hovered_idx_ = in.dock_bar_tooltip_index = 0;
    const double now = NowAnimMs();
    dock.ComputeGeometry(work, cfg, -1, 0.f, now - 100.);
    const float first = dock.items[0].rest_cx;
    host.dock_bar_smooth_x_ = host.dock_bar_target_x_ = first;
    dock.ComputeGeometry(work, cfg, first, 1.f, now);
    renderer.InvalidateAll();
    if (!draw()) return false;
    host.StartVsyncClockThread();
    if (!host.vsync_wake_event_) return false;
    host.SyncFlowPills(static_cast<int>(first), static_cast<int>(dock.items[0].draw_cy));
    host.SyncHoverGlassTimer();
    const bool watched = host.hover_glass_timer_active_;
    const bool queued = host.vsync_active_.load() && !renderer.HasDirtyWork() &&
                        dock.flow_open_target && dock.flow_pills.size() == 6;
    // End the clock before advancing deterministic sample timestamps.
    host.StopVsyncClockThread();
    if (!check(watched, "active Dock arms the stalled-frame deadline")) return false;
    if (!check(queued, "opening the window row schedules one animation without an immediate full repaint"))
        return false;
    const double start = host.last_motion_ms_;
    host.TickMotionAnimations(start + 16.);
    if (!check(dock.flow_open_amt > 0 && dock.flow_open_amt < 1 && renderer.HasDirtyWork() && draw(),
               "the first scheduled frame starts the row at an intermediate position")) return false;
    host.TickMotionAnimations(start + 800.);
    if (!check(dock.flow_open_amt > .99f && dock.flow_open_amt < 1.02f && draw(),
               "the row catches up after a compositor stall without exploding")) return false;
    dock.CloseFlowPills();
    host.TickMotionAnimations(start + 816.);
    const bool closing = dock.flow_open_amt > .1f && dock.flow_open_amt < 1.f;
    host.TickMotionAnimations(start + 1450.);
    host.TickMotionAnimations(start + 1490.);
    return check(closing && dock.flow_open_key.empty() && dock.flow_pills.empty() && draw(),
                 "closing after a gap clears row geometry and paints the final state");
}
