// Test fixture: drives pulse.directories V2 refresh_current from a worker thread.
// Built and installed by scripts/test_directory_refresh.ps1 into an isolated
// PULSE_TEST_DATA_DIR; never shipped with Pulse.
#include <pulse/app.hpp>

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

using namespace pulse::sdk;

namespace {

std::mutex g_log_mutex;
std::atomic<int> g_instances{0};

std::string EnvUtf8(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return {};
    std::wstring value(size, L'\0');
    GetEnvironmentVariableW(name, value.data(), size);
    value.resize(size - 1);
    if (value.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), bytes, nullptr, nullptr);
    return out;
}

void Log(const std::string& line) {
    const std::string path = EnvUtf8(L"PULSE_REFRESH_FIXTURE_LOG");
    if (path.empty()) return;
    std::lock_guard lock(g_log_mutex);
    std::ofstream out(path, std::ios::app | std::ios::binary);
    out << line << "\n";
}

std::string ReadCommand(const char* key) {
    const std::string path = EnvUtf8(L"PULSE_REFRESH_FIXTURE_COMMAND");
    if (path.empty()) return {};
    std::ifstream in(path, std::ios::binary);
    std::string line;
    const std::string prefix = std::string(key) + "=";
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
    }
    return {};
}

}  // namespace

class RefreshFixtureApp final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        instance_ = ++g_instances;
        const auto folder = CurrentFolder();
        Log("ready|inst=" + std::to_string(instance_) + "|dir=" + (folder ? folder->directory : std::string("-")));
        const std::string event_name = ReadCommand(("event" + std::to_string(instance_)).c_str());
        if (!event_name.empty()) {
            std::wstring wide(event_name.begin(), event_name.end());
            event_ = CreateEventW(nullptr, FALSE, FALSE, wide.c_str());
            if (event_) Log("watch|inst=" + std::to_string(instance_));
        }
        worker_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                if (!event_) {
                    const std::string event_name = ReadCommand(("event" + std::to_string(instance_)).c_str());
                    if (!event_name.empty()) {
                        std::wstring wide(event_name.begin(), event_name.end());
                        event_ = CreateEventW(nullptr, FALSE, FALSE, wide.c_str());
                        if (event_) Log("watch|inst=" + std::to_string(instance_));
                    }
                    if (!event_) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        continue;
                    }
                }
                if (WaitForSingleObject(event_, 50) != WAIT_OBJECT_0) continue;
                if (stop.stop_requested()) break;
                const auto status = Post([this] { Run(); });
                if (status != PULSE_OK) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
        return PULSE_OK;
    }

    void OnStop() override {
        Log("stop|inst=" + std::to_string(instance_));
        if (worker_.joinable()) {
            worker_.request_stop();
            if (event_) SetEvent(event_);
            worker_.join();
        }
        if (event_) {
            CloseHandle(event_);
            event_ = nullptr;
        }
    }

private:
    void Run() {
        const auto folder = CurrentFolder();
        if (!folder) {
            Log("nofolder|inst=" + std::to_string(instance_));
            return;
        }
        const std::string wanted = ReadCommand("path");
        if (!wanted.empty() && wanted != folder->directory) {
            Log("skip|inst=" + std::to_string(instance_) + "|dir=" + folder->directory);
            return;
        }
        const std::string mode = ReadCommand("mode");
        const std::string tag = mode.empty() ? "normal" : mode;
        Log("start|inst=" + std::to_string(instance_) + "|dir=" + folder->directory +
            "|rev=" + std::to_string(folder->navigation_revision) + "|tag=" + tag);

        if (tag == "stale") {
            FolderContext stale = *folder;
            stale.navigation_revision = stale.navigation_revision == 0 ? 999 : stale.navigation_revision - 1;
            const auto status = RefreshCurrentFolder(stale, [this, tag](PulseStatus st, uint32_t err, uint64_t rows) {
                Log("complete|inst=" + std::to_string(instance_) + "|tag=" + tag + "|status=" + std::to_string(st) +
                    "|err=" + std::to_string(err) + "|rows=" + std::to_string(rows));
            });
            Log("reject|inst=" + std::to_string(instance_) + "|tag=" + tag + "|status=" + std::to_string(status));
            return;
        }

        uint64_t first = 0;
        const auto status = RefreshCurrentFolder(*folder, [this, tag](PulseStatus st, uint32_t err, uint64_t rows) {
            Log("complete|inst=" + std::to_string(instance_) + "|tag=" + tag + "|status=" + std::to_string(st) +
                "|err=" + std::to_string(err) + "|rows=" + std::to_string(rows));
        }, 0, &first);
        Log("accept|inst=" + std::to_string(instance_) + "|tag=" + tag + "|status=" + std::to_string(status) +
            "|id=" + std::to_string(first));

        if (tag == "double" && status == PULSE_OK) {
            uint64_t second = 0;
            const auto second_status = RefreshCurrentFolder(*folder, [this, tag](PulseStatus st, uint32_t err, uint64_t rows) {
                Log("complete|inst=" + std::to_string(instance_) + "|tag=" + tag + "-2|status=" + std::to_string(st) +
                    "|err=" + std::to_string(err) + "|rows=" + std::to_string(rows));
            }, 0, &second);
            Log("accept|inst=" + std::to_string(instance_) + "|tag=" + tag + "-2|status=" +
                std::to_string(second_status) + "|id=" + std::to_string(second));
        } else if (tag == "cancel" && status == PULSE_OK) {
            const auto cancel = CancelRefresh(first);
            Log("cancel|inst=" + std::to_string(instance_) + "|status=" + std::to_string(cancel));
        }
    }

    int instance_ = 0;
    HANDLE event_ = nullptr;
    std::jthread worker_;
};

PULSE_APP(RefreshFixtureApp)
