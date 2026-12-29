#pragma once

#include "FluentTokens.h"
#include "confirm_dialog.h"
#include "fluent_components.h"
#include "ui_compositor.h"
#include "operation_flight.h"
#include "fluent_menu.h"
#include "../ops/ops_manager.h"

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pulse::app { class FramePump; }

namespace pulse::ui {

struct FileOperationCallbacks {
    std::function<void()> cancel;
    std::function<void(uint64_t)> cancel_task;
    std::function<void()> pause;
    std::function<void()> resume;
    std::function<void()> dismiss;
    std::function<void(uint64_t)> pause_task;
    std::function<void(uint64_t)> resume_task;
    std::function<void(uint64_t)> dismiss_task;
    std::function<void(uint64_t, uint64_t)> skip_current;
    std::function<void(uint64_t)> retry_authorization;
    std::function<void(uint64_t)> skip_authorization;
    // Partial failure: re-queue failed items (OpsManager::RetryFailedItems)
    // and open the destination folder.
    std::function<std::vector<ops::OpsManager::RetrySpawn>(uint64_t, const std::vector<size_t>&)> retry_failed;
    std::function<bool(uint64_t)> can_retry_copy_remainder;
    std::function<void(uint64_t)> retry_copy_remainder;
    std::function<void(const std::wstring&)> open_folder;
    std::function<void(const std::wstring&)> open_native_folder;
    std::function<void(uint64_t)> locate_results;
    std::function<void(uint64_t, int)> more_action;
    // A button of an ended plugin task (OpsManager::InvokeExternalTaskAction).
    std::function<void(uint64_t, const std::string&)> task_action;
    // Screen point of the status-bar operation pill: hiding shrinks the card
    // toward it, reopening from the pill grows it from there. Empty = unknown.
    std::function<std::optional<POINT>()> status_anchor;
    // The card finished shrinking into the pill (or hid without motion).
    std::function<void()> reached_status;
    // How a finished task ended (OpsManager::FinalStatus): retries that ran
    // back to back are only partly seen through Update.
    std::function<std::optional<ops::OpStatus>(uint64_t)> task_outcome;
    // The engine's background speed history (OpsManager::SpeedGraph): a card
    // first shown late, or shown again after hiding, draws the whole run.
    std::function<ops::OpSpeedGraph(uint64_t)> speed_history;
    // A row of the other-operations strip was clicked: show that task here.
    std::function<void(uint64_t)> select_task;
};

// What the footer offers while failed items are listed.
struct TransferFailureView {
    bool native_handoff = false;
    bool on = false;
    bool can_retry = false;   // a listed item can be retried
    bool can_retry_copy_remainder = false;
    bool can_open = false;    // the destination folder is known
};

class FileOperationWindow {
public:
    FileOperationWindow();
    ~FileOperationWindow();

    bool Create(HWND owner, FileOperationCallbacks callbacks);
    void Destroy();
    void SetTheme(bool dark, D2D1_COLOR_F accent);
    void Update(const ops::OpStatus& status);
    void SetPreparationOnly(bool on) { preparation_only_ = on; }
    // from_status: opened from the status-bar pill, so it grows out of it.
    void Show(bool activate = true, bool from_status = false);
    // Immediate, no motion (the app moving or closing the UI).
    void Hide();
    bool IsVisible() const;
    // A completed card's automatic close may hand off to another active task; manual hides may not.
    bool CanFollowNextTask() const;
    // When the window is built after the task started (first pill click), the
    // app passes the start it recorded so 已用时间 counts from the real start.
    void SetTaskStart(uint64_t task_id, std::chrono::steady_clock::time_point started);
    // A successful live task stays visible briefly; explicit summaries can opt out.
    void SetAutoClose(bool on);
    // Include every running task and enough queued rows for the expanded strip.
    static constexpr size_t kTaskExpandedRows = 8;
    void SetOtherTasks(std::vector<ops::OpStatus> tasks, size_t omitted_queued = 0);

private:
    friend struct FileOperationWindowTestAccess;
    friend struct NativeTaskProbe;
    friend struct OperationFlightTestAccess;
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    LRESULT HandleMessage(UINT message, WPARAM wparam, LPARAM lparam);
    void ApplyWindowTheme();
    void Render();
    void ResizeForDetails(bool preserve_center);
    int HitTestControl(float x, float y) const;
    void RequestDismiss(bool to_status = true);
    void RequestCancel();
    // Shrinks into the status pill, then hides; the task keeps running.
    void HideToStatus(bool after_success = false);
    POINT StatusZoomOrigin() const;
    void EndZoom();
    void FinishHideToStatus();
    void FinishShowFromStatus();
    void SyncSuccessDismiss();
    bool TickSuccessDismiss(ULONGLONG now);
    bool Shown() const;
    void CreateCardFormats();
    std::vector<FluentMenuItem> MoreItems() const;
    void RunMoreAction(int command);
    void ShowMoreMenu();
    bool SampleGraph(ULONGLONG now);
    bool NeedsContinuousAnimation() const;
    void AdvanceDisplayPercent();
    bool DisplayPercentMoving() const;
    bool ProgressAnimationPending() const;
    void SyncRenderTimer();
    void InvalidateProgress();
    bool progress_paint_pending_ = false;
    void FlushPaintStats();
    TransferFailureView FailureView() const;
public:
    // A retry started from the failed-items list: its outcome is shown in the
    // list (no separate locked-item prompt).
    bool TracksRetry(uint64_t task_id) const;
    uint64_t FailureBoardTaskId() const { return board_ ? board_->task_id : 0; }
private:
    size_t VisibleFailureRows() const;
    float FailureBlockDip() const;
    ops::OpStatus BoardStatus() const;
    void RetryFailureRows(const std::vector<size_t>& rows);
    void FinishRetry(const ops::OpStatus& status);

    bool preparation_only_ = false;
    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Compositor compositor_;
    fluent::Painter painter_;
    FileOperationCallbacks callbacks_;
    ops::OpStatus status_;
    void ObservePresentation(unsigned kind, ULONGLONG now, ULONGLONG elapsed = 0);
    ULONGLONG presentation_tick_[5]{};
    ULONGLONG presentation_report_[5]{};
    ULONGLONG status_update_tick_ = 0;
    bool presentation_minimized_ = false;
    UINT render_timer_ms_ = 0;
    // Progress easing follows the compositor clock while it moves. The old
    // 16 ms WM_TIMER quantised to ~32 Hz on a 15.6 ms system tick.
    std::unique_ptr<pulse::app::FramePump> frame_pump_;
    // The engine reports progress at its own cadence (80 ms notifications).
    // The card animates this display value toward the reported target, so the
    // bar moves continuously at the compositor's frame rate instead of stepping
    // once per notification. The engine status itself is never delayed.
    float display_stage_ = 0.0f;
    float display_percent_ = 0.0f;
    float display_target_percent_ = 0.0f;
    uint64_t display_percent_tick_ = 0;  // motion::NowMs
    uint64_t last_rendered_elapsed_sec_ = UINT64_MAX;
    uint64_t paint_task_id_ = 0;
    uint64_t paint_count_ = 0;
    uint64_t slow_paint_count_ = 0;
    uint64_t paint_total_ms_ = 0;
    uint64_t paint_max_ms_ = 0;
    // Speed graph: x is progress when the task
    // reports a percentage, otherwise sample order.
    ops::OpSpeedGraph graph_;
    ULONGLONG graph_tip_started_ = 0;
    void SyncGraph();
    ULONGLONG task_start_tick_ = 0;
    ULONGLONG task_end_tick_ = 0;
    static constexpr ULONGLONG kSuccessDismissMs = 1200;
    ULONGLONG success_dismiss_at_ = 0;
    uint64_t success_dismiss_task_id_ = 0;
    std::optional<uint64_t> success_hiding_task_;
    bool auto_close_ = true;
    bool keep_open_requested_ = false;
    bool locate_after_ = false;
    // Status-pill zoom (Compositor::PlayZoom). While closing the card counts
    // as hidden and ignores input; the window hides when the zoom ends.
    static constexpr UINT kHideZoomMs = 340;
    static constexpr UINT kShowZoomMs = 260;
    OperationFlightLayer flight_;
    std::optional<bool> flight_animations_override_;
    bool FlightAnimationsEnabled() const;
    bool flight_activate_ = false;
    uint64_t pending_locate_task_ = 0;
    bool closing_ = false;
    bool opening_ = false;
    bool rendering_ = false;
    // When the running zoom ends. WM_TIMER only arrives once the queue is
    // empty, and the main window's frame pump keeps it busy while a task
    // runs, so Update (every UI tick) also ends a zoom that is due.
    ULONGLONG zoom_until_ = 0;
    void ScheduleZoom(UINT duration);
    void TickZoom();
    ComPtr<IDWriteTextFormat> pct_format_;
    ComPtr<IDWriteTextFormat> unit_format_;
    ComPtr<IDWriteTextFormat> title_format_;
    ComPtr<IDWriteTextFormat> speed_format_;
    ComPtr<IDWriteTextFormat> label_format_;
    ComPtr<IDWriteTextFormat> value_format_;
    ComPtr<IDWriteTextFormat> chip_format_;
    ComPtr<IDWriteTextFormat> glyph_format_;
    ComPtr<IDWriteTextFormat> tile_glyph_format_;
    ComPtr<IDWriteTextFormat> mono_format_;
    bool dark_ = false;
    bool backdrop_enabled_ = false;
    bool detailed_ = false;
    bool positioned_ = false;
    float scale_ = 1.0f;
    D2D1_COLOR_F accent_ = HexColor(0x0078D4);
    int hover_ = 0;
    int pressed_ = 0;
    // Leaving the authorization view is deferred briefly: a retry that fails
    // again returns to it within milliseconds, and switching immediately
    // flashes the progress/estimate view in between.
    // A retry that fails at once keeps "Retrying..." visible this long so the
    // click is acknowledged rather than looking ignored.
    static constexpr ULONGLONG kAuthorizationExitDelayMs = 400;
    static constexpr ULONGLONG kRetryMinVisibleMs = 350;
    ops::OpStatus held_status_;
    bool has_held_status_ = false;
    ULONGLONG hold_until_ = 0;
    ULONGLONG retry_shown_tick_ = 0;

    // Partial failure (部分失败): the failed items stay
    // listed while their retries run, each retry being a task of its own; the
    // card keeps showing the task that failed until another one starts.
    struct FailureRow {
        ops::OpFailure failure;
        uint64_t origin_task = 0;   // the task whose failures list holds it
        size_t origin_index = 0;
        uint64_t retry_task = 0;    // the retry in flight, 0 = none
        enum class State { Failed, Retrying, Done } state = State::Failed;
    };
    struct FailureBoard {
        uint64_t task_id = 0;
        ops::OpStatus status;       // the finish that opened the list
        std::vector<FailureRow> rows;
        uint64_t unlisted = 0;      // failed beyond the listed rows
        // Every retry started from the list: their statuses keep arriving
        // after they finish and must not read as another operation.
        std::vector<uint64_t> retry_tasks;
    };
    std::optional<FailureBoard> board_;
    size_t board_scroll_ = 0;
    // Row retry buttons as last drawn: visible row, bounds (pixels).
    std::vector<std::pair<size_t, D2D1_RECT_F>> failure_buttons_;

    // Other-operations strip: the tasks as listed (needing a choice first,
    // then running, then queued), and its rows' geometry in DIPs.
    std::vector<ops::OpStatus> other_tasks_;
    size_t other_task_count_ = 0;
    size_t TaskStripRows() const;
    bool TaskStripHasMoreLine() const;
    D2D1_RECT_F TaskMoreLine() const;  // DIPs
    bool strip_expanded_ = false;      // "+N more" clicked: every task listed (up to kTaskExpandedRows)
    float TaskStripDip() const;
    struct TaskRowGeometry { D2D1_RECT_F row, pause, cancel; bool has_pause; };
    TaskRowGeometry TaskRow(size_t index) const;
};

struct ConflictDialogResult {
    ops::ConflictChoice choice = ops::ConflictChoice::Cancel;
    bool apply_to_all = false;
};

// A background transfer awaits the answer; the file manager keeps its normal message loop.
class PendingFileConflict {
public:
    virtual ~PendingFileConflict() = default;
    virtual bool Reparent(HWND owner) = 0;
};
std::shared_ptr<PendingFileConflict> PresentFileConflict(HWND owner, const ops::ConflictItemInfo& conflict,
    bool dark, D2D1_COLOR_F accent, std::function<void(ConflictDialogResult)> answer);

ConflictDialogResult ShowFileConflictDialog(HWND owner,
                                            const ops::ConflictItemInfo& conflict,
                                            bool dark,
                                            D2D1_COLOR_F accent);

// Permanent delete confirmation.
struct PermanentDeleteInfo {
    std::vector<ops::receipt::Version> metadata; // preflight, in display order
    std::vector<std::wstring> paths;
    bool no_recycle_bin = false; // meant for the bin, but these items have none
    // Why there is no bin for them: the location has none, the bin is turned
    // off for the drive, or an item is larger than the bin can hold.
    enum class NoBinReason { Location, Disabled, TooLarge } no_bin_reason = NoBinReason::Location;
    bool offer_recycle = false;  // show 移到回收站 as the alternative
};

enum class PermanentDeleteChoice { Cancel, Delete, Recycle };

PermanentDeleteChoice ShowPermanentDeleteDialog(HWND owner, const PermanentDeleteInfo& info,
                                                bool dark, D2D1_COLOR_F accent);

// File in use. Watches the owners and the item and
// returns Retry on its own once the item is free.
struct LockedItemInfo {
    ops::OpType type = ops::OpType::RecycleDelete;
    std::wstring path;                 // the locked item
    std::vector<ops::LockOwner> owners;
    bool can_end = false;              // every owner may be ended: 结束进程并重试
    bool can_skip = false;             // 跳过此项 (OpsManager::CanSkipLockedItem)
};

enum class LockedItemChoice { Cancel, Retry, EndAndRetry, Skip };

LockedItemChoice ShowLockedItemDialog(HWND owner, const LockedItemInfo& info, bool dark,
                                      D2D1_COLOR_F accent);

} // namespace pulse::ui
