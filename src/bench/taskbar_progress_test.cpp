// pulse_taskbar_progress_test: the taskbar button's progress, badge and tail
// (taskbar_progress_model.h), plus the badge icons on Windows.
#include "../app/taskbar_progress_model.h"
#ifdef _WIN32
#include <windows.h>
#include "../app/taskbar_badge_icon.h"
#endif
#include <cstdio>
#include <vector>

using namespace pulse::app;
static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    ++(ok ? g_pass : g_fail);
}
static TaskbarTask Copy(uint64_t id, float pct, double left, uint64_t started = 1) {
    TaskbarTask t; t.task_id = id; t.percent = pct; t.remaining_seconds = left; t.started_ms = started; t.can_pause = true;
    return t;
}

int main() {
    {   // A short copy never reaches the taskbar.
        TaskbarProgressModel m;
        auto v = m.Update({Copy(1, 10, 1.5)}, 1, TaskbarEnd::None, 1000, true);
        check(v.bar == TaskbarBar::None, "short copy: nothing at start");
        v = m.Update({Copy(1, 60, 0.8)}, 1, TaskbarEnd::None, 2200, true);
        check(v.bar == TaskbarBar::None, "short copy: still nothing after 1.2 s with < 3 s left");
        v = m.Update({}, 1, TaskbarEnd::Completed, 2900, false);
        check(v.bar == TaskbarBar::None && v.badge == TaskbarBadge::None && !v.flash, "short copy finished in background: no bar, badge or flash");
    }
    {   // A long copy: shown after 1 s, full hold, then gone (window in front).
        TaskbarProgressModel m;
        auto v = m.Update({Copy(1, 2, 60)}, 1, TaskbarEnd::None, 0, true);
        check(v.bar == TaskbarBar::None, "long copy: hidden before 1 s");
        check(m.NextWakeMs() == 1000, "long copy: wakes at the 1 s show time");
        v = m.Update({Copy(1, 4, 58)}, 1, TaskbarEnd::None, 1000, true);
        check(v.bar == TaskbarBar::Normal && v.permille == 40 && v.badge == TaskbarBadge::Copy, "long copy: green 4% with copy badge at 1 s");
        check(v.percent == 4 && v.remaining_seconds == 58 && v.can_pause && v.active(), "long copy: tooltip facts and pause");
        v = m.Update({Copy(1, 42.4f, 30)}, 1, TaskbarEnd::None, 20000, true);
        check(v.permille == 424, "long copy: permille follows percent");
        v = m.Update({}, 1, TaskbarEnd::Completed, 40000, true);
        check(v.bar == TaskbarBar::Normal && v.permille == 1000 && v.badge == TaskbarBadge::None && !v.flash, "done in front: full bar, no badge, no flash");
        check(m.NextWakeMs() == 40000 + TaskbarProgressModel::kDoneHoldMs, "done: wakes when the hold ends");
        v = m.Update({}, 1, TaskbarEnd::Completed, 40000 + TaskbarProgressModel::kDoneHoldMs, true);
        check(v == TaskbarView{} || (v.bar == TaskbarBar::None && v.badge == TaskbarBadge::None), "done in front: cleared after the hold");
    }
    {   // Finished in the background: flash once, check badge until activation.
        TaskbarProgressModel m;
        m.Update({Copy(1, 5, 50)}, 1, TaskbarEnd::None, 0, false);
        m.Update({Copy(1, 6, 50)}, 1, TaskbarEnd::None, 1500, false);
        auto v = m.Update({}, 1, TaskbarEnd::Completed, 60000, false);
        check(v.flash && v.badge == TaskbarBadge::Done && v.bar == TaskbarBar::Normal, "done in background: flash + check during hold");
        v = m.Update({}, 1, TaskbarEnd::Completed, 60100, false);
        check(!v.flash, "flash is one-shot");
        v = m.Update({}, 1, TaskbarEnd::Completed, 70000, false);
        check(v.bar == TaskbarBar::None && v.badge == TaskbarBadge::Done && !v.active(), "done in background: check badge stays after the hold");
        m.Acknowledge();
        v = m.Update({}, 1, TaskbarEnd::Completed, 70100, true);
        check(v.badge == TaskbarBadge::None && v.bar == TaskbarBar::None, "activation clears the check badge");
    }
    {   // Failure: red with cross until activation; cancelled: gone.
        TaskbarProgressModel m;
        m.Update({Copy(1, 5, 50)}, 1, TaskbarEnd::None, 0, false);
        m.Update({Copy(1, 67, 20)}, 1, TaskbarEnd::None, 2000, false);
        auto v = m.Update({}, 1, TaskbarEnd::Failed, 3000, false);
        check(v.bar == TaskbarBar::Error && v.permille == 670 && v.badge == TaskbarBadge::Failed && v.flash, "failed in background: red at the stop point, cross, flash");
        v = m.Update({}, 1, TaskbarEnd::Failed, 600000, false);
        check(v.bar == TaskbarBar::Error, "failed in background: stays red");
        m.Acknowledge();
        v = m.Update({}, 1, TaskbarEnd::Failed, 600100, true);
        check(v.bar == TaskbarBar::None && v.badge == TaskbarBadge::None, "failed: activation clears");

        TaskbarProgressModel f;
        f.Update({Copy(1, 5, 50)}, 1, TaskbarEnd::None, 0, true);
        f.Update({Copy(1, 30, 20)}, 1, TaskbarEnd::None, 2000, true);
        v = f.Update({}, 1, TaskbarEnd::Failed, 3000, true);
        check(v.bar == TaskbarBar::Error && !v.flash, "failed in front: red, no flash");
        v = f.Update({}, 1, TaskbarEnd::Failed, 3000 + TaskbarProgressModel::kFailedInFrontMs, true);
        check(v.bar == TaskbarBar::None, "failed in front: clears by itself");

        TaskbarProgressModel c;
        c.Update({Copy(1, 5, 50)}, 1, TaskbarEnd::None, 0, false);
        c.Update({Copy(1, 30, 20)}, 1, TaskbarEnd::None, 2000, false);
        v = c.Update({}, 1, TaskbarEnd::Cancelled, 3000, false);
        check(v.bar == TaskbarBar::None && v.badge == TaskbarBadge::None && !v.flash, "cancelled: cleared at once");
    }
    {   // Delete: indeterminate until it has an estimate, delete badge.
        TaskbarProgressModel m;
        TaskbarTask d; d.task_id = 7; d.kind = TaskbarKind::Delete; d.indeterminate = true; d.started_ms = 1;
        auto v = m.Update({d}, 7, TaskbarEnd::None, 0, true);
        check(v.bar == TaskbarBar::None, "delete: hidden at start");
        v = m.Update({d}, 7, TaskbarEnd::None, 2999, true);
        check(v.bar == TaskbarBar::None, "delete without estimate: hidden before 3 s");
        v = m.Update({d}, 7, TaskbarEnd::None, 3000, true);
        check(v.bar == TaskbarBar::Indeterminate && v.badge == TaskbarBadge::Delete && v.percent == -1, "delete without estimate: indeterminate + delete badge at 3 s");
        d.indeterminate = false; d.percent = 12; d.remaining_seconds = 13;
        v = m.Update({d}, 7, TaskbarEnd::None, 3500, true);
        check(v.bar == TaskbarBar::Normal && v.permille == 120, "delete with estimate: percentage");
        TaskbarProgressModel e;
        TaskbarTask em; em.task_id = 9; em.kind = TaskbarKind::Emptying; em.indeterminate = true;
        v = e.Update({em}, 9, TaskbarEnd::None, 0, true);
        v = e.Update({em}, 9, TaskbarEnd::None, 400, true);
        check(v.bar == TaskbarBar::Indeterminate && v.badge == TaskbarBadge::Delete, "emptying the Recycle Bin: shown after 0.4 s");
    }
    {   // Attention and pause.
        TaskbarProgressModel m;
        TaskbarTask t = Copy(1, 30, 40);
        t.attention = true;
        auto v = m.Update({t}, 1, TaskbarEnd::None, 100, false);
        check(v.bar == TaskbarBar::Paused && v.badge == TaskbarBadge::Attention && v.permille == 300, "conflict: shown at once, yellow, ! badge");
        t.attention = false; t.paused = true;
        v = m.Update({t}, 1, TaskbarEnd::None, 5000, true);
        check(v.bar == TaskbarBar::Paused && v.badge == TaskbarBadge::Copy && v.paused && !v.can_pause, "paused: yellow, copy badge, resume offered");
        TaskbarTask scan = Copy(1, -1, -1); scan.indeterminate = true; scan.attention = true;
        TaskbarProgressModel s;
        s.Update({Copy(1, 25, 30)}, 1, TaskbarEnd::None, 0, true);
        s.Update({Copy(1, 25, 30)}, 1, TaskbarEnd::None, 1500, true);
        v = s.Update({scan}, 1, TaskbarEnd::None, 1600, true);
        check(v.bar == TaskbarBar::Paused && v.permille == 250, "waiting while counting: yellow at the last known point");
    }
    {   // Several tasks: one bar.
        TaskbarProgressModel m;
        auto a = Copy(1, 50, 10, 1);      // 10 s in, 10 s left: total 20
        auto b = Copy(2, 10, 90, 1);      // 10 s in, 90 s left: total 100
        m.Update({a, b}, 1, TaskbarEnd::None, 0, true);
        auto v = m.Update({a, b}, 1, TaskbarEnd::None, 10001, true);
        // (50*20 + 10*100) / 120 = 16.67%
        check(v.bar == TaskbarBar::Normal && v.permille == 167 && v.tasks == 2, "two tasks: weighted by expected total time");
        check(v.remaining_seconds == 90 && v.task_id == 1, "two tasks: the longest left, controls on the card's task");
        b.remaining_seconds = -1;
        v = m.Update({a, b}, 1, TaskbarEnd::None, 10002, true);
        check(v.permille == 300 && v.remaining_seconds < 0, "two tasks, one without estimate: equal weights, no time");
        TaskbarTask q = Copy(3, 0, -1); q.queued = true;
        v = m.Update({a, q}, 1, TaskbarEnd::None, 10003, true);
        check(v.permille == 500 && v.tasks == 2 && v.remaining_seconds < 0, "queued task: not in the bar, time unknown");
        v = m.Update({a, q}, 1, TaskbarEnd::None, 10003, true, 2046);
        check(v.tasks == 2048 && v.task_id == a.task_id && v.permille == 500 && v.remaining_seconds < 0,
              "compact queue keeps every task counted and only weights running progress");
        b.remaining_seconds = 30; b.indeterminate = true;
        v = m.Update({a, b}, 1, TaskbarEnd::None, 10004, true);
        check(v.bar == TaskbarBar::Indeterminate, "a task still counting: indeterminate");
        a.paused = true; b.paused = true; b.indeterminate = false;
        v = m.Update({a, b}, 1, TaskbarEnd::None, 10005, true);
        check(v.bar == TaskbarBar::Paused && v.paused, "every task paused: yellow");
        b.paused = false;
        v = m.Update({a, b}, 1, TaskbarEnd::None, 10006, true);
        check(v.bar == TaskbarBar::Normal && !v.paused && v.can_pause, "one of two paused: still green");
        TaskbarProgressModel n;
        auto almost = Copy(5, 95, -1); almost.near_done = true;
        auto other = Copy(6, 5, -1);
        v = n.Update({almost, other}, 5, TaskbarEnd::None, 0, true);
        v = n.Update({almost, other}, 5, TaskbarEnd::None, 3000, true);
        check(v.bar == TaskbarBar::Normal, "several tasks: shown after 3 s even when the card's task is nearly done");
    }
    {   // A new batch after a done badge starts clean.
        TaskbarProgressModel m;
        m.Update({Copy(1, 5, 50)}, 1, TaskbarEnd::None, 0, false);
        m.Update({Copy(1, 6, 50)}, 1, TaskbarEnd::None, 1500, false);
        m.Update({}, 1, TaskbarEnd::Completed, 3000, false);
        m.Update({}, 1, TaskbarEnd::Completed, 9000, false);
        auto v = m.Update({Copy(2, 1, 80)}, 2, TaskbarEnd::None, 10000, false);
        check(v.bar == TaskbarBar::None && v.badge == TaskbarBadge::None, "new batch: the old check badge goes, the new one waits for its show time");
        v = m.Update({Copy(2, 2, 79)}, 2, TaskbarEnd::None, 11000, false);
        check(v.bar == TaskbarBar::Normal && v.badge == TaskbarBadge::Copy, "new batch: shown at its own 1 s");
    }
#ifdef _WIN32
    for (int size : {16, 20, 24, 32}) {
        for (auto badge : {TaskbarBadge::Copy, TaskbarBadge::Delete, TaskbarBadge::Attention, TaskbarBadge::Done, TaskbarBadge::Failed}) {
            HICON icon = pulse::MakeTaskbarBadgeIcon(badge, 0x202020, size);
            ICONINFO info{};
            bool ok = icon && GetIconInfo(icon, &info);
            BITMAP bm{};
            if (ok) { ok = GetObjectW(info.hbmColor, sizeof(bm), &bm) && bm.bmWidth == size; DeleteObject(info.hbmColor); DeleteObject(info.hbmMask); }
            if (icon) DestroyIcon(icon);
            if (!ok) { check(false, "badge icon builds at every size"); goto icons_done; }
        }
        for (auto glyph : {pulse::ThumbGlyph::Pause, pulse::ThumbGlyph::Resume, pulse::ThumbGlyph::Show, pulse::ThumbGlyph::Cancel}) {
            HICON icon = pulse::MakeThumbButtonIcon(glyph, true, size);
            if (!icon) { check(false, "thumb icon builds at every size"); goto icons_done; }
            DestroyIcon(icon);
        }
    }
    check(true, "badge and thumbnail icons build at 16/20/24/32 px");
    check(pulse::MakeTaskbarBadgeIcon(TaskbarBadge::None, 0x202020, 16) == nullptr, "no icon for no badge");
icons_done:
#endif
    std::printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
