// UI-thread-only selection rename helper. Keep RenameBatch as an App member,
// call Cancel() in OnStop(), and keep transforms short and free of disk I/O.
// Preview and PreviewUndo never submit work for execution. Only Commit opens
// the host's native review. Accepted calls complete later unless cancelled.
#pragma once
#include "app.hpp"
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::sdk {

class RenameBatch {
public:
    using Transform = std::function<std::string(const SelectedItem&, size_t)>;

    RenameBatch() = default;
    ~RenameBatch() { Cancel(); }
    RenameBatch(const RenameBatch&) = delete;
    RenameBatch& operator=(const RenameBatch&) = delete;

    bool Busy() const noexcept { return run_ && static_cast<bool>(run_->done); }

    // Forget any preview, suppress callbacks and request cancellation of a
    // submitted task if its ID has arrived. Cancellation cannot undo work.
    void Cancel() noexcept {
        if (auto run = std::exchange(run_, {})) run->Stop();
    }

    // The transform runs in selection order (zero-based), after resolving all
    // selected ordinary files to opaque handles. Return a new UTF-8 leaf.
    PulseStatus Preview(App& app, const Selection& selection, Transform transform, FilesCompletionFn done) {
        if (Busy()) return PULSE_ERROR_STATE;
        Cancel();
        if (!transform || !done || selection.Empty() || selection.Count() > 64 ||
            selection.Folders() || selection.directory.empty()) return PULSE_ERROR_ARGUMENT;
        if (!app.Active()) return PULSE_ERROR_STATE;
        const auto* files = app.Files();
        if (!files || !files->Table().list || !files->Table().prepare_rename || !files->Table().cancel_request)
            return PULSE_ERROR_UNAVAILABLE;
        const auto folder = app.CurrentFolder();
        if (!folder || folder->loading || folder->directory.empty()) return PULSE_ERROR_STATE;
        auto run = std::make_shared<Run>(app, *files, *folder, std::move(done));
        run->selection = selection;
        // Frozen menu snapshots can have no revision. Bind such a snapshot to
        // the live revision only after matching all of its paths and names.
        if (!run->selection.revision) run->selection.revision = folder->selection_revision;
        if (!run->Current()) return PULSE_ERROR_STATE;
        for (size_t i = 0; i < selection.Count(); ++i) {
            const auto& item = selection.items[i];
            if (item.path.empty() || !Leaf(item.name) || !run->index.emplace(item.name, i).second)
                return PULSE_ERROR_ARGUMENT;
        }
        run->inputs.resize(selection.Count());
        run->transform = std::move(transform);
        run_ = run;
        return run->Start(run->List({}));
    }

    PulseStatus Preview(App& app, const Selection& selection, std::vector<std::string> names, FilesCompletionFn done) {
        if (Busy()) return PULSE_ERROR_STATE;
        if (names.size() != selection.Count()) {
            Cancel();
            return PULSE_ERROR_ARGUMENT;
        }
        for (const auto& name : names) {
            if (!Leaf(name)) {
                Cancel();
                return PULSE_ERROR_ARGUMENT;
            }
        }
        return Preview(app, selection, [names = std::move(names)](const SelectedItem&, size_t i) { return names[i]; },
                       std::move(done));
    }

    // The host owns the original task and validates its eligibility. Undo
    // follows the current directory, even when the selection has changed.
    PulseStatus PreviewUndo(App& app, uint64_t task_id, FilesCompletionFn done) {
        if (Busy()) return PULSE_ERROR_STATE;
        Cancel();
        if (!task_id || !done) return PULSE_ERROR_ARGUMENT;
        if (!app.Active()) return PULSE_ERROR_STATE;
        const auto* files = app.Files();
        if (!files || !files->SupportsRenameUndo()) return PULSE_ERROR_UNAVAILABLE;
        const auto folder = app.CurrentFolder();
        if (!folder || folder->loading || folder->directory.empty()) return PULSE_ERROR_STATE;
        auto run = std::make_shared<Run>(app, *files, *folder, std::move(done));
        run->undo = true;
        run_ = run;
        return run->Start(run->files.PrepareUndoRename(task_id, run->request, run->Reply(PULSE_FILES_PREPARE_UNDO_RENAME)));
    }

    // Consume this helper's last successful preview. The callback receives a
    // terminal task reply (inspect task.completed) or the first failed reply.
    // An immediate non-OK return never invokes the callback.
    PulseStatus Commit(FilesCompletionFn done) {
        auto run = run_;
        if (!run || Busy() || run->plan.empty()) return PULSE_ERROR_STATE;
        if (!done) return PULSE_ERROR_ARGUMENT;
        if (Clock::now() >= run->expires || !run->Current()) {
            run->Discard();
            return PULSE_ERROR_STATE;
        }
        const auto& api = run->files.Table();
        if (!api.commit_rename || !api.task_get || !api.task_cancel) {
            run->Discard();
            return PULSE_ERROR_UNAVAILABLE;
        }
        run->done = std::move(done);
        const auto status = run->Start(run->files.CommitRename(
            run->plan, run->request, run->Reply(PULSE_FILES_COMMIT_RENAME)));
        if (status == PULSE_OK) run->plan.clear();  // The host now owns the request and its one-use plan.
        else run->Discard();
        return status;
    }

private:
    using Clock = std::chrono::steady_clock;
    static bool Leaf(std::string_view name) {
        if (name.empty() || name.size() > 1024 || name.ends_with('.') || name.ends_with(' ') ||
            name.find_first_of("/\\:<>\"|?*") != name.npos) return false;
        for (const unsigned char c : name) if (c < 32) return false;
        return true; // Host validates UTF-8, reserved devices and on-disk conflicts.
    }

    struct Run : std::enable_shared_from_this<Run> {
        App& app;
        FilesClient files;
        FolderContext folder;
        FilesCompletionFn done;
        FilesClient::Request request;
        Selection selection;
        Transform transform;
        std::map<std::string, size_t> index;
        std::vector<RenameInputSpec> inputs;
        std::set<std::string> cursors;
        std::set<std::string> handles;
        uint64_t total = 0, seen = 0, task = 0;
        std::string plan;
        Clock::time_point expires{};
        bool undo = false;

        Run(App& owner, const FilesClient& service, const FolderContext& context, FilesCompletionFn callback)
            : app(owner), files(service), folder(context), done(std::move(callback)) {}

        bool Current() const {
            if (!app.Active()) return false;
            const auto now = app.CurrentFolder();
            if (!now || now->loading || now->directory != folder.directory ||
                now->navigation_revision != folder.navigation_revision) return false;
            if (undo) return true;
            if (now->selection_revision != selection.revision || now->selection_count != selection.Count()) return false;
            const auto current = app.CurrentSelection();
            if (!current || current->directory != selection.directory || current->revision != selection.revision ||
                current->Count() != selection.Count()) return false;
            for (size_t i = 0; i < selection.Count(); ++i) {
                const auto& a = selection.items[i];
                const auto& b = current->items[i];
                if (a.path != b.path || a.name != b.name || a.directory != b.directory) return false;
            }
            return true;
        }

        void Discard() noexcept {
            if (plan.empty()) return;
            const auto id = std::exchange(plan, {});
            // Share the app's lazy V2 lookup across successive previews. The
            // copied table remains usable during stop. V1 reclaims on expiry.
            const auto* active = app.Active() ? app.Files() : nullptr;
            const auto& owner = active && active->Table().context == files.Table().context ? *active : files;
            (void)owner.DiscardRenamePlan(id);
        }

        void Stop() noexcept {
            request.Cancel();
            Discard();
            const auto& api = files.Table();
            if (task && api.task_cancel) {
                // No callback state to outlive the helper. A local Request's
                // destructor would immediately retract the cancellation.
                PulseFilesRequestId id = 0;
                (void)api.task_cancel(api.context, task, [](void*, const PulseFilesReply*) noexcept {}, nullptr, &id);
            }
            task = 0;
            done = {};
        }

        PulseStatus Start(PulseStatus status) {
            if (status == PULSE_OK && !request.Pending()) status = PULSE_ERROR_STATE;
            if (status != PULSE_OK) done = {};
            return status;
        }

        FilesCompletionFn Reply(uint32_t expected) {
            return [weak = weak_from_this(), expected](const FilesReplyData& reply) {
                const auto self = weak.lock();
                if (!self || !self->done) return;
                try {
                    // Take ownership before validating the snapshot. A successful
                    // host preview still consumes a slot if the user navigated away.
                    if (reply.operation == expected && reply.status == PULSE_OK &&
                        (expected == PULSE_FILES_PREPARE_RENAME || expected == PULSE_FILES_PREPARE_UNDO_RENAME))
                        self->plan = reply.plan.plan_id;
                    if (!self->app.Active()) return self->Stop();
                    if (reply.operation != expected) return self->Fail(expected, PULSE_ERROR_STATE, "invalid_reply");
                    if (reply.status != PULSE_OK) return self->Finish(reply);
                    self->Receive(reply);
                } catch (...) {
                    if (self->done) self->Fail(expected, PULSE_ERROR_STATE, "internal_error");
                }
            };
        }

        void Finish(const FilesReplyData& reply) {
            task = 0;
            transform = {};
            auto callback = std::exchange(done, {});
            // The callback may immediately commit, preview again or destroy us.
            try { if (callback) callback(reply); } catch (...) {}
        }

        void Fail(uint32_t operation, PulseStatus status, const char* reason) {
            Discard();
            FilesReplyData failure;
            failure.operation = operation;
            failure.status = status;
            failure.error = reason;
            failure.task.task_id = task;
            Finish(failure);
        }

        void Follow(uint32_t operation, PulseStatus status) {
            if (status != PULSE_OK) return Fail(operation, status, "request_failed");
            if (!request.Pending()) Fail(operation, PULSE_ERROR_STATE, "invalid_reply");
        }

        PulseStatus List(std::string_view cursor) {
            return files.List(cursor, 256, request, Reply(PULSE_FILES_LIST));
        }

        void Page(const FilePageData& page) {
            if (!seen) total = page.total;
            if (page.total != total || page.entries.size() > total - seen || page.entries.size() > 256)
                return Fail(PULSE_FILES_LIST, PULSE_ERROR_STATE, "stale_reference");
            seen += page.entries.size();
            for (const auto& file : page.entries) {
                const auto found = index.find(file.name);
                if (found == index.end()) continue;
                auto& input = inputs[found->second];
                // Directory, device and reparse bits in the native attributes.
                if (file.IsDirectory() || file.IsReparsePoint() || (file.attributes & (0x10u | 0x40u | 0x400u)))
                    return Fail(PULSE_FILES_LIST, PULSE_ERROR_ARGUMENT, "unsupported_entry");
                if (file.entry.empty() || !input.entry.empty() || !handles.insert(file.entry).second)
                    return Fail(PULSE_FILES_LIST, PULSE_ERROR_STATE, "stale_reference");
                input.entry = file.entry;
            }
            if (handles.size() != inputs.size()) {
                if (page.entries.empty() || seen >= total || page.next_cursor.empty() ||
                    !cursors.insert(page.next_cursor).second)
                    return Fail(PULSE_FILES_LIST, PULSE_ERROR_STATE, "stale_reference");
                return Follow(PULSE_FILES_LIST, List(page.next_cursor));
            }

            auto make_name = std::move(transform);
            for (size_t i = 0; i < inputs.size(); ++i) {
                try { inputs[i].new_leaf_name = make_name(selection.items[i], i); }
                catch (...) { return Fail(PULSE_FILES_PREPARE_RENAME, PULSE_ERROR_STATE, "transform_failed"); }
                if (!done) return; // The transform cancelled or destroyed its owner.
                if (!Leaf(inputs[i].new_leaf_name))
                    return Fail(PULSE_FILES_PREPARE_RENAME, PULSE_ERROR_ARGUMENT, "invalid_name");
            }
            if (!Current()) return Fail(PULSE_FILES_PREPARE_RENAME, PULSE_ERROR_STATE, "stale_selection");
            Follow(PULSE_FILES_PREPARE_RENAME, files.PrepareRename(inputs, request, Reply(PULSE_FILES_PREPARE_RENAME)));
        }

        bool ValidPlan(const RenamePlanData& value) const {
            if (value.plan_id.empty() || !value.expires_in_ms || value.expires_in_ms > 60000 ||
                value.rows.empty() || value.rows.size() > 64 || (!undo && value.rows.size() != inputs.size())) return false;
            for (size_t i = 0; i < value.rows.size(); ++i) {
                const auto& row = value.rows[i];
                if (!Leaf(row.original_name) || !Leaf(row.new_leaf_name)) return false;
                if (!undo && (row.entry != inputs[i].entry || row.original_name != selection.items[i].name ||
                    row.new_leaf_name != inputs[i].new_leaf_name)) return false;
            }
            return true;
        }

        void Receive(const FilesReplyData& reply) {
            const auto op = reply.operation;
            if (op == PULSE_FILES_COMMIT_RENAME || op == PULSE_FILES_TASK_GET) {
                if (!reply.task.task_id || (task && reply.task.task_id != task))
                    return Fail(op, PULSE_ERROR_STATE, "invalid_reply");
                if (reply.task.terminal) return Finish(reply);
                task = reply.task.task_id;
                return Follow(PULSE_FILES_TASK_GET, files.TaskGet(task, request, Reply(PULSE_FILES_TASK_GET)));
            }
            if (!Current()) return Fail(op, PULSE_ERROR_STATE, undo ? "stale_directory" : "stale_selection");
            if (op == PULSE_FILES_LIST) return Page(reply.page);
            if (!ValidPlan(reply.plan)) return Fail(op, PULSE_ERROR_STATE, "stale_plan");
            expires = Clock::now() + std::chrono::milliseconds(reply.plan.expires_in_ms);
            Finish(reply);
        }
    };

    std::shared_ptr<Run> run_;
};

}  // namespace pulse::sdk
