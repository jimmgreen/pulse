#pragma once

bool DesktopPreviewHostTestPeer::IdleTipChecks(DesktopHostSession& host) {
    const auto check = [](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        return ok;
    };
    auto& tip = host.dock_name_tip_;
    auto& renderer = host.renderer_;
    auto& in = host.interaction_;
    const auto count = [](trace::Stage stage) {
        return (*trace::active)[static_cast<size_t>(stage)].calls;
    };
    const auto cold = [&] {
        host.PrepareIdleDockTip();
        return !tip.Hwnd() && !host.dock_tip_idle_attempted_;
    };
    if (!check(cold(), "no tip window before the first desktop frame")) return false;
    renderer.InvalidateAll();
    if (!renderer.Tick(host.state_, {}, {}, host.live_data_, in) || renderer.HasDirtyWork()) return false;
    host.state_.settings.dock_enabled = false;
    if (!check(cold(), "disabled Dock skips idle label creation")) return false;
    host.state_.settings.dock_enabled = true;
    in.external_dock_name_tip = false;
    if (!check(cold(), "inline labels need no idle window")) return false;
    in.external_dock_name_tip = true;
    host.session_locked_ = true;
    if (!check(cold(), "a locked desktop defers the idle window")) return false;
    host.session_locked_ = false;
    host.dock_bar_pointer_inside_ = true;
    if (!check(cold(), "an active hover keeps the normal on-demand path")) return false;
    host.dock_bar_pointer_inside_ = false;
    renderer.InvalidateAll();
    if (!check(cold(), "queued rendering takes priority over idle window creation")) return false;
    if (!renderer.Tick(host.state_, {}, {}, host.live_data_, in)) return false;
    const auto presents = renderer.Metrics().total_presents;
    const auto active = GetActiveWindow(), focus = GetFocus();
    const auto windows = count(trace::Stage::Window), targets = count(trace::Stage::Target);
    const auto draws = count(trace::Stage::Draw), uploads = count(trace::Stage::Upload);
    host.PrepareIdleDockTip();
    const HWND hidden = tip.Hwnd();
    if (!check(IsWindow(hidden) && !IsWindowVisible(hidden) && GetActiveWindow() == active &&
               GetFocus() == focus && GetWindowThreadProcessId(hidden, nullptr) == GetCurrentThreadId(),
               "idle window is hidden, belongs to the host thread and does not take focus")) return false;
    for (int i = 0; i < 80; ++i) host.PrepareIdleDockTip();
    return check(hidden == tip.Hwnd() && count(trace::Stage::Window) == windows + 1 &&
                 count(trace::Stage::Target) == targets && count(trace::Stage::Draw) == draws &&
                 count(trace::Stage::Upload) == uploads && tip.CanPrepare() &&
                 !renderer.HasDirtyWork() && renderer.Metrics().total_presents == presents,
                 "idle checks create one window without graphics, label uploads or desktop frames");
}
