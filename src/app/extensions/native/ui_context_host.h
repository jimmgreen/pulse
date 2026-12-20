#pragma once
#include "ui_adapter.h"
#include "actions_view.h"
#include "../transfer_ui.h"
#include "../../app_runtime.h"
#include "../../../common/json_value.h"
#include "../../../../sdk/native/include/pulse/context.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <memory>
#include <map>
#include <optional>
#include <queue>
#include <string>
#include <tuple>

namespace pulse::extensions::native {
namespace model_context {
// Limit queued work as well as simultaneously running callbacks. Directory
// snapshots can be large. Cancelled tasks keep their slot until they exit.
struct DirectoryBudget {
    static constexpr unsigned kOwnerLimit = 4;
    static constexpr unsigned kProcessLimit = 16;
    inline static std::atomic<unsigned> global{0};
    std::atomic<unsigned> local{0};
    bool Acquire() noexcept {
        if (local.fetch_add(1) < kOwnerLimit) {
            if (global.fetch_add(1) < kProcessLimit) return true;
            --global;
        }
        --local;
        return false;
    }
    void Release() noexcept { --global; --local; }
};
struct DirectoryWork {
    std::shared_ptr<const std::vector<fs::DirEntry>> entries;
    ui::UiDataRequest request;
    ui::UiDataCompletion done;
    std::shared_ptr<std::atomic<bool>> cancelled;
    std::string revision;
    size_t offset = 0;
    std::shared_ptr<DirectoryBudget> slot;
    ~DirectoryWork() { if (slot) slot->Release(); }

    ui::UiDataPage Page() const {
        // Only read immutable, already-published memory here. Bound retained
        // indices by the tree renderer's row limit, even for huge directories.
        const auto& data = *entries;
        const bool descending = request.sort == "nameDesc";
        const auto before = [&](size_t a, size_t b) {
            const auto cmp = CompareStringOrdinal(data[a].name.c_str(), -1, data[b].name.c_str(), -1, TRUE);
            if (cmp == CSTR_EQUAL || !cmp) return a < b;
            return cmp == (descending ? CSTR_GREATER_THAN : CSTR_LESS_THAN);
        };
        const auto filter = json::Wide(request.filter);
        const size_t limit = (std::min)(size_t{4096}, offset + static_cast<size_t>(request.page_size));
        std::priority_queue<size_t, std::vector<size_t>, decltype(before)> ordered(before);
        size_t total = 0;
        for (size_t i = 0; i < data.size(); ++i) {
            if ((i & 127) == 0 && cancelled->load(std::memory_order_relaxed)) return {};
            if (!filter.empty() && FindStringOrdinal(FIND_FROMSTART, data[i].name.c_str(), -1,
                                                      filter.c_str(), -1, TRUE) < 0) continue;
            ++total;
            if (ordered.size() == limit) {
                if (!before(i, ordered.top())) continue;
                ordered.pop();
            }
            ordered.push(i);
        }
        ui::UiDataPage page;
        page.revision = revision;
        if (total > limit && limit < 4096) page.next_cursor = revision + "." + std::to_string(limit);
        if (total > 4096 && limit == 4096) {
            page.error = "row_limit_exceeded";
            page.status = "error";
        }
        while (ordered.size() > offset) {
            const auto i = ordered.top();
            ordered.pop();
            const auto& entry = data[i];
            UiDataRow row;
            row.id = "entry." + std::to_string(i);
            row.text = json::Utf8(entry.name);
            row.cells = {row.text, entry.is_dir ? std::string{} : std::to_string(entry.size)};
            page.rows.push_back(std::move(row));
        }
        std::reverse(page.rows.begin(), page.rows.end());
        return page;
    }
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* raw) noexcept {
        std::unique_ptr<DirectoryWork> work(static_cast<DirectoryWork*>(raw));
        try {
            auto page = work->Page();
            if (!work->cancelled->load()) work->done(std::move(page));
        } catch (...) {
            try {
                ui::UiDataPage page;
                page.status = "error";
                page.error = "directory_projection_failed";
                if (!work->cancelled->load()) work->done(std::move(page));
            } catch (...) {}
        }
    }
};
struct Context {
    HWND owner;
    CallerBinding caller;
    PulseContextV1 api;
    UiModelCapabilities permissions;
    uint64_t directory_revision = 0;
    uint64_t summary_epoch = 0, transfer_epoch = 0;
    std::tuple<uint64_t, uint64_t, uint64_t, int> last_transfer{};
    std::tuple<uint64_t, uint64_t> last_summary{};
    uint64_t TransferRevision() {
        if (!permissions.operations) return 0;
        auto* live = Live();
        if (!live) return 0;
        auto& state = *live;
        const auto id = CurrentTransferRequest(state, caller);
        const auto info = id ? GetTransferRequestSnapshot(state, caller, id) : TransferRequestSnapshot{};
        auto key = std::make_tuple(id, info.completed_items, info.total_items,
                                   static_cast<int>(info.state) * 1024 + static_cast<int>(info.percent));
        if (key != last_transfer) { last_transfer = key; ++transfer_epoch; }
        return transfer_epoch;
    }
    uint64_t SummaryRevision() {
        uint64_t revision = 0;
        if (permissions.context) {
            api.get(api.context, [](void* ptr, const PulseContextSnapshot* context) noexcept {
                if (context) *static_cast<uint64_t*>(ptr) = context->revision;
            }, &revision);
        }
        const auto key = std::make_tuple(revision, TransferRevision());
        if (key != last_summary) { last_summary = key; ++summary_epoch; }
        return summary_epoch;
    }
    uintptr_t tab_key = 0;
    std::weak_ptr<const std::vector<fs::DirEntry>> snapshot;
    uint64_t listing = 0;
    bool loading = false;
    bool pending = false;
    std::map<std::string, uint64_t> transfer_ids;
    std::shared_ptr<DirectoryBudget> budget = std::make_shared<DirectoryBudget>();

    AppState* Live() const noexcept {
        return IsWindow(owner) && ValidateCallerBinding(caller) ? GetAppState(owner) : nullptr;
    }
    uint64_t Observe() {
        auto* state = Live();
        const auto* tab = state ? ActiveTab(*state) : nullptr;
        const auto identity = reinterpret_cast<uintptr_t>(tab);
        if (!tab) {
            if (tab_key) { tab_key = 0; ++directory_revision; }
        } else if (identity != tab_key || tab->applied_generation != listing || tab->loading != loading ||
                   static_cast<bool>(tab->pending_generation) != pending ||
                   snapshot.owner_before(tab->snapshot) || tab->snapshot.owner_before(snapshot)) {
            tab_key = identity;
            snapshot = tab->snapshot;
            listing = tab->applied_generation;
            loading = tab->loading;
            pending = static_cast<bool>(tab->pending_generation);
            ++directory_revision;
        }
        return directory_revision;
    }
    std::optional<std::string> Read(const std::string& key) const {
        auto* state = Live();
        if (!state) return {};
        if (key == "context.transferStatus") {
            if (!permissions.operations) return {};
            return json::Utf8(TransferDisplayLabel(ReadTransferDisplayState(*state, caller)));
        }
        if (!permissions.context) return {};
        struct Result { const std::string& key; std::optional<std::string> value; } out{key, {}};
        const auto status = api.get(api.context, [](void* ptr, const PulseContextSnapshot* view) noexcept {
            try {
                auto& result = *static_cast<Result*>(ptr);
                if (!view || view->size < sizeof(*view)) return;
                const auto copy = [](PulseStringView v) { return v.length ? std::string(v.data, v.length) : std::string{}; };
                if (result.key == "context.directory") result.value = copy(view->directory);
                if (result.key == "context.selectionName") result.value = copy(view->selection_name);
                if (result.key == "context.selectionCount") result.value = std::to_string(view->selection_count);
                if (result.key == "context.viewMode") result.value = copy(view->view_mode);
            } catch (...) {}
        }, &out);
        return status == PULSE_OK ? std::move(out.value) : std::nullopt;
    }
    ui::UiDataCancel Request(const ui::UiDataRequest& request, ui::UiDataCompletion done) {
        auto fail = [&](std::string reason) -> ui::UiDataCancel {
            ui::UiDataPage page;
            page.status = "error";
            page.error = std::move(reason);
            done(std::move(page));
            return {};
        };
        auto* state = Live();
        if (!state) return fail("owner_unavailable");
        if (request.source == "context.transferTask" && permissions.operations) {
            const auto id = CurrentTransferRequest(*state, caller);
            auto& shown = transfer_ids[request.node_id];
            if (request.operation == "cancel" && (!id || shown != id || !CancelTransferRequest(*state, caller, id)))
                return fail("stale_transfer");
            shown = id;
            ui::UiDataPage page;
            if (!id) page.status = "idle";
            else {
                const auto info = GetTransferRequestSnapshot(*state, caller, id);
                UiDataRow row;
                row.id = "transfer." + std::to_string(id);
                row.text = json::Utf8(TransferDisplayLabel(info.state));
                row.cells = {row.text, std::to_string(info.completed_items), std::to_string(info.total_items)};
                page.rows.push_back(std::move(row));
                page.progress = (std::clamp)(static_cast<int>(info.percent), 0, 100);
                if (info.system_error) { page.status = "error"; page.error = std::to_string(info.system_error); }
            }
            done(std::move(page));
            return {};
        }
        if (!permissions.context || !permissions.directory || request.source != "context.directoryEntries")
            return fail("unsupported_source");
        // Clear rows and the cursor from the previous directory before
        // reporting a load error or publishing a replacement snapshot.
        const auto clear = [&] {
            ui::UiDataPage empty;
            empty.status = "idle";
            done(std::move(empty));
        };
        const auto* tab = ActiveTab(*state);
        if (ValidateActionDirectory(tab) != PULSE_OK || tab->pending_generation) {
            clear();
            return fail("directory_unavailable");
        }
        if (request.cursor.empty()) {
            clear();
            ui::UiDataPage loading_page;
            loading_page.status = "loading";
            done(std::move(loading_page));
        }
        const auto revision = std::to_string(Observe());
        size_t offset = 0;
        if (!request.cursor.empty()) {
            const std::string prefix = revision + ".";
            if (!request.cursor.starts_with(prefix)) {
                clear();
                return fail("stale_directory");
            }
            const char* end = request.cursor.data() + request.cursor.size();
            const auto parsed = std::from_chars(request.cursor.data() + prefix.size(), end, offset);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !offset || offset >= 4096)
                return fail("invalid_cursor");
        }
        if (!request.page_size) return fail("invalid_page_size");
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        ui::UiDataCancel stop = [cancel] { cancel->store(true); };
        auto work = std::unique_ptr<DirectoryWork>(
            new DirectoryWork{tab->snapshot, request, done, cancel, revision, offset, {}});
        if (!budget->Acquire()) return fail("directory_busy");
        work->slot = budget;
        auto* raw = work.release();
        if (!TrySubmitThreadpoolCallback(DirectoryWork::Run, raw, nullptr)) {
            delete raw;
            return fail("worker_unavailable");
        }
        return stop;
    }
};
} // namespace model_context

inline UiAdapter::ModelHost MakeUiContextHost(HWND window, const CallerBinding& caller, PulseContextV1 api,
                                               const Manifest& manifest) {
    const auto declares = [&](const char* name) {
        return std::find(manifest.resources.begin(), manifest.resources.end(), name) != manifest.resources.end();
    };
    UiModelCapabilities permissions{true, declares("context.read"), declares("files.readCurrentDirectory"),
                                     declares("operations.own")};
    auto model = std::make_shared<model_context::Context>(model_context::Context{window, caller, api, permissions});
    UiAdapter::ModelHost result;
    result.permissions = permissions;
    result.reset = [model] { model->transfer_ids.clear(); };
    result.binding = [model](const auto& key) { return model->Read(key); };
    result.provider = [model](const auto& request, auto done) { return model->Request(request, std::move(done)); };
    result.revision = [model] { return model->Observe(); };
    result.summary_revision = [model] { return model->SummaryRevision(); };
    result.transfer_revision = [model] { return model->TransferRevision(); };
    return result;
}
} // namespace pulse::extensions::native
