// Test-only plugin. Operates on the isolated file and directory made by
// tools/extensions/test_native_operation_queue.py, cancelling before review.
#include <pulse/app.hpp>
#include <pulse/operation_queue.hpp>
#include <windows.h>
#include <filesystem>
#include <fstream>

namespace {
using namespace pulse::sdk;
namespace fs = std::filesystem;

std::wstring Environment(const wchar_t* name) {
    std::wstring result(32768, L'\0');
    const DWORD n = GetEnvironmentVariableW(name, result.data(), static_cast<DWORD>(result.size()));
    if (!n || n >= result.size()) return {};
    result.resize(n);
    return result;
}
std::string Path(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

class QueueProbe final : public App {
public:
    using App::App;
    PulseStatus OnStart() override {
        root_ = Environment(L"PULSE_TEST_DATA_DIR");
        const auto mode = Environment(L"PULSE_TEST_QUEUE_MODE");
        if (!root_.is_absolute() || (mode != L"observe" && mode != L"denied") ||
            Environment(L"PULSE_TEST_HIDDEN_SHOT") != L"1") return PULSE_ERROR_STATE;
        queue_ = OperationQueue();
        if (!queue_ || !FileOps() || !Directories()) return PULSE_ERROR_UNAVAILABLE;
        const auto status = queue_->Subscribe([this](const PulseFileOperationQueueEvent& e) { Observe(e); }, events_);
        if (mode == L"denied") {
            std::vector<PulseFileOperationQueueEntry> entries;
            done_ = Check(status == PULSE_ERROR_PERMISSION && queue_->List(entries) == PULSE_ERROR_PERMISSION,
                          "operations.own is required for both observation paths");
            return PULSE_OK;
        }
        if (!Check(status == PULSE_OK && !initial_, "subscribe without inline callbacks")) return PULSE_ERROR_STATE;
        // Context callbacks borrow their snapshot. Query it only after returning.
        return OnFolderChange([this](const FolderContext&) { Post([this] { StartWhenReady(); }); });
    }
    void OnStop() override {
        events_.Reset();
        open_.Cancel();
        destination_.Reset();
        if (root_.is_absolute()) {
            std::ofstream output(root_ / L"queue-report.txt", std::ios::binary);
            output << notes_ << (done_ ? "complete\n" : "incomplete\n");
        }
    }

private:
    fs::path root_;
    OperationQueueClient* queue_ = nullptr;
    OperationQueueClient::Subscription events_;
    DirectoriesClient::Request open_;
    DirectoriesClient::Handle destination_;
    std::string notes_;
    bool started_ = false, released_ = false, done_ = false, initial_ = false;
    uint64_t revision_ = 0;
    PulseFileOperationRequestId id_ = 0;

    bool Check(bool ok, const char* text) {
        notes_ += std::string(ok ? "[PASS] " : "[FAIL] ") + text + "\n";
        return ok;
    }
    void StartWhenReady() {
        if (!initial_ || started_) return;
        const auto context = CurrentFolder();
        if (!context || context->loading || context->directory.empty()) return;
        started_ = true;
        if (!Check(context->directory == Path(root_ / L"source"), "isolated source directory")) return;
        const auto scan = SelectMatching([](const ActionViewItem& item) {
            return item.name == "queue-test-001.txt" && !item.Directory() && !item.Reparse();
        }, PULSE_ACTION_SELECT_REPLACE, [this](PulseStatus status, uint32_t count) {
            if (!Check(status == PULSE_OK && count == 1, "select only the temporary source")) return;
            const auto accepted = Directories()->Open(Path(root_ / L"target"), open_, [this](const DirectoryReplyData& reply) {
                if (!Check(reply.status == PULSE_OK && reply.directory_id, "open isolated destination")) return;
                destination_ = Directories()->Adopt(reply.directory_id);
                Submit();
            });
            Check(accepted == PULSE_OK, "schedule opening destination");
        });
        Check(scan == PULSE_OK, "schedule source selection");
    }
    void Submit() {
        if (!Check(FileOps()->SubmitToDirectory(PULSE_FILEOPS_COPY_SELECTION_TO_DIRECTORY, destination_.Id(), id_) ==
                   PULSE_OK && id_, "submit a controlled copy")) return;
        PulseFileOperation status{};
        std::vector<PulseFileOperationQueueEntry> entries;
        const bool before = queue_->List(entries) == PULSE_OK && entries.size() == 1 &&
            entries[0].operation == PULSE_FILEOPS_COPY_SELECTION_TO_DIRECTORY && entries[0].status.request_id == id_ &&
            queue_->Peek(id_, status) == PULSE_OK && !status.terminal && queue_->Release(id_) == PULSE_ERROR_STATE;
        const auto cancelled = queue_->Cancel(id_);
        if (cancelled != PULSE_OK) (void)FileOps()->Cancel(id_);
        Check(before, "current request can be read but cannot be released during preparation");
        Check(cancelled == PULSE_OK, "cancel before any transfer");
    }
    void Observe(const PulseFileOperationQueueEvent& e) {
        if (initial_ && !Check(e.revision > revision_, "event revision advanced")) return;
        revision_ = e.revision;
        if (e.changes == PULSE_FILEOPS_QUEUE_INITIAL) {
            initial_ = Check(!e.count, "initial empty queue");
            Post([this] { StartWhenReady(); });
        } else if (released_) {
            done_ = Check(!e.count && (e.changes & PULSE_FILEOPS_QUEUE_REMOVED), "release sent an empty queue");
            events_.Reset();
        } else if (e.count == 1 && e.entries && e.entries[0].status.request_id == id_ && e.entries[0].status.terminal) {
            PulseFileOperation first{}, second{};
            if (!Check(queue_->Peek(id_, first) == PULSE_OK && queue_->Peek(id_, second) == PULSE_OK &&
                       first.state == PULSE_FILEOPS_CANCELLED && second.state == first.state && !first.task_id,
                       "cancelled terminal state is repeatable without consuming")) return;
            released_ = Check(queue_->Release(id_) == PULSE_OK && queue_->Peek(id_, first) == PULSE_ERROR_STATE,
                              "release from the event invalidates the result");
        }
    }
};
} // namespace
PULSE_APP(QueueProbe)
