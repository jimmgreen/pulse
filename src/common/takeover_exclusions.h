// takeover_exclusions.h — programs Pulse never touches.
//
// Two sources, asked by every takeover path before it does anything to a
// process (user/admin auto-attach, the "show in folder" bootstrap and the
// COM-registered dialog DLL):
//   * built-in security software: antivirus, endpoint protection and similar
//     self-protecting clients. Injecting into them, or even opening them for
//     write access, can make them refuse to start;
//   * the user's 「不接管的软件」 list from Settings › 对话框,
//     %LOCALAPPDATA%\Pulse\dialog_takeover_exclusions.txt.
//
// Header-only on purpose: pulse.exe, PulseDialogAdminAuto.exe and the
// in-process dialog DLLs link different libraries (the DLLs have no JSON).
// The file is UTF-8 text, one program per line: "<file name>\t<full path>".
// Matching uses the executable file name, case-insensitively; the path is
// shown in Settings only. A missing file means no overrides. An unreadable policy blocks activation.
#pragma once
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::takeover_exclusions {

inline constexpr wchar_t kFileName[] = L"dialog_takeover_exclusions.txt";
inline constexpr size_t kMaxEntries = 128;
inline constexpr size_t kMaxFileBytes = 64u * 1024u;
inline constexpr size_t kMaxNameChars = 260;

struct Entry {
    std::wstring name;   // executable file name, e.g. L"Defender.exe" (the match key)
    std::wstring path;   // where it was chosen from (display only; may be empty)
};

namespace detail {
inline bool EqualNoCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
inline bool StartsWithNoCase(std::wstring_view text, std::wstring_view prefix) noexcept {
    return text.size() >= prefix.size() && EqualNoCase(text.substr(0, prefix.size()), prefix);
}
inline bool ContainsNoCase(std::wstring_view hay, std::wstring_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i)
        if (EqualNoCase(hay.substr(i, needle.size()), needle)) return true;
    return false;
}
inline std::wstring Widen(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}
inline std::string Narrow(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}
inline std::wstring_view Trim(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r')) s.remove_suffix(1);
    return s;
}
} // namespace detail

// "C:\\x\\Defender.exe" -> "Defender.exe" (also strips a \\?\ prefix's path).
inline std::wstring_view Basename(std::wstring_view path) noexcept {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

// A usable list key: a bare file name without path or control characters.
inline bool ValidName(std::wstring_view name) noexcept {
    if (name.empty() || name.size() > kMaxNameChars || name == L"." || name == L"..") return false;
    for (const wchar_t ch : name)
        if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') return false;
    return true;
}

// Keep these hosts entirely on the native route. Restrict by exact basename,
// so products with similar names and unrelated GUI processes are unaffected.
inline bool RequiresNativeDialogs(std::wstring_view image_path) noexcept {
    const auto name = Basename(image_path);
    return detail::EqualNoCase(name, L"taskmgr.exe") ||
           detail::EqualNoCase(name, L"Diablo IV.exe");
}

// AutoCAD plug-ins such as 天正 TSAVEAS (#955) wrap the file dialog in their own
// MFC flow: hook procedures, dialog templates, IFileDialog event sinks or custom
// controls. Pulse still takes over AutoCAD's plain open/save dialogs; only those
// customized dialogs stay native, decided per dialog before any UI is shown.
inline bool KeepsCustomizedDialogsNative(std::wstring_view image_path) noexcept {
    return detail::EqualNoCase(Basename(image_path), L"acad.exe");
}

inline bool CurrentProcessKeepsCustomizedDialogsNative() noexcept {
    static const bool keep = []() noexcept {
        wchar_t image[MAX_PATH * 4]{};
        const DWORD n = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(sizeof(image) / sizeof(image[0])));
        return n != 0 && n < sizeof(image) / sizeof(image[0]) &&
               KeepsCustomizedDialogsNative(std::wstring_view(image, n));
    }();
    return keep;
}

// Security software that must never be attached to or opened for writing.
// Names are matched exactly, prefixes at the start of the file name, and
// vendor folders anywhere in the path.
inline bool IsBuiltInSecuritySoftware(std::wstring_view image_path) noexcept {
    const std::wstring_view name = Basename(image_path);
    if (name.empty()) return false;
    static constexpr std::wstring_view kNames[] = {
        // Microsoft Defender / Windows Security
        L"msmpeng.exe", L"mpcmdrun.exe", L"nissrv.exe", L"mpdefendercoreservice.exe", L"msseces.exe",
        L"securityhealthsystray.exe", L"securityhealthservice.exe", L"securityhealthhost.exe",
        // Third-party clients named "Defender" (the reported case)
        L"defender.exe", L"defenderui.exe", L"defendertray.exe",
        // Huorong 火绒
        L"hipstray.exe", L"hipsmain.exe", L"hipsdaemon.exe", L"usysdiag.exe", L"wsctrlsvc.exe", L"hrsword.exe",
        // 360
        L"360tray.exe", L"360sd.exe", L"360safe.exe", L"360rp.exe", L"360rps.exe", L"zhudongfangyu.exe",
        L"360sdupd.exe", L"360safetray.exe", L"360entclient.exe",
        // Tencent 电脑管家
        L"qqpctray.exe", L"qqpcrtp.exe", L"qqpcmgr.exe", L"qqpcntray.exe", L"qqpcexternal.exe",
        // Kingsoft 毒霸, 2345
        L"kxetray.exe", L"kxescore.exe", L"kwsprotect64.exe", L"ksafetray.exe", L"2345safetray.exe", L"2345mpcsafe.exe",
        // Kaspersky, ESET, Bitdefender
        L"avp.exe", L"avpui.exe", L"ksde.exe", L"ksdeui.exe", L"ekrn.exe", L"egui.exe",
        L"bdagent.exe", L"vsserv.exe", L"bdservicehost.exe", L"seccenter.exe",
        // Norton / Symantec, McAfee, Avast, AVG, Avira
        L"norton.exe", L"nortonsecurity.exe", L"ns.exe", L"smc.exe", L"smcgui.exe",
        L"mcuicnt.exe", L"mcshield.exe", L"mfemms.exe", L"avastui.exe", L"avastsvc.exe",
        L"avgui.exe", L"avgsvc.exe", L"avira.systray.exe",
        // Malwarebytes, Sophos, Trend Micro, SentinelOne, Comodo, Webroot, G DATA
        L"mbam.exe", L"mbamtray.exe", L"mbamservice.exe", L"sophosui.exe", L"uiseagnt.exe", L"pccntmon.exe",
        L"coreserviceshell.exe", L"sentinelui.exe", L"cis.exe", L"cistray.exe", L"wrsa.exe", L"avktray.exe",
    };
    for (const auto item : kNames)
        if (detail::EqualNoCase(name, item)) return true;
    static constexpr std::wstring_view kPrefixes[] = {
        L"securityhealth", L"antimalware", L"easyanticheat", L"faceit", L"riotclient", L"valorant",
    };
    for (const auto item : kPrefixes)
        if (detail::StartsWithNoCase(name, item)) return true;
    static constexpr std::wstring_view kFolders[] = {
        L"\\Windows Defender\\", L"\\Windows Defender Advanced Threat Protection\\",
        L"\\Huorong\\", L"\\360Safe\\", L"\\360sd\\", L"\\360EntClient\\", L"\\Tencent\\QQPCMgr\\",
        L"\\Kingsoft\\Kingsoft Antivirus\\", L"\\Kaspersky Lab\\", L"\\ESET\\", L"\\Bitdefender\\",
        L"\\Norton\\", L"\\Norton Security\\", L"\\NortonLifeLock\\", L"\\Symantec\\", L"\\McAfee\\",
        L"\\AVAST Software\\", L"\\Avira\\", L"\\Malwarebytes\\", L"\\Sophos\\", L"\\Trend Micro\\",
        L"\\CrowdStrike\\", L"\\SentinelOne\\", L"\\Sangfor\\", L"\\Qianxin\\",
    };
    for (const auto item : kFolders)
        if (detail::ContainsNoCase(image_path, item)) return true;
    return false;
}

// <data_dir>\dialog_takeover_exclusions.txt; data_dir defaults to %LOCALAPPDATA%\Pulse.
inline std::wstring ListPath(std::wstring data_dir = {}) {
    if (data_dir.empty()) {
        PWSTR local = nullptr;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) || !local) {
            if (local) CoTaskMemFree(local);
            return {};
        }
        data_dir = std::wstring(local) + L"\\Pulse";
        CoTaskMemFree(local);
    }
    while (!data_dir.empty() && (data_dir.back() == L'\\' || data_dir.back() == L'/')) data_dir.pop_back();
    return data_dir.empty() ? std::wstring() : data_dir + L"\\" + kFileName;
}

inline bool Contains(const std::vector<Entry>& entries, std::wstring_view image_path_or_name) noexcept {
    const std::wstring_view name = Basename(image_path_or_name);
    if (name.empty()) return false;
    for (const auto& entry : entries)
        if (detail::EqualNoCase(entry.name, name)) return true;
    return false;
}

// Every takeover path asks this before it touches a process.
inline bool IsExcluded(std::wstring_view image_path, const std::vector<Entry>& user_list) noexcept {
    return RequiresNativeDialogs(image_path) || IsBuiltInSecuritySoftware(image_path) || Contains(user_list, image_path);
}

inline std::vector<Entry> Parse(std::string_view utf8) {
    std::vector<Entry> out;
    if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF &&
        static_cast<unsigned char>(utf8[1]) == 0xBB && static_cast<unsigned char>(utf8[2]) == 0xBF) utf8.remove_prefix(3);
    const std::wstring text = detail::Widen(utf8);
    size_t start = 0;
    while (start <= text.size() && out.size() < kMaxEntries) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        const std::wstring_view line = detail::Trim(std::wstring_view(text).substr(start, end - start));
        start = end + 1;
        if (line.empty() || line.front() == L'#') continue;
        const size_t tab = line.find(L'\t');
        const std::wstring_view name = detail::Trim(tab == std::wstring_view::npos ? line : line.substr(0, tab));
        const std::wstring_view path = tab == std::wstring_view::npos ? std::wstring_view() : detail::Trim(line.substr(tab + 1));
        if (!ValidName(name) || Contains(out, name)) continue;
        out.push_back({std::wstring(name), std::wstring(path.substr(0, 32767))});
    }
    return out;
}

inline std::string Serialize(const std::vector<Entry>& entries) {
    std::string out = "# Pulse: programs whose dialogs are never taken over. One per line: <file name><TAB><path>\r\n";
    for (const auto& entry : entries) {
        if (!ValidName(entry.name)) continue;
        std::wstring path = entry.path;
        for (auto& ch : path) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
        out += detail::Narrow(entry.name);
        if (!path.empty()) { out += '\t'; out += detail::Narrow(path); }
        out += "\r\n";
    }
    return out;
}

// Settings can show an empty list on error. Admission must distinguish a missing
// list from one whose contents could not be checked.
inline bool Load(const std::wstring& file, std::vector<Entry>& out, bool* missing = nullptr) noexcept {
    if (missing) *missing = false;
    out.clear();
    if (file.empty()) return false;
    try {
        const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (missing) *missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
            return false;
        }
        struct FileCloser {
            HANDLE handle;
            ~FileCloser() { CloseHandle(handle); }
        } closer{h};
        LARGE_INTEGER size{};
        std::string data;
        bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && static_cast<uint64_t>(size.QuadPart) <= kMaxFileBytes;
        if (ok) {
            data.resize(static_cast<size_t>(size.QuadPart));
            DWORD read = 0;
            ok = data.empty() || (ReadFile(h, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) && read == data.size());
        }
        if (!ok) return false;
        out = Parse(data);
        return true;
    } catch (...) {
        out.clear();
        return false;
    }
}

inline bool ExcludedByFile(const std::wstring& file, std::wstring_view image) noexcept {
    bool missing = false;
    std::vector<Entry> entries;
    if (!Load(file, entries, &missing)) return !missing;
    return Contains(entries, image);
}

// The thin COM entry module has no shell32 import. Callers supply the target
// user's LocalAppData rather than ever falling back to the service profile.
inline bool ExcludedInProfile(std::wstring_view local, std::wstring_view image) noexcept {
    if (local.empty() || image.empty()) return true;
    try {
        while (!local.empty() && (local.back() == L'\\' || local.back() == L'/')) local.remove_suffix(1);
        if (local.empty()) return true;
        return ExcludedByFile(std::wstring(local) + L"\\Pulse\\" + kFileName, image);
    } catch (...) {
        return true;
    }
}

inline bool Save(const std::wstring& file, const std::vector<Entry>& entries) noexcept {
    if (file.empty()) return false;
    try {
        const std::string data = Serialize(entries);
        const size_t slash = file.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            const std::wstring dir = file.substr(0, slash);
            if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
        const std::wstring tmp = file + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        const bool ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size() &&
            FlushFileBuffers(h);
        CloseHandle(h);
        if (!ok || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Adds the program at `image_path`; false when invalid, already listed or full.
inline bool Add(std::vector<Entry>& entries, std::wstring_view image_path) {
    const std::wstring_view name = Basename(image_path);
    if (!ValidName(name) || Contains(entries, name) || entries.size() >= kMaxEntries) return false;
    entries.push_back({std::wstring(name), std::wstring(image_path)});
    return true;
}

// Removes the program with this file name; false when it was not listed.
inline bool Remove(std::vector<Entry>& entries, std::wstring_view name) {
    for (auto it = entries.begin(); it != entries.end(); ++it)
        if (detail::EqualNoCase(it->name, Basename(name))) { entries.erase(it); return true; }
    return false;
}

// The list as a long-running loop sees it: rereads the file when its write
// time or size changes, checking at most once per `interval_ms`.
class Watcher {
public:
    explicit Watcher(std::wstring file = {}, ULONGLONG interval_ms = 1000) : file_(std::move(file)), interval_(interval_ms) {}
    void SetFile(std::wstring file) { file_ = std::move(file); stamped_ = false; checked_ = 0; entries_.clear(); }
    const std::wstring& File() const noexcept { return file_; }
    // True when the list was (re)read.
    bool Refresh() noexcept {
        if (file_.empty()) return false;
        const ULONGLONG now = GetTickCount64();
        if (stamped_ && now - checked_ < interval_) return false;
        checked_ = now;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        const bool present = GetFileAttributesExW(file_.c_str(), GetFileExInfoStandard, &data) != FALSE;
        const uint64_t write = present ? (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime : 0;
        const uint64_t size = present ? (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow : 0;
        if (stamped_ && present == present_ && write == write_ && size == size_) return false;
        stamped_ = true; present_ = present; write_ = write; size_ = size;
        std::vector<Entry> loaded;
        (void)Load(file_, loaded);
        entries_.swap(loaded);
        return true;
    }
    bool Matches(std::wstring_view image_path) noexcept { (void)Refresh(); return Contains(entries_, image_path); }
    // The UI may cache rows. Never reuse a stale negative decision at launch.
    bool Excludes(std::wstring_view image_path) const noexcept {
        return RequiresNativeDialogs(image_path) || IsBuiltInSecuritySoftware(image_path) ||
               ExcludedByFile(file_, image_path);
    }
    const std::vector<Entry>& Entries() const noexcept { return entries_; }

private:
    std::wstring file_;
    ULONGLONG interval_ = 1000, checked_ = 0;
    uint64_t write_ = 0, size_ = 0;
    bool present_ = false, stamped_ = false;
    std::vector<Entry> entries_;
};

} // namespace pulse::takeover_exclusions
