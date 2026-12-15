// Included by app_main.cpp for isolated test instances only. Exercise the real
// UI timer and Shell connection without changing any production deadlines.
#include <tlhelp32.h>
#include "../app/hot_entry_data_dir.h"
#include "../ui/lumatext_renderer.h"
namespace idle_probe {
static bool running = false;

static void Pump(DWORD ms) {
    const auto until = GetTickCount64() + ms;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const auto now = GetTickCount64();
        if (now >= until) return;
        MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(until - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

static SIZE_T PrivateBytes(HANDLE process) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    return GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                sizeof(counters)) ? counters.PrivateUsage : 0;
}

static int Run(AppState& s, std::wstring_view mode) {
    const bool visible = mode == L"visible" || mode == L"repaint";
    if (!visible && mode != L"minimized" && mode != L"tray") return 2;
    FILE* file = nullptr;
    const auto& profile = pulse::VerifiedHotEntryDataDirectory();
    if (profile.empty() || app::GetPulseDataDir() != profile) return 2;
    const auto path = profile + L"\\idle.tsv";
    if (_wfopen_s(&file, path.c_str(), L"wbx") || !file) return 3;
    running = true;
    const auto start = GetTickCount64();
    std::fprintf(file, "stage\tms\tmain\tshell_pid\tshell\ticonic\tvisible\ttray\tactivity_ms\tcall_us\ttrim_tick\tpresent\tglyphs\n");
    const auto sample = [&](const char* stage, long long us = 0) {
        DWORD pid = 0;
        SIZE_T bytes = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Process32FirstW(snap, &entry); ok; ok = Process32NextW(snap, &entry)) {
            if (entry.th32ParentProcessID != GetCurrentProcessId() || _wcsicmp(entry.szExeFile, L"pulse_shell.exe")) continue;
            pid = entry.th32ProcessID;
            if (HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                bytes = PrivateBytes(child);
                CloseHandle(child);
            }
        }
        CloseHandle(snap);
        const auto now = GetTickCount64();
        const auto own = PrivateBytes(GetCurrentProcess());
        const auto* stats = s.compositor.GetLumaTextStats();
        std::fprintf(file, "%s\t%llu\t%zu\t%lu\t%zu\t%d\t%d\t%d\t%llu\t%lld\t%llu\t%ld\t%llu\n", stage,
                     now - start, own, pid, bytes, !!IsIconic(s.hwnd), !!IsWindowVisible(s.hwnd),
                     s.core.tray_hibernated, now - s.core.sessionActivity, us, s.core.last_idle_graphics_tick,
                     s.compositor.LastPresent(), stats ? stats->freetype_glyphs + stats->cache_hits : 0ull);
        std::fflush(file);
        if (mode == L"repaint" && std::string_view(stage) == "idle" && pid) return false;
        return own && (!pid || bytes);
    };
    using Clock = std::chrono::steady_clock;
    const auto elapsed = [](auto t) { return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t).count(); };
    auto& shell = ipc::ShellClient::Instance();
    Pump(2200);
    bool ok = shell.Ping();
    Pump(700);
    ok &= sample("ready");
    if (mode == L"minimized") ShowWindow(s.hwnd, SW_SHOWMINNOACTIVE);
    if (mode == L"tray") ShowWindow(s.hwnd, SW_HIDE);
    Pump(5500);
    ok &= sample("early");
    if (mode == L"tray") ok &= shell.Ping(); // busy at the first tray trim
    Pump(5700);
    ok &= sample("first");
    if (mode == L"repaint") {
        // Reproduce a background refresh just before the host is due.
        Pump(46500);
        RedrawWindow(s.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        Pump(20500);
        ok &= GetTickCount64() - s.core.sessionActivity < 30000;
    } else {
        Pump(visible ? 67000 : 14500);
    }
    ok &= sample("idle");
    ok &= (s.core.last_idle_graphics_tick != 0) == visible;
    const auto frame = s.lastFrameTime;
    const auto show = Clock::now();
    if (!visible) ShowWindow(s.hwnd, SW_SHOWNOACTIVATE);
    else SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(12, 12));
    RedrawWindow(s.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    ok &= sample("redraw", elapsed(show));
    Pump(350);
    ok &= IsWindowVisible(s.hwnd) && !IsIconic(s.hwnd) && !s.core.tray_hibernated && s.lastFrameTime > frame;
    const auto wake = Clock::now();
    ok &= shell.Ping();
    const auto ping_us = elapsed(wake);
    Pump(500);
    ok &= sample("wake", ping_us);
    std::fclose(file);
    running = false;
    return ok ? 0 : 4;
}
} // namespace idle_probe
