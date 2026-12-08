// app_processes.cpp - see app_processes.h.
#include "host/live/app_processes.h"

#include <appmodel.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <memory>
#include <unordered_set>

namespace pulse::desktop::live {
namespace {

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

bool EqualPath(std::wstring_view a, std::wstring_view b) {
    return !a.empty() && a.size() == b.size() &&
           CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool StartsWithPath(std::wstring_view path, std::wstring_view prefix) {
    return !prefix.empty() && path.size() >= prefix.size() && EqualPath(path.substr(0, prefix.size()), prefix);
}

bool ContainsNoCase(std::wstring_view text, std::wstring_view part) {
    if (part.empty() || text.size() < part.size()) return false;
    for (size_t i = 0; i + part.size() <= text.size(); ++i)
        if (EqualPath(text.substr(i, part.size()), part)) return true;
    return false;
}

std::wstring FolderOf(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? std::wstring{} : std::wstring(path.substr(0, slash + 1));
}

std::wstring LongFolder(const std::wstring& path) {
    wchar_t stack[MAX_PATH]{};
    DWORD len = GetLongPathNameW(path.c_str(), stack, ARRAYSIZE(stack));
    if (len > 0 && len < ARRAYSIZE(stack)) return std::wstring(stack, len);
    if (len >= ARRAYSIZE(stack)) {
        std::wstring expanded(len, L'\0');
        len = GetLongPathNameW(path.c_str(), expanded.data(), len);
        if (len > 0 && len < expanded.size()) return expanded.substr(0, len);
    }
    return path;
}

std::wstring NormalizeFolder(std::wstring_view folder) {
    std::wstring normalized;
    normalized.reserve(folder.size() + 1);
    for (wchar_t ch : folder) {
        if (ch == L'/') ch = L'\\';
        if (ch == L'\\' && normalized.size() > 1 && normalized.back() == L'\\') continue;
        normalized.push_back(ch);
    }
    if (normalized.empty()) return normalized;
    if (normalized.back() != L'\\') normalized.push_back(L'\\');
    normalized = LongFolder(normalized);
    if (normalized.back() != L'\\') normalized.push_back(L'\\');
    return normalized;
}

template <typename Fn>
std::wstring QueryWin32Folder(Fn&& fn) {
    wchar_t stack[MAX_PATH]{};
    UINT len = fn(stack, ARRAYSIZE(stack));
    if (len > 0 && len < ARRAYSIZE(stack)) return NormalizeFolder(std::wstring_view(stack, len));
    if (len < ARRAYSIZE(stack)) return {};
    std::wstring path(len, L'\0');
    len = fn(path.data(), len);
    return (len > 0 && len < path.size()) ? NormalizeFolder(std::wstring_view(path).substr(0, len)) : std::wstring{};
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(id, 0, nullptr, &raw);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> guard(raw, CoTaskMemFree);
    if (FAILED(hr) || !raw) return {};
    return NormalizeFolder(raw);
}

// A program in a Steam library is a game, never a launcher's helper.
bool InGameLibrary(std::wstring_view path) { return ContainsNoCase(path, L"\\steamapps\\"); }

bool Matches(const ProcessFacts& process, std::span<const AppProcessIdentity> apps) {
    return std::any_of(apps.begin(), apps.end(), [&](const AppProcessIdentity& app) {
        if (!CanTerminateApp(app)) return false;
        if (!process.aumid.empty() && !app.aumid.empty()) return EqualPath(process.aumid, app.aumid);
        return !app.exe_path.empty() && EqualPath(process.path, app.exe_path);
    });
}

std::wstring ImagePath(HANDLE process) {
    std::wstring path(1024, L'\0');
    DWORD len = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &len)) return {};
    path.resize(len);
    return path;
}

std::wstring PackageAppId(HANDLE process) {
    wchar_t aumid[APPLICATION_USER_MODEL_ID_MAX_LENGTH]{};
    UINT32 length = ARRAYSIZE(aumid);
    return GetApplicationUserModelId(process, &length, aumid) == ERROR_SUCCESS ? std::wstring(aumid) : std::wstring{};
}

// The processes with a visible window of their own: programs the user sees, not background helpers.
std::unordered_set<DWORD> WindowedProcesses() {
    std::unordered_set<DWORD> pids;
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
            if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
            RECT rc{};
            if (!GetWindowRect(hwnd, &rc) || rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid) reinterpret_cast<std::unordered_set<DWORD>*>(param)->insert(pid);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&pids));
    return pids;
}

// The session's processes (without Pulse's own), each with an open query handle: kept open until the end, it
// keeps the PID from being reused by another process before it is ended.
struct Snapshot {
    std::vector<ProcessFacts> facts;
    std::vector<Handle> handles;
};

Snapshot TakeSnapshot(bool need_package_ids) {
    Snapshot snap;
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return snap;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0), CloseHandle);
    if (snapshot.get() == INVALID_HANDLE_VALUE) {
        snapshot.release();
        return snap;
    }
    const std::unordered_set<DWORD> windowed = WindowedProcesses();
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
        DWORD process_session = 0;
        if (entry.th32ProcessID == 0 || entry.th32ProcessID == GetCurrentProcessId() ||
            !ProcessIdToSessionId(entry.th32ProcessID, &process_session) || process_session != session)
            continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, entry.th32ProcessID), CloseHandle);
        if (!process) continue;
        ProcessFacts facts;
        facts.path = ImagePath(process.get());
        if (facts.path.empty() || IsSharedHostProgram(facts.path)) continue;
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) continue;
        facts.pid = entry.th32ProcessID;
        facts.parent = entry.th32ParentProcessID;
        facts.created = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        if (need_package_ids) facts.aumid = PackageAppId(process.get());
        facts.has_window = windowed.contains(facts.pid);
        snap.facts.push_back(std::move(facts));
        snap.handles.push_back(std::move(process));
    }
    return snap;
}

bool NeedPackageIds(std::span<const AppProcessIdentity> apps) {
    return std::any_of(apps.begin(), apps.end(), [](const AppProcessIdentity& app) { return !app.aumid.empty(); });
}

} // namespace

bool IsSharedHostProgram(std::wstring_view exe_path) {
    const size_t slash = exe_path.find_last_of(L"\\/");
    const std::wstring_view name = exe_path.substr(slash == std::wstring_view::npos ? 0 : slash + 1);
    constexpr std::wstring_view kHosts[] = {L"explorer.exe", L"ApplicationFrameHost.exe", L"RuntimeBroker.exe",
                                            L"dllhost.exe",  L"svchost.exe",              L"sihost.exe",
                                            L"ShellExperienceHost.exe", L"StartMenuExperienceHost.exe",
                                            L"SearchHost.exe", L"TextInputHost.exe", L"csrss.exe", L"dwm.exe",
                                            L"winlogon.exe", L"conhost.exe"};
    return std::any_of(std::begin(kHosts), std::end(kHosts), [&](std::wstring_view host) { return EqualPath(name, host); });
}

bool CanTerminateApp(const AppProcessIdentity& app) {
    return (!app.exe_path.empty() || !app.aumid.empty()) && (app.exe_path.empty() || !IsSharedHostProgram(app.exe_path));
}

bool IsSharedAppFolder(std::wstring_view folder) {
    const std::wstring normalized = NormalizeFolder(folder);
    if (normalized.empty() || (normalized.size() <= 3 && normalized.find(L":\\") != std::wstring::npos)) return true;
    if (normalized.starts_with(L"\\\\") && std::count(normalized.begin(), normalized.end(), L'\\') <= 4) return true;  // \\server\share\ itself
    if (StartsWithPath(normalized, QueryWin32Folder(GetSystemDirectoryW)) ||
        StartsWithPath(normalized, QueryWin32Folder(GetSystemWow64DirectoryW)))
        return true;
    if (EqualPath(normalized, QueryWin32Folder(GetWindowsDirectoryW)) ||
        EqualPath(normalized, QueryWin32Folder([](wchar_t* buf, UINT size) -> UINT { return GetTempPathW(size, buf); })))
        return true;
    const KNOWNFOLDERID shared[] = {
        FOLDERID_ProgramFiles,  FOLDERID_ProgramFilesX86, FOLDERID_ProgramFilesCommon, FOLDERID_ProgramFilesCommonX86,
        FOLDERID_Profile,       FOLDERID_Desktop,         FOLDERID_Downloads,          FOLDERID_Documents,
        FOLDERID_PublicDesktop, FOLDERID_PublicDocuments, FOLDERID_LocalAppData,       FOLDERID_RoamingAppData,
        FOLDERID_UserProgramFiles,
    };
    return std::any_of(std::begin(shared), std::end(shared), [&](const KNOWNFOLDERID& id) { return EqualPath(normalized, KnownFolder(id)); });
}

std::vector<bool> SelectAppProcesses(const std::vector<ProcessFacts>& processes, std::span<const AppProcessIdentity> apps,
                                     const std::function<bool(std::wstring_view folder)>& shared_folder) {
    std::vector<bool> selected(processes.size(), false);
    std::vector<std::wstring> folders;
    for (size_t i = 0; i < processes.size(); ++i) {
        if (!Matches(processes[i], apps)) continue;
        selected[i] = true;
        std::wstring folder = FolderOf(processes[i].path);
        if (folder.empty() || (shared_folder && shared_folder(folder))) continue;
        if (std::none_of(folders.begin(), folders.end(), [&](const std::wstring& f) { return EqualPath(f, folder); }))
            folders.push_back(std::move(folder));
    }
    const auto inside = [&](const std::wstring& path) {
        return std::any_of(folders.begin(), folders.end(),
                           [&](const std::wstring& folder) { return path.size() > folder.size() && StartsWithPath(path, folder); });
    };
    // From the app's processes down: a child started from its folder, without a window of its own, is a helper.
    bool changed;
    do {
        changed = false;
        for (size_t c = 0; c < processes.size(); ++c) {
            const ProcessFacts& child = processes[c];
            if (selected[c] || child.has_window || InGameLibrary(child.path) || !inside(child.path)) continue;
            for (size_t p = 0; p < processes.size(); ++p) {
                if (selected[p] && p != c && processes[p].pid == child.parent && child.created >= processes[p].created) {
                    selected[c] = changed = true;
                    break;
                }
            }
        }
    } while (changed);
    return selected;
}

AppTermination PlanAppTermination(std::span<const AppProcessIdentity> apps) {
    AppTermination plan;
    if (std::none_of(apps.begin(), apps.end(), CanTerminateApp)) return plan;
    const Snapshot snap = TakeSnapshot(NeedPackageIds(apps));
    const std::vector<bool> selected = SelectAppProcesses(snap.facts, apps, IsSharedAppFolder);
    for (size_t i = 0; i < snap.facts.size(); ++i) {
        if (!selected[i]) continue;
        if (Matches(snap.facts[i], apps)) ++plan.app;
        else ++plan.helpers;
    }
    return plan;
}

AppTerminationResult TerminateAppProcesses(std::span<const AppProcessIdentity> apps) {
    AppTerminationResult result;
    if (std::none_of(apps.begin(), apps.end(), CanTerminateApp)) return result;
    const Snapshot snap = TakeSnapshot(NeedPackageIds(apps));
    const std::vector<bool> selected = SelectAppProcesses(snap.facts, apps, IsSharedAppFolder);
    // The app first, so it cannot start a helper again; then its helpers.
    for (const bool app_pass : {true, false}) {
        for (size_t i = 0; i < snap.facts.size(); ++i) {
            if (!selected[i] || Matches(snap.facts[i], apps) != app_pass) continue;
            if (WaitForSingleObject(snap.handles[i].get(), 0) == WAIT_OBJECT_0) continue;  // already gone
            Handle target(OpenProcess(PROCESS_TERMINATE, FALSE, snap.facts[i].pid), CloseHandle);
            if (target && TerminateProcess(target.get(), ERROR_PROCESS_ABORTED)) ++result.ended;
            else ++result.failed;
        }
    }
    return result;
}

} // namespace pulse::desktop::live
