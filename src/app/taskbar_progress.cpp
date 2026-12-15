#include "taskbar_progress.h"

#include "app_internal.h"
#include "app_ops_ui.h"
#include "taskbar_badge_icon.h"
#include "taskbar_progress_model.h"
#include "window_identity_ui.h"
#include "../common/localization.h"
#include "../common/windows_compat.h"
#include "../ui/file_operation_progress_state.h"

#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pulse {
namespace {

constexpr UINT_PTR kTimerId = 0x7A57;
constexpr ULONGLONG kThrottleMs = 100;
constexpr ULONGLONG kHeartbeatMs = 500;
constexpr UINT kButtonPause = 0x7A51, kButtonShow = 0x7A52, kButtonCancel = 0x7A53;

struct Controller {
    HWND hwnd = nullptr;  // the window whose button shows progress
    Microsoft::WRL::ComPtr<ITaskbarList3> taskbar;
    bool taskbar_failed = false;
    app::TaskbarProgressModel model;
    app::TaskbarView applied{};
    bool applied_any = false;
    app::TaskbarBadge badge = app::TaskbarBadge::None;
    HICON badge_icon = nullptr;
    int badge_size = 0;
    bool badge_light = false;
    std::vector<HWND> buttons_added;
    HICON thumb_icons[4]{};
    int thumb_size = 0;
    bool thumb_light = false;
    uint32_t buttons_key = 0xFFFFFFFF;
    std::wstring tip;
    ULONGLONG last_sync = 0;
};
Controller& C() {
    static Controller controller;
    return controller;
}

ITaskbarList3* Taskbar() {
    auto& c = C();
    if (!c.taskbar && !c.taskbar_failed) {
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&c.taskbar))) ||
            FAILED(c.taskbar->HrInit())) {
            c.taskbar.Reset();
            c.taskbar_failed = true;  // no shell taskbar in this session
        }
    }
    return c.taskbar.Get();
}

bool QuickType(ops::OpType type) {
    return type == ops::OpType::Rename || type == ops::OpType::CreateFolder || type == ops::OpType::CreateTextFile;
}

app::TaskbarTask ToTask(const ops::OpStatus& st, uint64_t now) {
    app::TaskbarTask t;
    t.task_id = st.task_id;
    t.kind = st.type == ops::OpType::EmptyRecycle ? app::TaskbarKind::Emptying
           : (st.type == ops::OpType::RecycleDelete || st.type == ops::OpType::RealDelete) ? app::TaskbarKind::Delete
           : app::TaskbarKind::Transfer;
    t.queued = st.phase == ops::OpPhase::Queued;
    t.attention = st.phase == ops::OpPhase::WaitingForConflict || st.authorization != ops::AuthorizationState::None;
    t.paused = st.phase == ops::OpPhase::Paused || st.pause_requested;
    t.can_pause = st.can_pause;
    bool indeterminate = ui::TransferIndeterminate(st);
    // A delete counts items until it has an estimate (the card shows "N 个");
    // its percentage is worth showing only from then on.
    if (t.kind == app::TaskbarKind::Delete && ui::TransferHasAdvisoryEta(st)) {
        const auto stage = ui::TransferEtaStage(st, now);
        indeterminate = stage != ops::EtaStage::Range && stage != ops::EtaStage::Finishing;
    }
    t.indeterminate = indeterminate || st.percent < 0.0f;
    t.percent = st.percent;
    t.remaining_seconds = ui::TransferAutoShowRemainingSeconds(st, now);
    t.near_done = ui::TransferNearDoneSuppressesAutoShow(st);
    t.started_ms = st.started_tick;
    return t;
}

app::TaskbarEnd EndOf(const ops::OpStatus& st) {
    if (st.task_id == 0 || st.active) return app::TaskbarEnd::None;
    if (st.phase == ops::OpPhase::Failed) {
        const std::wstring cancelled = L"\u5DF2\u53D6\u6D88";  // 已取消
        if (st.last_error == cancelled || st.last_error == l10n::Cn(cancelled.c_str()) || st.last_error == L"Canceled" ||
            (st.external && st.external_outcome == ops::ExternalOutcome::Cancelled))
            return app::TaskbarEnd::Cancelled;
        return app::TaskbarEnd::Failed;
    }
    if (st.phase == ops::OpPhase::Completed)
        return st.failed_items > 0 ? app::TaskbarEnd::Failed : app::TaskbarEnd::Completed;
    return app::TaskbarEnd::None;
}

bool InFront(HWND hwnd) {
    const HWND fg = GetForegroundWindow();
    return fg && (fg == hwnd || GetAncestor(fg, GA_ROOTOWNER) == hwnd);
}

std::wstring Trimmed(std::wstring text) {
    while (!text.empty() && text.back() == L' ') text.pop_back();
    while (!text.empty() && text.front() == L' ') text.erase(text.begin());
    return text;
}

std::wstring Duration(uint64_t seconds) {
    if (seconds < 60) return std::to_wstring(std::max<uint64_t>(seconds, 1)) + l10n::Get(l10n::StringId::OpSeconds);
    if (seconds < 3600) return std::to_wstring((seconds + 59) / 60) + L" " + Trimmed(l10n::Get(l10n::StringId::OpMinutes));
    return std::to_wstring((seconds + 3599) / 3600) + L" " + Trimmed(l10n::Get(l10n::StringId::OpHours));
}

std::wstring Verb(const ops::OpStatus* st, app::TaskbarKind kind) {
    if (st) {
        switch (st->type) {
        case ops::OpType::Copy: return l10n::Get(l10n::StringId::OpCopying);
        case ops::OpType::Move:
        case ops::OpType::RestoreRecycle: return l10n::Get(l10n::StringId::OpMoving);
        case ops::OpType::RecycleDelete:
        case ops::OpType::RealDelete: return l10n::Get(l10n::StringId::OpDeleting);
        case ops::OpType::EmptyRecycle: return l10n::Get(l10n::StringId::OpEmptying);
        case ops::OpType::External:
            if (!st->external_title.empty()) return st->external_title;
            break;
        default: break;
        }
    }
    return l10n::Get(kind == app::TaskbarKind::Transfer ? l10n::StringId::OpCopying
                   : kind == app::TaskbarKind::Emptying ? l10n::StringId::OpEmptying : l10n::StringId::OpDeleting);
}

// "正在复制 42% · 约 2 分", "3 个任务 · 正在删除 · 约 13–26 秒", "已暂停 42%".
std::wstring StatusText(const app::TaskbarView& v, const ops::OpStatus* st, uint64_t now) {
    if (v.badge == app::TaskbarBadge::Failed) return l10n::Get(l10n::StringId::OpFailed);
    if (v.bar == app::TaskbarBar::None)
        return v.badge == app::TaskbarBadge::Done ? l10n::Get(l10n::StringId::OpCompleted) : std::wstring{};
    if (v.tasks == 0) return l10n::Get(l10n::StringId::OpCompleted);  // the full bar's short hold
    std::wstring text = v.attention ? l10n::Get(l10n::StringId::OpWaiting)
                      : v.paused ? l10n::Get(l10n::StringId::OpPaused) : Verb(st, v.kind);
    if (v.percent >= 0) text += L" " + std::to_wstring(v.percent) + L"%";
    std::wstring eta;
    if (!v.attention && !v.paused) {
        if (v.tasks <= 1 && st) {
            if (auto advisory = ui::TransferAdvisoryEtaText(*st, now, [](uint64_t s) { return Duration(s); }))
                eta = *advisory;
        }
        if (eta.empty() && v.remaining_seconds > 0.5)
            eta = l10n::Get(l10n::StringId::OpApprox) + Duration(static_cast<uint64_t>(std::ceil(v.remaining_seconds)));
    }
    if (!eta.empty()) text += L" \u00B7 " + Trimmed(eta);
    if (v.tasks > 1) {
        wchar_t count[64]{};
        swprintf_s(count, l10n::Get(l10n::StringId::TaskbarTaskCount).c_str(), static_cast<unsigned>(v.tasks));
        text = std::wstring(count) + L" \u00B7 " + text;
    }
    return text;
}

TBPFLAG Flag(app::TaskbarBar bar) {
    switch (bar) {
    case app::TaskbarBar::Indeterminate: return TBPF_INDETERMINATE;
    case app::TaskbarBar::Normal: return TBPF_NORMAL;
    case app::TaskbarBar::Paused: return TBPF_PAUSED;
    case app::TaskbarBar::Error: return TBPF_ERROR;
    case app::TaskbarBar::None: break;
    }
    return TBPF_NOPROGRESS;
}

std::wstring BadgeLabel(app::TaskbarBadge badge, app::TaskbarKind kind) {
    switch (badge) {
    case app::TaskbarBadge::Copy: return l10n::Get(l10n::StringId::OpCopying);
    case app::TaskbarBadge::Delete: return Verb(nullptr, kind);
    case app::TaskbarBadge::Attention: return l10n::Get(l10n::StringId::OpWaiting);
    case app::TaskbarBadge::Done: return l10n::Get(l10n::StringId::OpCompleted);
    case app::TaskbarBadge::Failed: return l10n::Get(l10n::StringId::OpFailed);
    case app::TaskbarBadge::None: break;
    }
    return {};
}

int SmallIconSize(HWND hwnd) {
    return pulse::compat::SystemMetricsForDpi(SM_CXSMICON, pulse::compat::WindowDpi(hwnd));
}

void ApplyBadge(AppState& s, ITaskbarList3* taskbar, const app::TaskbarView& view) {
    auto& c = C();
    const int size = SmallIconSize(s.hwnd);
    const bool light = TaskbarUsesLightTheme();
    if (view.badge == c.badge && (view.badge == app::TaskbarBadge::None || (size == c.badge_size && light == c.badge_light)))
        return;
    if (view.badge == app::TaskbarBadge::None) {
        c.badge = app::TaskbarBadge::None;
        taskbar->SetOverlayIcon(s.hwnd, nullptr, nullptr);
        if (c.badge_icon) DestroyIcon(c.badge_icon);
        c.badge_icon = nullptr;
        SyncWindowOverlay(s);  // the identity dot comes back when several windows are open
        return;
    }
    HICON icon = MakeTaskbarBadgeIcon(view.badge, light ? 0xEEEEEE : 0x202020, size);
    if (!icon) return;
    const std::wstring label = BadgeLabel(view.badge, view.kind);
    taskbar->SetOverlayIcon(s.hwnd, icon, label.c_str());
    if (c.badge_icon) DestroyIcon(c.badge_icon);
    c.badge_icon = icon;
    c.badge = view.badge;
    c.badge_size = size;
    c.badge_light = light;
}

void ApplyButtons(AppState& s, ITaskbarList3* taskbar, const app::TaskbarView& view) {
    auto& c = C();
    const bool running = view.active();
    const bool show_pause = running && (view.can_pause || view.paused);
    const bool show_card = running || view.badge == app::TaskbarBadge::Failed;
    const bool show_cancel = running;
    const int size = SmallIconSize(s.hwnd);
    const bool light_glyph = !TaskbarUsesLightTheme();
    const bool added = std::find(c.buttons_added.begin(), c.buttons_added.end(), s.hwnd) != c.buttons_added.end();
    if (!added && !show_card) return;  // the toolbar is added the first time it has something to offer
    const uint32_t key = (show_pause ? 1u : 0u) | (view.paused ? 2u : 0u) | (show_card ? 4u : 0u) |
                         (show_cancel ? 8u : 0u) | (light_glyph ? 16u : 0u) | (static_cast<uint32_t>(size) << 8);
    if (added && key == c.buttons_key) return;
    if (size != c.thumb_size || light_glyph != c.thumb_light || !c.thumb_icons[0]) {
        for (auto& icon : c.thumb_icons) { if (icon) DestroyIcon(icon); icon = nullptr; }
        const ThumbGlyph glyphs[4] = {ThumbGlyph::Pause, ThumbGlyph::Resume, ThumbGlyph::Show, ThumbGlyph::Cancel};
        for (int i = 0; i < 4; ++i) c.thumb_icons[i] = MakeThumbButtonIcon(glyphs[i], light_glyph, size);
        c.thumb_size = size;
        c.thumb_light = light_glyph;
    }
    THUMBBUTTON buttons[3]{};
    const auto fill = [](THUMBBUTTON& b, UINT id, HICON icon, const std::wstring& tip, bool visible) {
        b.dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
        b.iId = id;
        b.hIcon = icon;
        wcsncpy_s(b.szTip, tip.c_str(), _TRUNCATE);
        b.dwFlags = visible ? THBF_ENABLED : THBF_HIDDEN;
    };
    fill(buttons[0], kButtonPause, c.thumb_icons[view.paused ? 1 : 0],
         l10n::Get(view.paused ? l10n::StringId::OpResume : l10n::StringId::OpPause), show_pause);
    fill(buttons[1], kButtonShow, c.thumb_icons[2], l10n::Get(l10n::StringId::TaskbarShowProgress), show_card);
    fill(buttons[2], kButtonCancel, c.thumb_icons[3], l10n::Get(l10n::StringId::Cancel), show_cancel);
    if (!added) {
        if (FAILED(taskbar->ThumbBarAddButtons(s.hwnd, 3, buttons))) return;  // no button yet; TaskbarButtonCreated retries
        c.buttons_added.push_back(s.hwnd);
    } else if (FAILED(taskbar->ThumbBarUpdateButtons(s.hwnd, 3, buttons))) {
        return;
    }
    c.buttons_key = key;
}

void ClearWindow(HWND hwnd) {
    auto& c = C();
    if (!hwnd) return;
    if (ITaskbarList3* taskbar = Taskbar()) {
        taskbar->SetProgressState(hwnd, TBPF_NOPROGRESS);
        taskbar->SetThumbnailTooltip(hwnd, nullptr);
        if (c.badge != app::TaskbarBadge::None) taskbar->SetOverlayIcon(hwnd, nullptr, nullptr);
        if (std::find(c.buttons_added.begin(), c.buttons_added.end(), hwnd) != c.buttons_added.end()) {
            THUMBBUTTON hidden[3]{};
            const UINT ids[3] = {kButtonPause, kButtonShow, kButtonCancel};
            for (int i = 0; i < 3; ++i) { hidden[i].dwMask = THB_FLAGS; hidden[i].iId = ids[i]; hidden[i].dwFlags = THBF_HIDDEN; }
            taskbar->ThumbBarUpdateButtons(hwnd, 3, hidden);
        }
    }
    const bool had_badge = c.badge != app::TaskbarBadge::None;
    c.badge = app::TaskbarBadge::None;
    if (had_badge) if (AppState* old = GetAppState(hwnd)) SyncWindowOverlay(*old);
    c.applied = {};
    c.applied_any = false;
    c.buttons_key = 0xFFFFFFFF;
    c.tip.clear();
}

void Schedule(HWND hwnd, ULONGLONG delay_ms);

void CALLBACK TimerProc(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    KillTimer(hwnd, id);
    if (AppState* s = GetAppState(hwnd)) SyncTaskbarProgress(*s, true);
}

void Schedule(HWND hwnd, ULONGLONG delay_ms) {
    if (hwnd) SetTimer(hwnd, kTimerId, static_cast<UINT>(std::clamp<ULONGLONG>(delay_ms, 10, 60000)), TimerProc);
}

AppState& Target(AppState& s) {
    AppState* ui = GetAppState(s.ops.UiWindow());
    return ui && ui->hwnd ? *ui : s;
}

}  // namespace

void SyncTaskbarProgress(AppState& any, bool force) {
    AppState& s = Target(any);
    auto& c = C();
    if (!s.hwnd) return;
    const ULONGLONG now = GetTickCount64();
    if (!force && c.hwnd == s.hwnd && now - c.last_sync < kThrottleMs) {
        Schedule(s.hwnd, kThrottleMs - (now - c.last_sync));
        return;
    }
    c.last_sync = now;
    if (c.hwnd != s.hwnd) {
        if (c.hwnd) {
            KillTimer(c.hwnd, kTimerId);
            ClearWindow(c.hwnd);
        }
        c.hwnd = s.hwnd;
    }

    // Waiting tasks contribute a count and make the remaining time unknown.
    // One representative also covers the transition with no running task.
    const auto snapshot = s.ops.TaskList(1);
    const auto& statuses = snapshot.tasks;
    std::vector<app::TaskbarTask> tasks;
    for (const auto& st : statuses)
        if ((st.active || st.phase == ops::OpPhase::Queued) && !QuickType(st.type)) tasks.push_back(ToTask(st, now));
    const ops::OpStatus presented = tasks.empty() ? s.ops.Status() : ops::OpStatus{};
    const uint64_t card_task = s.operationUiTaskId ? s.operationUiTaskId : (tasks.empty() ? 0 : tasks.front().task_id);
    const app::TaskbarView view = c.model.Update(tasks, card_task, tasks.empty() ? EndOf(presented) : app::TaskbarEnd::None,
                                                 now, InFront(s.hwnd), snapshot.omitted_queued);
    const ops::OpStatus* shown = nullptr;
    for (const auto& st : statuses) if (st.task_id == view.task_id) { shown = &st; break; }

    if (ITaskbarList3* taskbar = Taskbar()) {
        const bool valued = view.bar == app::TaskbarBar::Normal || view.bar == app::TaskbarBar::Paused ||
                            view.bar == app::TaskbarBar::Error;
        const bool state_changed = !c.applied_any || view.bar != c.applied.bar;
        if (valued && (state_changed || view.permille != c.applied.permille)) {
            // A value switches an empty or indeterminate bar to normal, so the
            // state follows the value.
            taskbar->SetProgressValue(s.hwnd, static_cast<ULONGLONG>(view.permille), 1000);
            if (view.bar != app::TaskbarBar::Normal || state_changed) taskbar->SetProgressState(s.hwnd, Flag(view.bar));
        } else if (state_changed) {
            taskbar->SetProgressState(s.hwnd, Flag(view.bar));
        }
        ApplyBadge(s, taskbar, view);
        ApplyButtons(s, taskbar, view);
        const std::wstring text = StatusText(view, shown, now);
        const std::wstring name = WindowIdentityShown(s) ? WindowDisplayName(s) : std::wstring(L"Pulse");
        const std::wstring tip = text.empty() ? std::wstring{} : name + L" \u2014 " + text;
        if (tip != c.tip) {
            taskbar->SetThumbnailTooltip(s.hwnd, tip.empty() ? nullptr : tip.c_str());
            c.tip = tip;
        }
    }
    if (view.flash && !s.hidden_to_tray) {
        FLASHWINFO flash{sizeof(flash), s.hwnd, FLASHW_TRAY, 2, 0};
        FlashWindowEx(&flash);
    }
    // Hidden to the notification area: no button, so the icon's tip tells.
    const std::wstring text = StatusText(view, shown, now);
    s.tray_controller.SetTip(text.empty() ? std::wstring{} : L"Pulse \u2014 " + text);
    c.applied = view;
    c.applied.flash = false;
    c.applied_any = true;

    ULONGLONG next = 0;
    if (const uint64_t wake = c.model.NextWakeMs()) next = wake > now ? wake - now : 10;
    if (view.active()) next = next ? std::min<ULONGLONG>(next, kHeartbeatMs) : kHeartbeatMs;
    if (next) Schedule(s.hwnd, next);
    else KillTimer(s.hwnd, kTimerId);
}

void ResetTaskbarProgressButton(AppState& s) {
    auto& c = C();
    std::erase(c.buttons_added, s.hwnd);
    if (c.hwnd != s.hwnd) return;
    c.applied = {};
    c.applied_any = false;
    c.badge = app::TaskbarBadge::None;
    c.buttons_key = 0xFFFFFFFF;
    c.tip.clear();
}

bool HandleTaskbarProgressCommand(AppState& s, WPARAM wparam) {
    if (HIWORD(wparam) != THBN_CLICKED) return false;
    const UINT id = LOWORD(wparam);
    if (id != kButtonPause && id != kButtonShow && id != kButtonCancel) return false;
    auto& c = C();
    if (id == kButtonPause) {
        const auto statuses = s.ops.ActiveStatuses(false);
        for (const auto& st : statuses) {
            if (!st.active || QuickType(st.type) || st.phase == ops::OpPhase::Queued) continue;
            const bool paused = st.phase == ops::OpPhase::Paused || st.pause_requested;
            if (c.applied.paused && paused) s.ops.ResumeTask(st.task_id);
            else if (!c.applied.paused && !paused && st.can_pause) s.ops.PauseTask(st.task_id);
        }
    } else if (id == kButtonShow) {
        if (IsIconic(s.hwnd)) ShowWindow(s.hwnd, SW_RESTORE);
        SetForegroundWindow(s.hwnd);
        c.model.Acknowledge();
        PinAndShowOperationWindow(s);
    } else if (c.applied.task_id) {
        s.ops.CancelTask(c.applied.task_id);
    }
    SyncTaskbarProgress(s, true);
    return true;
}

void NoteTaskbarProgressActivated(AppState& s) {
    auto& c = C();
    if (c.hwnd != s.hwnd || !c.applied_any) return;
    c.model.Acknowledge();
    SyncTaskbarProgress(s, true);
}

void ReleaseTaskbarProgress(AppState& s) {
    auto& c = C();
    std::erase(c.buttons_added, s.hwnd);
    if (c.hwnd != s.hwnd) return;
    KillTimer(s.hwnd, kTimerId);
    c.hwnd = nullptr;
    c.applied = {};
    c.applied_any = false;
    c.badge = app::TaskbarBadge::None;
    if (c.badge_icon) DestroyIcon(c.badge_icon);
    c.badge_icon = nullptr;
    c.buttons_key = 0xFFFFFFFF;
    c.tip.clear();
    c.model = {};
}

bool TaskbarProgressOwnsOverlay(const AppState& s) {
    const auto& c = C();
    return c.hwnd && c.hwnd == s.hwnd && c.badge != app::TaskbarBadge::None;
}

}  // namespace pulse
