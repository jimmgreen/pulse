// single_instance_test.cpp - Targeted P0/P1 regression tests for:
//   1. Single-instance activation/exemption matrix & instance-id sanitization
//   2. Two-process isolated takeover via ActiveInfo + kMsgHostTakeover (graceful -> exit 0, restore=false)
//   3. Exempted modes (--selftest, --taskbar-guard, different --instance-id) do not disturb live instance
//   4. Legacy WM_CLOSE fallback & hung-host TerminateProcess(..., 0) fallback
//   5. Real pulse_desktop_host.exe --instance-id two-process end-to-end takeover
//   6. HostBackdropLayer in-place diff (5 Acrylic cards, 20 frames mutating 1 card: 0 recreations, 0 RemoveAll)
//   7. Non-DComp HWND swapchain high-DPI (144 DPI) dirty-rect Present1 path
//   8. DesktopTakeover ownership preservation & DesktopMountHost::Unmount(false)/(true) assertions
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>

#include "desktop_takeover_record.h"
#include "host/desktop_mount.h"
#include "host/host_single_instance.h"
#include "host/render/desktop_renderer.h"
#include "host/render/host_backdrop_layer.h"
#include "ipc/desktop_ipc.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace host = pulse::desktop::host;
namespace ipc = pulse::desktop::ipc;
namespace model = pulse::desktop::model;
namespace mount = pulse::desktop::mount;
namespace render = pulse::desktop::render;

int g_pass = 0;
int g_fail = 0;

void Check(bool ok, const char* name, const char* detail = "") {
    if (ok) {
        ++g_pass;
        if (detail && detail[0] != '\0') {
            std::printf("[PASS] %s (%s)\n", name, detail);
        } else {
            std::printf("[PASS] %s\n", name);
        }
    } else {
        ++g_fail;
        std::printf("[FAIL] %s %s\n", name, detail ? detail : "");
    }
    std::fflush(stdout);
}

std::wstring SelfExePath() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    return (n > 0 && n < ARRAYSIZE(buf)) ? std::wstring(buf, n) : std::wstring{};
}

std::wstring SiblingExePath(const wchar_t* name) {
    std::wstring self = SelfExePath();
    const size_t slash = self.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    self.resize(slash + 1);
    self += name;
    return self;
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetTempPathW(ARRAYSIZE(buf), buf);
    return (n > 0 && n < ARRAYSIZE(buf)) ? std::wstring(buf, n) : std::wstring(L".\\");
}

struct WorkerState {
    host::HostSingleInstance* si = nullptr;
    UINT takeover_msg = 0;
    bool legacy_mode = false;
    std::wstring result_path;
};

LRESULT CALLBACK WorkerWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    WorkerState* st = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        st = static_cast<WorkerState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<WorkerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (st && !st->legacy_mode && st->takeover_msg != 0 && msg == st->takeover_msg) {
        const bool restore_icons = (lp == 0);
        if (!st->result_path.empty()) {
            std::ofstream ofs(std::filesystem::path(st->result_path), std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs << "taken_over=1 restore_icons=" << (restore_icons ? 1 : 0)
                    << " from_pid=" << static_cast<unsigned long>(wp) << "\n";
            }
        }
        DestroyWindow(hwnd);
        if (st->si) st->si->ReleaseActive();
        PostQuitMessage(0);
        return host::kTakeoverAck;
    }
    if (msg == WM_CLOSE) {
        if (st && !st->result_path.empty()) {
            std::ofstream ofs(std::filesystem::path(st->result_path), std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs << "wm_close=1\n";
            }
        }
        DestroyWindow(hwnd);
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int RunWorkerMode(const std::wstring& mode,
                  const std::wstring& instance_id,
                  const std::wstring& ready_event_name,
                  const std::wstring& result_path) {
    host::HostSingleInstance si;
    if (!si.AcquireAndTakeOver(instance_id)) {
        return 10;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WorkerWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseSingleInstanceTestWorkerWindow";
    RegisterClassExW(&wc);

    WorkerState ws{};
    ws.si = &si;
    ws.takeover_msg = host::RegisterHostTakeoverMessage();
    ws.legacy_mode = (mode == L"--worker-legacy");
    ws.result_path = result_path;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName,
        L"Pulse SI Worker",
        WS_POPUP,
        -30000, -30000, 64, 64,
        nullptr, nullptr, wc.hInstance, &ws);
    if (!hwnd) {
        return 11;
    }

    si.PublishHwndAndReleaseTakeoverLock(hwnd);

    if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_event_name.c_str())) {
        SetEvent(ev);
        CloseHandle(ev);
    }

    if (mode == L"--worker-hung") {
        // Deliberately stop pumping messages so graceful & WM_CLOSE both time out and TerminateProcess(0) triggers.
        Sleep(15000);
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
        si.ReleaseActive();
        return 99;
    }

    // Safety timer so a broken test never leaves a hung worker behind.
    SetTimer(hwnd, 1, 15000, nullptr);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER && msg.hwnd == hwnd && msg.wParam == 1) {
            DestroyWindow(hwnd);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    si.ReleaseActive();
    return 0;
}

bool SpawnProcess(const std::wstring& exe, const std::wstring& args, PROCESS_INFORMATION& out_pi) {
    out_pi = {};
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &si, &out_pi) != FALSE;
}

// ---------------------------------------------------------------------------
// Test 1: Sanitization & Exemption Matrix
// ---------------------------------------------------------------------------
void TestSanitizationAndExemptions() {
    Check(host::SanitizeInstanceId(L"abc-123_XYZ") == L"abc-123_XYZ",
          "SanitizeInstanceId preserves alphanumeric, hyphen, underscore");
    Check(host::SanitizeInstanceId(L"..\\bad/id:1?2* ") == L"badid12",
          "SanitizeInstanceId strips unsafe path/namespace characters");
    Check(host::SanitizeInstanceId(std::wstring(100, L'a')).size() == 64u,
          "SanitizeInstanceId caps length at 64 characters");

    host::HostLaunchModes base{};
    Check(host::ShouldEnableSingleInstance(base), "Interactive launch enables single-instance takeover");

    auto check_exempt = [&](auto member_ptr, const char* label) {
        host::HostLaunchModes m{};
        m.*member_ptr = true;
        Check(!host::ShouldEnableSingleInstance(m), label);
    };
    check_exempt(&host::HostLaunchModes::probe_hierarchy, "--probe-hierarchy exempt from single-instance");
    check_exempt(&host::HostLaunchModes::restore_icons, "--restore-icons exempt from single-instance");
    check_exempt(&host::HostLaunchModes::verify_hosted_edit, "--verify-hosted-edit exempt from single-instance");
    check_exempt(&host::HostLaunchModes::benchmark_4k, "--benchmark-4k exempt from single-instance");
    check_exempt(&host::HostLaunchModes::benchmark_live_memory, "--benchmark-live-memory exempt from single-instance");
    check_exempt(&host::HostLaunchModes::render_snapshots, "--render-snapshots exempt from single-instance");
    check_exempt(&host::HostLaunchModes::check_lumatext, "--check-lumatext exempt from single-instance");
    check_exempt(&host::HostLaunchModes::taskbar_guard, "--taskbar-guard exempt from single-instance");
    check_exempt(&host::HostLaunchModes::selftest, "--selftest exempt from single-instance");
    check_exempt(&host::HostLaunchModes::headless_test_env, "PULSE_DESKTOP_HEADLESS_TEST=1 exempt from single-instance");
}

// ---------------------------------------------------------------------------
// Test 2: Two-Process Isolated Graceful Takeover + Exempted Non-Disturbance
// ---------------------------------------------------------------------------
void TestTwoProcessGracefulTakeoverAndExemptions() {
    const std::wstring self = SelfExePath();
    const std::wstring id = L"si_graceful_" + std::to_wstring(GetCurrentProcessId()) +
                            L"_" + std::to_wstring(GetTickCount64());
    const std::wstring ready_name = L"Local\\PulseSITestReady_" + id;
    const std::wstring result_path = TempDir() + L"pulse_si_graceful_" + id + L".txt";
    DeleteFileW(result_path.c_str());

    HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, ready_name.c_str());
    PROCESS_INFORMATION pi1{};
    const bool spawned1 = SpawnProcess(
        self, L"--worker-graceful " + id + L" " + ready_name + L" \"" + result_path + L"\"", pi1);
    Check(spawned1, "Spawned isolated worker instance 1");
    if (!spawned1) {
        if (ready_ev) CloseHandle(ready_ev);
        return;
    }

    const bool ready1 = ready_ev && WaitForSingleObject(ready_ev, 5000) == WAIT_OBJECT_0;
    Check(ready1, "Worker instance 1 acquired Active lock and published HWND");

    Check(host::IsActiveDesktopHostRunning(id), "IsActiveDesktopHostRunning returns true while instance 1 is alive");

    host::ActiveHostInfo info1{};
    const bool read1 = host::ReadActiveDesktopHostInfo(info1, id);
    Check(read1 && info1.pid == pi1.dwProcessId && info1.hwnd != 0 && info1.generation == 1u,
          "ActiveInfo shared memory exposes instance 1 PID, HWND, and generation=1");

    // Exempted mode 1: different --instance-id must NOT disturb instance 1.
    {
        host::HostSingleInstance other_si;
        host::TakeoverReport other_rep{};
        const std::wstring other_id = id + L"_other";
        const bool other_ok = other_si.AcquireAndTakeOver(other_id, &other_rep);
        other_si.ReleaseTakeoverLock();
        const bool still_alive = WaitForSingleObject(pi1.hProcess, 0) == WAIT_TIMEOUT;
        Check(other_ok && other_rep.peers.empty() && still_alive && host::IsActiveDesktopHostRunning(id),
              "Different --instance-id does not disturb active instance 1");
        other_si.ReleaseActive();
    }

    // Exempted mode 2: pulse_desktop_host.exe --selftest & --taskbar-guard must NOT disturb instance 1.
    const std::wstring host_exe = SiblingExePath(L"pulse_desktop_host.exe");
    if (GetFileAttributesW(host_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
        for (const wchar_t* flag : {L"--selftest", L"--taskbar-guard"}) {
            PROCESS_INFORMATION pi_ex{};
            const bool ex_spawn = SpawnProcess(host_exe, flag, pi_ex);
            DWORD ex_code = 999;
            bool ex_done = false;
            if (ex_spawn) {
                ex_done = WaitForSingleObject(pi_ex.hProcess, 5000) == WAIT_OBJECT_0;
                if (ex_done) GetExitCodeProcess(pi_ex.hProcess, &ex_code);
                CloseHandle(pi_ex.hThread);
                CloseHandle(pi_ex.hProcess);
            }
            const bool still_alive = WaitForSingleObject(pi1.hProcess, 0) == WAIT_TIMEOUT;
            Check(ex_spawn && ex_done && ex_code == 0 && still_alive,
                  (std::wcscmp(flag, L"--selftest") == 0)
                      ? "Exempted --selftest exits 0 without disturbing active instance 1"
                      : "Exempted --taskbar-guard exits 0 without disturbing active instance 1");
        }
    }

    // Now instance 2 (this process) takes over instance 1 via the same --instance-id!
    host::HostSingleInstance si2;
    host::TakeoverReport rep2{};
    const bool took_over = si2.AcquireAndTakeOver(id, &rep2);

    const bool p1_exited = WaitForSingleObject(pi1.hProcess, 1000) == WAIT_OBJECT_0;
    DWORD p1_exit_code = 999;
    if (p1_exited) GetExitCodeProcess(pi1.hProcess, &p1_exit_code);
    CloseHandle(pi1.hThread);
    CloseHandle(pi1.hProcess);
    if (ready_ev) CloseHandle(ready_ev);

    std::string worker_log;
    {
        std::ifstream ifs(std::filesystem::path(result_path), std::ios::binary);
        if (ifs) worker_log.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    DeleteFileW(result_path.c_str());

    Check(took_over && rep2.lock_acquired && rep2.active_acquired &&
              rep2.peers.size() == 1u &&
              rep2.peers[0].pid == pi1.dwProcessId &&
              rep2.peers[0].method == host::TakeoverMethod::Graceful &&
              rep2.peers[0].exited,
          "Instance 2 discovers instance 1 via ActiveInfo and completes graceful kMsgHostTakeover");
    Check(p1_exited && p1_exit_code == 0,
          "Taken-over instance 1 exits cleanly with exit code 0");
    Check(worker_log.find("taken_over=1 restore_icons=0") != std::string::npos,
          "Instance 1 received kMsgHostTakeover with skip_restore=1 (restore_icons=false)");

    const HWND dummy_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12345678u));
    Check(si2.PublishHwndAndReleaseTakeoverLock(dummy_hwnd),
          "Instance 2 publishes HWND and releases TakeoverLock");

    host::ActiveHostInfo info2{};
    const bool read2 = host::ReadActiveDesktopHostInfo(info2, id);
    Check(read2 && info2.pid == GetCurrentProcessId() &&
              info2.hwnd == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dummy_hwnd)) &&
              info2.generation == 2u,
          "ActiveInfo updated to instance 2 PID, HWND, and generation=2");

    si2.ReleaseActive();
    Check(!host::IsActiveDesktopHostRunning(id),
          "IsActiveDesktopHostRunning returns false after instance 2 releases Active lock");
}

// ---------------------------------------------------------------------------
// Test 3: Legacy WM_CLOSE Fallback & Hung TerminateProcess(0) Fallback
// ---------------------------------------------------------------------------
void TestFallbackTakeoverPaths() {
    const std::wstring self = SelfExePath();

    // 3A: Legacy peer ignores kMsgHostTakeover -> WM_CLOSE fallback -> exit code 0
    {
        const std::wstring id = L"si_legacy_" + std::to_wstring(GetCurrentProcessId()) +
                                L"_" + std::to_wstring(GetTickCount64());
        const std::wstring ready_name = L"Local\\PulseSITestReady_" + id;
        const std::wstring result_path = TempDir() + L"pulse_si_legacy_" + id + L".txt";
        DeleteFileW(result_path.c_str());

        HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, ready_name.c_str());
        PROCESS_INFORMATION pi{};
        const bool ok = SpawnProcess(
            self, L"--worker-legacy " + id + L" " + ready_name + L" \"" + result_path + L"\"", pi);
        const bool ready = ok && ready_ev && WaitForSingleObject(ready_ev, 5000) == WAIT_OBJECT_0;

        host::HostSingleInstance si;
        host::TakeoverReport rep{};
        const bool took = ready && si.AcquireAndTakeOver(id, &rep);
        DWORD exit_code = 999;
        const bool exited = ok && WaitForSingleObject(pi.hProcess, 1000) == WAIT_OBJECT_0;
        if (exited) GetExitCodeProcess(pi.hProcess, &exit_code);
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (ready_ev) CloseHandle(ready_ev);
        DeleteFileW(result_path.c_str());
        si.ReleaseActive();
        si.ReleaseTakeoverLock();

        Check(took && exited && exit_code == 0 &&
                  rep.peers.size() == 1u &&
                  rep.peers[0].method == host::TakeoverMethod::WmClose &&
                  rep.peers[0].exited,
              "Legacy peer fallback sends WM_CLOSE and exits with code 0");
    }

    // 3B: Hung peer ignores kMsgHostTakeover & WM_CLOSE -> bounded TerminateProcess(..., 0)
    {
        const std::wstring id = L"si_hung_" + std::to_wstring(GetCurrentProcessId()) +
                                L"_" + std::to_wstring(GetTickCount64());
        const std::wstring ready_name = L"Local\\PulseSITestReady_" + id;
        HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, ready_name.c_str());
        PROCESS_INFORMATION pi{};
        const bool ok = SpawnProcess(self, L"--worker-hung " + id + L" " + ready_name + L" \"\"", pi);
        const bool ready = ok && ready_ev && WaitForSingleObject(ready_ev, 5000) == WAIT_OBJECT_0;

        host::HostSingleInstance si;
        host::TakeoverReport rep{};
        const bool took = ready && si.AcquireAndTakeOver(id, &rep);
        DWORD exit_code = 999;
        const bool exited = ok && WaitForSingleObject(pi.hProcess, 1000) == WAIT_OBJECT_0;
        if (exited) GetExitCodeProcess(pi.hProcess, &exit_code);
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (ready_ev) CloseHandle(ready_ev);
        si.ReleaseActive();
        si.ReleaseTakeoverLock();

        Check(took && exited && exit_code == 0 &&
                  rep.peers.size() == 1u &&
                  rep.peers[0].method == host::TakeoverMethod::Terminate &&
                  rep.peers[0].exited,
              "Hung peer fallback terminates with exit code 0 (never triggers crash breaker)");
    }
}

// ---------------------------------------------------------------------------
// Test 4: Real pulse_desktop_host.exe --instance-id End-to-End Takeover
// ---------------------------------------------------------------------------
void TestRealHostExecutableTakeover() {
    const std::wstring host_exe = SiblingExePath(L"pulse_desktop_host.exe");
    if (GetFileAttributesW(host_exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Check(false, "Sibling pulse_desktop_host.exe present for end-to-end takeover test");
        return;
    }

    const std::wstring id = L"realhost_" + std::to_wstring(GetCurrentProcessId()) +
                            L"_" + std::to_wstring(GetTickCount64());
    const std::wstring layout_file = TempDir() + L"pulse_desktop_layout_" + id + L".json";
    const std::wstring snap_file = TempDir() + L"pulse_desktop_snapshot_" + id + L".json";
    const std::wstring reg_key = std::wstring(desktop_takeover::kDefaultRecordKey) + L"_" + id;

    PROCESS_INFORMATION pi1{};
    const bool s1 = SpawnProcess(host_exe, L"--instance-id " + id, pi1);
    Check(s1, "Launched real pulse_desktop_host.exe #1 with isolated --instance-id");
    if (!s1) return;

    host::ActiveHostInfo info1{};
    bool ready1 = false;
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 8000) {
        if (host::ReadActiveDesktopHostInfo(info1, id) &&
            info1.pid == pi1.dwProcessId && info1.hwnd != 0) {
            ready1 = true;
            break;
        }
        if (WaitForSingleObject(pi1.hProcess, 40) == WAIT_OBJECT_0) break;
    }
    Check(ready1 && host::IsActiveDesktopHostRunning(id),
          "Real pulse_desktop_host.exe #1 mounted and published ActiveInfo HWND");

    PROCESS_INFORMATION pi2{};
    const bool s2 = ready1 && SpawnProcess(host_exe, L"--instance-id " + id, pi2);
    Check(s2, "Launched real pulse_desktop_host.exe #2 with same --instance-id");

    bool p1_exited = false;
    DWORD p1_code = 999;
    host::ActiveHostInfo info2{};
    bool ready2 = false;
    if (s2) {
        p1_exited = WaitForSingleObject(pi1.hProcess, 8000) == WAIT_OBJECT_0;
        if (p1_exited) GetExitCodeProcess(pi1.hProcess, &p1_code);

        const ULONGLONG t2 = GetTickCount64();
        while (GetTickCount64() - t2 < 8000) {
            if (host::ReadActiveDesktopHostInfo(info2, id) &&
                info2.pid == pi2.dwProcessId && info2.hwnd != 0) {
                ready2 = true;
                break;
            }
            if (WaitForSingleObject(pi2.hProcess, 40) == WAIT_OBJECT_0) break;
        }
    }

    Check(p1_exited && p1_code == 0,
          "Real pulse_desktop_host.exe #1 exited with code 0 upon takeover by #2");
    Check(ready2 && info2.generation > info1.generation,
          "Real pulse_desktop_host.exe #2 took ownership and incremented generation");

    // Cleanly shut down #2 via kMsgHostTakeover (zero orphan processes).
    bool p2_exited = false;
    DWORD p2_code = 999;
    if (s2) {
        if (ready2 && info2.hwnd != 0) {
            DWORD_PTR ack = 0;
            const LRESULT smt = SendMessageTimeoutW(
                reinterpret_cast<HWND>(static_cast<uintptr_t>(info2.hwnd)),
                host::RegisterHostTakeoverMessage(),
                static_cast<WPARAM>(GetCurrentProcessId()),
                static_cast<LPARAM>(1),
                SMTO_ABORTIFHUNG | SMTO_NORMAL,
                1500,
                &ack);
            Check(smt != 0 && static_cast<LRESULT>(ack) == host::kTakeoverAck,
                  "Real pulse_desktop_host.exe #2 acknowledges kMsgHostTakeover with kTakeoverAck");
        }
        p2_exited = WaitForSingleObject(pi2.hProcess, 5000) == WAIT_OBJECT_0;
        if (p2_exited) {
            GetExitCodeProcess(pi2.hProcess, &p2_code);
        } else {
            TerminateProcess(pi2.hProcess, 0);
            WaitForSingleObject(pi2.hProcess, 1500);
        }
        CloseHandle(pi2.hThread);
        CloseHandle(pi2.hProcess);
    }
    if (!p1_exited) {
        TerminateProcess(pi1.hProcess, 0);
        WaitForSingleObject(pi1.hProcess, 1500);
    }
    CloseHandle(pi1.hThread);
    CloseHandle(pi1.hProcess);

    Check(p2_exited && p2_code == 0 && !host::IsActiveDesktopHostRunning(id),
          "Real pulse_desktop_host.exe #2 exited with code 0 and released Active lock");

    DeleteFileW(layout_file.c_str());
    DeleteFileW(snap_file.c_str());
    desktop_takeover::ClearActive(reg_key.c_str(), true);
}

// ---------------------------------------------------------------------------
// Test 5: HostBackdropLayer In-Place Diff & Non-DComp High-DPI Dirty Rects
// ---------------------------------------------------------------------------
void TestHostBackdropInPlaceDiffAndNonDCompDpi() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseBackdropInPlaceDiffFixture";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
        wc.lpszClassName,
        L"Pulse Backdrop InPlace Diff",
        WS_POPUP,
        -30000, -30000, 1280, 720,
        nullptr, nullptr, wc.hInstance, nullptr);
    Check(hwnd != nullptr, "Created offscreen fixture HWND for HostBackdropLayer test");
    if (!hwnd) return;

    {
        render::HostBackdropLayer layer;
        const bool active = layer.Initialize(hwnd);
        if (active) {
            const bool mat_ok = layer.SetMaterial(false, 0.28f, 0.78f, 0xFFFCFCFCu);
            Check(mat_ok, "HostBackdropLayer SetMaterial succeeded");

            const D2D1_RECT_F stationary[4] = {
                D2D1::RectF(24.0f, 24.0f, 232.0f, 232.0f),
                D2D1::RectF(248.0f, 24.0f, 456.0f, 232.0f),
                D2D1::RectF(24.0f, 248.0f, 232.0f, 456.0f),
                D2D1::RectF(248.0f, 248.0f, 456.0f, 456.0f),
            };
            const float scale = 1.5f;

            // Frame 0: 4 stationary widgets + 1 bottom Dock pill = 5 Acrylic cards.
            layer.BeginFrame();
            for (const auto& r : stationary) layer.AddCard(r, 16.0f, scale, 1.0f);
            layer.AddCard(D2D1::RectF(300.0f, 620.0f, 980.0f, 692.0f), 22.0f, scale, 1.0f);
            layer.EndFrame();

            Check(layer.VisualCount() == 5u && layer.VisualCreateCount() == 5u && layer.RebuildCount() == 0u,
                  "Initial 5 Acrylic cards create exactly 5 SpriteVisuals with 0 rebuilds");

            const void* initial_ids[5]{};
            for (size_t i = 0; i < 5u; ++i) {
                initial_ids[i] = layer.VisualIdentityPtr(i);
            }
            Check(initial_ids[0] && initial_ids[1] && initial_ids[2] && initial_ids[3] && initial_ids[4],
                  "All 5 initial SpriteVisual COM identities are non-null");

            // Simulate 20 frames of 60Hz Dock hover magnification (card 4 widens/shifts while cards 0..3 stay stationary).
            bool all_frames_invariant = true;
            for (int f = 1; f <= 20; ++f) {
                const float expand = static_cast<float>((f <= 10) ? (f * 6) : ((20 - f) * 6));
                layer.BeginFrame();
                for (const auto& r : stationary) layer.AddCard(r, 16.0f, scale, 1.0f);
                layer.AddCard(D2D1::RectF(300.0f - expand, 620.0f, 980.0f + expand, 692.0f), 22.0f, scale, 1.0f);
                layer.EndFrame();

                if (layer.VisualCount() != 5u ||
                    layer.VisualCreateCount() != 5u ||
                    layer.RebuildCount() != 0u) {
                    all_frames_invariant = false;
                    break;
                }
                for (size_t i = 0; i < 5u; ++i) {
                    if (layer.VisualIdentityPtr(i) != initial_ids[i]) {
                        all_frames_invariant = false;
                        break;
                    }
                }
                if (!all_frames_invariant) break;
            }
            char diff_detail[128]{};
            std::snprintf(diff_detail, sizeof(diff_detail), "creates=%llu rebuilds=%llu updates=%llu",
                          static_cast<unsigned long long>(layer.VisualCreateCount()),
                          static_cast<unsigned long long>(layer.RebuildCount()),
                          static_cast<unsigned long long>(layer.UpdateCount()));
            Check(all_frames_invariant,
                  "20 frames of Dock magnification keep all 4 stationary + 1 animated SpriteVisual identities invariant (0 recreations, 0 RemoveAll)",
                  diff_detail);

            // Shrink by removing middle stationary card 1 -> cards 0, 2, 3, 4 retain their exact COM identities!
            layer.BeginFrame();
            layer.AddCard(stationary[0], 16.0f, scale, 1.0f);
            layer.AddCard(stationary[2], 16.0f, scale, 1.0f);
            layer.AddCard(stationary[3], 16.0f, scale, 1.0f);
            layer.AddCard(D2D1::RectF(300.0f, 620.0f, 980.0f, 692.0f), 22.0f, scale, 1.0f);
            layer.EndFrame();
            Check(layer.VisualCount() == 4u &&
                      layer.VisualCreateCount() == 5u &&
                      layer.RebuildCount() == 0u &&
                      layer.VisualIdentityPtr(0) == initial_ids[0] &&
                      layer.VisualIdentityPtr(1) == initial_ids[2] &&
                      layer.VisualIdentityPtr(2) == initial_ids[3] &&
                      layer.VisualIdentityPtr(3) == initial_ids[4],
                  "Removing 1 middle card preserves surviving SpriteVisual COM identities with 0 recreations");

            // Append 1 new card -> creates exactly 1 new SpriteVisual (total 6), 0 rebuilds.
            layer.BeginFrame();
            for (const auto& r : stationary) layer.AddCard(r, 16.0f, scale, 1.0f);
            layer.AddCard(D2D1::RectF(300.0f, 620.0f, 980.0f, 692.0f), 22.0f, scale, 1.0f);
            layer.EndFrame();
            Check(layer.VisualCount() == 5u && layer.VisualCreateCount() == 6u && layer.RebuildCount() == 0u,
                  "Appending 1 card allocates exactly 1 SpriteVisual with 0 RemoveAll rebuilds");

            layer.Reset();
        } else {
            std::printf("[INFO] HostBackdropLayer inactive on this OS build; skipped live WUC assertion\n");
        }
    }

    // Non-DComp HWND swapchain fallback at 144 DPI (150%): verify full frame + DIP->px dirty-rect Present1 succeeds.
    {
        HWND sw_hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName,
            L"Pulse NonDComp DPI Fixture",
            WS_POPUP,
            -30000, -30000, 960, 600,
            nullptr, nullptr, wc.hInstance, nullptr);
        render::DesktopRenderer r;
        const bool init_ok = sw_hwnd && r.InitializeForHwnd(sw_hwnd, 960, 600, /*prefer_dcomp=*/false, false);
        Check(init_ok && !r.UsingComposition() && !r.UsingVirtualSurface(),
              "Initialized non-DComp HWND swapchain fallback renderer");
        if (init_ok) {
            r.SetSurfaceGeometry(144, {0, 0, 960, 600}, {-30000, -30000, 960, 600});
            model::DesktopModelState st{};
            st.settings.organize_enabled = false;
            st.settings.tiles_enabled = false;
            st.settings.dock_enabled = false;
            render::LiveTileRuntimeData live{};
            render::DesktopInteractionState inter{};
            inter.banner_suppressed = true;
            inter.force_opaque_wallpaper = true;

            r.InvalidateAll();
            const bool full_ok = r.Tick(st, {}, {}, live, inter);
            r.InvalidateRect({40, 40, 200, 120});
            const bool dirty_ok = r.Tick(st, {}, {}, live, inter);
            const auto metrics = r.Metrics();
            char dpi_detail[128]{};
            std::snprintf(dpi_detail, sizeof(dpi_detail), "total=%llu dirty=%llu",
                          static_cast<unsigned long long>(metrics.total_presents),
                          static_cast<unsigned long long>(metrics.dirty_presents));
            Check(full_ok && dirty_ok && metrics.dirty_presents >= 1u,
                  "Non-DComp HWND swapchain at 144 DPI executes DIP->px dirty-rect Present1 cleanly",
                  dpi_detail);
            r.Shutdown();
        }
        if (sw_hwnd) DestroyWindow(sw_hwnd);
    }

    DestroyWindow(hwnd);
}

// ---------------------------------------------------------------------------
// Test 6: DesktopTakeover Ownership & DesktopMountHost::Unmount(false)/(true)
// ---------------------------------------------------------------------------
void TestDesktopTakeoverOwnershipAndUnmount() {
    const std::wstring reg_key =
        L"Software\\Pulse\\DesktopTakeover_SingleInstanceTest_" + std::to_wstring(GetCurrentProcessId());
    desktop_takeover::ClearActive(reg_key.c_str(), true);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseMockListViewForTakeoverTest";
    RegisterClassExW(&wc);

    HWND mock_lv = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"MockListView",
        WS_POPUP | WS_VISIBLE,
        -30000, -30000, 32, 32,
        nullptr, nullptr, wc.hInstance, nullptr);
    Check(mock_lv != nullptr, "Created isolated mock SysListView32 window");

    // Host 1 records active & hides mock_lv -> HidIcons=1, ListViewHwnd=mock_lv, HostPid=111111.
    constexpr DWORD kPid1 = 111111u;
    const DWORD self_pid = GetCurrentProcessId();
    const bool r1 = desktop_takeover::RecordActive(kPid1, false, L"C:\\Temp\\s1.json", reg_key.c_str());
    const bool h1 = mock_lv && desktop_takeover::HideNativeDesktopListView(mock_lv, reg_key.c_str());
    const auto st1 = desktop_takeover::ReadState(reg_key.c_str());
    Check(r1 && h1 && st1.active && st1.hid_icons &&
              st1.listview_hwnd == reinterpret_cast<uintptr_t>(mock_lv) &&
              st1.host_pid == kPid1,
          "Host 1 recorded Active=1, HidIcons=1, ListViewHwnd, HostPid");

    // Host 2 takes over while SysListView32 is already hidden: RecordActivePreservingDebt MUST keep HidIcons & ListViewHwnd!
    const bool r2 = desktop_takeover::RecordActivePreservingDebt(self_pid, L"C:\\Temp\\s2.json", reg_key.c_str());
    const auto st2 = desktop_takeover::ReadState(reg_key.c_str());
    Check(r2 && st2.active && st2.hid_icons &&
              st2.listview_hwnd == reinterpret_cast<uintptr_t>(mock_lv) &&
              st2.host_pid == self_pid &&
              st2.snapshot_path == L"C:\\Temp\\s2.json",
          "RecordActivePreservingDebt updates HostPid while preserving HidIcons & ListViewHwnd recovery debt");

    // Host 1 calling ClearActiveIfOwned must NOT clear Host 2's active ownership!
    const bool cleared_by_wrong = desktop_takeover::ClearActiveIfOwned(kPid1, reg_key.c_str());
    const auto st_after_wrong = desktop_takeover::ReadState(reg_key.c_str());
    Check(!cleared_by_wrong && st_after_wrong.active && st_after_wrong.host_pid == self_pid,
          "ClearActiveIfOwned refuses to clear record owned by another HostPid");

    // Mount a DesktopMountHost with isolated key & takeover_native_icons=true, then verify Unmount(false) preserves record!
    const std::wstring snap_path = TempDir() + L"pulse_si_unmount_snap_" + std::to_wstring(self_pid) + L".json";
    {
        mount::DesktopMountHost mh;
        mount::MountHostCallbacks cb{};
        const bool m_ok = mh.Mount(/*takeover_native_icons=*/true, snap_path, cb, reg_key.c_str());
        Check(m_ok && mh.Hwnd() != nullptr, "DesktopMountHost mounted on isolated test key");
        // Ensure record has self_pid + HidIcons=1 pointing at mock_lv (NOT real desktop!).
        desktop_takeover::RecordActivePreservingDebt(self_pid, snap_path, reg_key.c_str());
        mh.Unmount(/*restore_icons=*/false);
        const auto st_after_no_restore = desktop_takeover::ReadState(reg_key.c_str());
        Check(mh.Hwnd() == nullptr && !mh.IsMounted() &&
                  st_after_no_restore.active &&
                  st_after_no_restore.hid_icons &&
                  st_after_no_restore.host_pid == self_pid,
              "DesktopMountHost::Unmount(false) destroys HWND without restoring icons or clearing DesktopTakeover");
    }

    // Verify DesktopMountHost::Unmount(true) does NOT clear when owned by ANOTHER PID!
    {
        mount::DesktopMountHost mh;
        mount::MountHostCallbacks cb{};
        const bool m_ok = mh.Mount(/*takeover_native_icons=*/true, snap_path, cb, reg_key.c_str());
        desktop_takeover::RecordActivePreservingDebt(kPid1, snap_path, reg_key.c_str());
        mh.Unmount(/*restore_icons=*/true);
        const auto st_other = desktop_takeover::ReadState(reg_key.c_str());
        Check(m_ok && st_other.active && st_other.host_pid == kPid1 && st_other.hid_icons,
              "DesktopMountHost::Unmount(true) skips ClearActive when DesktopTakeover is owned by another HostPid");
    }

    // Verify DesktopMountHost::Unmount(true) DOES clear when owned by self_pid (with hid_icons=0 so real desktop untouched).
    {
        mount::DesktopMountHost mh;
        mount::MountHostCallbacks cb{};
        const bool m_ok = mh.Mount(/*takeover_native_icons=*/true, snap_path, cb, reg_key.c_str());
        desktop_takeover::RecordActive(self_pid, false, snap_path, reg_key.c_str());
        mh.Unmount(/*restore_icons=*/true);
        const auto st_cleared = desktop_takeover::ReadState(reg_key.c_str());
        Check(m_ok && !st_cleared.active && st_cleared.host_pid == 0,
              "DesktopMountHost::Unmount(true) clears DesktopTakeover when owned by current HostPid");
    }

    DeleteFileW(snap_path.c_str());
    if (mock_lv) DestroyWindow(mock_lv);
    desktop_takeover::ClearActive(reg_key.c_str(), true);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc >= 4 &&
        (std::wcscmp(argv[1], L"--worker-graceful") == 0 ||
         std::wcscmp(argv[1], L"--worker-legacy") == 0 ||
         std::wcscmp(argv[1], L"--worker-hung") == 0)) {
        const std::wstring result_path = (argc >= 5) ? argv[4] : L"";
        return RunWorkerMode(argv[1], argv[2], argv[3], result_path);
    }

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com_hr)) return 3;

    TestSanitizationAndExemptions();
    TestTwoProcessGracefulTakeoverAndExemptions();
    TestFallbackTakeoverPaths();
    TestRealHostExecutableTakeover();
    TestHostBackdropInPlaceDiffAndNonDCompDpi();
    TestDesktopTakeoverOwnershipAndUnmount();

    CoUninitialize();
    std::printf("SINGLE_INSTANCE_TEST_RESULT pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
