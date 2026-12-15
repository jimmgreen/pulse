// Test-only DLL, launched by tools/extensions/test_native_file_writer.py.
#include <pulse/file_writer.hpp>
#include <shellapi.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace pulse::sdk;

std::wstring Environment(const wchar_t* key) {
    std::wstring value(32768, L'\0');
    const auto size = GetEnvironmentVariableW(key, value.data(), static_cast<DWORD>(value.size()));
    if (!size || size >= value.size()) return {};
    value.resize(size);
    return value;
}

bool PrivateDesktop() {
    wchar_t desktop[128]{};
    DWORD required = 0;
    const auto expected = Environment(L"PULSE_TEST_WRITER_DESKTOP");
    return expected.starts_with(L"PulseWriter_") &&
           GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), &required) &&
           expected == desktop;
}

bool Directory(const fs::path& path) {
    const auto attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}

struct Fixture {
    fs::path profile, destination;
    DWORD thread = GetCurrentThreadId();
    bool approve = false;

    bool Initialize() {
        const auto mode = Environment(L"PULSE_TEST_WRITER_MODE");
        if ((mode != L"confirm" && mode != L"cancel") || !PrivateDesktop() ||
            Environment(L"PULSE_TEST_HIDDEN_SHOT") != L"1") return false;
        approve = mode == L"confirm";
        const fs::path data(Environment(L"PULSE_TEST_DATA_DIR"));
        const auto root = data.parent_path();
        if (!data.is_absolute() || root.filename() != mode || data.filename() != L"profile") return false;
        int argc = 0;
        std::unique_ptr<LPWSTR, decltype(&LocalFree)> command(CommandLineToArgvW(GetCommandLineW(), &argc), LocalFree);
        const auto args = command.get();
        if (!args || argc != 9 || _wcsicmp(fs::path(args[0]).filename().c_str(), L"pulse.exe") ||
            wcscmp(args[1], L"--test-instance") || wcscmp(args[2], L"--extension-manifest") ||
            args[3] != root / L"manifest.json" || wcscmp(args[4], L"--extension-native") ||
            wcscmp(args[6], L"--shot") || args[7] != root / L"frame.png" || args[8] != root / L"fixture") return false;
        if (!Directory(root) || !Directory(data) || !Directory(args[8]) || !fs::is_empty(args[8]) ||
            !fs::is_regular_file(data / Environment(L"PULSE_TEST_WRITER_DESKTOP"))) return false;
        destination = args[8];
        profile = data;
        return true;
    }

    bool Staged() const {
        const auto prefix = L".pulse-stage-" + std::to_wstring(GetCurrentProcessId()) + L"-";
        fs::path stage;
        for (const auto& item : fs::directory_iterator(destination)) {
            if (!stage.empty() || !item.path().filename().native().starts_with(prefix) || !Directory(item.path()))
                return false;
            stage = item.path();
        }
        return !stage.empty() && Directory(stage / L"report") && Directory(stage / L"report/empty") &&
               Directory(stage / L"report/nested") && fs::is_regular_file(stage / L"report/nested/data.bin") &&
               fs::is_regular_file(stage / L"report/摘要.txt") && fs::is_regular_file(stage / L"readme.txt");
    }
};

bool OwnWindow(HWND window, DWORD thread, std::wstring_view expected) {
    DWORD pid = 0;
    wchar_t name[128]{};
    return window && GetWindowThreadProcessId(window, &pid) == thread && pid == GetCurrentProcessId() &&
           GetClassNameW(window, name, ARRAYSIZE(name)) && name == expected;
}

bool PublishDialog(HWND window, DWORD thread) {
    if (!OwnWindow(window, thread, L"PulseConfirmWindow") || !IsWindowVisible(window)) return false;
    const HWND owner = GetWindow(window, GW_OWNER);
    if (!OwnWindow(owner, thread, L"PulseMainWindow") || IsWindowEnabled(owner)) return false;
    wchar_t text[128]{};
    DWORD_PTR length = 0;
    if (!SendMessageTimeoutW(window, WM_GETTEXT, ARRAYSIZE(text), reinterpret_cast<LPARAM>(text),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &length) || !length) return false;
    const std::wstring_view title(text);
    return title == L"确认增强包生成的文件" || title == L"Publish extension files" || title == L"確認增強包產生的檔案";
}

// The worker watches only this private instance's UI thread. No global input,
// foreground activation or saved trust choice is needed.
bool Respond(const Fixture& fixture, std::stop_token stop) {
    if (!PrivateDesktop()) return false;
    struct Dialog { DWORD thread; HWND window; } dialog{fixture.thread, nullptr};
    while (!stop.stop_requested()) {
        EnumThreadWindows(fixture.thread, [](HWND window, LPARAM context) -> BOOL {
            auto& match = *reinterpret_cast<Dialog*>(context);
            if (!PublishDialog(window, match.thread)) return TRUE;
            match.window = window;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&dialog));
        if (dialog.window) {
            if (!fixture.Staged() || !PublishDialog(dialog.window, fixture.thread)) return false;
            return PostMessageW(dialog.window, fixture.approve ? WM_KEYDOWN : WM_CLOSE,
                                fixture.approve ? VK_RETURN : 0, 0) != FALSE;
        }
        Sleep(20);
    }
    return false;
}

PulseTaskState Publish(const Fixture& fixture, const StagingClient& staging, TaskProgress& progress) {
    const auto utf8 = fixture.destination.u8string();
    const std::string destination(utf8.begin(), utf8.end());
    constexpr std::array bytes{std::byte{0}, std::byte{0xff}, std::byte{10}, std::byte{13},
                               std::byte{0x80}, std::byte{0}, std::byte{65}};
    const std::array entries{
        FileWriteEntry::Directory("report/empty"),
        FileWriteEntry::Text("report/摘要.txt", "批量测试\n"),
        FileWriteEntry::Binary("report/nested/data.bin", std::span<const std::byte>(bytes)),
        FileWriteEntry::Text("readme.txt", "root\r\n")
    };
    bool responded = false;
    std::jthread observer([&](std::stop_token stop) {
        try { responded = Respond(fixture, stop); } catch (...) { responded = false; }
    });
    const auto result = FileWriter::WriteBatch(progress, staging, destination, entries);
    observer.request_stop();
    observer.join();
    std::ofstream report(fixture.profile / L"writer.txt", std::ios::binary);
    report << "pid=" << GetCurrentProcessId() << "\n"
           << "staged-dialog=" << (responded ? (fixture.approve ? "confirm" : "cancel") : "missing") << "\n"
           << "state=" << result.state << " status=" << result.status << " system=" << result.system_error
           << " completed=" << result.completed << "\n" << result.error << "\n";
    return result.state;
}

class FileWriterProbe final : public App {
public:
    using App::App;
    PulseStatus OnStart() override {
        if (!fixture_.Initialize()) return PULSE_ERROR_STATE;
        auto* service = Staging();
        if (!service) return PULSE_ERROR_UNAVAILABLE;
        return Post([this, staging = *service] {
            started_ = RunTask(LocalText("File writer test"), [fixture = fixture_, staging](TaskProgress& progress) {
                return Publish(fixture, staging, progress);
            }, [this](PulseTaskState state) { finished_ = state; });
        });
    }
    void OnStop() override {
        if (fixture_.profile.empty()) return;
        std::ofstream report(fixture_.profile / L"task.txt", std::ios::binary);
        report << "start=" << started_ << " finished=" << finished_ << "\n";
    }
private:
    Fixture fixture_;
    PulseStatus started_ = PULSE_ERROR_STATE;
    PulseTaskState finished_ = PULSE_TASK_RUNNING;
};
} // namespace

PULSE_APP(FileWriterProbe)
