// Test-only DLL for tools/extensions/test_native_rename_batch.py.
#include <pulse/rename.hpp>
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace pulse::sdk;

std::wstring Environment(const wchar_t* key) {
    std::wstring value(32768, L'\0');
    const auto count = GetEnvironmentVariableW(key, value.data(), static_cast<DWORD>(value.size()));
    if (!count || count >= value.size()) return {};
    value.resize(count);
    return value;
}

bool IsPrivateDesktop() {
    const auto expected = Environment(L"PULSE_TEST_RENAME_DESKTOP");
    wchar_t name[128]{};
    DWORD required = 0;
    return expected.starts_with(L"PulseRename_") &&
           GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name, sizeof(name), &required) &&
           expected == name;
}

bool Ordinary(const fs::path& path, bool directory) {
    const auto attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
           ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

bool Contains(const fs::path& path, std::string_view expected) {
    if (!Ordinary(path, false) || fs::file_size(path) != expected.size()) return false;
    std::ifstream input(path, std::ios::binary);
    std::string bytes(expected.size(), '\0');
    return input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) && bytes == expected;
}

struct Fixture {
    DWORD thread = GetCurrentThreadId();
    fs::path profile, folder;
    std::wstring mode;
    std::string directory;

    bool Initialize() {
        mode = Environment(L"PULSE_TEST_RENAME_MODE");
        if ((mode != L"cancel" && mode != L"confirm" && mode != L"retry" && mode != L"undo" &&
             mode != L"stale" && mode != L"discard") ||
            !IsPrivateDesktop() || Environment(L"PULSE_TEST_HIDDEN_SHOT") != L"1") return false;
        const fs::path data(Environment(L"PULSE_TEST_DATA_DIR"));
        const auto root = data.parent_path();
        if (!data.is_absolute() || root.filename() != mode || data.filename() != L"profile") return false;
        int count = 0;
        std::unique_ptr<LPWSTR, decltype(&LocalFree)> command(CommandLineToArgvW(GetCommandLineW(), &count), LocalFree);
        const auto args = command.get();
        if (!args || count != 9 || _wcsicmp(fs::path(args[0]).filename().c_str(), L"pulse.exe") ||
            wcscmp(args[1], L"--test-instance") || wcscmp(args[2], L"--extension-manifest") ||
            args[3] != root / L"manifest.json" || wcscmp(args[4], L"--extension-native") ||
            wcscmp(args[6], L"--shot") || args[7] != root / L"frame.png" || args[8] != root / L"fixture") return false;
        if (!Ordinary(root, true) || !Ordinary(data, true) ||
            !Ordinary(data / Environment(L"PULSE_TEST_RENAME_DESKTOP"), false)) return false;
        folder = args[8];
        if (!CheckFiles(false)) return false;
        const auto utf8 = folder.u8string();
        directory.assign(utf8.begin(), utf8.end());
        profile = data;
        return true;
    }

    bool CheckFiles(bool renamed) const {
        if (!Ordinary(folder, true) || std::distance(fs::directory_iterator(folder), fs::directory_iterator{}) != 3)
            return false;
        return Contains(folder / (renamed ? L"done-alpha.txt" : L"alpha.txt"), "alpha\n") &&
               Contains(folder / (renamed ? L"已改名.txt" : L"中文.txt"), "second\n") &&
               Contains(folder / L"keep.bin", "untouched\n");
    }

    bool Substitute() const {
        const auto root = folder.parent_path();
        const auto target = folder / L"done-alpha.txt";
        const auto replacement = root / L"replacement.txt";
        // Both moves refuse existing destinations. Retain the original file
        // so its identity cannot be reused for the same-size replacement.
        return mode == L"stale" && Contains(replacement, "other\n") &&
               MoveFileW(target.c_str(), (root / L"retained.txt").c_str()) &&
               MoveFileW(replacement.c_str(), target.c_str());
    }
};

bool OwnWindow(HWND window, DWORD thread, std::wstring_view expected) {
    DWORD pid = 0;
    wchar_t name[128]{};
    return window && GetWindowThreadProcessId(window, &pid) == thread && pid == GetCurrentProcessId() &&
           GetClassNameW(window, name, ARRAYSIZE(name)) && name == expected;
}

bool ReviewWindow(HWND window, DWORD thread) {
    if (!OwnWindow(window, thread, L"PulseBatchRenameWindow") || !IsWindowVisible(window)) return false;
    const HWND owner = GetWindow(window, GW_OWNER);
    if (!OwnWindow(owner, thread, L"PulseMainWindow") || IsWindowEnabled(owner)) return false;
    wchar_t text[128]{};
    DWORD_PTR length = 0;
    if (!SendMessageTimeoutW(window, WM_GETTEXT, ARRAYSIZE(text), reinterpret_cast<LPARAM>(text),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &length) || !length) return false;
    const std::wstring_view title(text);
    return title == L"批量重命名" || title == L"Batch rename" || title == L"批次重新命名";
}

class RenameProbe final : public App {
public:
    using App::App;
    PulseStatus OnStart() override {
        if (!fixture_.Initialize() || !Actions() || !Files()) return PULSE_ERROR_STATE;
        log_ = "pid=" + std::to_string(GetCurrentProcessId()) + "\n";
        watcher_ = std::jthread([this](std::stop_token stop) {
            try { Watch(stop); } catch (...) { failed_ = true; }
        });
        return PULSE_OK;
    }
    void OnStop() override {
        if (watcher_.joinable()) {
            watcher_.request_stop();
            watcher_.join();
        }
        rename_.Cancel();
        if (fixture_.profile.empty()) return;
        std::ofstream report(fixture_.profile / L"rename.txt", std::ios::binary);
        report << log_ << "dialogs=" << dialogs_ << "\n" << (done_ && !failed_ ? "complete\n" : "incomplete\n");
    }

private:
    enum class Phase { Initial, Idle, Cancel, Confirm, VerifyRename, WaitRefresh, WaitUndoRetry, UndoCancel, UndoConfirm };
    Fixture fixture_;
    RenameBatch rename_;
    std::string log_;
    std::atomic<Phase> phase_{Phase::Initial};
    std::atomic<bool> failed_{false};
    bool done_ = false;
    uint64_t task_ = 0, initial_revision_ = 0;
    uint64_t stable_revision_ = 0, stable_view_ = 0, stable_since_ = 0;
    unsigned dialogs_ = 0;
    std::set<std::string> preview_ids_;
    std::jthread watcher_;

    bool Check(bool ok, const char* label) {
        log_ += std::string(ok ? "[PASS] " : "[FAIL] ") + label + "\n";
        if (!ok) failed_ = true;
        return ok;
    }
    bool Accepted(PulseStatus status, const char* label) {
        if (status != PULSE_OK) log_ += "status=" + std::to_string(status) + "\n";
        return Check(status == PULSE_OK, label);
    }

    // Poll only this test instance. Read the disk on the observer thread.
    // Wait for both a refreshed host snapshot and the two expected names.
    void Watch(std::stop_token stop) {
        if (!IsPrivateDesktop()) { failed_ = true; return; }
        while (!stop.stop_requested() && !failed_) {
            const auto phase = phase_.load();
            if (phase == Phase::Initial || phase == Phase::WaitRefresh || phase == Phase::WaitUndoRetry) {
                (void)Post([this, phase] { if (phase_ == phase) Ready(phase); });
            } else if (phase == Phase::VerifyRename) {
                const bool valid = fixture_.CheckFiles(true) && (fixture_.mode != L"stale" || fixture_.Substitute());
                phase_ = Phase::Idle;
                (void)Post([this, valid] {
                    if (!Check(valid, "renamed bytes and unselected file verified before undo") ||
                        !Accepted(Actions()->NavRefresh(), "refresh after original task")) return;
                    phase_ = Phase::WaitRefresh;
                });
            } else if (phase != Phase::Idle) {
                struct Match { DWORD thread; HWND found; } match{fixture_.thread, nullptr};
                EnumThreadWindows(match.thread, [](HWND window, LPARAM context) -> BOOL {
                    auto& dialog = *reinterpret_cast<Match*>(context);
                    if (!ReviewWindow(window, dialog.thread)) return TRUE;
                    dialog.found = window;
                    return FALSE;
                }, reinterpret_cast<LPARAM>(&match));
                if (match.found) {
                    const bool undo = phase == Phase::UndoCancel || phase == Phase::UndoConfirm;
                    const bool approve = phase == Phase::Confirm || phase == Phase::UndoConfirm;
                    if (!fixture_.CheckFiles(undo) || !ReviewWindow(match.found, match.thread)) {
                        failed_ = true;
                        return;
                    }
                    phase_ = Phase::Idle;
                    ++dialogs_;
                    if (!PostMessageW(match.found, WM_KEYDOWN, approve ? VK_RETURN : VK_ESCAPE, 0)) failed_ = true;
                }
            }
            Sleep(50);
        }
    }

    void Ready(Phase phase) {
        const bool undo = phase != Phase::Initial;
        const auto folder = CurrentFolder();
        const auto reset = [this] { stable_view_ = stable_since_ = 0; };
        if (!folder || folder->loading || folder->directory != fixture_.directory) {
            reset();
            return;
        }
        // A fresh read always allocates an opaque token. Re-read the held
        // snapshot so that the host can invalidate it on a view change.
        ActionViewPage page;
        if (Actions()->ViewRead(page, stable_view_) != PULSE_OK || page.total != 3 || page.items.size() != 3 ||
            (undo && page.revision == initial_revision_)) {
            reset();
            return;
        }
        std::set<std::string> expected{undo ? "done-alpha.txt" : "alpha.txt", undo ? "已改名.txt" : "中文.txt", "keep.bin"};
        for (const auto& item : page.items)
            if (item.Directory() || item.Reparse() || !expected.erase(item.name)) {
                reset();
                return;
            }
        // The first snapshot may be replaced by the final enumerator result.
        // Begin the scenario only after the tested folder has settled. Never
        // retry a failed rename, selection or undo operation.
        const auto now = GetTickCount64();
        if (!stable_since_ || stable_revision_ != folder->selection_revision || stable_view_ != page.revision) {
            stable_view_ = page.revision;
            stable_since_ = now;
            stable_revision_ = folder->selection_revision;
            return;
        }
        if (now - stable_since_ < 350) return;
        reset();
        phase_ = Phase::Idle;
        if (undo) {
            Check(true, "refreshed host view includes both renamed files");
            PreviewUndo(phase == Phase::WaitUndoRetry);
            return;
        }
        initial_revision_ = page.revision;
        Accepted(SelectMatching([](const ActionViewItem& item) {
            return !item.Directory() && !item.Reparse() && (item.name == "alpha.txt" || item.name == "中文.txt");
        }, PULSE_ACTION_SELECT_REPLACE, [this](PulseStatus status, uint32_t matched) {
            if (Check(status == PULSE_OK && matched == 2, "select only the two requested files")) Preview(false);
        }), "start selection by predicate");
    }

    void Preview(bool retry) {
        const auto selection = CurrentSelection();
        // Context exposes a display directory while selection preserves the
        // extended-length Win32 path. Require the exact fixture in either form.
        const bool here = selection && (selection->directory == fixture_.directory ||
                                        selection->directory == "\\\\?\\" + fixture_.directory);
        std::set<std::string> expected{"alpha.txt", "中文.txt"};
        if (here) {
            for (const auto& item : selection->items)
                if (!item.directory && item.path == selection->directory + "\\" + item.name) expected.erase(item.name);
        }
        if (!Check(here && selection->Count() == 2 && expected.empty(), "read selected files from the fixture")) {
            if (selection) log_ += "directory=" + selection->directory + " count=" + std::to_string(selection->Count()) + "\n";
            return;
        }
        const bool approve = retry || (fixture_.mode != L"cancel" && fixture_.mode != L"retry");
        Accepted(rename_.Preview(*this, *selection, [](const SelectedItem& item, size_t) -> std::string {
            if (item.name == "alpha.txt") return "done-alpha.txt";
            if (item.name == "中文.txt") return "已改名.txt";
            return {};
        }, [this, approve](const FilesReplyData& reply) {
            Review(reply, false, approve);
        }), "request rename preview");
    }

    void PreviewUndo(bool retry) {
        Accepted(rename_.PreviewUndo(*this, task_, [this, retry](const FilesReplyData& reply) {
            if (fixture_.mode == L"stale") {
                log_ += "undo error=" + reply.error + "\n";
                done_ = Check(reply.status != PULSE_OK && reply.error == "stale_reference" && reply.plan.plan_id.empty(),
                              "replaced destination rejected without an undo plan");
                return;
            }
            Review(reply, true, retry);
        }), "request undo preview from task ID");
    }

    void Review(const FilesReplyData& reply, bool undo, bool approve) {
        if (reply.status != PULSE_OK) log_ += "preview error=" + reply.error + "\n";
        std::map<std::string, std::string> expected{{"alpha.txt", "done-alpha.txt"}, {"中文.txt", "已改名.txt"}};
        bool correct = reply.status == PULSE_OK && !reply.plan.plan_id.empty() && reply.plan.rows.size() == 2;
        for (const auto& row : reply.plan.rows) {
            const auto it = expected.find(undo ? row.new_leaf_name : row.original_name);
            if (it == expected.end() || it->second != (undo ? row.original_name : row.new_leaf_name) ||
                row.action != PULSE_RENAME_READY) { correct = false; break; }
            expected.erase(it);
        }
        if (!Check(correct && expected.empty(), undo ? "undo preview reverses both mappings" : "preview matches both mappings"))
            return;
        if (fixture_.mode == L"discard") {
            if (!Check(preview_ids_.insert(reply.plan.plan_id).second, "received a distinct preview plan")) return;
            // Exceed the host's four live-plan slots in a single attachment.
            // Only the seventh plan should reach the native review.
            if (preview_ids_.size() <= 6) {
                rename_.Cancel();
                if (!Check(!rename_.Busy(), "discarded uncommitted preview")) return;
                Accepted(Post([this] { Preview(false); }), "request next preview after discard");
                return;
            }
        }
        phase_ = undo ? (approve ? Phase::UndoConfirm : Phase::UndoCancel) : (approve ? Phase::Confirm : Phase::Cancel);
        Accepted(rename_.Commit([this, undo, approve](const FilesReplyData& result) {
            log_ += "task=" + std::to_string(result.task.task_id) + " error=" + result.error + "\n";
            if (!approve) {
                if (!Check(result.status != PULSE_OK && result.error == "cancelled" && !result.task.task_id,
                           "host refusal yields no task")) return;
                // A directory notification may replace the snapshot during the modal review.
                // Wait for its view and selection before requesting a new independent plan.
                if (undo) phase_ = Phase::WaitUndoRetry;
                else if (fixture_.mode == L"retry") Preview(true);
                else done_ = true;
                return;
            }
            if (!Check(result.status == PULSE_OK && result.task.task_id && result.task.terminal && result.task.completed &&
                       result.task.items.size() == 2 && (!undo || result.task.task_id != task_),
                       "host operation completed both rows")) return;
            if (!undo && (fixture_.mode == L"undo" || fixture_.mode == L"stale")) {
                task_ = result.task.task_id;
                phase_ = Phase::VerifyRename;
            } else {
                done_ = true;
            }
        }), "open native review");
    }
};
} // namespace

PULSE_APP(RenameProbe)
