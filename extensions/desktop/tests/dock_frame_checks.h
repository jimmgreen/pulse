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
    const bool saved_preview = cfg.dock_window_preview;
    for (bool enabled : {false, true}) {
        cfg.dock_window_preview = enabled;
        const auto rc = host.DockItemClientRect(0);
        bool handled = false;
        host.OnSurfaceMessage(host.mount_.Hwnd(), WM_MOUSEMOVE, 0,
                              MAKELPARAM(static_cast<int>(first), static_cast<int>(dock.items[0].draw_cy)), handled);
        if (!check(!dock.flow_open_target && dock.flow_pills.empty() && rc == host.DockItemClientRect(0),
                   "Flow hover keeps icon geometry stable with either preview preference")) return false;
    }
    host.DismissDockPreview();
    // The rendering fixture exercises animation batching independently of live hover.
    const auto queue_frame = [&] {
        host.dock_bar_finish_frame_ = true;
        host.StartDockInputClock(true);
        host.QueueAnimationFrame(host.mount_.Hwnd());
    };
    dock.OpenFlowPills(dock.items[0].key, std::vector<render::LiquidDockBarState::FlowPill>(6), NowAnimMs());
    queue_frame();
    host.SyncHoverGlassTimer();
    const double start = host.last_motion_ms_;
    const bool watched = host.hover_glass_timer_active_ && host.dock_response_pending_ &&
                         host.dock_frame_deadline_base_ == start;
    host.StartDockInputClock(true);
    const bool shared = host.dock_response_pending_ && host.dock_frame_deadline_base_ == start;
    const bool queued = host.vsync_active_.load() && host.vsync_frame_pending_.load() &&
                        !renderer.HasDirtyWork() && dock.flow_open_target && dock.flow_pills.size() == 6;
    // The worker can only post messages. Advance one tick without pumping them.
    host.TickMotionAnimations(start + 16.);
    host.SyncHoverGlassTimer();
    const bool normal = !host.dock_response_pending_ && host.hover_glass_timer_active_ &&
                        host.dock_frame_deadline_base_ == start + 16.;
    host.StopVsyncClockThread();
    if (!check(watched && shared, "repeated input shares the short first-frame deadline")) return false;
    if (!check(normal, "the first tick restores the normal stalled-frame deadline")) return false;
    if (!check(queued, "opening the window row posts the first animation before a title is hovered"))
        return false;
    if (!check(dock.flow_open_amt > 0 && dock.flow_open_amt < 1 && renderer.HasDirtyWork() && draw(),
               "the first scheduled frame starts the row at an intermediate position")) return false;
    host.TickMotionAnimations(start + 800.);
    if (!check(dock.flow_open_amt > .99f && dock.flow_open_amt < 1.02f && draw(),
               "the row catches up after a compositor stall without exploding")) return false;
    host.StartVsyncClockThread();
    if (!host.vsync_wake_event_) return false;
    const auto point_at = [&](size_t index) {
        const auto box = dock.flow_pills[index].rect;
        dock.flow_hot_pill = dock.HitTestFlowPill((box.left + box.right) * .5f, (box.top + box.bottom) * .5f);
        queue_frame();
    };
    const auto prior = renderer.Metrics().total_presents;
    point_at(0);
    point_at(1);
    const bool batched = dock.flow_hot_pill == 1 && !renderer.HasDirtyWork() &&
                         host.vsync_active_.load() && host.vsync_frame_pending_.load();
    host.TickMotionAnimations(start + 808.);
    host.StopVsyncClockThread();
    if (!check(batched && renderer.HasDirtyWork() && draw() && renderer.Metrics().total_presents == prior + 1,
               "crossing two titles schedules one frame for the final hover")) return false;
    dock.CloseFlowPills();
    cfg.dock_window_preview = saved_preview;
    host.TickMotionAnimations(start + 816.);
    const bool closing = dock.flow_open_amt > .1f && dock.flow_open_amt < 1.f;
    host.TickMotionAnimations(start + 1450.);
    host.TickMotionAnimations(start + 1490.);
    if (!check(closing && dock.flow_open_key.empty() && dock.flow_pills.empty() && draw(),
               "closing after a gap clears row geometry and paints the final state")) return false;

    for (size_t count : {2u, 6u}) {
        render::LiquidDockBarState steady;
        steady.flow_style = true;
        steady.OpenFlowPills(L"steady", std::vector<render::LiquidDockBarState::FlowPill>(count), 1000.);
        steady.flow_open_amt = 1.f;
        const double done = 1000. + steady.kFlowPillInMs + (count - 1) * steady.kFlowPillStaggerMs;
        if (!check(steady.HasActiveFlowMotion(done - 1.) && steady.FlowPillProgress(count - 1, done - 1.) < 1.f &&
                   !steady.HasActiveFlowMotion(done) && steady.FlowPillProgress(count - 1, done) == 1.f,
                   "a settled flow row stops at its last actual title")) return false;
    }

    const auto key = dock.items[0].key;
    const auto other = dock.items[1].key;
    std::vector<render::LiquidDockBarState::FlowPill> titles(6);
    for (auto& pill : titles) pill.title = L"Document";
    const auto layout = [&](double ms) { dock.ComputeGeometry(work, cfg, first, 1.f, ms); };
    dock.OpenFlowPills(key, titles, 2000.);
    layout(2080.);
    const float visible = dock.FlowPillProgress(0, 2080.);
    dock.CloseFlowPills(2085.);
    layout(2090.);
    dock.CloseFlowPills(2095.);
    if (!check(visible > 0 && visible < 1 && dock.FlowPillProgress(0, 2100.) == visible &&
               dock.FlowPillProgress(5, 2100.) == 0 && dock.flow_open_step_ms == 2090.,
               "folding holds the last visible title and keeps delayed titles hidden")) return false;
    const float amount = dock.flow_open_amt, velocity = dock.flow_open_vel;
    dock.OpenFlowPills(key, titles, 2100.);
    if (!check(dock.FlowPillProgress(0, 2100.) == visible && dock.FlowPillProgress(0, 2110.) > visible &&
               dock.flow_open_amt == amount && dock.flow_open_vel == velocity && dock.flow_open_step_ms == 2100.,
               "a quick return resumes the same titles and spring without replaying them")) return false;
    dock.OpenFlowPills(other, titles, 2110.);
    if (!check(dock.FlowPillProgress(0, 2110.) == 0 && dock.flow_open_amt == 0 && dock.flow_open_vel == 0 &&
               dock.FlowPillProgress(5, 0.) == 1, "switching apps starts folded and static captures stay complete"))
        return false;
    layout(2150.);
    layout(2630.);
    layout(3110.);
    dock.CloseFlowPills(6000.);
    layout(6008.);
    return check(dock.FlowPillProgress(5, 6008.) == 1 && dock.flow_open_amt > .95f && dock.flow_open_amt < 1.f,
                 "closing after a long dwell uses only the elapsed time since leave");
}
