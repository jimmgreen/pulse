#include <windows.h>
#include <cstdio>
#include <string>
#include <filesystem>
#include <fstream>

// Exercise the installer function, not a copy of its start policy. No call can
// open the real SCM; the existing test executable stands in for the staged file.
namespace {
bool exists, started;
DWORD start_type, start_error, config_error, query_error, queried_state, win32_exit, service_exit, sleeps;
void WINAPI FakeWait(DWORD) { ++sleeps; }
std::wstring configured_binary;
SC_HANDLE WINAPI Manager(LPCWSTR, LPCWSTR, DWORD) { return reinterpret_cast<SC_HANDLE>(1); }
SC_HANDLE WINAPI Open(SC_HANDLE, LPCWSTR, DWORD) {
    if (exists) return reinterpret_cast<SC_HANDLE>(2);
    SetLastError(ERROR_SERVICE_DOES_NOT_EXIST);
    return nullptr;
}
SC_HANDLE WINAPI Create(SC_HANDLE, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD type, DWORD, LPCWSTR binary,
                        LPCWSTR, LPDWORD, LPCWSTR, LPCWSTR, LPCWSTR) {
    exists = true;
    start_type = type;
    configured_binary = binary;
    return reinterpret_cast<SC_HANDLE>(2);
}
BOOL WINAPI Configure(SC_HANDLE, DWORD, DWORD type, DWORD, LPCWSTR binary, LPCWSTR, LPDWORD,
                      LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR) {
    if (config_error) { SetLastError(config_error); return FALSE; }
    if (type != SERVICE_NO_CHANGE) start_type = type;
    configured_binary = binary;
    return TRUE;
}
BOOL WINAPI ConfigureExtra(SC_HANDLE, DWORD, LPVOID) { return TRUE; }
BOOL WINAPI Close(SC_HANDLE) { return TRUE; }
BOOL WINAPI Start(SC_HANDLE, DWORD, LPCWSTR*) {
    if (start_type == SERVICE_DISABLED || start_error) {
        SetLastError(start_type == SERVICE_DISABLED ? ERROR_SERVICE_DISABLED : start_error);
        return FALSE;
    }
    started = true;
    return TRUE;
}
BOOL WINAPI Query(SC_HANDLE, SC_STATUS_TYPE, LPBYTE buffer, DWORD, LPDWORD) {
    if (query_error) { SetLastError(query_error); return FALSE; }
    auto& status = *reinterpret_cast<SERVICE_STATUS_PROCESS*>(buffer);
    status.dwCurrentState = queried_state;
    status.dwWin32ExitCode = win32_exit;
    status.dwServiceSpecificExitCode = service_exit;
    return TRUE;
}
} // namespace

#include "setup_service.h"
namespace pulse::setup {
DWORD StopService(const wchar_t*, unsigned) { started = false; return ERROR_SUCCESS; }
DWORD DeleteOwnedService(const wchar_t*, const std::wstring&) { return ERROR_ACCESS_DENIED; }
}
#define OpenSCManagerW Manager
#define OpenServiceW Open
#define CreateServiceW Create
#define ChangeServiceConfigW Configure
#define ChangeServiceConfig2W ConfigureExtra
#define StartServiceW Start
#define QueryServiceStatusEx Query
#define CloseServiceHandle Close
#define Sleep FakeWait
#include <setup_dialog_bridge.cpp>

int wmain(int argc, wchar_t** argv) {
    if (argc < 1) return 2;
    const std::wstring path = argv[0];
    int failures = 0;
    const auto check = [&](const char* label, bool existing, DWORD prior, bool request_start,
                           DWORD simulated_error, DWORD expected_type, DWORD expected_error, bool expected_running) {
        exists = existing;
        started = false;
        start_type = prior;
        start_error = simulated_error;
        configured_binary.clear();
        queried_state = SERVICE_RUNNING;
        bool running = true;
        const DWORD error = pulse::setup::InstallOrUpdateDialogBrokerService(path, request_start, running);
        const bool ok = exists && start_type == expected_type && error == expected_error &&
            running == expected_running && started == expected_running && configured_binary == L"\"" + path + L"\"";
        std::printf("[%s] %s type=%lu running=%d error=%lu\n", ok ? "PASS" : "FAIL", label, start_type, running, error);
        failures += !ok;
    };
    check("disabled upgrade", true, SERVICE_DISABLED, true, 0, SERVICE_DISABLED, 0, false);
    check("manual upgrade without start", true, SERVICE_DEMAND_START, false, 0, SERVICE_DEMAND_START, 0, false);
    check("automatic upgrade", true, SERVICE_AUTO_START, true, 0, SERVICE_AUTO_START, 0, true);
    check("first install", false, SERVICE_DISABLED, true, 0, SERVICE_AUTO_START, 0, true);
    check("other start failures", true, SERVICE_AUTO_START, true, ERROR_ACCESS_DENIED, SERVICE_AUTO_START, ERROR_ACCESS_DENIED, false);
    const auto diagnose = [&](const char* label, DWORD write, DWORD start, DWORD query, DWORD state,
                              DWORD win32, DWORD service, DWORD expected, DWORD expected_sleeps, const wchar_t* step) {
        exists = true;
        started = false;
        start_type = SERVICE_AUTO_START;
        config_error = write;
        start_error = start;
        query_error = query;
        queried_state = state;
        win32_exit = win32;
        service_exit = service;
        sleeps = 0;
        pulse::setup::BrokerServiceDiagnostic detail;
        bool running = true;
        const DWORD result = pulse::setup::InstallOrUpdateDialogBrokerService(path, true, running, &detail);
        const bool ok = !running && result == expected && sleeps == expected_sleeps &&
            std::wstring(detail.step) == step && detail.win32_exit == win32 && detail.service_exit == service;
        std::printf("[%s] %s error=%lu\n", ok ? "PASS" : "FAIL", label, result);
        failures += !ok;
    };
    diagnose("1783 on configuration is not swallowed", RPC_X_BAD_STUB_DATA, 0, 0, 0, 0, 0,
             RPC_X_BAD_STUB_DATA, 0, L"ChangeServiceConfigW");
    diagnose("1783 on startup is not swallowed", 0, RPC_X_BAD_STUB_DATA, 0, 0, 0, 0,
             RPC_X_BAD_STUB_DATA, 0, L"StartServiceW");
    diagnose("state cannot be queried", 0, 0, ERROR_ACCESS_DENIED, 0, 0, 0,
             ERROR_ACCESS_DENIED, 0, L"QueryServiceStatusEx");
    diagnose("broker stops with service-specific exit", 0, 0, 0, SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, 27,
             ERROR_SERVICE_SPECIFIC_ERROR, 0, L"stopped_during_start");
    diagnose("broker stops without a reported error", 0, 0, 0, SERVICE_STOPPED, 0, 0,
             ERROR_SERVICE_NOT_ACTIVE, 0, L"stopped_during_start");
    diagnose("broker never leaves start pending", 0, 0, 0, SERVICE_START_PENDING, 0, 0,
             ERROR_SERVICE_REQUEST_TIMEOUT, 40, L"start_timeout");
    // Run full provisioning with a private filesystem root and fake SCM.
    // No production service, registration, or Common Files path is touched.
    namespace fs = std::filesystem;
    const fs::path fixture = fs::temp_directory_path() /
        (L"pulse-broker-policy-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    struct RemoveFixture { fs::path root; ~RemoveFixture() { std::error_code ec; fs::remove_all(root, ec); } } cleanup{fixture};
    fs::create_directories(fixture / L"stage");
    { std::ofstream(fixture / L"stage" / L"PulseDialogBroker.exe") << "mock broker"; }
    { std::ofstream(fixture / L"stage" / L"PulseDialogCore64.dll") << "mock core"; }
    pulse::setup::BridgeStageRequest request;
    request.app_dir = (fixture / L"app").wstring();
    request.stage_source_dir = (fixture / L"stage").wstring();
    request.bridge_root_override = (fixture / L"bridge").wstring();
    request.harden_dacl = false;
    config_error = RPC_X_BAD_STUB_DATA;
    start_error = query_error = 0;
    const auto staged = pulse::setup::ProvisionDialogBridge(request);
    const auto check_stage = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    check_stage(staged.error == RPC_X_BAD_STUB_DATA && staged.generation == 1 && staged.core64_staged &&
        std::wstring(staged.step) == L"configure_broker" && std::wstring(staged.broker.step) == L"ChangeServiceConfigW",
        "full staged bridge reports the exact SCM failure without installing");
    config_error = 0;
    queried_state = SERVICE_RUNNING;
    const auto healthy = pulse::setup::ProvisionDialogBridge(request);
    check_stage(!healthy.error && healthy.generation == 2 && healthy.service_running &&
        std::wstring(healthy.step) == L"complete", "healthy retry confirms both stages and running");
    const auto pointer = fs::path(request.bridge_root_override) / L"active-bridge.json";
    HANDLE held = CreateFileW(pointer.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const auto blocked = pulse::setup::ProvisionDialogBridge(request);
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    check_stage(held != INVALID_HANDLE_VALUE && blocked.error != ERROR_SUCCESS && blocked.generation == 3 &&
        std::wstring(blocked.step) == L"publish_active_pointer" && std::wstring(blocked.broker.step) == L"not_attempted",
        "full staging distinguishes an unpublishable pointer from SCM errors");
    return failures ? 1 : 0;
}
