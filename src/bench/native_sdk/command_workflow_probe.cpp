// Test-only DLL for tools/extensions/test_native_command_workflow.py.
#include <pulse/app.hpp>
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace pulse::sdk;

std::wstring Environment(const wchar_t* name) {
    std::wstring value(32768, L'\0');
    const DWORD count = GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size()));
    if (!count || count >= value.size()) return {};
    value.resize(count);
    return value;
}

// A test DLL loaded elsewhere must never send input to a normal Pulse window.
bool TestInstance(const fs::path& profile) {
    const auto desktop = Environment(L"PULSE_TEST_COMMAND_DESKTOP");
    wchar_t name[128]{};
    DWORD bytes = 0;
    if (!desktop.starts_with(L"PulseCommand_") ||
        !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name, sizeof(name), &bytes) ||
        desktop != name || Environment(L"PULSE_TEST_HIDDEN_SHOT") != L"1" ||
        !profile.is_absolute() || profile.filename() != L"profile") return false;
    int count = 0;
    std::unique_ptr<LPWSTR, decltype(&LocalFree)> command(CommandLineToArgvW(GetCommandLineW(), &count), LocalFree);
    const auto args = command.get();
    const auto root = profile.parent_path();
    return args && count == 9 && !_wcsicmp(fs::path(args[0]).filename().c_str(), L"pulse.exe") &&
           !wcscmp(args[1], L"--test-instance") && !wcscmp(args[2], L"--extension-manifest") &&
           args[3] == root / L"manifest.json" && !wcscmp(args[4], L"--extension-native") &&
           !wcscmp(args[6], L"--shot") && args[7] == root / L"frame.png" && args[8] == root / L"fixture";
}

bool TestWindow(HWND window) {
    DWORD pid = 0;
    wchar_t name[64]{};
    return window && GetWindowThreadProcessId(window, &pid) == GetCurrentThreadId() &&
           pid == GetCurrentProcessId() && GetClassNameW(window, name, ARRAYSIZE(name)) &&
           std::wstring_view(name) == L"PulseMainWindow" && !IsWindowVisible(window) && IsWindowEnabled(window);
}

BOOL CALLBACK FindMainWindow(HWND window, LPARAM data) {
    if (!TestWindow(window)) return TRUE;
    *reinterpret_cast<HWND*>(data) = window;
    return FALSE;
}

class CommandProbe final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        const fs::path profile(Environment(L"PULSE_TEST_DATA_DIR"));
        if (!TestInstance(profile)) return PULSE_ERROR_STATE;
        output_ = profile / L"command-workflow.txt";
        const auto utf8 = (profile.parent_path() / L"fixture").u8string();
        directory_.assign(utf8.begin(), utf8.end());
        if (!Check(Actions() != nullptr, "query actions")) return PULSE_ERROR_UNAVAILABLE;
        const auto invalid = Command("invalid", "Invalid shortcut").Shortcut("F25").Run([](const Selection&) {});
        if (!Check(invalid == PULSE_ERROR_ARGUMENT && !FindCommand("invalid"), "reject F25 without registering"))
            return PULSE_ERROR_INITIALIZATION;
        const auto registration = Command("inspect", "Inspect text file").Files(1, 1).Extensions({".txt"})
            .Shortcut("F23").Run([this](const Selection& selection) {
                ++calls_;
                last_ = selection;
            });
        if (!Check(registration == PULSE_OK && FindCommand("inspect"), "register F23 command"))
            return PULSE_ERROR_INITIALIZATION;
        const auto watch = OnSelectionChange([this](const FolderContext& folder) {
            if ((folder.changes & PULSE_CONTEXT_SELECTION) && folder.directory == directory_ &&
                folder.selection_count == 1 && folder.selection_name == "中文.TXT")
                event_revision_ = folder.selection_revision;
        });
        if (!Check(watch == PULSE_OK, "subscribe to selection changes")) return watch;
        const auto folder = OnFolderChange([this](const FolderContext& context) {
            if (!started_ && !context.loading) Post([this] { StartWhenReady(); });
        });
        if (folder != PULSE_OK) return folder;
        return Post([this] { StartWhenReady(); });
    }

    void OnStop() override {
        if (output_.empty()) return;
        if (done_) done_ = Check(event_revision_ && event_revision_ == last_.revision,
                                 "selection event matches the final command snapshot");
        std::ofstream report(output_, std::ios::binary);
        report << "pid=" << GetCurrentProcessId() << '\n' << log_ << "calls=" << calls_ << '\n'
               << (done_ ? "complete\n" : "incomplete\n");
    }

private:
    fs::path output_;
    std::string directory_, log_;
    HWND window_ = nullptr;
    bool started_ = false, done_ = false;
    uint64_t event_revision_ = 0;
    unsigned calls_ = 0;
    Selection last_;

    bool Check(bool ok, const char* label) {
        log_ += std::string(ok ? "[PASS] " : "[FAIL] ") + label + "\n";
        return ok;
    }

    bool FixtureDirectory(std::string_view actual) const {
        // Context summaries use display paths. View and command snapshots keep
        // the extended prefix supplied by this local-drive host.
        if (actual.starts_with("\\\\?\\")) actual.remove_prefix(4);
        return actual == directory_;
    }

    bool Select(std::initializer_list<std::string_view> names) {
        ActionViewPage page;
        const auto read = Actions()->ViewRead(page);
        log_ += "view=" + std::to_string(read) + " total=" + std::to_string(page.total) +
                " count=" + std::to_string(page.items.size()) + " dir=" + page.directory + " expected=" + directory_ + "\n";
        if (!Check(read == PULSE_OK && FixtureDirectory(page.directory) &&
                   page.total == 4 && page.items.size() == 4, "read fixture rows")) return false;
        std::vector<uint32_t> rows;
        for (const auto name : names) {
            const auto row = std::find_if(page.items.begin(), page.items.end(),
                                          [name](const auto& item) { return item.name == name; });
            if (!Check(row != page.items.end(), "locate requested file or folder")) return false;
            rows.push_back(static_cast<uint32_t>(row - page.items.begin()));
        }
        const auto status = Actions()->SelectionApply(page.revision, rows);
        const auto selected = CurrentSelection();
        if (!Check(status == PULSE_OK && selected && FixtureDirectory(selected->directory) &&
                   selected->Count() == names.size(), "apply selection and read back count")) return false;
        for (const auto& item : selected->items) {
            if (!Check(std::find(names.begin(), names.end(), item.name) != names.end() &&
                       item.directory == (item.name == "folder.txt"), "verify selection name and type")) return false;
        }
        return true;
    }

    // Send synchronously on the owning thread. Returning from the window procedure
    // is the dispatch barrier for both positive and negative assertions.
    bool Press(UINT key, bool expected, const char* label) {
        const auto before = calls_;
        const auto selected = CurrentSelection();
        if (!selected || !TestWindow(window_)) return Check(false, "hidden test window and selection");
        const auto bits = 1u | (MapVirtualKeyW(key, MAPVK_VK_TO_VSC) << 16);
        SendMessageW(window_, WM_KEYDOWN, key, bits);
        if (!TestWindow(window_)) return Check(false, "window remains private after key down");
        SendMessageW(window_, WM_KEYUP, key, bits | 0xc0000000u);
        log_ += "vk=" + std::to_string(key) + " calls=" + std::to_string(calls_) +
                " revision=" + std::to_string(selected->revision) + "\n";
        if (!expected) return Check(calls_ == before, label);
        return Check(calls_ == before + 1 && last_.revision == selected->revision &&
                     FixtureDirectory(last_.directory) && last_.directory == selected->directory &&
                     last_.Count() == 1 && last_.Files() == 1 &&
                     selected->Count() == 1 && last_.First().name == selected->First().name &&
                     last_.First().path == selected->First().path, label);
    }

    void StartWhenReady() {
        if (started_) return;
        const auto folder = CurrentFolder();
        if (!folder || folder->loading || folder->directory != directory_) return;
        started_ = true;
        EnumThreadWindows(GetCurrentThreadId(), FindMainWindow, reinterpret_cast<LPARAM>(&window_));
        auto* command = FindCommand("inspect");
        if (!Check(command && TestWindow(window_), "locate hidden main window on the test UI thread")) return;
        if (!Select({"alpha.txt"}) ||
            !Press(VK_F24, false, "unbound key ignored") ||
            !Press(VK_F23, true, "invoke on a text file") ||
            !Check(command->SetEnabled(false) == PULSE_OK, "disable live command") ||
            !Press(VK_F23, false, "disabled command ignored with unchanged selection") ||
            !Check(command->SetEnabled(true) == PULSE_OK, "enable live command") ||
            !Press(VK_F23, true, "invoke again without re-registering") ||
            !Select({"skip.bin"}) || !Press(VK_F23, false, "wrong extension ignored") ||
            !Select({"folder.txt"}) || !Press(VK_F23, false, "folder ignored") ||
            !Select({"alpha.txt", "中文.TXT"}) || !Press(VK_F23, false, "multiple selection ignored") ||
            !Select({}) || !Press(VK_F23, false, "empty selection ignored")) return;
        const auto previous = last_.revision;
        if (!Select({"中文.TXT"}) || !Press(VK_F23, true, "invoke on a different Unicode text file") ||
            !Check(last_.revision != previous, "command receives the new selection revision")) return;
        done_ = true;
    }
};
}  // namespace

PULSE_APP(CommandProbe)
