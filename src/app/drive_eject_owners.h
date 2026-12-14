#pragma once
#include "drive_verbs.h"
#include <algorithm>
#include <memory>

namespace pulse::app::eject_detail {

inline bool SameUser(HANDLE process) {
    struct UserBuffer { alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{}; };
    const auto user = [](HANDLE target, UserBuffer& buffer) -> PSID {
        HANDLE token{};
        if (!OpenProcessToken(target, TOKEN_QUERY, &token)) return nullptr;
        DWORD length{};
        const BOOL ok = GetTokenInformation(token, TokenUser, buffer.data, sizeof(buffer.data), &length);
        CloseHandle(token);
        return ok ? reinterpret_cast<TOKEN_USER*>(buffer.data)->User.Sid : nullptr;
    };
    UserBuffer self{}, other{};
    const auto a = user(GetCurrentProcess(), self), b = user(process, other);
    return a && b && EqualSid(a, b);
}

// A name or an event alone is not authority to end a process. Require a live
// same-user instance that predates the request. Never offer the desktop shell.
inline bool MayEnd(ops::LockOwner& owner, ULONGLONG since) {
    const auto pid = owner.pid;
    if (pid <= 4 || pid == GetCurrentProcessId() || owner.image_name.empty()) return false;
    DWORD session{}, own_session{};
    if (!ProcessIdToSessionId(pid, &session) || !session ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || session != own_session) return false;
    std::unique_ptr<void, decltype(&CloseHandle)> process(
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid), CloseHandle);
    FILETIME end{}, kernel{}, user{};
    BOOL critical = TRUE;
    if (!process || WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT ||
        !GetProcessTimes(process.get(), &owner.start_time, &end, &kernel, &user) ||
        !IsProcessCritical(process.get(), &critical) || critical || !SameUser(process.get())) return false;
    const auto start = (static_cast<ULONGLONG>(owner.start_time.dwHighDateTime) << 32) | owner.start_time.dwLowDateTime;
    if (!start || start > since) return false;
    wchar_t image[MAX_PATH]{}, windows[MAX_PATH]{}, self[MAX_PATH]{};
    DWORD size = ARRAYSIZE(image);
    if (!QueryFullProcessImageNameW(process.get(), 0, image, &size) ||
        !GetWindowsDirectoryW(windows, ARRAYSIZE(windows)) || !GetModuleFileNameW(nullptr, self, ARRAYSIZE(self))) return false;
    const auto* leaf = wcsrchr(image, L'\\');
    const auto* base = wcsrchr(self, L'\\');
    if (!leaf || !base || _wcsicmp(leaf + 1, owner.image_name.c_str()) != 0 ||
        !_wcsnicmp(self, image, base - self + 1)) return false;
    if (_wcsicmp(leaf + 1, L"explorer.exe") == 0) {
        DWORD desktop{}, tray{};
        GetWindowThreadProcessId(GetShellWindow(), &desktop);
        GetWindowThreadProcessId(FindWindowW(L"Shell_TrayWnd", nullptr), &tray);
        return desktop && tray && pid != desktop && pid != tray &&
            _wcsicmp(image, (std::wstring(windows) + L"\\explorer.exe").c_str()) == 0;
    }
    return _wcsnicmp(windows, image, wcslen(windows)) != 0;
}

inline bool SameOwner(const ops::LockOwner& a, const ops::LockOwner& b) {
    return a.closable && b.closable && a.pid && a.pid == b.pid &&
        (a.start_time.dwLowDateTime || a.start_time.dwHighDateTime) &&
        CompareFileTime(&a.start_time, &b.start_time) == 0 && _wcsicmp(a.image_name.c_str(), b.image_name.c_str()) == 0;
}

inline bool SameDevice(const DriveEjectRetry& retry, const DriveVerbResult& current) {
    return !retry.device.empty() && !retry.volume.empty() &&
        !_wcsicmp(retry.device.c_str(), current.device.c_str()) && !_wcsicmp(retry.volume.c_str(), current.volume.c_str());
}

// The first action after confirmation is a fresh, normal safe-removal request.
// If the blocker has gone or changed, the old selection no longer applies.
template<class Request, class Wait>
DWORD RemoveWithRetry(DriveVerbResult& result, const DriveEjectRetry& retry, Request request, Wait wait) {
    const DWORD error = request();
    if (error != ERROR_DEVICE_IN_USE || result.device.empty() || result.volume.empty()) return error;
    if (retry.end_owner) {
        if (!SameDevice(retry, result)) return ERROR_MEDIA_CHANGED;
        const auto match = std::find_if(result.owners.begin(), result.owners.end(),
            [&](const auto& owner) { return SameOwner(retry.selected, owner); });
        if (match == result.owners.end()) return error;
        result.end_error = retry.end_owner(*match);
        if (result.end_error) {
            result.veto_name = match->image_name + L" (PID " + std::to_wstring(match->pid) + L")";
            return error;
        }
    } else if (result.block != EjectBlock::Explorer && result.block != EjectBlock::Pending &&
               result.block != EjectBlock::Handles) {
        return error;
    }
    wait();
    result.owners.clear();
    result.veto_name.clear();
    result.block = EjectBlock::None;
    return request();
}
} // namespace pulse::app::eject_detail
