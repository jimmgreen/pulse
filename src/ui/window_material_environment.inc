// Shared popup policy and diagnostics. Also built by the standalone GDI companion,
// which has no app renderer or D2D compositor to register.
#include "high_contrast_state.h"
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
namespace pulse::ui {
namespace {
void AppendMaterialLog(const char* line) {
    static const std::wstring path = []() -> std::wstring {
        wchar_t dir[MAX_PATH]{};
        const DWORD count = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
        if (!count || count >= MAX_PATH) return {};
        std::wstring folder = std::wstring(dir) + L"\\Pulse";
        CreateDirectoryW(folder.c_str(), nullptr);
        return folder + L"\\material.log";
    }();
    if (path.empty()) return;
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    CloseHandle(file);
}
} // namespace

void LogWindowMaterial(const char* fmt, ...) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[1024];
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (n < 0) return;
    char out[1200];
    sprintf_s(out, "%02u:%02u:%02u.%03u %s\n", st.wHour, st.wMinute, st.wSecond,
              st.wMilliseconds, line);
    AppendMaterialLog(out);
    OutputDebugStringA(out);
    fputs(out, stderr);
    fflush(stderr);
}

bool SystemAllowsPopupAcrylic() noexcept {
    if (IsHighContrast()) return false;
    DWORD transparency = 1;
    DWORD size = sizeof(transparency);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &transparency,
                     &size) == ERROR_SUCCESS && transparency == 0)
        return false;
    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power) && power.SystemStatusFlag == 1) return false;
    return true;
}
} // namespace pulse::ui
