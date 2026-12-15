#include "setup_legacy_delivery_cleanup.h"
#include "../common/dialog_legacy_delivery.h"
#include "../common/dialog_registration_mutex.h"
#include "../dialog_launcher/managed_launch_profile.h"
#include <shlobj.h>
#include <wincrypt.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <set>
#include <vector>

namespace pulse::setup {
namespace {
namespace fs = std::filesystem;
struct Failed { DWORD error; bool busy; };
void Fail(DWORD e, bool mapped = false) {
    throw Failed{e, e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ||
        e == ERROR_USER_MAPPED_FILE || (mapped && e == ERROR_ACCESS_DENIED)};
}
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : h(value) {}
    ~Handle() { reset(); }
    Handle(Handle&& other) noexcept : h(other.h) { other.h = INVALID_HANDLE_VALUE; }
    void reset() { if (h != INVALID_HANDLE_VALUE && h) CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    Handle(const Handle&) = delete;
};
bool Equal(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}
std::wstring Final(HANDLE h) {
    std::wstring name(32768, 0);
    const auto n = GetFinalPathNameByHandleW(h, name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED);
    if (!n || n >= name.size()) Fail(ERROR_BAD_PATHNAME);
    name.resize(n);
    if (!name.starts_with(LR"(\\?\)")) Fail(ERROR_BAD_PATHNAME);
    return name.substr(4);
}
bool Below(const std::wstring& child, const std::wstring& root) {
    return Equal(child, root) || (child.size() > root.size() && child[root.size()] == L'\\' &&
        Equal(child.substr(0, root.size()), root));
}
void MediumUserOnly() {
    HANDLE raw = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw)) {
        CloseHandle(raw); Fail(ERROR_ACCESS_DENIED);
    }
    if (GetLastError() != ERROR_NO_TOKEN || !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
        Fail(ERROR_ACCESS_DENIED);
    Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD bytes = 0;
    alignas(void*) unsigned char buffer[256]{};
    if (!GetTokenInformation(raw, TokenElevation, &elevation, sizeof(elevation), &bytes) || elevation.TokenIsElevated ||
        !GetTokenInformation(raw, TokenIntegrityLevel, buffer, sizeof(buffer), &bytes)) Fail(ERROR_ACCESS_DENIED);
    auto sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
    if (!IsValidSid(sid) || !*GetSidSubAuthorityCount(sid)) Fail(ERROR_ACCESS_DENIED);
    const auto rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
    if (rid < SECURITY_MANDATORY_MEDIUM_RID || rid >= SECURITY_MANDATORY_HIGH_RID) Fail(ERROR_ACCESS_DENIED);
}
Handle Open(const fs::path& path, bool directory, DWORD access, DWORD share) {
    Handle f(CreateFileW(path.c_str(), access | FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (f.h == INVALID_HANDLE_VALUE) Fail(GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(f.h, &info)) Fail(GetLastError());
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (!directory && (info.nNumberOfLinks != 1 || (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))) ||
        !Equal(Final(f.h), path.native())) Fail(ERROR_INVALID_DATA);
    return f;
}
bool SameFile(const BY_HANDLE_FILE_INFORMATION& x, HANDLE b) {
    BY_HANDLE_FILE_INFORMATION y{};
    return GetFileInformationByHandle(b, &y) &&
        x.dwVolumeSerialNumber == y.dwVolumeSerialNumber && x.nFileIndexLow == y.nFileIndexLow &&
        x.nFileIndexHigh == y.nFileIndexHigh;
}
struct Item {
    fs::path path;
    bool directory;
    Handle stable;
    Item(const fs::path& p, bool dir) : path(p), directory(dir),
        stable(Open(p, dir, dir ? 0 : GENERIC_READ, FILE_SHARE_READ)) {}
};
std::string Read(HANDLE h, DWORD expected) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart != expected) Fail(ERROR_INVALID_DATA);
    std::string result(expected, 0);
    DWORD got = 0;
    if (!ReadFile(h, result.data(), expected, &got, nullptr) || got != expected) Fail(ERROR_READ_FAULT);
    return result;
}
void CheckWrapper(HANDLE h) {
    // Historical 1.0.60 outer launcher, NOT either version's inner pulse.exe.
    const auto bytes = Read(h, 1008128);
    constexpr BYTE expected[] = {0x47,0x4b,0x0a,0x3f,0x57,0xfb,0xa1,0x82,0x40,0xe1,0x1f,0x18,0x9a,0x26,0x05,0x2e,
        0xd5,0x8e,0xdf,0xca,0x6b,0x73,0x36,0x37,0xb5,0xbf,0x6c,0x3e,0x65,0x6e,0xd1,0xa9};
    BYTE digest[32]{}; DWORD n = sizeof(digest);
    if (!CryptHashCertificate(0, CALG_SHA_256, 0, reinterpret_cast<const BYTE*>(bytes.data()),
        static_cast<DWORD>(bytes.size()), digest, &n) || n != sizeof(expected) ||
        !std::equal(std::begin(digest), std::end(digest), std::begin(expected))) Fail(ERROR_CRC);
}
std::array<BYTE, 32> Fingerprint(HANDLE h) {
    LARGE_INTEGER zero{}, size{};
    // Both pinned releases have files under 17 MB. Bound even a raced handoff.
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 32 * 1024 * 1024 ||
        !SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) Fail(ERROR_FILE_INVALID);
    auto bytes = Read(h, static_cast<DWORD>(size.QuadPart));
    std::array<BYTE, 32> digest{};
    DWORD n = static_cast<DWORD>(digest.size());
    if (!CryptHashCertificate(0, CALG_SHA_256, 0, reinterpret_cast<const BYTE*>(bytes.data()),
            static_cast<DWORD>(bytes.size()), digest.data(), &n) || n != digest.size()) Fail(ERROR_CRC);
    return digest;
}
void CheckStreams(HANDLE h, bool directory) {
    alignas(FILE_STREAM_INFO) BYTE buffer[1024]{};
    if (!GetFileInformationByHandleEx(h, FileStreamInfo, buffer, sizeof(buffer))) {
        if (directory && GetLastError() == ERROR_HANDLE_EOF) return;
        Fail(GetLastError());
    }
    const auto* info = reinterpret_cast<const FILE_STREAM_INFO*>(buffer);
    if (info->NextEntryOffset || (info->StreamNameLength == 0 && !directory) ||
        (info->StreamNameLength != 0 && (info->StreamNameLength != 7 * sizeof(wchar_t) ||
        std::wstring_view(info->StreamName, 7) != L"::$DATA"))) Fail(ERROR_INVALID_NAME);
}
void CheckPointer(HANDLE h, const std::string& digest) {
    const auto expected = "{\"schema\":1,\"directory\":\"DialogBridge/" + digest + "\",\"manifest_sha256\":\"" + digest + "\"}\n";
    if (Read(h, static_cast<DWORD>(expected.size())) != expected) Fail(ERROR_INVALID_DATA);
}
// Resolve existing aliases (junctions and short names included); unknown/invalid
// registration data is NOT evidence that the old package is retired.
void CheckValue(HKEY hive, REGSAM view, const wchar_t* key, const wchar_t* value, const fs::path& candidate) {
    HKEY opened = nullptr;
    LONG e = RegOpenKeyExW(hive, key, 0, KEY_QUERY_VALUE | view, &opened);
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return;
    if (e) Fail(e);
    wchar_t data[32768]{};
    DWORD count = sizeof(data), type = 0;
    e = RegQueryValueExW(opened, value, nullptr, &type, reinterpret_cast<BYTE*>(data), &count);
    RegCloseKey(opened);
    if (e == ERROR_FILE_NOT_FOUND) return;
    if (e) Fail(e);
    if ((type != REG_SZ && type != REG_EXPAND_SZ) || count < sizeof(wchar_t) * 2 || count % sizeof(wchar_t) ||
        data[count / sizeof(wchar_t) - 1] || count != (wcslen(data) + 1) * sizeof(wchar_t)) Fail(ERROR_BAD_LENGTH);
    std::wstring path(data);
    if (type == REG_EXPAND_SZ) {
        DWORD n = ExpandEnvironmentStringsW(data, nullptr, 0);
        if (n < 2 || n > 32768) Fail(ERROR_BAD_PATHNAME);
        path.resize(n);
        if (ExpandEnvironmentStringsW(data, path.data(), n) != n) Fail(ERROR_BAD_PATHNAME);
        path.pop_back();
    }
    Handle file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (file.h == INVALID_HANDLE_VALUE) Fail(GetLastError());
    if (Below(Final(file.h), candidate.native())) Fail(ERROR_CURRENT_DIRECTORY);
}
void CheckRegistrations(const fs::path& candidate) {
    for (REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
        CheckValue(HKEY_CURRENT_USER, view, view == KEY_WOW64_64KEY ? L"Software\\Pulse\\DialogAuto" :
            L"Software\\Pulse\\DialogAuto32", L"DllPath", candidate);
        for (auto hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            CheckValue(hive, view, LR"(Software\Classes\CLSID\{DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}\InprocServer32)", nullptr, candidate);
            CheckValue(hive, view, LR"(Software\Classes\CLSID\{C0B4E2F3-BA21-4773-8DBA-335EC946EB8B}\InprocServer32)", nullptr, candidate);
        }
    }
}
void CheckSavedProfiles(const fs::path& local, const fs::path& candidate) {
    // Existing managed-launch sessions can still use the saved bundle even
    // after both standard COM registrations moved to the protected stub.
    const auto operations = local / L"Pulse" / L"DialogManagement" / L"operations";
    if (GetFileAttributesW(operations.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto e = GetLastError();
        if (e == ERROR_PATH_NOT_FOUND || e == ERROR_FILE_NOT_FOUND) return;
        Fail(e);
    }
    auto base = Open(operations, true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
    unsigned entries = 0;
    for (const auto& entry : fs::directory_iterator(operations)) {
        if (++entries > 512) Fail(ERROR_FILE_TOO_LARGE);
        const auto id = entry.path().filename().native();
        GUID guid{};
        if (id.size() != 38 || FAILED(CLSIDFromString(id.c_str(), &guid))) continue;
        auto op = Open(entry.path(), true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        const auto path = entry.path() / L"launch.profile";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            const auto e = GetLastError(); if (e == ERROR_FILE_NOT_FOUND) continue; Fail(e);
        }
        auto pin = Open(path, false, GENERIC_READ, FILE_SHARE_READ);
        dialog_launcher::ManagedLaunchProfile profile;
        if (const auto e = dialog_launcher::LoadProfile(path.native(), profile)) Fail(e);
        for (const auto* ref : {&profile.bundle_root, &profile.launcher, &profile.host, &profile.runtime, &profile.target}) {
            if (ref->empty()) continue;
            if (Below(*ref, candidate.native())) Fail(ERROR_CURRENT_DIRECTORY);
            Handle file(CreateFileW(ref->c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            if (file.h == INVALID_HANDLE_VALUE) {
                const auto e = GetLastError(); if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) continue;
                Fail(e);
            }
            if (Below(Final(file.h), candidate.native())) Fail(ERROR_CURRENT_DIRECTORY);
        }
    }
}
void Collect(const fs::path& p, std::vector<Item>& files, std::vector<Item>& dirs, unsigned depth = 0) {
    if (depth > 10 || files.size() + dirs.size() > 512) Fail(ERROR_FILE_TOO_LARGE);
    dirs.emplace_back(p, true);
    for (auto& entry : fs::directory_iterator(p)) {
        if (files.size() + dirs.size() >= 512) Fail(ERROR_FILE_TOO_LARGE);
        DWORD a = GetFileAttributesW(entry.path().c_str());
        if (a == INVALID_FILE_ATTRIBUTES) Fail(GetLastError());
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) Fail(ERROR_INVALID_DATA);
        if (a & FILE_ATTRIBUTE_DIRECTORY) Collect(entry.path(), files, dirs, depth + 1);
        else files.emplace_back(entry.path(), false);
    }
}
void Retire(const fs::path& local, const fs::path& dir, const fs::path& app) {
    if (Below(app.native(), dir.native()) || Below(dir.native(), app.native())) Fail(ERROR_CURRENT_DIRECTORY);
    std::vector<Item> files, dirs;
    Collect(dir, files, dirs);
    const auto bridge = dir / L"DialogBridge";
    std::array<dialog_bundle::BundleLease, 2> leases;
    for (const auto& d : dirs) {
        if (d.path.parent_path() != bridge) continue;
        bool found = false;
        for (size_t i = 0; i < leases.size(); ++i) {
            const auto arch = i ? dialog_auto::Architecture::X86 : dialog_auto::Architecture::X64;
            if (!leases[i] && dialog_auto::TryLeaseLegacyDelivery(local.native(), arch,
                    (d.path / dialog_auto::DllNameFor(arch)).native(), leases[i])) { found = true; break; }
        }
        if (!found) Fail(ERROR_INVALID_DATA);
    }
    if (!leases[0] || !leases[1]) Fail(ERROR_INVALID_DATA);
    std::set<fs::path> parents;
    unsigned outer = 0;
    for (const auto& f : files) {
        if (f.path.parent_path() == dir) {
            const auto name = f.path.filename();
            if (name == L"pulse.exe") CheckWrapper(f.stable.h);
            else if (name == L"dialog-current.json") CheckPointer(f.stable.h, leases[0].ManifestDigest());
            else if (name == L"dialog-x86-current.json") CheckPointer(f.stable.h, leases[1].ManifestDigest());
            else Fail(ERROR_INVALID_DATA);
            ++outer;
        } else if (!Below(f.path.native(), leases[0].Directory()) && !Below(f.path.native(), leases[1].Directory()))
            Fail(ERROR_INVALID_DATA);
        for (auto p = f.path.parent_path(); p != dir; p = p.parent_path()) parents.insert(p);
    }
    if (outer != 3 || std::any_of(dirs.begin(), dirs.end(), [&](auto& d){return d.path != dir && !parents.contains(d.path);}))
        Fail(ERROR_INVALID_DATA);
    for (auto& lease : leases) {
        if (const auto e = dialog_bundle::RecheckDirectory(lease)) Fail(e);
        lease = {};
    }
    struct Mutex {
        Handle handle{dialog_auto::CreateRegistrationMutex()};
        bool held = false;
        ~Mutex() { if (held) ReleaseMutex(handle.h); }
    } mutex;
    if (!mutex.handle.h) Fail(GetLastError());
    auto w = WaitForSingleObject(mutex.handle.h, 3000);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) Fail(ERROR_LOCK_VIOLATION);
    mutex.held = true;
    CheckRegistrations(dir);
    CheckSavedProfiles(local, dir);
    // Pin every verified member, then replace its read handle with an exclusive
    // handle. Recheck ID and bytes across that unavoidable share-mode handoff.
    // Neither a concurrent replacement nor a permissively shared reader passes.
    std::vector<Handle> file_locks, dir_locks;
    auto lock = [&](Item& item, std::vector<Handle>& locks) {
        BY_HANDLE_FILE_INFORMATION old{};
        if (!GetFileInformationByHandle(item.stable.h, &old)) Fail(GetLastError());
        const auto digest = item.directory ? std::array<BYTE, 32>{} : Fingerprint(item.stable.h);
        item.stable.reset();
        auto f = Open(item.path, item.directory, DELETE | (item.directory ? 0 : GENERIC_READ), 0);
        if (!SameFile(old, f.h) || (!item.directory && Fingerprint(f.h) != digest)) Fail(ERROR_FILE_INVALID);
        CheckStreams(f.h, item.directory);
        locks.push_back(std::move(f));
    };
    for (auto& d : dirs) lock(d, dir_locks);
    for (auto& f : files) lock(f, file_locks);
    // An ordinary DELETE-only open may still succeed on a mapped PE image.
    // Cancel all prior delete dispositions before closing any file in that case.
    size_t marked = 0;
    FILE_DISPOSITION_INFO remove{TRUE}, keep{FALSE};
    for (; marked < file_locks.size(); ++marked) {
        if (!SetFileInformationByHandle(file_locks[marked].h, FileDispositionInfo, &remove, sizeof(remove))) {
            const DWORD cause = GetLastError();
            bool restored = true;
            while (marked) if (!SetFileInformationByHandle(file_locks[--marked].h, FileDispositionInfo, &keep, sizeof(keep)))
                restored = false;
            if (!restored) Fail(ERROR_WRITE_FAULT);
            Fail(cause, true);
        }
    }
    file_locks.clear();
    // Reverse traversal is child first. A new/unknown directory entry can only
    // prevent removal of the nonempty container, never become a delete target.
    for (auto i = dir_locks.rbegin(); i != dir_locks.rend(); ++i) {
        if (!SetFileInformationByHandle(i->h, FileDispositionInfo, &remove, sizeof(remove))) Fail(GetLastError());
        i->reset();
    }
}
LegacyCleanupReport Run(const fs::path& local, const fs::path& app) {
    LegacyCleanupReport report;
    try {
        if (local.empty() || app.empty()) Fail(ERROR_BAD_PATHNAME);
        auto app_pin = Open(app, true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        auto local_pin = Open(local, true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        const auto base = local / L"Pulse" / L"DialogBridge";
        auto pulse_pin = Open(base.parent_path(), true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        auto bridge_pin = Open(base, true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE);
        std::vector<fs::path> candidates;
        size_t visited = 0;
        for (const auto& e : fs::directory_iterator(base)) {
            if (++visited > 4096 || candidates.size() > 32) Fail(ERROR_FILE_TOO_LARGE);
            if (dialog_auto::IsLegacyDeliveryName(e.path().filename().native())) candidates.push_back(e.path());
        }
        for (const auto& candidate : candidates) {
            try { Retire(local, candidate, app); ++report.removed; }
            catch (const Failed& f) {
                ++report.retained; report.retryable += f.busy; report.error = f.error;
            } catch (const fs::filesystem_error& e) {
                ++report.retained; report.error = static_cast<DWORD>(e.code().value());
            }
        }
    } catch (const Failed& f) {
        if (f.error != ERROR_PATH_NOT_FOUND && f.error != ERROR_FILE_NOT_FOUND) report.error = f.error;
    } catch (const fs::filesystem_error& e) { report.error = static_cast<DWORD>(e.code().value()); }
    return report;
}
}
#ifdef PULSE_LEGACY_DELIVERY_FIXTURE
LegacyCleanupReport CleanupLegacyDeliveryTree(const std::wstring& local, const std::wstring& app) {
    return Run(local, app);
}
#endif
LegacyCleanupReport CleanupLegacyDeliveriesForCurrentUser(const std::wstring& app) noexcept {
    try {
        MediumUserOnly();
        PWSTR raw = nullptr;
        const HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &raw);
        if (FAILED(result)) return {0, 0, 0, static_cast<DWORD>(result)};
        struct Free { PWSTR p; ~Free(){ CoTaskMemFree(p); } } mem{raw};
        return Run(raw, app);
    } catch (const Failed& f) { return {0, 0, 0, f.error}; }
    catch (...) { return {0, 0, 0, ERROR_NOT_ENOUGH_MEMORY}; }
}
}
