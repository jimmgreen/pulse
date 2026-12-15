#include <pulse/rename.hpp>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <thread>

namespace {
using namespace pulse::sdk;
int failures = 0;
void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}
std::string Copy(PulseStringView v) { return {v.data ? v.data : "", v.length}; }
const auto Ignore = [](const FilesReplyData&) {};

// Each response requires an explicit step. A second operation can only be
// enqueued after the previous callback has been removed from the mock host.
struct Fixture {
    struct Pending {
        uint32_t op = 0;
        PulseFilesCompletionFn callback = nullptr;
        void* user = nullptr;
        PulseFilesRequestId id = 0;
    } pending;
    bool version2 = true, loading = false;
    uint64_t navigation = 5, serial = 0, task = 0;
    uint32_t rejects = 0;
    int prepares = 0, commits = 0, requests_cancelled = 0, tasks_cancelled = 0;
    int v2_queries = 0;
    std::set<std::string> live_plans;
    std::vector<std::string> discarded;
    Selection selection{"C:\\data", {{"C:\\data\\b.txt", "b.txt"}, {"C:\\data\\a.txt", "a.txt"}}, 7};
    std::vector<RenameInputSpec> mappings;
    std::vector<std::string> names{"B2.txt", "A2.txt"};
    std::string cursor, committed, display_directory;
    PulseHostV1 host{sizeof(PulseHostV1), PULSE_ABI_VERSION_1, this, Query};
    App app{host};
    RenameBatch batch;
    FilesReplyData result;
    int callbacks = 0;

    explicit Fixture(bool undo = true) : version2(undo) {
        if (app.StartInternal() != PULSE_OK) throw std::runtime_error("app startup");
    }
    ~Fixture() { batch.Cancel(); app.StopInternal(); }
    FilesCompletionFn Record() {
        return [this](const FilesReplyData& reply) { ++callbacks; result = reply; };
    }

    static PulseStatus PULSE_CALL Query(void* ptr, PulseStringView name, uint32_t version, void* out, uint32_t size) {
        auto& f = *static_cast<Fixture*>(ptr);
        const std::string_view service(name.data, name.length);
        if (service == PULSE_CONTEXT_INTERFACE_NAME && version == PULSE_CONTEXT_VERSION_1 && size == sizeof(PulseContextV1)) {
            *static_cast<PulseContextV1*>(out) = {size, version, ptr, Folder, nullptr, nullptr, Selected};
            return PULSE_OK;
        }
        if (service != PULSE_FILES_INTERFACE_NAME) return PULSE_ERROR_UNAVAILABLE;
        if (version == PULSE_FILES_VERSION_2) ++f.v2_queries;
        if (f.version2 && version == PULSE_FILES_VERSION_2 && size == sizeof(PulseFilesV2)) {
            *static_cast<PulseFilesV2*>(out) = {size, version, ptr, nullptr, List, Prepare, Commit, GetTask,
                                               CancelTask, CancelRequest, Undo, Discard};
            return PULSE_OK;
        }
        if (version != PULSE_FILES_VERSION_1 || size != sizeof(PulseFilesV1)) return PULSE_ERROR_ABI;
        *static_cast<PulseFilesV1*>(out) = {size, version, ptr, nullptr, List, Prepare, Commit, GetTask,
                                           CancelTask, CancelRequest};
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Folder(void* ptr, PulseContextChangeFn fn, void* user) {
        const auto& f = *static_cast<Fixture*>(ptr);
        PulseContextSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.selection_revision = f.selection.revision;
        snapshot.navigation_revision = f.navigation;
        snapshot.selection_count = f.selection.Count();
        snapshot.directory = View(f.display_directory.empty() ? f.selection.directory : f.display_directory);
        snapshot.loading = f.loading;
        fn(user, &snapshot);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Selected(void* ptr, PulseContextSelectionFn fn, void* user) {
        const auto& selection = static_cast<Fixture*>(ptr)->selection;
        std::vector<PulseContextSelectionEntry> entries;
        for (const auto& item : selection.items) {
            const uint32_t flags = item.directory ? PULSE_CONTEXT_ENTRY_DIRECTORY : 0u;
            entries.push_back({sizeof(PulseContextSelectionEntry), flags, View(item.path), View(item.name)});
        }
        PulseContextSelectionSnapshot snapshot{sizeof(snapshot), selection.revision, View(selection.directory),
                                               entries.data(), static_cast<uint32_t>(entries.size())};
        fn(user, &snapshot);
        return PULSE_OK;
    }
    PulseStatus Queue(uint32_t op, PulseFilesCompletionFn fn, void* user, PulseFilesRequestId* id) {
        *id = 0;
        if (rejects == op) return PULSE_ERROR_PERMISSION;
        if (pending.op) return PULSE_ERROR_STATE;
        *id = ++serial;
        pending = {op, fn, user, *id};
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL List(void* ptr, PulseStringView key, uint32_t limit, PulseFilesCompletionFn fn,
                                       void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        if (!limit || limit > 256) return PULSE_ERROR_ARGUMENT;
        f.cursor = Copy(key);
        return f.Queue(PULSE_FILES_LIST, fn, user, id);
    }
    static PulseStatus PULSE_CALL Prepare(void* ptr, const PulseRenameInput* inputs, uint32_t count,
                                          PulseFilesCompletionFn fn, void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        ++f.prepares;
        f.mappings.clear();
        for (uint32_t i = 0; i < count; ++i) f.mappings.push_back({Copy(inputs[i].entry), Copy(inputs[i].new_leaf_name)});
        return f.Queue(PULSE_FILES_PREPARE_RENAME, fn, user, id);
    }
    static PulseStatus PULSE_CALL Undo(void* ptr, uint64_t task, PulseFilesCompletionFn fn,
                                       void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        f.task = task;
        return f.Queue(PULSE_FILES_PREPARE_UNDO_RENAME, fn, user, id);
    }
    static PulseStatus PULSE_CALL Commit(void* ptr, PulseStringView key, PulseFilesCompletionFn fn,
                                         void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        ++f.commits;
        f.committed = Copy(key);
        const auto status = f.Queue(PULSE_FILES_COMMIT_RENAME, fn, user, id);
        if (status == PULSE_OK) f.live_plans.erase(f.committed);
        return status;
    }
    static PulseStatus PULSE_CALL Discard(void* ptr, PulseStringView key) {
        auto& f = *static_cast<Fixture*>(ptr);
        f.discarded.push_back(Copy(key));
        return f.live_plans.erase(f.discarded.back()) ? PULSE_OK : PULSE_ERROR_STATE;
    }
    static PulseStatus PULSE_CALL GetTask(void* ptr, uint64_t task, PulseFilesCompletionFn fn,
                                          void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        f.task = task;
        return f.Queue(PULSE_FILES_TASK_GET, fn, user, id);
    }
    static PulseStatus PULSE_CALL CancelTask(void* ptr, uint64_t task, PulseFilesCompletionFn fn,
                                             void* user, PulseFilesRequestId* id) {
        auto& f = *static_cast<Fixture*>(ptr);
        ++f.tasks_cancelled;
        f.task = task;
        return f.Queue(PULSE_FILES_TASK_CANCEL, fn, user, id);
    }
    static PulseStatus PULSE_CALL CancelRequest(void* ptr, PulseFilesRequestId id) {
        auto& f = *static_cast<Fixture*>(ptr);
        if (id != f.pending.id) return PULSE_ERROR_STATE;
        ++f.requests_cancelled;
        f.pending = {};
        return PULSE_OK;
    }

    void Send(PulseFilesReply reply) {
        const auto call = std::exchange(pending, {});
        if (!call.callback) throw std::runtime_error("no pending request");
        reply.size = sizeof(reply);
        reply.operation = call.op;
        reply.request_id = call.id;
        call.callback(call.user, &reply);
    }
    void Error(std::string_view code) {
        PulseFilesReply reply{};
        reply.status = PULSE_ERROR_STATE;
        reply.error = View(code);
        reply.cancel_accepted = 1;
        Send(reply);
    }
    void Page(const std::vector<std::string>& leaves = {"a.txt", "b.txt"}, std::string_view next = {},
              uint64_t total = 2, uint32_t flags = 0, uint32_t attributes = 0) {
        std::vector<PulseFileEntry> rows;
        std::vector<std::string> ids;
        ids.reserve(leaves.size());
        for (const auto& name : leaves) {
            ids.push_back("handle-" + name);
            rows.push_back({View(ids.back()), View(name), 0, 0, attributes, flags});
        }
        PulseFilesReply reply{};
        reply.page = {rows.data(), static_cast<uint32_t>(rows.size()), 0, View(next), total};
        Send(reply);
    }
    void Plan(uint64_t ttl = 60000, std::string id = "host-plan") {
        if (live_plans.size() >= 4) return Error("plan_budget");
        live_plans.insert(id);
        std::vector<PulseRenameRow> rows;
        if (pending.op == PULSE_FILES_PREPARE_UNDO_RENAME) {
            rows.push_back({{}, View("B2.txt"), View("b.txt"), PULSE_RENAME_READY, 0});
        } else {
            for (size_t i = 0; i < mappings.size(); ++i)
                rows.push_back({View(mappings[i].entry), View(selection.items.at(i).name),
                                View(mappings[i].new_leaf_name), PULSE_RENAME_READY, 0});
        }
        PulseFilesReply reply{};
        reply.plan = {View(id), ttl, rows.data(), static_cast<uint32_t>(rows.size()), 0};
        Send(reply);
    }
    void Task(bool terminal, bool completed = false) {
        PulseFilesReply reply{};
        PulseFileTaskItem row{View("old"), View("new"), PULSE_FILE_TASK_FAILED, 5, 32};
        reply.task.task_id = 42;
        reply.task.terminal = terminal;
        reply.task.completed = completed;
        if (terminal && !completed) {
            reply.task.items = &row;
            reply.task.count = 1;
        }
        Send(reply);
    }
    void Preview() {
        if (batch.Preview(app, selection, names, Record()) != PULSE_OK) throw std::runtime_error("preview rejected");
    }
    void Ready() { Preview(); Page(); Plan(); }
};

void HappyPath() {
    Fixture f;
    std::vector<std::string> order;
    const auto accepted = f.batch.Preview(f.app, f.selection, [&](const SelectedItem& item, size_t i) {
        order.push_back(item.name);
        return f.names.at(i);
    }, f.Record());
    Check(accepted == PULSE_OK && f.batch.Busy() && !f.callbacks && f.pending.op == PULSE_FILES_LIST &&
          f.batch.Preview(f.app, f.selection, f.names, Ignore) == PULSE_ERROR_STATE &&
          f.batch.Commit(Ignore) == PULSE_ERROR_STATE && f.batch.PreviewUndo(f.app, 1, Ignore) == PULSE_ERROR_STATE,
        "deferred preview rejects concurrent requests");
    f.Page({"a.txt", "ignored"}, "next", 3);
    Check(order.empty() && f.cursor == "next" && !f.prepares, "follows the borrowed host cursor asynchronously");
    f.Page({"b.txt"}, {}, 3);
    Check(order == std::vector<std::string>{"b.txt", "a.txt"} && f.mappings.size() == 2 &&
          f.mappings[0].entry == "handle-b.txt" && f.mappings[0].new_leaf_name == "B2.txt" &&
          f.mappings[1].entry == "handle-a.txt" && f.mappings[1].new_leaf_name == "A2.txt",
        "transform and host input preserve selection order across pages");
    f.Plan();
    Check(!f.batch.Busy() && !f.commits && !f.pending.op && f.callbacks == 1 &&
          f.result.plan.plan_id == "host-plan" && f.result.plan.rows.size() == 2 &&
          f.result.plan.rows[0].original_name == "b.txt" && f.result.plan.rows[0].new_leaf_name == "B2.txt",
        "complete preview delivered with no implicit commit");
    PulseStatus undo = PULSE_ERROR_STATE;
    Check(f.batch.Commit([&](const FilesReplyData& reply) {
        f.result = reply;
        undo = f.batch.PreviewUndo(f.app, reply.task.task_id, f.Record());
    }) == PULSE_OK && f.committed == "host-plan", "explicit commit uses only this preview");
    f.Task(false);
    Check(f.pending.op == PULSE_FILES_TASK_GET && f.task == 42 && f.batch.Busy(), "submission starts task tracking");
    f.Task(false);
    Check(f.pending.op == PULSE_FILES_TASK_GET && f.callbacks == 1, "nonterminal poll queues another deferred read");
    f.Task(true, true);
    Check(f.result.task.completed && f.result.task.terminal && undo == PULSE_OK &&
          f.pending.op == PULSE_FILES_PREPARE_UNDO_RENAME && f.task == 42, "reuse from terminal callback for undo preview");
    ++f.selection.revision;
    f.selection.items.clear();
    f.Plan();
    Check(f.result.plan.rows.size() == 1 && f.result.plan.rows[0].entry.empty() &&
          f.batch.Commit(f.Record()) == PULSE_OK, "undo preview and commit tolerate changed selection");
    f.Error("review_cancelled");
    Check(f.result.operation == PULSE_FILES_COMMIT_RENAME && f.result.error == "review_cancelled" &&
          f.result.cancel_accepted && f.batch.Commit(Ignore) == PULSE_ERROR_STATE,
        "review cancellation preserved and plan consumed");
}

void Limits() {
    Fixture f;
    auto forged = f.selection;
    forged.items[0].path = "D:\\other\\b.txt";
    Check(f.batch.Preview(f.app, forged, f.names, Ignore) == PULSE_ERROR_STATE &&
          f.batch.Preview(f.app, f.selection, std::vector<std::string>{"..\\out", "ok"}, Ignore) == PULSE_ERROR_ARGUMENT &&
          f.batch.Preview(f.app, f.selection, std::vector<std::string>{"one"}, Ignore) == PULSE_ERROR_ARGUMENT &&
          !f.pending.op, "invented sources, target paths and wrong name count rejected before listing");
    f.selection.items[0].directory = true;
    Check(f.batch.Preview(f.app, f.selection, f.names, Ignore) == PULSE_ERROR_ARGUMENT, "selected folder rejected");
    f.selection.items.clear();
    f.names.clear();
    Check(f.batch.Preview(f.app, f.selection, f.names, Ignore) == PULSE_ERROR_ARGUMENT, "empty selection rejected");
    std::vector<std::string> leaves;
    for (int i = 0; i < 65; ++i) {
        leaves.push_back(std::to_string(i));
        f.selection.items.push_back({"C:\\data\\" + leaves.back(), leaves.back()});
        f.names.push_back(leaves.back() + ".txt");
    }
    Check(f.batch.Preview(f.app, f.selection, f.names, Ignore) == PULSE_ERROR_ARGUMENT, "65 items rejected");
    f.selection.items.pop_back();
    leaves.pop_back();
    f.names.pop_back();
    f.Preview();
    f.Page(leaves, {}, 64);
    f.Plan();
    Check(f.result.plan.rows.size() == 64 && !f.commits, "64 ordinary files accepted");
    f.selection.items.resize(1);
    f.names.resize(1);
    f.display_directory = f.selection.directory;
    f.selection.directory = "\\\\?\\" + f.display_directory;
    f.selection.items[0].path = f.selection.directory + "\\0";
    f.Preview();
    f.Page({"0"}, {}, 1);
    f.Plan();
    Check(f.result.plan.rows.size() == 1 && f.result.plan.rows[0].original_name == "0",
        "single selection with an extended-length path and a friendly folder label");
    Fixture older(false);
    Check(older.batch.PreviewUndo(older.app, 1, Ignore) == PULSE_ERROR_UNAVAILABLE,
        "V1 host reports missing undo without falling back to path edits");
    older.Ready();
    Check(older.result.plan.rows.size() == 2, "V1 preview remains available");
}

void StaleAndFailures() {
    Fixture f;
    f.Preview();
    f.Page({"a.txt"}, "1");
    ++f.selection.revision;
    f.Page({"b.txt"});
    Check(f.result.error == "stale_selection" && !f.prepares, "same-size selection change detected during pagination");
    f.Preview();
    f.Page({"a.txt"}, "1", 4);
    f.Page({"other"}, "1", 4);
    Check(f.result.error == "stale_reference" && !f.pending.op, "cursor cycle rejected");
    f.Preview();
    f.Page({"a.txt", "other"});
    Check(f.result.error == "stale_reference" && !f.prepares, "missing selection entry never guessed");
    f.Preview();
    f.Page({"a.txt", "b.txt"}, {}, 2, PULSE_FILE_REPARSE_POINT);
    Check(f.result.error == "unsupported_entry" && !f.prepares, "reparse selection cannot be transformed");
    f.Preview();
    f.Page({"a.txt", "b.txt"}, {}, 2, 0, 0x400);
    Check(f.result.error == "unsupported_entry" && !f.prepares, "native reparse attribute checked as well");
    f.Preview();
    f.Page();
    f.Error("stale_reference");
    Check(f.result.status == PULSE_ERROR_STATE && f.result.operation == PULSE_FILES_PREPARE_RENAME &&
          f.result.request_id == f.serial && f.result.error == "stale_reference" && f.result.cancel_accepted &&
          f.batch.Commit(Ignore) == PULSE_ERROR_STATE, "expired handle reply propagated intact");
    f.Ready();
    ++f.selection.revision;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits, "changed selection invalidates ready plan");
    f.Ready();
    ++f.navigation;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits, "leaving and returning invalidates ready plan");
    f.batch.PreviewUndo(f.app, 42, f.Record());
    f.Plan();
    ++f.navigation;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits, "undo also checks directory generation");
    f.Preview();
    f.Page();
    f.Plan(0);
    Check(f.result.error == "stale_plan" && f.batch.Commit(Ignore) == PULSE_ERROR_STATE, "expired plan rejected");
    const auto before = f.callbacks;
    f.rejects = PULSE_FILES_LIST;
    Check(f.batch.Preview(f.app, f.selection, f.names, f.Record()) == PULSE_ERROR_PERMISSION &&
          !f.batch.Busy() && before == f.callbacks, "immediate failure has no callback");
    f.rejects = PULSE_FILES_PREPARE_RENAME;
    f.Preview();
    f.Page();
    Check(f.result.status == PULSE_ERROR_PERMISSION && f.result.operation == PULSE_FILES_PREPARE_RENAME &&
          !f.batch.Busy(), "failure to enqueue a continuation reaches the accepted preview callback");
    f.rejects = 0;
    f.batch.Preview(f.app, f.selection, [](const SelectedItem&, size_t) -> std::string { throw 1; }, f.Record());
    f.Page();
    Check(f.result.error == "transform_failed" && !f.batch.Busy(), "transform exception contained");
    f.batch.Preview(f.app, f.selection, [](const SelectedItem&, size_t) { return "dir/file"; }, f.Record());
    f.Page();
    Check(f.result.error == "invalid_name" && !f.batch.Busy(), "transform cannot supply target paths");
    const auto prepares_before = f.prepares;
    f.batch.Preview(f.app, f.selection, [&](const SelectedItem& item, size_t) {
        ++f.selection.revision;
        return "prefix-" + item.name;
    }, f.Record());
    f.Page();
    Check(f.result.error == "stale_selection" && f.prepares == prepares_before,
        "selection rechecked after a transform that changed the UI");
    f.Ready();
    f.batch.Commit(f.Record());
    f.Task(false);
    f.Task(true);
    Check(f.result.task.terminal && !f.result.task.completed && f.result.task.items.size() == 1 &&
          f.result.task.items[0].system_error == 5 && f.result.task.items[0].cleanup_error == 32,
        "terminal failure preserves per-item details");
}

void Cancellation() {
    Fixture f;
    f.Preview();
    f.batch.Cancel();
    Check(!f.callbacks && !f.pending.op && f.requests_cancelled == 1 && !f.batch.Busy(), "cancel pending list");
    f.Preview();
    f.Page();
    f.batch.Cancel();
    Check(!f.callbacks && !f.pending.op && f.requests_cancelled == 2, "cancel pending preview");
    f.Ready();
    f.batch.Cancel();
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits, "cancel discards prepared plan");
    f.Ready();
    f.batch.Commit(f.Record());
    f.batch.Cancel();
    Check(f.requests_cancelled == 3 && !f.tasks_cancelled && !f.pending.op, "cancel pending review request");
    f.Ready();
    f.batch.Commit(f.Record());
    f.Task(false);
    const auto before = f.callbacks;
    f.batch.Cancel();
    Check(!f.batch.Busy() && f.pending.op == PULSE_FILES_TASK_CANCEL && f.tasks_cancelled == 1 && f.task == 42,
        "in-flight cancellation targets only this helper's submitted task");
    f.Task(true);
    Check(f.callbacks == before, "no completion after local cancellation");
    auto helper = std::make_unique<RenameBatch>();
    PulseStatus status = PULSE_ERROR_STATE;
    helper->Preview(f.app, f.selection, f.names, [&](const FilesReplyData&) {
        status = helper->Commit([&](const FilesReplyData&) { helper.reset(); });
    });
    f.Page();
    f.Plan();
    f.Task(false);
    f.Task(true, true);
    Check(status == PULSE_OK && !helper && !f.pending.op, "commit from preview callback and destruction from terminal callback");
    helper = std::make_unique<RenameBatch>();
    helper->Preview(f.app, f.selection, f.names, [&](const FilesReplyData&) { helper.reset(); });
    f.Page();
    f.Plan();
    Check(!helper && !f.pending.op, "destruction from preview callback");
    f.batch.Preview(f.app, f.selection, [&](const SelectedItem&, size_t) {
        f.batch.Cancel();
        return "cancelled.txt";
    }, f.Record());
    f.Page();
    Check(!f.batch.Busy() && !f.pending.op && f.callbacks == before, "reentrant cancellation from transform");
}

void DiscardPlans() {
    Fixture f;
    f.Ready();
    Check(!f.v2_queries && f.live_plans.size() == 1, "plain preview only queries V1");
    for (int i = 0; i < 8; ++i) {
        f.Preview();
        f.Page();
        f.Plan(60000, "preview-" + std::to_string(i));
    }
    Check(f.result.status == PULSE_OK && f.result.plan.plan_id == "preview-7" && f.v2_queries == 1 &&
          f.discarded.size() == 8 && f.live_plans == std::set<std::string>{"preview-7"},
        "repeated replacement keeps one plan under the four-slot limit with one V2 lookup");
    f.batch.Cancel();
    f.batch.Cancel();
    Check(f.live_plans.empty() && f.discarded.size() == 9 && f.discarded.back() == "preview-7",
        "cancelling twice releases the ready plan once");
    f.Preview();
    f.Page();
    ++f.selection.revision;
    f.Plan(60000, "late-plan");
    Check(f.live_plans.empty() && f.result.error == "stale_selection" && f.discarded.back() == "late-plan",
        "late successful preview after a selection change is discarded immediately");
    f.batch.PreviewUndo(f.app, 42, f.Record());
    ++f.navigation;
    f.Plan(60000, "late-undo");
    Check(f.live_plans.empty() && f.result.error == "stale_directory" && f.discarded.back() == "late-undo",
        "late successful undo preview after navigation is discarded immediately");
    f.Preview();
    f.Page();
    f.Plan(0, "expired-reply");
    Check(f.live_plans.empty() && f.discarded.back() == "expired-reply",
        "already expired preview reply still releases its slot");
    f.Preview();
    f.Page();
    f.Plan(1, "expired-preview");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits && f.live_plans.empty() &&
          f.discarded.back() == "expired-preview", "expiry before commit releases the plan");
    f.Ready();
    ++f.selection.revision;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits && f.live_plans.empty(),
        "selection invalidation before commit releases the plan");
    f.batch.PreviewUndo(f.app, 42, f.Record());
    f.Plan(60000, "undo-plan");
    ++f.navigation;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_STATE && !f.commits && f.live_plans.empty() &&
          f.discarded.back() == "undo-plan", "directory invalidation before undo releases the plan");
    f.Ready();
    f.rejects = PULSE_FILES_COMMIT_RENAME;
    Check(f.batch.Commit(Ignore) == PULSE_ERROR_PERMISSION && f.live_plans.empty() && !f.batch.Busy(),
        "immediate commit rejection releases the unsubmitted plan");
    f.rejects = 0;
    const auto releases = f.discarded.size();
    f.Ready();
    f.batch.Commit(f.Record());
    f.Task(false);
    f.Task(true, true);
    f.batch.Cancel();
    f.Ready();
    f.batch.Commit(f.Record());
    f.batch.Cancel();
    Check(f.live_plans.empty() && f.discarded.size() == releases,
        "accepted commit owns its plan through completion or request cancellation");
    {
        RenameBatch temporary;
        temporary.Preview(f.app, f.selection, f.names, f.Record());
        f.Page();
        f.Plan(60000, "abandoned");
    }
    Check(f.live_plans.empty() && f.discarded.back() == "abandoned", "destruction releases unsubmitted preview");
    Fixture older(false);
    older.Ready();
    older.batch.Cancel();
    older.Ready();
    Check(older.v2_queries == 1 && older.discarded.empty() && older.result.status == PULSE_OK,
        "V1 cancellation falls back to host expiry and subsequent previews remain usable");
}
}  // namespace

int main() {
    try {
        HappyPath();
        Limits();
        StaleAndFailures();
        Cancellation();
        DiscardPlans();
        return failures ? 1 : 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        return 1;
    }
}
