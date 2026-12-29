// ops_manager.h — Operation queue, progress status, undo stack (UI-process side).
//
// All file operations are serialized on one worker thread and executed through
// pulse_shell.exe (ShellClient). The UI thread never touches COM/shell:
// it calls Submit/Cancel/Undo/Status and gets repaints via the notify callback.
//
// Undo model (stage 1B-1):
//   Move          -> undo = move the copies at dest back to their original parent
//   Rename        -> undo = rename back to the original name
//   Copy          -> undo = recycle-delete the produced copies (Explorer-like)
//   CreateFolder /
//   CreateTextFile-> undo = recycle-delete the created item
//   RecycleDelete -> undo = restore the original paths from $Recycle.Bin
//   RealDelete    -> never recorded, not undoable.
#pragma once
#include <windows.h>
#include <shellapi.h>
#include "file_lock_owner.h"
#include "operation_item_control.h"
#include "operation_receipt_types.h"
#include "recycle_batch.h"
#include "../common/rename_identity_types.h"
#include "duplicate_cleanup_guard.h"
#include "op_speed_graph.h"
#include "controlled_transfer.h"
#include "transfer_rate_estimator.h"
#include "operation_eta.h"
#include "../common/menu_icon.h"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <future>
#include <memory>
#include <mutex>
#include <array>
#include <atomic>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace pulse::ops {

enum class OpType { Copy, Move, RecycleDelete, RealDelete, Rename, CreateFolder, CreateTextFile, RestoreRecycle, EmptyRecycle, BatchRename, External, RemoveEmptyFolder };
enum class CollisionPolicy { System, Replace, KeepBoth };
enum class OpPhase { Queued, Scanning, WaitingForConflict, Running, Paused,
                     Verifying, Cancelling, Completed, Failed };
enum class ConflictChoice { Cancel, Replace, Skip, KeepBoth };
enum class AuthorizationState { None, Requesting, ActionRequired };
enum class AuthorizationChoice { Cancel, Retry, Skip };
// Every task reports speed in exactly one unit; the transfer dialog labels the history
// graph, the current speed and the peak from it. Empty-recycle counts as bytes because
// its poller tracks recycled bytes.
enum class OpSpeedBasis { None, Bytes, Items };

inline OpSpeedBasis SpeedBasisFor(OpType type) {
    switch (type) {
    case OpType::Copy:
    case OpType::Move:
    case OpType::EmptyRecycle: return OpSpeedBasis::Bytes;
    case OpType::RecycleDelete:
    case OpType::RealDelete:
    case OpType::RestoreRecycle: return OpSpeedBasis::Items;
    default: return OpSpeedBasis::None;
    }
}

struct ConflictItemInfo {
    uint64_t token = 0;
    uint64_t task_id = 0;
    std::wstring source;
    std::wstring destination;
    uint64_t source_size = 0;
    uint64_t destination_size = 0;
    FILETIME source_modified{};
    FILETIME destination_modified{};
    bool source_is_directory = false;
    bool destination_is_directory = false;
    size_t remaining = 0;     // this one included; advisory when remaining_is_snapshot
    bool remaining_is_snapshot = false;
    size_t ordinal = 0;       // 1-based position among the conflicts asked so far (0 = unknown)
    OpType type = OpType::Copy;
    std::wstring keep_both_name; // leaf name 保留两者 would give the new copy
};

struct GeneratedDirectoryReceipt {
    std::wstring path;
    DWORD volume = 0, index_high = 0, index_low = 0;
};
struct OpRequest {
    std::optional<RenameIdentity> authorized_rename_identity; // Session-only helper identity.
    // Host-only batch authority; never serialized, replayed, or copied into undo records.
    std::vector<RenameIdentity> authorized_rename_identities;
    std::function<bool()> rename_authorized;
    std::function<void(ControlledTransferResult)> rename_completed;
    OpType type = OpType::Copy;
    std::vector<std::wstring> sources;
    std::wstring dest_dir;    // Copy / Move
    std::wstring new_name;    // Rename, or explicit leaf name for a single-root Move
    std::vector<std::wstring> new_names; // BatchRename, parallel to sources
    // Status text name for the first source when its file name means nothing
    // to the user (还原 from the 回收站 view: sources are $R payloads).
    std::wstring display_name;
    // CreateTextFile from a 新建 (ShellNew) entry: copy this template file, or
    // write these bytes; neither = an empty file.
    std::wstring template_file;
    std::vector<uint8_t> template_data;
    CollisionPolicy collision_policy = CollisionPolicy::System; // Copy / Move
    // Host-only staging publication; excluded from recovery and persisted undo.
    bool generated_output = false;
    std::optional<GeneratedDirectoryReceipt> generated_directory_replay;
    std::vector<std::pair<std::wstring, std::wstring>> generated_backups;
    std::vector<std::wstring> generated_directories;
    std::vector<GeneratedDirectoryReceipt> generated_directory_receipts;
    bool is_undo = false;     // undo-originated ops do not re-enter the stack
    // An undo task: the operation it reverses, so it finishes as 已撤销复制
    // rather than as the inverse (删除完成). Session only.
    std::optional<OpType> undo_of;
    // Several operations making up one user action (合并到文件夹, 解散文件夹)
    // share a nonzero group and undo as one step, under this label.
    uint64_t undo_group = 0;
    std::wstring undo_label;
    // RecycleDelete only: skip any source that is not an empty folder when
    // its turn comes. Network dissolve uses nonrecursive RemoveEmptyFolder.
    bool only_if_empty = false;
    // Lock retry only: end these processes first (never journaled, so a
    // recovered operation cannot terminate anything).
    std::vector<LockOwner> close_first;
    // Retry of a locked-file failure (with or without ending processes): the
    // failed attempt may have handled part of the selection already.
    bool lock_retry = false;
    bool retry_failed_items = false;
    receipt::Snapshot source_versions;
    std::shared_ptr<DeleteReport> delete_report;
    std::shared_ptr<const DeleteReport> purge_batch;
    receipt::Pending copied_move; // Already written. Only the verified source disposition may be retried.
    bool offer_permanent_on_refusal = false; // Only an interactive, ordinary Delete may ask again.
    bool duplicate_cleanup = false;
    std::vector<DuplicateCleanupGroup> duplicate_groups;
    // Phone operations (IsShellTransferRequest): Pulse folders to re-list
    // when the task ends (a pulse:device: folder, a local target). A phone
    // folder has no change notifications Pulse can follow.
    std::vector<std::wstring> refresh_directories;
};

// A phone's items (MTP / PTP) have no path, only a shell parsing name
// ("::{20D04FE0-...}\\\\?\\usb#..."). Requests naming one run through the
// shell host's IFileOperation, Explorer's own engine (REQ_SHELL_TRANSFER):
// Copy / Move with sources or dest_dir a shell id; CreateFolder /
// CreateTextFile with dest_dir the phone folder and new_name the leaf (no
// sources); RealDelete with shell id sources (a phone has no Recycle Bin).
inline bool IsShellItemId(const std::wstring& path) {
    return path.size() > 2 && path[0] == L':' && path[1] == L':';
}
inline bool IsShellTransferRequest(const OpRequest& req) {
    if (IsShellItemId(req.dest_dir)) return true;
    for (const auto& source : req.sources)
        if (IsShellItemId(source)) return true;
    return false;
}

// The persisted JSON text of one UndoEntry, cached by OpsManager::UndoJsonSnapshot
// so each snapshot serializes only entries that changed. A copied entry starts
// without it (a copy may be edited); a moved entry keeps it. The text is used
// only while the entry still has the shape it was built from (type, flags,
// names, path counts), so an in-place append invalidates it on its own.
struct UndoJsonFragment {
    UndoJsonFragment() = default;
    UndoJsonFragment(const UndoJsonFragment&) {}
    UndoJsonFragment& operator=(const UndoJsonFragment&) { text.reset(); return *this; }
    UndoJsonFragment(UndoJsonFragment&&) = default;
    UndoJsonFragment& operator=(UndoJsonFragment&&) = default;
    std::shared_ptr<const std::wstring> text;
    int type = 0;
    bool supported = false;
    size_t sources = 0;
    size_t destinations = 0;
    std::wstring dest_dir;
    std::wstring new_name;
};

struct UndoEntry {
    bool generated_output = false;
    // Exact payload returned when this step recycled a source; never pick between versions by date.
    std::map<std::wstring, std::wstring> recycle_payloads;
    std::vector<std::pair<std::wstring, std::wstring>> generated_backups;
    std::vector<std::wstring> generated_directories;
    std::vector<GeneratedDirectoryReceipt> generated_directory_receipts;
    OpType type = OpType::Copy;
    std::vector<std::wstring> sources;
    std::vector<std::wstring> destinations; // actual names, including keep-both results
    std::wstring dest_dir;
    std::wstring new_name;
    bool supported = true;    // false = recorded for history, cannot be undone
    uint64_t group = 0;       // OpRequest::undo_group (session only, not persisted)
    std::wstring label;       // OpRequest::undo_label
    uint64_t task_id = 0;     // the task that recorded it (session only)
    bool redo_cleared = false;
    uint64_t recorded_at = 0; // UTC FILETIME when it was recorded (session only; 0 = unknown)
    mutable UndoJsonFragment json;  // persistence cache, guarded by OpsManager::mutex_
};

struct UndoHistoryItem {
    UndoEntry entry;
    bool undone = false;
    bool redo_cleared = false;
};
struct UndoHistorySnapshot {
    std::vector<UndoHistoryItem> entries; // newest original action first
    bool busy = false;
    uint64_t completed_sequence = 0; // increases once per replay attempt, including failure
    size_t completed_steps = 0;      // only fully committed history entries
    bool completed_redo = false;
    bool completed_success = false;
};

// Frequent operation notifications need replay state, never the stored path batches.
struct UndoHistoryProgress {
    bool has_entries = false;
    bool busy = false;
    uint64_t completed_sequence = 0;
    size_t completed_steps = 0;
    bool completed_redo = false;
    bool completed_success = false;
};

// Status rendering needs only counts and representative paths, not every file
// in each operation. Keep this snapshot independent of operation batch size.
struct UndoHistorySummaryItem {
    OpType type = OpType::Copy;
    uint64_t task_id = 0;
    std::wstring label;
    size_t source_count = 0;
    size_t destination_count = 0;
    std::wstring first_source;
    std::wstring first_destination;
    bool supported = true;
    bool undone = false;
    bool redo_cleared = false;
    uint64_t recorded_at = 0; // UndoEntry::recorded_at
    const std::wstring& PreviewPath() const {
        return undone || destination_count == 0 ? first_source : first_destination;
    }
    size_t PreviewCount() const {
        return undone || destination_count == 0 ? source_count : destination_count;
    }
};

// One item a copy, move or delete could not handle while the rest went on
// (partial failure). A delete's has no destination.
struct OpFailure {
    std::wstring source;
    std::wstring destination;
    std::wstring reason;        // in the user's words, without the path
    HRESULT hr = S_OK;
    receipt::Pending copied_move;
    bool retryable = true;
};

enum class ExternalOutcome { None, Completed, Partial, Failed, Cancelled };
struct ExternalAction {
    std::string id;
    std::wstring text;
    bool primary = false;
};

// Why a queued operation has not started (OpsManager::ActiveStatuses).
enum class OpWaitReason : uint8_t {
    None,       // not queued, or not looked at yet: starts after those ahead of it
    SamePlace,  // touches a place an operation running or queued ahead of it uses
    LanesFull,  // as many operations as run at once already run
    NetworkTurn,  // network operations take turns with each other
};

struct OpStatus {
    bool external = false;
    std::wstring external_title;
    std::wstring external_kind;
    ExternalOutcome external_outcome = ExternalOutcome::None;
    // Plugin task presentation: named steps (1-based current one), a footer hint, the
    // failure's explanation, what stayed safe, and buttons once it has ended.
    std::vector<std::wstring> external_steps;
    uint32_t external_step = 0;
    std::wstring external_note, external_detail, external_assurance, external_log;
    std::wstring external_result, external_result_path; // completed: the result notice and what it opens
    std::vector<ExternalAction> external_actions;
    uint64_t external_linked = 0; // host operation shown as this task while it runs
    uint64_t started_tick = 0;
    uint64_t ended_tick = 0;
    uint64_t terminal_sequence = 0;
    bool active = false;
    bool can_pause = true;
    uint64_t current_item_token = 0; // Bound to the individually cancellable item, never the next item.
    // Pause was asked for and not yet resumed. The worker may still be inside
    // a write and only reports Paused at its next check; the UI shows paused
    // from this so a second click resumes instead of pausing again.
    bool pause_requested = false;
    AuthorizationState authorization = AuthorizationState::None;
    bool can_skip_authorization = false;
    // ActionRequired only: "Retry" was chosen and the attempt is in flight
    // without a UAC prompt (reused elevated session). The dialog keeps the
    // same view and disables its actions instead of switching views.
    bool authorization_retrying = false;
    OpType type = OpType::Copy;
    OpPhase phase = OpPhase::Completed;
    OpWaitReason wait_reason = OpWaitReason::None;  // phase Queued only
    uint64_t task_id = 0;
    bool enumeration_complete = true; // false: discovered totals are still growing
    float percent = -1.0f;    // <0 = nothing to show
    std::wstring summary;     // one-line status-bar text
    std::wstring last_error;
    HRESULT last_error_hr = S_OK;
    std::wstring native_handoff_directory; // Manual Explorer inspection; never replays a failed request.
    std::wstring source_label;
    std::wstring destination_label;
    std::wstring destination_dir;   // copy / move: the folder items go to
    std::wstring current_item;
    uint64_t total_bytes = 0;
    uint64_t transferred_bytes = 0;
    uint64_t total_items = 0;
    uint64_t completed_items = 0;
    uint64_t scanned_items = 0;
    uint64_t scanned_bytes = 0;
    double bytes_per_second = 0.0;
    double peak_bytes_per_second = 0.0;
    double items_per_second = 0.0;
    double peak_items_per_second = 0.0;
    OpSpeedBasis speed_basis = OpSpeedBasis::None;
    uint64_t eta_seconds = 0;
    OperationEta eta_detail; // advisory, task-bound presentation; never authoritative totals
    uint64_t completed_ops = 0; // bumped on every finished op (UI edge detect)
    // Failed because other processes hold the item (Restart Manager result).
    std::wstring locked_path;
    std::vector<LockOwner> lock_owners;
    // Items that failed while the task went on (Failed phase). At most
    // kMaxReportedFailures are listed; failed_items is the full count.
    std::vector<OpFailure> failures;
    uint64_t failed_items = 0;
};

struct CompletedOperation {
    uint64_t task_id = 0;
    OpType type = OpType::Copy;
    std::vector<std::wstring> sources;
    std::vector<std::wstring> destinations;
    bool refresh_only = false;
    std::vector<std::wstring> refresh_directories;
};

// Why a recycle left items untouched: the Shell would have deleted them for
// good. The UI then asks, as Explorer does, whether to delete them anyway.
enum class RecycleRefusal { None, TooLarge, Disabled, Location };

struct FinishedTask {
    uint64_t task_id = 0;
    std::optional<OpStatus> final_status; // Failure evidence survives bounded query-history eviction.
    std::vector<std::wstring> moved_sources; // Confirmed whole request roots, never descendants alone.
    OpType type = OpType::Copy;
    bool success = false;
    bool is_undo = false;   // an undo's own step (never on the undo stack)
    std::vector<std::wstring> sources;
    // Recycle delete: sources the Recycle Bin would not take, untouched, and
    // the reason that covers them all (Location over Disabled over TooLarge).
    std::vector<std::wstring> recycle_refused;
    receipt::Snapshot refused_versions;
    RecycleRefusal recycle_refusal = RecycleRefusal::None;
    std::optional<ControlledTransferResult> controlled_result;
};

// Failures about the target, the device or the session rather than one item:
// every later item would fail the same way, so the task stops on them instead
// of going on with the next item.
bool IsStopTransferError(HRESULT hr);

using TaskResult = FinishedTask;

struct ControlledTaskStatus {
    extensions::transfer_plan::Error error = extensions::transfer_plan::Error::NotFound;
    uint64_t task_id = 0;
    OpPhase phase = OpPhase::Queued;
    bool cancel_requested = false;
    OpStatus progress;
    std::optional<ControlledTransferResult> result;
};

struct RecoveryEntry {
    uint64_t sequence = 0;
    OpRequest request;
    bool was_active = false;
};

struct RecoverySnapshot {
    std::vector<RecoveryEntry> entries;
    bool has_uncertain_destructive = false;
};

// One Explorer verb coming back from a pulse_shell context-menu session.
// Software submenus keep one level: header row (has_children) + child rows.
struct ShellMenuItem {
    uint32_t id = 0;             // host menu id; pass to InvokeShellMenu
    bool enabled = true;
    bool separator_after = false;
    bool has_children = false;
    bool child = false;
    std::wstring verb;           // canonical verb (may be empty)
    std::wstring text;
    std::wstring clsid;
    std::wstring handler;
    wchar_t mnemonic = 0;        // access key from the Explorer label, 0 = none
    common::MenuIconRef icon;    // the row's app icon, as Explorer shows it
    uint8_t depth = 0;          // preorder tree depth; legacy child rows default to 1
};

// One handler of a context-menu answer, in menu order (ipc::CtxHandlerStatus).
struct ShellMenuHandlerStatus {
    std::wstring clsid;
    bool done = false;       // finished; its rows (maybe none) are in the answer
    bool duplicate = false;  // finished, rows dropped as copies of classic rows
    uint32_t elapsed_ms = 0; // finished: its own query time; else time so far
    uint32_t rows = 0;
};

// What an answer carries besides its rows.
struct ShellMenuAnswer {
    // Complete answers only: the handler provably hung on its own.
    std::vector<std::wstring> slow_clsids;
    // Empty from an older host or the no-handler fallback menu.
    std::vector<ShellMenuHandlerStatus> handlers;
};

class OpsManager {
#ifdef PULSE_ELEVATED_TEST_CLIENT
    friend struct OpsManagerReviewTestAccess;
#endif
public:
    OpsManager() = default;
    ~OpsManager();

    // notify is invoked from worker/IPC threads whenever status changes.
    // A picker uses a private local-files queue without taking ownership
    // of the main window's singleton Shell client or its callbacks.
    void Start(std::function<void()> notify, bool own_shell_client = true);
    void Stop();

    void SetJournalPath(std::wstring path);
    RecoverySnapshot PendingRecovery() const;
    bool RetryRecovery();
    void DiscardRecovery();
    void SetVerifyCopies(bool enabled) noexcept { verify_copies_.store(enabled); }
    bool VerifyCopies() const noexcept { return verify_copies_.load(); }
    // Owner window for the shell dialogs the open thread raises (打开方式…,
    // 属性). Explorer parents those to the folder window; passing our own HWND
    // keeps them tied to Pulse instead of whatever happens to be foreground
    // when the ops thread gets to the request.
    void SetUiWindow(HWND hwnd) noexcept { ui_hwnd_.store(hwnd); }
    HWND UiWindow() const noexcept { return ui_hwnd_.load(); }

    uint64_t Submit(OpRequest req);
    // Registry must outlive this manager's worker and retained task records.
    // Only host-consumed permits are accepted; no recovery/retry/undo conversion.
    uint64_t SubmitControlled(extensions::transfer_plan::ExecutionPermit permit,
                              extensions::authorization::Registry& registry, bool retain_result = false);
    ControlledTaskStatus QueryControlled(uint64_t task_id,
        const extensions::authorization::PrincipalBinding& expected) const;
    bool CancelControlled(uint64_t task_id,
        const extensions::authorization::PrincipalBinding& expected);
    // Host request leases survive the ordinary short terminal history.
    bool ReleaseControlled(uint64_t task_id,
        const extensions::authorization::PrincipalBinding& expected);
    bool HasPendingOperations() const;
    // Atomically reject shutdown when work is queued/running and stop new submissions.
    bool TryPrepareForUpdate(bool continue_shutdown = false);
    void CancelUpdatePreparation();
    void CancelCurrent();
    bool SkipCurrentItem(uint64_t task, uint64_t token);
    bool PauseTask(uint64_t task_id);
    bool ResumeTask(uint64_t task_id);
    void PauseCurrent();
    void ResumeCurrent();
    std::optional<ConflictItemInfo> PendingConflict() const;
    void ResolveConflict(uint64_t token, ConflictChoice choice, bool apply_to_all);
    void ResolveAuthorization(uint64_t task_id, bool retry);
    // Re-queue the operation that failed on a locked item (status.task_id).
    // close_owners = end the closable lock owners on the worker first. Items
    // that are already gone are skipped for delete/move. skip_item = drop the
    // locked item itself and go on with the rest (see CanSkipLockedItem).
    bool RetryLockedOperation(uint64_t task_id, bool close_owners, bool skip_item = false);
    // The locked item is one of several top-level sources, so the rest can go
    // on without it (an item inside a source folder cannot be left out).
    bool CanSkipLockedItem(uint64_t task_id) const;
    // Re-queue failed items of a finished copy, move or delete (indices into
    // status.failures of task_id): each goes back to the folder it was meant
    // for (a delete's go as one request). Empty `indices` = all of them, once. Returns the queued tasks and
    // the items each covers; empty when that task's failures are gone (the
    // last few tasks with failures are kept).
    struct RetrySpawn {
        uint64_t task_id = 0;
        std::vector<size_t> items;
    };
    bool CanRetryCopyRemainder(uint64_t task_id) const;
    uint64_t RetryCopyRemainder(uint64_t task_id);
    std::vector<RetrySpawn> RetryFailedItems(uint64_t task_id, const std::vector<size_t>& indices = {});
    // How a recent task ended (the last 16). Status() only shows the newest
    // task, so retries that run back to back are looked up here.
    std::optional<OpStatus> FinalStatus(uint64_t task_id) const;
    std::vector<OpStatus> RecentStatuses() const;
    // The speed history of the newest task, recorded while it runs whether
    // or not a progress card is visible; empty for any other task.
    OpSpeedGraph SpeedGraph(uint64_t task_id) const;
    static constexpr size_t kMaxReportedFailures = 500;

    // Double-click open: ShellExecuteEx on a dedicated open thread (plan §6.2).
    void OpenWith(const std::wstring& path, bool allow_archive_fallback = true);
    void EnableArchiveOpenFallback() { archive_open_fallback_enabled_ = true; }
    void SetCustomOpenFallbackExtensions(std::vector<std::wstring> extensions);
    std::vector<std::wstring> TakeArchiveOpenFallbacks();
    // An open the open thread could not do (default app, terminal, menu
    // command). The UI thread shows it in a Pulse dialog: a MessageBox from
    // the worker looked foreign and could not offer another way.
    struct OpenFailure {
        std::wstring title;    // what failed
        std::wstring path;     // the item (may be empty)
        std::wstring detail;   // system text and code
        DWORD error = 0;
        bool offer_open_with = false;   // a file whose default app failed
    };
    std::vector<OpenFailure> TakeOpenFailures();
    bool HasOpenFailures() const;

    // Shell "properties" verb on the ops worker thread. Compile-verified only
    // in 1B-2; wired to the context menu but exercised manually.
    void ShowProperties(const std::wstring& path);
    // Several items: one merged Explorer sheet (SHMultiFileProperties) on a
    // short-lived STA thread that pumps messages while the sheet is open.
    void ShowProperties(const std::vector<std::wstring>& paths);

    // Any registry shell verb ("print", "edit", …) via ShellExecuteEx on the
    // ops worker thread. "openas" / "打开方式…" uses SHOpenWithDialog.
    void ExecuteVerb(const std::wstring& path, const std::wstring& verb);

    // Open `file` with a specific application (open-with MRU entry).
    void OpenWithApp(const std::wstring& app_exe, const std::wstring& file);

    // Expand a registry command template (%1/%L) and launch it on the open thread.
    void ExecuteCommand(const std::wstring& command, const std::wstring& path);
    void CreateShellNew(const std::wstring& directory, const std::wstring& stem,
                        const std::wstring& extension, const std::wstring& command);

    // `wt.exe -d <dir>` on the ops worker thread. Compile-verified only.
    void OpenTerminal(const std::wstring& dir);

    // Start a console program (cmd.exe, powershell.exe, ...) with `dir` as its
    // working directory, on the open thread. wt.exe gets `-d <dir>` before args.
    void OpenProgramIn(const std::wstring& exe, const std::wstring& dir,
                       const std::wstring& args);

    // Items dropped on a program shortcut: `program` (its resolved target)
    // starts with the shortcut's own arguments, then `args`, in the shortcut's
    // start-in folder, elevated when the shortcut asks for it. The .lnk is
    // read on the open thread.
    void OpenShortcutProgram(const std::wstring& lnk, const std::wstring& program,
                             const std::wstring& args);

    // --- Explorer context-menu sessions (pulse_shell IContextMenu) ---------
    // Runs on a dedicated forwarding thread so a slow pipe reconnect or an
    // in-flight transfer never delays a right-click. The callback fires on the
    // shell client's reader thread; PostMessage from it, do not paint.
    using ShellMenuCallback =
        std::function<void(uint32_t token, std::vector<ShellMenuItem> items, bool partial,
                           ShellMenuAnswer answer)>;
    void SetShellMenuCallback(ShellMenuCallback cb);
    // Returns a token identifying the session (0 when the manager is stopped).
    uint32_t QueryShellMenu(std::vector<std::wstring> paths, void* owner_hwnd,
                            bool background, bool extended,
                            std::vector<std::wstring> disabled_clsids = {});
    void InvokeShellMenu(uint32_t token, uint32_t item_id,
                         std::wstring verb = {}, std::wstring text = {}); // host auto-closes after
    void CloseShellMenu(uint32_t token);                    // dismissed without invoke
    // True if a context-menu InvokeCommand finished since the last take
    // (UI uses this to refresh the folder the verb may have mutated).
    bool TakeCtxInvokeDone();
    // Explorer's own verb on shell items (phone files: open, copy, cut,
    // delete, properties; "paste" with `background` into a folder), run by
    // the shell host. Empty verb = the default one. "drop:copy" / "drop:move"
    // with `background`: the folder, then the dropped paths or shell items,
    // which the folder's own drop target transfers. A delete / paste / drop /
    // rename completion counts as a context-menu invoke (TakeCtxInvokeDone: the
    // folder refreshes); a failure leaves its message for TakeShellVerbError.
    // False when it could not be queued.
    bool RunShellVerb(std::vector<std::wstring> shell_ids, std::wstring verb, bool background,
                      void* owner_hwnd);
    // Renames one shell item (a phone file) through the host, same completion.
    bool RenameShellItem(std::wstring shell_id, std::wstring new_name);
    std::wstring TakeShellVerbError();

    bool CanUndo() const;
    // The newest undo step belongs to this task (the pill's 撤销).
    bool CanUndoTask(uint64_t task_id) const;
    bool UndoTask(uint64_t task_id);
    UndoHistorySnapshot UndoHistory() const;
    UndoHistoryProgress HistoryProgress() const;
    std::vector<UndoHistorySummaryItem> UndoHistorySummary(bool include_rows = true) const;
    size_t UndoHistoryCount() const;
    // File operations waiting behind the running one (the status pill's "+N").
    size_t QueuedTransferCount() const;
    std::vector<std::wstring> UndoHistoryPreviewPaths(uint64_t task_id) const;
    bool CanRedo() const;
    bool Redo();
    bool UndoTo(uint64_t task_id);
    bool RedoTo(uint64_t task_id);
    std::wstring UndoLabel() const;   // "撤销移动 xxx" etc; empty if none
    void Undo();

    // An item made outside the queue (an AI client's zip, ai_tools.h): one
    // undo step like 新建 (undo recycles it), and a completion so the folder
    // refreshes. Not recorded while an update is being prepared.
    void RecordExternalCreate(const std::wstring& path, uint64_t group, std::wstring label);
    // The group of the newest undo step; 0 when there is none or it has none.
    uint64_t TopUndoGroup() const;
    enum class GroupUndo { Started, NotOnTop, Pending, Unavailable };
    // Undo only when the newest step belongs to `group`, decided under the
    // same lock as the undo itself, so a step the user adds meanwhile is never
    // undone instead. Pending: part of the group is still queued.
    GroupUndo UndoGroup(uint64_t group);

    uint64_t CreateExternalTask(std::wstring title, std::wstring type_label, std::wstring source = {},
                                std::wstring destination = {}, std::vector<std::wstring> steps = {});
    // The plugin's handler for the ended task's buttons; InvokeExternalTaskAction runs it once.
    void SetExternalTaskActionHandler(uint64_t task_id, std::function<void(const std::string&)> handler);
    bool InvokeExternalTaskAction(uint64_t task_id, const std::string& action);
    bool UpdateExternalTask(uint64_t task_id, const OpStatus& progress);
    bool ExternalTaskCancelled(uint64_t task_id) const;
    bool FinishExternalTask(uint64_t task_id, ExternalOutcome outcome, const OpStatus& final_status = {});

    OpStatus Status() const;
    // Every operation running right now (the main worker's and each lane's),
    // oldest first. Empty when idle. Each can be paused or cancelled by task id.
    // include_queued adds the copies, moves and deletes waiting for their turn
    // (phase Queued, with wait_reason); those can be cancelled.
    std::vector<OpStatus> ActiveStatuses(bool include_queued = false) const;
    struct TaskListSnapshot {
        std::vector<OpStatus> tasks;
        size_t omitted_queued = 0;
    };
    // Always include running tasks. A positive limit also counts all waiting
    // transfers, but builds labels and full status objects only for the first rows.
    TaskListSnapshot TaskList(size_t queued_limit) const;
    // PauseTask/ResumeTask on a queued copy, move or delete; false when not queued.
    bool SetQueuedPaused(uint64_t task_id, bool paused);
    // Called by the UI thread once when servicing WM_OPS_NOTIFY so worker-side
    // notification coalescing resets only after delivery, not on every BuildVm read.
    void AcknowledgeNotify() const;
    // Single-lock UI frame snapshot: avoids 6-7 independent mutex acquisitions
    // per BuildVm during heavy file transfers.
    struct UiStatusSnapshot {
        uint64_t revision = 0;
        OpStatus status;
        bool can_undo = false;
        bool can_redo = false;
        bool can_undo_status_task = false;
        UndoHistoryProgress history_progress;
        std::vector<UndoHistorySummaryItem> undo_summary;
        size_t queued_transfers = 0;
    };
    uint64_t UiRevision() const noexcept { return ui_revision_.load(std::memory_order_acquire); }
    UiStatusSnapshot CaptureUiSnapshot(bool include_history_rows = false) const;
    // Query or cancel one exact queued/running/completed task. Unlike the UI
    // "current operation" controls, these methods never adopt a later task.
    std::optional<OpStatus> QueryTask(uint64_t task_id) const;
    // Keeps the terminal snapshot queryable for a caller-owned async request.
    bool RetainTask(uint64_t task_id);
    void ReleaseTask(uint64_t task_id);
    bool CancelTask(uint64_t task_id);
    std::vector<CompletedOperation> DrainCompletions();
    // Actual output names remain queryable after the UI drains notifications.
    CompletedOperation TaskLocations(uint64_t task_id) const;
    std::vector<FinishedTask> DrainFinishedTasks();
    std::vector<TaskResult> DrainTaskResults() { return DrainFinishedTasks(); }

    // Session persistence of the undo stack (JSON, same style as StagingTray).
    std::wstring UndoToJson() const;
    std::shared_ptr<const std::wstring> UndoJsonSnapshot() const;
    bool UndoFromJson(const std::wstring& in);

private:
    friend struct OpsManagerAuditAccess;
    struct ControlledJob {
        extensions::transfer_plan::ExecutionPermit permit;
        extensions::authorization::Registry& registry;
        std::atomic<bool> cancelled{false};
        bool retained = false;
        ControlledTaskStatus status;
        ControlledJob(extensions::transfer_plan::ExecutionPermit value,
                      extensions::authorization::Registry& authority)
            : permit(std::move(value)), registry(authority) {}
    };
    std::shared_ptr<ControlledJob> FindControlledLocked(uint64_t task_id) const;
    bool OwnsControlled(const ControlledJob& job,
        const extensions::authorization::PrincipalBinding& expected) const;
    void RunControlled(const std::shared_ptr<ControlledJob>& job, uint64_t task_id);
    void RetainControlledLocked(const std::shared_ptr<ControlledJob>& job);
    void TrimControlledLocked();
    std::deque<std::shared_ptr<ControlledJob>> controlled_finished_;
    void RecordShellDone(uint32_t id, uint32_t hr, bool cancelled, std::wstring error);
    struct CopyRemainder {
        struct SourceVersion {
            uint64_t bytes;
            FILETIME created, modified, accessed{};
            DWORD attributes = FILE_ATTRIBUTE_NORMAL;
            bool directory = false;
        };
        std::wstring directory;
        std::wstring volume_path;
        GeneratedDirectoryReceipt directory_id;
        std::vector<std::wstring> sources;
        std::vector<SourceVersion> versions;
        // Nonempty only for a fully enumerated plain tree. Replay the exact
        // old paths, not the selected folder or an enumerable subtree.
        std::wstring tree_source, tree_destination;
        std::vector<std::wstring> tree_destinations;
        std::vector<GeneratedDirectoryReceipt> tree_directories; // required prepared directories, parent first
        bool verify = false;
    };
    using CopyRemainderPtr = std::shared_ptr<const CopyRemainder>;
    std::deque<std::pair<uint64_t, CopyRemainderPtr>> copy_remainders_; // mutex_; session only
    struct QueueItem {
        std::shared_future<receipt::Snapshot> pending_versions;
        CopyRemainderPtr copy_remainder;
        OpRequest req;
        std::shared_ptr<ControlledJob> controlled;
        std::wstring open_path;   // non-empty => ShellExecuteEx instead
        std::wstring open_verb;   // empty = default action; "open" / "properties" / ...
        std::wstring open_args;   // e.g. -d "<dir>" for wt.exe
        bool allow_archive_fallback = false;
        std::wstring open_file;   // explicit program (empty => open_path is the file)
        std::vector<std::wstring> open_paths; // multi-item "properties"
        uint64_t seq = 0;
        // Request-owned control survives queue acceptance -> worker startup.
        // Guarded by mutex_; never inherited by a subsequent request.
        bool cancel_requested = false;
        bool transfer_cancelled = false;
        bool transfer_paused = false;
        ULONGLONG enqueued_at = 0; // diagnostics: queue wait vs shell cost
        OpWaitReason wait_reason = OpWaitReason::None; // the scheduler's last verdict
    };

    QueueItem* CurrentTransferLocked(); // mutex_ held; active request or queue front
    // Phone operations (IsShellTransferRequest), on the worker thread: the
    // conflicts are settled with Pulse's own dialog first, then the shell
    // host's IFileOperation does the transfer with progress and cancel.
    void RunShellTransfer(const OpRequest& req, uint64_t task_id);
    void RunShellItemOp(const OpRequest& req, uint64_t task_id);
    // Completion of a phone operation: re-list its folders (refresh only, no
    // undo step: Pulse cannot put a phone's files back).
    void CompleteShellRequest(const OpRequest& req, uint64_t task_id,
                              std::vector<std::wstring> destinations);

    struct MenuJob {
        enum class Kind { Query, Invoke, Close, Verb, Rename } kind = Kind::Query;
        uint32_t token = 0;
        uint32_t item_id = 0;
        uint32_t owner_hwnd = 0;
        bool background = false;
        bool extended = false;
        std::vector<std::wstring> paths;
        std::vector<std::wstring> disabled_clsids;
        std::wstring verb;
        std::wstring text;
    };

    void ConfigureShellCallbacks();
    void DispatchMenuJob(const MenuJob& job);
    void RegisterShellRequest(uint32_t id);
    void WorkerThread();
    void InteractiveThread();
    OpStatus ExecutionStatus() const;
    // The lane running `task_id` (0: none). Lanes are child OpsManagers, each a
    // whole engine with its own status, pause, cancel and conflict prompt, so
    // operations on separate paths run at the same time (ops_manager_interactive.inl).
    std::shared_ptr<OpsManager> InteractiveExecutor(uint64_t task_id) const;
    // The lane the single operation window should show: one waiting on the
    // user, or any busy lane while the main worker is idle.
    std::shared_ptr<OpsManager> PresentedInteractiveExecutor() const;
    bool InteractiveBlocksLocked(const QueueItem& item) const;
    bool AnyLaneBusyLocked() const;
    std::thread interactive_thread_;
    static constexpr size_t kLaneCount = 3;
    struct Lane {
        std::shared_ptr<OpsManager> executor;  // set in Start, never replaced
        std::optional<QueueItem> item;         // guarded by mutex_
    };
    std::array<Lane, kLaneCount> lanes_;
    bool interactive_child_ = false;
    std::set<uint64_t> interactive_serial_only_;
    bool queued_cancel_pending_ = false;
    // The queue head the scheduler cleared to start on the main worker beside
    // these running lanes (InteractiveBlocksLocked), and the head it last
    // looked at for the running set it saw (reset when that set changes).
    uint64_t primary_cleared_seq_ = 0;
    std::vector<uint64_t> primary_cleared_lanes_;
    uint64_t primary_checked_seq_ = 0;
    struct PrimaryTargetTreeState {
        uint64_t task_id = 0;
        bool ready = false;
        bool safe_without_walk = false;
        bool unsafe = false;
        std::vector<std::wstring> preexisting_dirs;
    };
    PrimaryTargetTreeState primary_target_tree_;
    void MenuThread();
    void OpenThread(bool program_lane);
    // front = interactive dialog request (打开方式…, 属性): it jumps ahead of
    // queued opens so the dialog answers the click. Plain opens keep FIFO order.
    void EnqueueOpen(QueueItem item, bool front = false);
    void RunShellOp(const OpRequest& req, uint64_t task_id);
    bool WaitShellDone(uint32_t id, uint32_t& hr, bool& cancelled, std::wstring& error);
    void RunTransfer(const OpRequest& req, uint64_t task_id, const CopyRemainderPtr& remainder);
    void RunAuthorizedTransfer(const OpRequest& req, uint64_t task_id);
    void RunAuthorizedDelete(const OpRequest& req, uint64_t task_id);
    AuthorizationChoice WaitForAuthorization(uint64_t task_id, const std::wstring& error,
                                            const std::wstring& source);
    LockReport ProbeLock(const OpRequest& req, uint64_t task_id, HRESULT hr,
                         const std::wstring& error);
    bool PrepareLockRetry(OpRequest& req, uint64_t task_id);
    void SetStatus(const std::function<void(OpStatus&)>& fn);
    // Per-file progress: the status always changes, but the UI is told at
    // most every kProgressNotifyMs. Phase changes and results use SetStatus.
    void SetProgressStatus(const std::function<void(OpStatus&)>& fn);
    void NotifyStatusChanged(bool urgent = true);
    void BumpUiRevision() const noexcept { ui_revision_.fetch_add(1, std::memory_order_release); }
    OpStatus StatusLocked() const;
    void PushUndo(const OpRequest& req, uint64_t task_id,
                  const std::vector<std::wstring>* actual_destinations = nullptr);
    // Undo's body; with `required_group` only when the newest step is in it.
    GroupUndo UndoNewest(const uint64_t* required_group, uint64_t required_task = 0);
    bool StartHistoryLocked(bool redo, uint64_t target, bool through_target);
    void QueueHistoryRequestLocked();
    void FinishHistoryRequestLocked(uint64_t task_id, bool success);
    void ClearRedoLocked();
    void InsertUndoLocked(UndoEntry entry);
    void LoadRecoveryJournal();
    void PersistJournal();
    std::wstring JournalJsonLocked() const;
    bool ConsumeCtxQueryDone(uint32_t id);
    bool ConsumeCtxInvokeDone(uint32_t id);   // true = RSP_DONE was a menu invoke
    void OnCtxItems(uint32_t client_id, std::vector<ShellMenuItem> items, bool partial,
                    ShellMenuAnswer answer);

    std::function<void()> notify_;
    // One posted notification at a time: stamped when notify_ runs, cleared
    // when the UI reads Status(). Without it a 10 000-file copy posts 50 000+
    // messages that the UI thread handles one by one. A consumer that never
    // reads Status() is still told again after kNotifyPendingMs.
    mutable std::atomic<ULONGLONG> notify_pending_since_{0};
    std::atomic<ULONGLONG> last_status_notify_{0};
    mutable std::atomic<uint64_t> ui_revision_{1};

    mutable std::mutex mutex_;            // guards queue_ + status_ + undo_
    std::condition_variable cv_;
    std::deque<QueueItem> queue_;
    std::deque<std::wstring> recovery_cleanup_roots_;
    std::optional<QueueItem> active_item_;
    // Undo asked for while part of that action is still queued; runs once
    // the group's last operation finishes. Guarded by mutex_.
    uint64_t deferred_undo_group_ = 0;
    bool GroupPendingLocked(uint64_t group) const;
    bool update_preparing_ = false;
    bool recovery_cleanup_active_ = false;
    struct LockRetry {
        uint64_t task_id = 0;
        OpRequest req;
        std::vector<LockOwner> owners;
        std::wstring path;              // the locked item
    };
    std::map<uint64_t, LockRetry> lock_retries_; // guarded by mutex_, retained like final_statuses_
    struct FailedItemsRetry {
        uint64_t task_id = 0;
        OpRequest req;
        std::vector<OpFailure> failures;
    };
    std::deque<FailedItemsRetry> failed_retries_;   // newest last; guarded by mutex_
    std::deque<OpStatus> final_statuses_;            // newest last; guarded by mutex_
    std::set<uint64_t> retained_task_ids_;
    std::map<uint64_t, OpStatus> retained_final_statuses_;
    OpSpeedGraph speed_graph_;                       // status_.task_id's; guarded by mutex_
    uint64_t speed_graph_task_ = 0;
    void SampleSpeedLocked();
    void ApplyUndoSummaryLocked();
    std::vector<RecoveryEntry> pending_recovery_;
    std::wstring journal_path_;
    std::mutex journal_write_mutex_;
    OpStatus status_;
    std::deque<UndoEntry> undo_;
    uint64_t undo_json_revision_ = 0;
    mutable uint64_t undo_json_cached_revision_ = UINT64_MAX;
    mutable std::shared_ptr<const std::wstring> undo_json_cache_;
    std::deque<UndoEntry> redo_;
    struct HistoryReplay {
        bool redo = false;
        std::vector<uint64_t> steps;
        size_t step = 0;
        std::vector<OpRequest> requests;
        size_t request = 0;
        uint64_t active_task = 0;
    };
    std::optional<HistoryReplay> history_replay_;
    // Successful subrequests survive a later failure; retry resumes exactly
    // there instead of repeating already committed moves/renames/deletes.
    std::map<std::pair<uint64_t, bool>, size_t> history_progress_;
    // Undo of a recycle restores originals in batches (one Recycle Bin index
    // scan per request, not per item). The exact originals each batch put back
    // are kept per undo step, so a retry after a partial failure skips those
    // and nothing else. restored_by_last_request_ is worker-thread scratch.
    std::map<uint64_t, std::set<std::wstring>> history_restored_;
    std::vector<std::wstring> restored_by_last_request_;
    bool CompleteHistoryStepLocked();
    bool redo_cleared_pending_ = false;
    uint64_t history_completed_sequence_ = 0;
    size_t history_completed_steps_ = 0;
    bool history_completed_redo_ = false;
    bool history_completed_success_ = false;
    std::deque<CompletedOperation> completions_;
    std::deque<CompletedOperation> recent_completions_;
    std::deque<FinishedTask> finished_tasks_;
    std::vector<std::wstring> moved_sources_; // Worker-owned until terminal publication.
    std::vector<std::wstring> recycle_refused_;     // same; see FinishedTask
    RecycleRefusal recycle_refusal_ = RecycleRefusal::None;

    std::thread thread_;
    bool running_ = false;
    std::atomic<bool> stopping_{false};
    struct ExternalTaskState {
        OpStatus status;
        bool cancelled = false; // guarded by mutex_; no plugin callbacks while locked.
        // Speed and remaining time from the reported bytes, like a built-in copy.
        TransferRateEstimator rate;
        bool rate_started = false;
        OpSpeedGraph speed_graph;
    };
    std::map<uint64_t, ExternalTaskState> external_tasks_;
    std::deque<OpStatus> external_finals_;
    std::deque<std::pair<uint64_t, OpSpeedGraph>> external_graphs_;
    std::map<uint64_t, std::function<void(const std::string&)>> external_action_handlers_;
    uint64_t terminal_sequence_ = 0;
    uint64_t next_seq_ = 1;

    std::atomic<uint32_t> current_req_id_{0};
    std::atomic<bool> shell_cancel_requested_{false};
    std::atomic<ULONGLONG> shell_activity_tick_{0};
    std::atomic<bool> transfer_active_{false};
    OperationItemControl item_control_;
    std::atomic<bool> transfer_cancel_{false};
    std::atomic<bool> transfer_pause_{false};
    std::atomic<bool> verify_copies_{false};

    mutable std::mutex transfer_control_mutex_;
    std::condition_variable transfer_control_cv_;
    std::optional<ConflictItemInfo> pending_conflict_;
    uint64_t next_conflict_token_ = 1;
    uint64_t resolved_conflict_token_ = 0;
    ConflictChoice resolved_conflict_choice_ = ConflictChoice::Cancel;
    bool resolved_conflict_apply_all_ = false;
    uint64_t authorization_task_ = 0;
    std::optional<AuthorizationChoice> authorization_choice_;

    // Completion sync for the op currently in flight.
    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    struct ShellDoneResult {
        uint32_t hr = 0;
        bool cancelled = false;
        std::wstring error;
    };
    std::set<uint32_t> shell_request_ids_;
    std::set<uint32_t>& file_op_ids_ = shell_request_ids_;
    std::map<uint32_t, ShellDoneResult> done_results_;

    // Context-menu forwarding thread + token <-> pipe-request-id bookkeeping.
    std::thread menu_thread_;
    bool menu_running_ = false;
    bool own_shell_client_ = true;
    mutable std::mutex menu_mutex_;
    std::condition_variable menu_cv_;
    std::deque<MenuJob> menu_queue_;
    bool menu_dispatching_ = false;
    ShellMenuCallback menu_cb_;
    uint32_t next_menu_token_ = 1;
    std::map<uint32_t, uint32_t> menu_session_by_token_;  // token -> query req id
    std::map<uint32_t, uint32_t> menu_token_by_session_;  // query req id -> token
    std::set<uint32_t> ctx_invoke_ids_;                   // in-flight invoke req ids
    std::atomic<uint32_t> ctx_invoke_done_{0};
    std::map<uint32_t, bool> shell_verb_ids_;             // in-flight RunShellVerb / RenameShellItem -> refresh
    std::wstring shell_verb_error_;                       // last failure, until taken (menu_mutex_)

    // ShellExecute / properties: dedicated STA thread so opens never
    // serialize behind transfers (SEE_MASK_NOASYNC on the transfer
    // worker made double-click open wait for in-flight copies).
    std::thread open_thread_;
    // Owner for the shell dialogs above; written by the UI thread only.
    std::atomic<HWND> ui_hwnd_{nullptr};
    bool open_running_ = false;
    mutable std::mutex open_mutex_;
    std::condition_variable open_cv_;
    std::deque<QueueItem> open_queue_;
    // 程序/快捷方式: a double-clicked .exe / .lnk (default action, nothing else)
    // starts on its own STA, so it never waits behind a modal 打开方式 dialog, a
    // slow DDE document handoff or an image open on the queue above.
    std::thread program_thread_;
    std::deque<QueueItem> program_queue_;   // guarded by open_mutex_
    std::atomic<bool> archive_open_fallback_enabled_{false};
    std::vector<std::wstring> custom_open_fallback_extensions_;
    std::vector<std::wstring> archive_open_fallbacks_;
    std::vector<OpenFailure> open_failures_;   // guarded by open_mutex_
    void QueueOpenFailure(OpenFailure failure);
};

// wt.exe argument string for "open terminal here" (unit-tested; launching is
// compile-verified only in 1B-2).
std::wstring TerminalCommandLine(const std::wstring& dir);

} // namespace pulse::ops
