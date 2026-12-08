// app_processes_test.cpp - 强制退出 from the Dock: which processes end with an app, and which keep running.
#include "host/live/app_processes.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace pulse::desktop::live;
namespace fs = std::filesystem;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

ProcessFacts P(DWORD pid, DWORD parent, uint64_t created, const wchar_t* path, bool window = false, const wchar_t* aumid = L"") {
    ProcessFacts f;
    f.pid = pid;
    f.parent = parent;
    f.created = created;
    f.path = path;
    f.aumid = aumid;
    f.has_window = window;
    return f;
}

bool Shared(std::wstring_view folder) {
    return folder == L"C:\\Program Files\\" || folder == L"C:\\Program Files (x86)\\" || folder == L"C:\\Windows\\System32\\";
}

std::vector<bool> Select(const std::vector<ProcessFacts>& ps, std::vector<AppProcessIdentity> apps) {
    return SelectAppProcesses(ps, apps, Shared);
}

// --- a real app, its helper and a program it started from elsewhere (copies of this test) ---
PROCESS_INFORMATION Start(const fs::path& exe, const std::wstring& args) {
    std::wstring command = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return {};
    CloseHandle(pi.hThread);
    pi.hThread = nullptr;
    return pi;
}

// Child mode: "app <helper> <game>" starts both and waits; "idle" just waits.
int ChildMain(int argc, wchar_t** argv) {
    if (argc >= 4 && std::wstring(argv[1]) == L"app") {
        const PROCESS_INFORMATION helper = Start(argv[2], L"idle");
        const PROCESS_INFORMATION game = Start(argv[3], L"idle");
        if (helper.hProcess) CloseHandle(helper.hProcess);
        if (game.hProcess) CloseHandle(game.hProcess);
    }
    Sleep(30000);
    return 0;
}

size_t Running(const fs::path& exe) {
    size_t n = 0;
    std::vector<AppProcessIdentity> one{{exe.wstring(), L""}};
    n = PlanAppTermination(one).app;
    return n;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 2) return ChildMain(argc, argv);

    // --- which processes count as the app's ---
    {
        const std::vector<ProcessFacts> ps = {
            P(10, 1, 100, L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe", true),
            P(11, 10, 110, L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe"),
            P(12, 10, 120, L"C:\\Program Files\\Tencent\\Weixin\\4.0\\WeChatAppEx.exe"),
            P(13, 12, 130, L"C:\\Program Files\\Tencent\\Weixin\\4.0\\crashpad_handler.exe"),
            P(14, 10, 140, L"C:\\Windows\\System32\\cmd.exe"),
            P(15, 1, 150, L"C:\\Program Files\\Tencent\\Weixin\\Updater.exe"),
        };
        const auto s = Select(ps, {{L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe", L""}});
        Check(s[0] && s[1], "every process of the app's program ends");
        Check(s[2] && s[3], "helpers it started from its folder end, and theirs too");
        Check(!s[4], "a program it started from elsewhere keeps running");
        Check(!s[5], "a program in its folder that it did not start keeps running");
    }
    {
        const std::vector<ProcessFacts> ps = {
            P(20, 1, 100, L"C:\\Program Files (x86)\\Steam\\steam.exe", true),
            P(21, 20, 110, L"C:\\Program Files (x86)\\Steam\\bin\\cef\\steamwebhelper.exe"),
            P(22, 20, 120, L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Portal 2\\portal2.exe"),
            P(23, 20, 130, L"C:\\Program Files (x86)\\Steam\\tools\\gameoverlayui.exe", true),
            P(24, 1, 90, L"D:\\SteamLibrary\\steamapps\\common\\Hades\\Hades.exe"),
        };
        const auto s = Select(ps, {{L"C:\\Program Files (x86)\\Steam\\steam.exe", L""}});
        Check(s[0] && s[1], "a launcher's background helper ends with it");
        Check(!s[2], "a game started from the launcher keeps running, even inside the launcher's folder");
        Check(!s[3], "a child with a window of its own is a program, not a helper");
        Check(!s[4], "a game from another library keeps running");
    }
    {
        // An app directly in Program Files has no folder of its own: only its program ends.
        const std::vector<ProcessFacts> ps = {
            P(30, 1, 100, L"C:\\Program Files\\tool.exe", true),
            P(31, 30, 110, L"C:\\Program Files\\other\\other.exe"),
        };
        const auto s = Select(ps, {{L"C:\\Program Files\\tool.exe", L""}});
        Check(s[0] && !s[1], "a shared folder is no app's folder");
    }
    {
        // A reused PID: the "parent" is younger than the child, so it did not start it.
        const std::vector<ProcessFacts> ps = {
            P(40, 1, 500, L"D:\\Apps\\Editor\\editor.exe", true),
            P(41, 40, 100, L"D:\\Apps\\Editor\\helper.exe"),
        };
        const auto s = Select(ps, {{L"D:\\Apps\\Editor\\editor.exe", L""}});
        Check(s[0] && !s[1], "a child older than its parent PID belongs to an earlier process");
    }
    {
        // A packaged app is matched by its package's app id, not its program path.
        const std::vector<ProcessFacts> ps = {
            P(50, 1, 100, L"C:\\Program Files\\WindowsApps\\Microsoft.WindowsCalculator_1\\CalculatorApp.exe", false,
              L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"),
            P(51, 1, 100, L"C:\\Program Files\\WindowsApps\\Other_1\\CalculatorApp.exe", false, L"Other_x!App"),
        };
        const auto s = Select(ps, {{L"", L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"}});
        Check(s[0] && !s[1], "a packaged app ends by its app id");
    }
    {
        const std::vector<ProcessFacts> ps = {P(60, 1, 100, L"C:\\Windows\\explorer.exe", true)};
        const auto s = Select(ps, {{L"C:\\Windows\\explorer.exe", L""}});
        Check(!s[0], "explorer is never ended as an app");
        Check(!CanTerminateApp({L"C:\\Windows\\System32\\ApplicationFrameHost.exe", L""}) && !CanTerminateApp({L"", L""}) &&
                  CanTerminateApp({L"D:\\Apps\\Editor\\editor.exe", L""}),
              "shared hosts and empty identities cannot be force-quit");
        Check(Select(ps, {}).size() == 1 && !Select(ps, {})[0], "no app, nothing ends");
    }
    {
        wchar_t windows[MAX_PATH]{};
        GetWindowsDirectoryW(windows, MAX_PATH);
        const std::wstring win = windows;
        Check(IsSharedAppFolder(win + L"\\System32\\") && IsSharedAppFolder(win + L"\\") && IsSharedAppFolder(L"C:\\"),
              "Windows, System32 and a drive's root are shared folders");
        Check(!IsSharedAppFolder(L"C:\\Program Files\\Tencent\\Weixin\\"), "an app's own folder is not shared");
    }

    // --- on this machine: an app, its helper from its folder, and a game it started from elsewhere ---
    {
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path root = fs::path(tmp) / (L"pulse-app-processes-" + std::to_wstring(GetCurrentProcessId()));
        const fs::path app = root / L"App" / L"app.exe";
        const fs::path helper = root / L"App" / L"bin" / L"helper.exe";
        const fs::path game = root / L"Games" / L"game.exe";
        std::error_code ec;
        fs::create_directories(helper.parent_path(), ec);
        fs::create_directories(game.parent_path(), ec);
        fs::copy_file(self, app, fs::copy_options::overwrite_existing, ec);
        fs::copy_file(self, helper, fs::copy_options::overwrite_existing, ec);
        fs::copy_file(self, game, fs::copy_options::overwrite_existing, ec);
        PROCESS_INFORMATION pi = Start(app, L"app \"" + helper.wstring() + L"\" \"" + game.wstring() + L"\"");
        for (int i = 0; i < 100 && (Running(helper) == 0 || Running(game) == 0); ++i) Sleep(50);
        const std::vector<AppProcessIdentity> apps{{app.wstring(), L""}};
        const AppTermination plan = PlanAppTermination(apps);
        Check(plan.app == 1 && plan.helpers == 1, "the plan: the app and its one helper");
        const AppTerminationResult done = TerminateAppProcesses(apps);
        Check(done.ended == 2 && done.failed == 0, "both end");
        if (pi.hProcess) {
            Check(WaitForSingleObject(pi.hProcess, 3000) == WAIT_OBJECT_0, "the app is gone");
            CloseHandle(pi.hProcess);
        }
        for (int i = 0; i < 60 && Running(helper) != 0; ++i) Sleep(50);
        Check(Running(helper) == 0, "its helper is gone");
        Check(Running(game) == 1, "the game it started from elsewhere still runs");
        TerminateAppProcesses(std::vector<AppProcessIdentity>{{game.wstring(), L""}});
        for (int i = 0; i < 60 && Running(game) != 0; ++i) Sleep(50);
        fs::remove_all(root, ec);
    }

    std::printf("\n%d/%d passed\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
