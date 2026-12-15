#pragma once
// What Pulse's taskbar button shows while files are copied, moved or deleted:
// the system progress bar, a state badge (the overlay icon) and the thumbnail
// controls. Pure logic, no Win32: taskbar_progress.cpp feeds it the running
// tasks and applies the view.
//
//  - It appears under the same rule as the progress window's auto-show
//    (after 1 s when at least 3 s are left, after 3 s while there is no
//    estimate and the task is not nearly done, 0.4 s for emptying the Recycle
//    Bin), so short tasks never touch the taskbar. A conflict or a consent
//    prompt shows it at once.
//  - Several tasks make one bar: their percentages weighted by each task's
//    expected total time (elapsed + left), equal weights while any has no
//    estimate. Any task still counting makes it indeterminate.
//  - Yellow (paused) while every running task is paused or something waits
//    for the person; red only when the work ended in a failure.
//  - Done: full for a moment, then gone. Finished while the window was in the
//    background: a check badge stays (and the button flashes once) until the
//    window is activated. Failed: red with a cross until the window is
//    activated (a few seconds when it already was in front). Cancelled: gone.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace pulse::app {

enum class TaskbarBar : uint8_t { None, Indeterminate, Normal, Paused, Error };
enum class TaskbarBadge : uint8_t { None, Copy, Delete, Attention, Done, Failed };
enum class TaskbarKind : uint8_t { Transfer, Delete, Emptying };

// One running or queued task, already reduced from ops::OpStatus.
struct TaskbarTask {
    uint64_t task_id = 0;
    TaskbarKind kind = TaskbarKind::Transfer;
    bool queued = false;
    bool attention = false;      // a conflict or a consent prompt waits for the person
    bool paused = false;         // paused or a pause was requested
    bool can_pause = false;
    bool indeterminate = false;  // still counting, or no percentage worth showing yet
    bool near_done = false;      // the auto-show rule's "nearly done" (no estimate yet)
    float percent = -1.0f;       // 0..100 when determinate
    double remaining_seconds = -1.0;  // < 0: no estimate yet
    uint64_t started_ms = 0;     // GetTickCount64 at start, 0 unknown
};

// How the presented task ended, when nothing runs any more.
enum class TaskbarEnd : uint8_t { None, Completed, Failed, Cancelled };

struct TaskbarView {
    TaskbarBar bar = TaskbarBar::None;
    int permille = 0;                 // 0..1000 for Normal, Paused and Error
    TaskbarBadge badge = TaskbarBadge::None;
    TaskbarKind kind = TaskbarKind::Transfer;
    uint64_t task_id = 0;             // the task the card shows
    size_t tasks = 0;                 // tasks counted (running and queued)
    int percent = -1;                 // whole percent for the tooltip, -1: none
    double remaining_seconds = -1.0;  // all counted tasks, -1: unknown
    bool can_pause = false;           // some running task can pause
    bool paused = false;              // every running task is paused
    bool attention = false;
    bool flash = false;               // one-shot: ended while the window was in the background
    bool active() const { return bar != TaskbarBar::None && badge != TaskbarBadge::Done && badge != TaskbarBadge::Failed; }
    bool operator==(const TaskbarView&) const = default;
};

class TaskbarProgressModel {
public:
    static constexpr uint64_t kAutoShowEarliestMs = 1000;
    static constexpr uint64_t kAutoShowWithoutEstimateMs = 3000;
    static constexpr uint64_t kEmptyingShowMs = 400;
    static constexpr double kMinRemainingSeconds = 3.0;
    static constexpr uint64_t kDoneHoldMs = 800;
    static constexpr uint64_t kFailedInFrontMs = 4000;

    // Include all running tasks and at least one queued task if any wait.
    // Count further waiting tasks in omitted_queued. `presented_task` is the task
    // the card shows when several run. `end`: how the presented task ended,
    // read once nothing runs. `foreground`: the window (or a window it owns)
    // is the active one.
    TaskbarView Update(const std::vector<TaskbarTask>& tasks, uint64_t presented_task, TaskbarEnd end,
                       uint64_t now_ms, bool foreground, size_t omitted_queued = 0) {
        if (!tasks.empty()) return UpdateRunning(tasks, presented_task, now_ms, omitted_queued);
        if (in_batch_) {
            in_batch_ = false;
            if (shown_) StartTail(end, now_ms, foreground);
            shown_ = false;
        }
        return Tail(now_ms);
    }

    // The window was activated: whatever waited for the person was seen.
    void Acknowledge() {
        if (tail_ == TailState::DoneBadge || tail_ == TailState::Failed) tail_ = TailState::None;
        done_badge_ = false;
        flash_pending_ = false;
    }

    // When Update must run again although no task changed (a hold ends, a
    // delayed show becomes due); 0: not needed.
    uint64_t NextWakeMs() const {
        if (in_batch_ && !shown_) return batch_since_ + kAutoShowEarliestMs;
        if (tail_ == TailState::DoneHold) return tail_until_;
        if (tail_ == TailState::Failed && tail_until_) return tail_until_;
        return 0;
    }
    bool Shown() const { return shown_; }

private:
    enum class TailState : uint8_t { None, DoneHold, DoneBadge, Failed };

    static int Permille(float percent) {
        return std::clamp(static_cast<int>(std::lround(percent * 10.0f)), 0, 1000);
    }

    TaskbarView UpdateRunning(const std::vector<TaskbarTask>& tasks, uint64_t presented_task, uint64_t now,
                              size_t omitted_queued) {
        if (!in_batch_) {
            in_batch_ = true;
            batch_since_ = now;
            shown_ = false;
            tail_ = TailState::None;
            done_badge_ = false;
            flash_pending_ = false;
        }
        const TaskbarTask* primary = nullptr;
        bool attention = false, any_queued = false, indeterminate = false, all_paused = true, can_pause = false;
        size_t running = 0;
        for (const auto& task : tasks) {
            if (task.task_id == presented_task) primary = &task;
            attention = attention || task.attention;
            if (task.queued) { any_queued = true; continue; }
            ++running;
            indeterminate = indeterminate || task.indeterminate;
            all_paused = all_paused && task.paused;
            can_pause = can_pause || (task.can_pause && !task.paused);
        }
        if (!primary) {
            for (const auto& task : tasks) if (!task.queued) { primary = &task; break; }
            if (!primary) primary = &tasks.front();
        }
        if (running == 0) { indeterminate = true; all_paused = false; }

        // One bar for all running tasks.
        double remaining = -1.0;
        int permille = 0;
        if (!indeterminate) {
            double weighted = 0.0, weights = 0.0, longest = 0.0;
            bool all_estimated = true;
            for (const auto& task : tasks)
                if (!task.queued && (task.remaining_seconds < 0.0 || !task.started_ms)) all_estimated = false;
            for (const auto& task : tasks) {
                if (task.queued) continue;
                double weight = 1.0;
                if (all_estimated) {
                    const double elapsed = now > task.started_ms ? (now - task.started_ms) / 1000.0 : 0.0;
                    weight = std::max(elapsed + task.remaining_seconds, 0.001);
                }
                weighted += std::clamp(static_cast<double>(task.percent), 0.0, 100.0) * weight;
                weights += weight;
                longest = std::max(longest, task.remaining_seconds);
            }
            permille = weights > 0.0 ? Permille(static_cast<float>(weighted / weights)) : 0;
            bool every_estimate = true;
            for (const auto& task : tasks) if (!task.queued && task.remaining_seconds < 0.0) every_estimate = false;
            if (every_estimate && !any_queued) remaining = longest;
        }

        if (!shown_) {
            const uint64_t waited = now - batch_since_;
            bool due = attention;
            if (!due) {
                if (primary->kind == TaskbarKind::Emptying) due = waited >= kEmptyingShowMs;
                else if (primary->remaining_seconds >= 0.0)
                    due = waited >= kAutoShowEarliestMs && primary->remaining_seconds >= kMinRemainingSeconds;
                else due = waited >= kAutoShowWithoutEstimateMs && !primary->near_done;
                // Several tasks together take long even when the presented one is nearly done.
                if (!due && running + (any_queued ? 1 : 0) > 1) due = waited >= kAutoShowWithoutEstimateMs;
            }
            shown_ = due;
        }
        if (!shown_) return {};

        TaskbarView view;
        view.tasks = tasks.size() + omitted_queued;
        view.task_id = primary->task_id;
        view.kind = primary->kind;
        view.attention = attention;
        view.paused = all_paused && running > 0;
        view.can_pause = can_pause;
        view.remaining_seconds = remaining;
        view.permille = permille;
        view.percent = indeterminate ? -1 : permille / 10;
        // A waiting prompt keeps the bar where it stopped, in yellow.
        view.bar = (attention || view.paused) ? TaskbarBar::Paused
                 : indeterminate ? TaskbarBar::Indeterminate : TaskbarBar::Normal;
        if (view.bar == TaskbarBar::Paused && indeterminate) view.permille = last_permille_;
        view.badge = attention ? TaskbarBadge::Attention
                   : primary->kind == TaskbarKind::Transfer ? TaskbarBadge::Copy : TaskbarBadge::Delete;
        if (!indeterminate) last_permille_ = permille;
        last_view_ = view;
        return view;
    }

    void StartTail(TaskbarEnd end, uint64_t now, bool foreground) {
        tail_until_ = 0;
        switch (end) {
        case TaskbarEnd::Cancelled:
            tail_ = TailState::None;
            return;
        case TaskbarEnd::Failed:
            tail_ = TailState::Failed;
            tail_until_ = foreground ? now + kFailedInFrontMs : 0;
            flash_pending_ = !foreground;
            return;
        case TaskbarEnd::Completed:
        case TaskbarEnd::None:
            tail_ = TailState::DoneHold;
            tail_until_ = now + kDoneHoldMs;
            done_badge_ = !foreground;
            flash_pending_ = !foreground;
            return;
        }
    }

    TaskbarView Tail(uint64_t now) {
        TaskbarView view;
        view.kind = last_view_.kind;
        view.task_id = last_view_.task_id;
        if (tail_ == TailState::DoneHold && now >= tail_until_)
            tail_ = done_badge_ ? TailState::DoneBadge : TailState::None;
        if (tail_ == TailState::Failed && tail_until_ && now >= tail_until_) tail_ = TailState::None;
        switch (tail_) {
        case TailState::None: break;
        case TailState::DoneHold:
            view.bar = TaskbarBar::Normal;
            view.permille = 1000;
            view.percent = 100;
            view.badge = done_badge_ ? TaskbarBadge::Done : TaskbarBadge::None;
            break;
        case TailState::DoneBadge:
            view.badge = TaskbarBadge::Done;
            break;
        case TailState::Failed:
            view.bar = TaskbarBar::Error;
            view.permille = std::max(last_permille_, 1);
            view.percent = last_permille_ / 10;
            view.badge = TaskbarBadge::Failed;
            break;
        }
        view.flash = flash_pending_;
        flash_pending_ = false;
        return view;
    }

    bool in_batch_ = false;
    bool shown_ = false;
    uint64_t batch_since_ = 0;
    TailState tail_ = TailState::None;
    uint64_t tail_until_ = 0;
    bool done_badge_ = false;
    bool flash_pending_ = false;
    int last_permille_ = 0;
    TaskbarView last_view_{};
};

}  // namespace pulse::app
