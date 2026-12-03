#include <windows.h>
#include <cstdio>
#include <string>

// Exercise the installer function, not a copy of its start policy. No call can
// open the real SCM; the existing test executable stands in for the staged file.
namespace {
bool exists, started;
DWORD start_type, start_error;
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
    reinterpret_cast<SERVICE_STATUS_PROCESS*>(buffer)->dwCurrentState = started ? SERVICE_RUNNING : SERVICE_STOPPED;
    return TRUE;
}
} // namespace

#include "setup_service.h"
namespace pulse::setup { DWORD StopService(const wchar_t*, unsigned) { started = false; return ERROR_SUCCESS; } }
#define OpenSCManagerW Manager
#define OpenServiceW Open
#define CreateServiceW Create
#define ChangeServiceConfigW Configure
#define ChangeServiceConfig2W ConfigureExtra
#define StartServiceW Start
#define QueryServiceStatusEx Query
#define CloseServiceHandle Close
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
    return failures ? 1 : 0;
}
