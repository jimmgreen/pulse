#include "../app/shell_integration_registry.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <aclapi.h>

namespace {
#ifdef PULSE_INTEGRATION_TEST
int writes = 0;
bool FailEnableAndRollback(const std::wstring&, const std::wstring&) {
    ++writes;
    return writes != 4 && writes != 5;
}
struct InterruptedUpgrade {};
bool InterruptUpgrade(const std::wstring&, const std::wstring&) {
    if (++writes == 3) throw InterruptedUpgrade{};
    return true;
}
bool FailRepairAndRollback(const std::wstring&, const std::wstring&) {
    ++writes;
    return writes != 3 && writes != 4;
}
#endif
int failures = 0;
void Check(bool ok, const char* label) { std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }
struct Value { bool exists = false; DWORD type = REG_NONE; std::vector<BYTE> bytes; bool operator==(const Value&) const = default; };
Value Read(const std::wstring& path, const wchar_t* name = L"") {
    Value v; HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return v;
    DWORD size = 0;
    if (RegQueryValueExW(key, name, nullptr, &v.type, nullptr, &size) == ERROR_SUCCESS) {
        v.bytes.resize(size);
        v.exists = RegQueryValueExW(key, name, nullptr, &v.type, v.bytes.data(), &size) == ERROR_SUCCESS;
    }
    RegCloseKey(key); return v;
}
bool Set(const std::wstring& path, const wchar_t* name, const std::wstring& text, DWORD type = REG_SZ,
         HKEY root = HKEY_CURRENT_USER) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const bool ok = RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE*>(text.c_str()), static_cast<DWORD>((text.size()+1)*sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(key); return ok;
}
bool SetDword(const std::wstring& path, const wchar_t* name, DWORD number) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const bool ok = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&number), sizeof(number)) == ERROR_SUCCESS;
    RegCloseKey(key); return ok;
}
// Snapshot v1 stores magic/count, then before/written pairs of flags/type/byte-count/payload.
// Reproduce an actual old build: keep its original before value and set written[0]
// to the same legacy command that is currently installed.
bool SetLegacySnapshotCommand(const std::wstring& path, const Value& command) {
    Value snapshot = Read(path, L"Snapshot");
    if (!snapshot.exists || snapshot.type != REG_BINARY || snapshot.bytes.size() < 20) return false;
    DWORD before_size = 0;
    std::memcpy(&before_size, snapshot.bytes.data() + 16, sizeof(before_size));
    const size_t written = 20 + static_cast<size_t>(before_size);
    if (written > snapshot.bytes.size() || snapshot.bytes.size() - written < 12) return false;
    DWORD old_size = 0;
    std::memcpy(&old_size, snapshot.bytes.data() + written + 8, sizeof(old_size));
    const size_t payload = written + 12;
    if (old_size > snapshot.bytes.size() - payload) return false;
    const DWORD flags = 3, size = static_cast<DWORD>(command.bytes.size());
    std::memcpy(snapshot.bytes.data() + written, &flags, sizeof(flags));
    std::memcpy(snapshot.bytes.data() + written + 4, &command.type, sizeof(command.type));
    std::memcpy(snapshot.bytes.data() + written + 8, &size, sizeof(size));
    snapshot.bytes.erase(snapshot.bytes.begin() + payload, snapshot.bytes.begin() + payload + old_size);
    snapshot.bytes.insert(snapshot.bytes.begin() + payload, command.bytes.begin(), command.bytes.end());
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    const bool ok = RegSetValueExW(key, L"Snapshot", 0, REG_BINARY, snapshot.bytes.data(),
                                  static_cast<DWORD>(snapshot.bytes.size())) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}
void Clear() { RegDeleteTreeW(HKEY_CURRENT_USER, L"Software"); }
bool KeyExists(const std::wstring& path) {
    HKEY key = nullptr;
    const LONG status = RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &key);
    if (key) RegCloseKey(key);
    return status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND;
}
void DeleteValue(const std::wstring& path, const wchar_t* name) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, name);
        RegCloseKey(key);
    }
}
void SetLegacyOrphans() {
    for (const auto* group : {L"Directory", L"Drive"}) {
        const auto shell = std::wstring(L"Software\\Classes\\") + group + L"\\shell";
        Set(shell, L"", L"open");
        Set(shell + L"\\open", L"DelegateExecute", L"");
    }
    Set(L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell\\opennewwindow\\command", L"DelegateExecute", L"");
    Set(L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell", L"", L"open");
    Set(L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell\\open\\command", L"DelegateExecute", L"");
}
}

namespace {
// Recreate the original 3-pair format from a clean registration. These extra
// pairs have absent values (no payload bytes) on both sides.
bool UsePreMarkerSnapshot(const std::wstring& key) {
    auto entry = Read(key, L"Snapshot");
    if (entry.type != REG_BINARY || entry.bytes.size() < 8) return false;
    DWORD count = 0;
    std::memcpy(&count, entry.bytes.data() + 4, sizeof(count));
    constexpr DWORD original = 3;
    if (count <= original) return false;
    const size_t extra = (count - original) * 6ull * sizeof(DWORD);
    if (entry.bytes.size() < extra + 8) return false;
    entry.bytes.resize(entry.bytes.size() - extra);
    std::memcpy(entry.bytes.data() + 4, &original, sizeof(original));
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Snapshot", REG_BINARY,
                           entry.bytes.data(), static_cast<DWORD>(entry.bytes.size())) == ERROR_SUCCESS;
}

int TestDesktopNamespaces(HKEY classes) {
    using namespace pulse::app;
    const std::wstring exe = L"F:\\Pulse test\\pulse.exe", next = L"D:\\Pulse next\\pulse.exe";
    for (const auto kind : {ShellIntegrationKind::ThisPc, ShellIntegrationKind::RecycleBin}) {
        const bool pc = kind == ShellIntegrationKind::ThisPc;
        std::printf("[CASE] %s\n", pc ? "This PC" : "Recycle Bin");
        const std::wstring shell = pc ? L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell" :
                                        L"Software\\Classes\\CLSID\\{645FF040-5081-101B-9F08-00AA002F954E}\\shell";
        const auto verb = shell + L"\\open", command = verb + L"\\command";
        const auto backup = std::wstring(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\") + (pc ? L"ThisPc" : L"RecycleBin");
        const auto set = [&](bool on) { return ApplyShellIntegration(kind, exe, on); };
        const auto active = [&] { return ReadShellIntegration(kind, exe); };
        constexpr auto marker = L"ProgrammaticAccessOnly";
        Clear();
        Check(Set(shell, L"", L"none") && Set(verb, marker, L"") &&
              SetDword(verb, L"HideBasedOnVelocityId", 0x10203040) &&
              Set(verb, L"AppliesTo", L"%fixture%", REG_EXPAND_SZ), "seed typed hidden desktop verb");
        const auto original = Read(shell), hidden = Read(verb, marker), velocity = Read(verb, L"HideBasedOnVelocityId");
        const auto filter = Read(verb, L"AppliesTo");
        Check(set(true) && active() && !Read(verb, marker).exists &&
              !Read(verb, L"HideBasedOnVelocityId").exists && !Read(verb, L"AppliesTo").exists,
              "desktop open becomes available after removing its hidden markers");
        const auto saved = Read(backup, L"Snapshot");
        Check(set(true) && Read(backup, L"Snapshot") == saved && set(false) && !active() && Read(shell) == original &&
              Read(verb, marker) == hidden && Read(verb, L"HideBasedOnVelocityId") == velocity &&
              Read(verb, L"AppliesTo") == filter && !Read(command).exists && !KeyExists(backup),
              "idempotent retry preserves typed originals, restores the default and drops the backup");
        Clear();
        Check(SetDword(verb, L"CommandFlags", 0x28), "seed hidden command with unrelated flags");
        const auto original_flags = Read(verb, L"CommandFlags");
        Check(set(true) && active(), "hidden command is enabled");
        const auto visible_flags = Read(verb, L"CommandFlags");
        Check(SetDword(verb, L"CommandFlags", 0x20) && visible_flags == Read(verb, L"CommandFlags") &&
              set(true) && PrepareShellIntegrationUpgrade(kind, exe) && UpgradeShellIntegration(kind, exe, next) &&
              ReadShellIntegration(kind, next) && ApplyShellIntegration(kind, next, false) &&
              original_flags == Read(verb, L"CommandFlags"), "clear only the hidden bit and restore all flags after move");
        Clear();
        Check(set(true) && UsePreMarkerSnapshot(backup) && SetDword(verb, L"CommandFlags", 0x28) &&
              !active() && ReconcileLegacyNamespaceOpen(kind, exe) && Read(verb, L"CommandFlags") == visible_flags,
              "legacy registration with only hidden CommandFlags is detected and repaired");
        Check(SetDword(verb, L"CommandFlags", 0x40), "external tool updates command flags");
        const auto later_flags = Read(verb, L"CommandFlags");
        Check(set(false) && later_flags == Read(verb, L"CommandFlags"), "preserve flags modified after registration");
        for (const auto name : {marker, L"LegacyDisable", L"NeverDefault", L"Extended", L"OnlyInBrowserWindow",
                                L"AppliesTo", L"HideBasedOnVelocityId"}) {
            Clear();
            Check(set(true) && Set(verb, name, L"external") && !active() && HasShellIntegrationOwnership(kind, exe) &&
                  !ReconcileLegacyNamespaceOpen(kind, exe) && Read(verb, name).exists,
                  "marker drift is detected without re-enabling it on startup");
            const auto external = Read(verb, name);
            Check(set(true) && active() && Set(verb, name, L"later") && Read(verb, name) != external &&
                  set(false) && Read(verb, name).exists && Read(verb, name) != external,
                  "disable keeps the later third-party marker");
        }
        Clear();
        Check(set(true) && UsePreMarkerSnapshot(backup) && Set(verb, marker, L"") &&
              !ReconcileLegacyNamespaceOpen(kind, next) && !active() && ReconcileLegacyNamespaceOpen(kind, exe) &&
              active() && !ReconcileLegacyNamespaceOpen(kind, exe) && set(false) && Read(verb, marker) == hidden,
              "one-time migration requires the exact old owner, then restores its marker on disable");
        Clear();
        Check(set(true) && UsePreMarkerSnapshot(backup) && Set(verb, marker, L"") &&
              Set(command, L"", L"external.exe"), "seed replaced desktop command");
        const auto other = Read(command);
        Check(!ReconcileLegacyNamespaceOpen(kind, exe) && set(false) && Read(command) == other &&
              Read(verb, marker) == hidden, "neither startup nor disable modifies a replacement handler");
        Clear();
        Check(set(true) && UsePreMarkerSnapshot(backup) && Set(verb, marker, L"") &&
              set(false) && Read(verb, marker) == hidden && !Read(command).exists,
              "disabling an old three-entry registration never consumes an untracked marker");
        Clear();
        Check(set(true) && UsePreMarkerSnapshot(backup) && Set(verb, marker, L""), "seed installer upgrade");
        const auto v1 = Read(backup, L"Snapshot");
        Check(PrepareShellIntegrationUpgrade(kind, exe) && Read(backup, L"Snapshot") == v1 &&
              UpgradeShellIntegration(kind, exe, next) && ReadShellIntegration(kind, next) &&
              ApplyShellIntegration(kind, next, false) && Read(verb, marker) == hidden && !Read(command).exists,
              "legacy installer handoff keeps its old proof readable and restores markers after a move");
        Clear();
        Check(Set(verb, marker, L"") && set(true) && PrepareShellIntegrationUpgrade(kind, exe) &&
              UpgradeShellIntegration(kind, exe, next) && ReadShellIntegration(kind, next) &&
              ApplyShellIntegration(kind, next, false) && Read(verb, marker) == hidden,
              "moving a repaired registration keeps the pre-Pulse hidden state");
        Clear();
        Check(Set(backup, L"Snapshot", L"damaged", REG_BINARY) && Set(verb, marker, L"") &&
              !ReconcileLegacyNamespaceOpen(kind, exe) && !set(true) &&
              LastShellIntegrationFailure().kind == ShellIntegrationFailureKind::BadBackup &&
              Read(verb, marker) == hidden && !Read(command).exists, "unreadable snapshot blocks marker edits");
#ifdef PULSE_INTEGRATION_TEST
        Clear();
        Check(Set(shell, L"", L"none") && Set(verb, marker, L"") && Set(verb, L"Extended", L""),
              "seed failed marker write");
        SetIntegrationWriteHookForTesting(+[](const std::wstring&, const std::wstring& name) { return name != L"Extended"; });
        const bool failed = !set(true);
        SetIntegrationWriteHookForTesting(nullptr);
        Check(failed && !active() && Read(verb, marker) == hidden && Read(verb, L"Extended").exists &&
              Read(shell) == original && !Read(command).exists && !Read(backup, L"Snapshot").exists,
              "failed marker removal rolls back the command and earlier marker edits");
        Check(set(true), "retry after rollback succeeds");
        SetIntegrationWriteHookForTesting(+[](const std::wstring&, const std::wstring& name) { return name != L"ProgrammaticAccessOnly"; });
        const bool interrupted = !set(false);
        SetIntegrationWriteHookForTesting(nullptr);
        Check(interrupted && Read(command).exists && Read(backup, L"Snapshot").exists &&
              set(false) && Read(verb, marker) == hidden && !Read(command).exists,
              "failed restore keeps the command and proof until retry succeeds");
#endif
        Clear();
        const auto merged = verb.substr(std::size(L"Software\\Classes\\") - 1);
        Check(Set(merged, marker, L"", REG_SZ, classes) && !set(true) && !active() &&
              LastShellIntegrationFailure().name == marker && !Read(verb, marker).exists,
              "an inherited hidden marker cannot be reported as effective");
        Check(RegDeleteKeyValueW(classes, merged.c_str(), marker) == ERROR_SUCCESS &&
              active() && set(false), "removing the inherited restriction unblocks the registration");
    }
    return failures ? 1 : 0;
}

int TestPrivateRegistry(const wchar_t* user_file, const wchar_t* machine_file, bool namespaces) {
    using namespace pulse::app;
    struct PrivateRoots {
        HKEY user = nullptr, machine = nullptr;
        bool user_override = false, machine_override = false, classes_override = false;
        ~PrivateRoots() {
            if (classes_override) RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
            if (machine_override) RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
            if (user_override) RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
            if (machine) RegCloseKey(machine);
            if (user) RegCloseKey(user);
        }
    } roots;
    if (GetFileAttributesW(user_file) != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(machine_file) != INVALID_FILE_ATTRIBUTES ||
        CompareStringOrdinal(user_file, -1, machine_file, -1, TRUE) == CSTR_EQUAL) return 2;
    if (RegLoadAppKeyW(user_file, &roots.user, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0) != ERROR_SUCCESS ||
        RegLoadAppKeyW(machine_file, &roots.machine, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0) != ERROR_SUCCESS) return 3;
    // Write sentinels via the private handles, never via a predefined root.
    const auto sentinel = std::wstring(L"PulsePrivateHive-") + std::to_wstring(GetCurrentProcessId());
    if (!Set(sentinel, L"User", L"private", REG_SZ, roots.user) ||
        !Set(sentinel, L"Machine", L"private", REG_SZ, roots.machine)) return 4;
    roots.user_override = RegOverridePredefKey(HKEY_CURRENT_USER, roots.user) == ERROR_SUCCESS;
    roots.machine_override = RegOverridePredefKey(HKEY_LOCAL_MACHINE, roots.machine) == ERROR_SUCCESS;
    HKEY marker = nullptr;
    const bool machine_redirected = roots.machine_override &&
        RegOpenKeyExW(HKEY_LOCAL_MACHINE, sentinel.c_str(), 0, KEY_READ, &marker) == ERROR_SUCCESS;
    if (marker) RegCloseKey(marker);
    if (!roots.user_override || !machine_redirected || !Read(sentinel, L"User").exists) return 5;
    if (namespaces) {
        roots.classes_override = RegOverridePredefKey(HKEY_CLASSES_ROOT, roots.machine) == ERROR_SUCCESS;
        if (!roots.classes_override) return 6;
        return TestDesktopNamespaces(roots.machine);
    }

    const auto folders = ShellIntegrationKind::Folders;
    const auto explore_kind = ShellIntegrationKind::DirectoryExplore;
    const auto directory = ShellIntegrationKind::Directory;
    const std::wstring exe = L"D:\\pulse-fixture\\pulse.exe", next = L"D:\\pulse-fixture-next\\pulse.exe";
    const std::wstring shell = L"Software\\Classes\\Directory\\shell";
    const std::wstring explore = shell + L"\\explore", explore_command = explore + L"\\command";
    const std::wstring open = shell + L"\\open\\command";
    const std::wstring inherited = L"Software\\Classes\\Folder\\shell\\explore\\command";
    const std::wstring backups = L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\";
    const std::wstring stock = L"{11dbb47c-a525-400b-9e80-a54615a090c0}";

    Check(!ApplyShellIntegration(explore_kind, exe, true) && !Read(explore_command).exists,
          "requires active standard Directory takeover");
    Check(ApplyShellIntegration(directory, exe, true) &&
          ApplyShellIntegration(ShellIntegrationKind::Drive, exe, true) && ReadShellIntegration(folders, exe)
          && !ReadShellIntegration(explore_kind, exe) && !Read(explore_command).exists,
          "older registrations begin without the new companion");
    const auto open_before = Read(open), default_before = Read(shell);
    const auto snapshot_before = Read(backups + L"Directory", L"Snapshot");
    Check(!ApplyShellIntegration(explore_kind, exe, true, true), "upgrade flag does not opt in");
    Check(Set(explore_command, L"", L"other manager") &&
          !ApplyShellIntegration(explore_kind, exe, true), "reject foreign user Directory explore");
    RegDeleteTreeW(HKEY_CURRENT_USER, explore.c_str());
    Check(Set(inherited, L"DelegateExecute", stock) &&
          !ApplyShellIntegration(explore_kind, exe, true), "reject inherited user Folder explore");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Folder");
    Check(Set(inherited, L"", L"other manager", REG_SZ, HKEY_LOCAL_MACHINE) &&
          !ApplyShellIntegration(explore_kind, exe, true), "reject foreign machine Folder explore");
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Folder");
    Check(Set(explore_command, L"DelegateExecute", stock, REG_SZ, HKEY_LOCAL_MACHINE),
          "set machine stock delegate in private hive");
#ifdef PULSE_INTEGRATION_TEST
    SetIntegrationWriteHookForTesting([](const std::wstring& key, const std::wstring& value) {
        return key.find(L"Directory\\shell\\explore") == std::wstring::npos || value != L"ProgrammaticAccessOnly";
    });
    const bool write_failed = !ApplyShellIntegration(explore_kind, exe, true);
    SetIntegrationWriteHookForTesting(nullptr);
    Check(write_failed && !Read(explore_command).exists && !HasShellIntegrationOwnership(explore_kind, exe),
          "failed write rolls back independently");
#endif
    Check(ApplyShellIntegration(explore_kind, exe, true) && ReadShellIntegration(explore_kind, exe) &&
          HasShellIntegrationOwnership(explore_kind, exe) && Read(explore_command) == open_before &&
          Read(explore, L"ProgrammaticAccessOnly").exists && Read(shell) == default_before &&
          Read(backups + L"Directory", L"Snapshot") == snapshot_before && !Read(inherited).exists,
          "explicit opt-in adds only the programmatic verb and separate ownership");
    const auto existing = Read(backups + L"DirectoryExplore", L"Snapshot");
    Check(ApplyShellIntegration(explore_kind, exe, true) && existing.exists &&
          Read(backups + L"DirectoryExplore", L"Snapshot") == existing, "repeat enable keeps snapshot");
    Check(PrepareShellIntegrationUpgrade(directory, exe) && UpgradeShellIntegration(directory, exe, next) &&
          ReadShellIntegration(explore_kind, next) && !ReadShellIntegration(explore_kind, exe),
          "installer Directory update brings existing optional verb forward");
    Check(ApplyShellIntegration(folders, next, false) && !Read(explore_command).exists &&
          !Read(explore, L"ProgrammaticAccessOnly").exists, "turning off folders releases optional verb");
    Check(ApplyShellIntegration(folders, exe, true) && ApplyShellIntegration(explore_kind, exe, true) &&
          PrepareShellIntegrationUpgrade(directory, exe), "prepare optional ownership for upgrade recovery");
#ifdef PULSE_INTEGRATION_TEST
    SetIntegrationWriteHookForTesting([](const std::wstring& key, const std::wstring& value) {
        if (key.find(L"Directory\\shell\\explore\\command") != std::wstring::npos && value.empty())
            throw InterruptedUpgrade{};
        return true;
    });
    bool interrupted = false;
    try { UpgradeShellIntegration(directory, exe, next); }
    catch (const InterruptedUpgrade&) { interrupted = true; }
    SetIntegrationWriteHookForTesting(nullptr);
    Check(interrupted && Read(backups + L"DirectoryExplore", L"UpgradeJournal").exists &&
          UpgradeShellIntegration(directory, exe, next) && ReadShellIntegration(explore_kind, next) &&
          !Read(backups + L"DirectoryExplore", L"UpgradeJournal").exists,
          "interrupted optional rebind resumes from its durable journal");
#else
    Check(UpgradeShellIntegration(directory, exe, next), "prepare next installation");
#endif
    DeleteValue(open, L"");
    Check(PrepareShellIntegrationUpgrade(explore_kind, next) &&
          UpgradeShellIntegration(explore_kind, next, exe) &&
          !Read(explore_command).exists && !Read(open).exists,
          "orphan-only installer cleanup never recreates a base association");
    Clear();
    Check(ApplyShellIntegration(folders, exe, true) && ApplyShellIntegration(explore_kind, exe, true) &&
          Set(explore_command, L"", L"another app") && SetDword(explore_command, L"DelegateExecute", 77),
          "write synthetic competing owner");
    const auto foreign_command = Read(explore_command), foreign_delegate = Read(explore_command, L"DelegateExecute");
    Check(!ApplyShellIntegration(explore_kind, exe, true) &&
          ApplyShellIntegration(folders, exe, false) &&
          Read(explore_command) == foreign_command &&
          Read(explore_command, L"DelegateExecute") == foreign_delegate,
          "foreign anchor and data survive enable and restore");
    Clear();
    Check(!ReconcileFolderExploreOnce(exe) && !Read(explore_command).exists,
          "startup without base takeover cannot add Explore");
    Check(ApplyShellIntegration(directory, exe, true) && ReconcileFolderExploreOnce(exe) &&
          ReadShellIntegration(explore_kind, exe) && !ReconcileFolderExploreOnce(exe),
          "startup upgrades older enabled profile once");
    DeleteValue(explore_command, L"");
    Check(!ReconcileFolderExploreOnce(exe) && !Read(explore_command).exists &&
          ApplyShellIntegration(folders, exe, true) && !Read(explore_command).exists &&
          UpgradeShellIntegration(directory, exe, next) && !Read(explore_command).exists,
          "explicit retry/startup and non-prepared move do not reclaim lost ownership");
    Clear();
    Check(Set(explore_command, L"", L"foreign") &&
          ApplyShellIntegration(folders, exe, true) && ReadShellIntegration(folders, exe) &&
          !ReadShellIntegration(explore_kind, exe) &&
          LastShellIntegrationFailure().kind == ShellIntegrationFailureKind::None &&
          !ReconcileFolderExploreOnce(exe),
          "foreign Explore is not a failure of the combined switch");
    RegDeleteTreeW(HKEY_CURRENT_USER, explore.c_str());
    Check(!ReconcileFolderExploreOnce(exe) &&
          ApplyShellIntegration(folders, exe, true) && ReadShellIntegration(explore_kind, exe),
          "startup does not retry the skipped takeover; explicit user reconcile can");
    Check(ApplyShellIntegration(folders, exe, false) && !Read(explore_command).exists,
          "combined switch rolls back the claimed Explore verb on disable");
#ifdef PULSE_INTEGRATION_TEST
    Clear();
    SetIntegrationWriteHookForTesting([](const std::wstring& key, const std::wstring& value) {
        return key.find(L"Directory\\shell\\explore") == std::wstring::npos || value != L"ProgrammaticAccessOnly";
    });
    const bool main_ok = ApplyShellIntegration(folders, exe, true);
    SetIntegrationWriteHookForTesting(nullptr);
    Check(main_ok && ReadShellIntegration(folders, exe) && !Read(explore_command).exists &&
          LastShellIntegrationFailure().kind == ShellIntegrationFailureKind::None &&
          ApplyShellIntegration(folders, exe, true) && ReadShellIntegration(explore_kind, exe),
          "optional write failure leaves main state on and permits explicit retry");
#endif
    Clear();
    Check(ApplyShellIntegration(folders, exe, true) &&
          Set(explore_command, L"", L"\"" + exe + L"\" --different %1"),
          "simulate another app changing arguments to the same executable");
    const auto changed_args = Read(explore_command);
    Check(ApplyShellIntegration(folders, exe, false) && Read(explore_command) == changed_args &&
          !Read(open).exists, "disable reports success and preserves a changed command with same executable");
    return failures ? 1 : 0;
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && std::wstring(argv[1]) == L"--directory-explore-private")
        return TestPrivateRegistry(argv[2], argv[3], false);
    if (argc == 4 && std::wstring(argv[1]) == L"--namespace-private")
        return TestPrivateRegistry(argv[2], argv[3], true);
    const std::wstring sandbox = L"Software\\PulseTest\\IntegrationRegistry-" + std::to_wstring(GetCurrentProcessId());
    HKEY root = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sandbox.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &root, nullptr) != ERROR_SUCCESS) return 2;
    if (RegOverridePredefKey(HKEY_CURRENT_USER, root) != ERROR_SUCCESS) { RegCloseKey(root); return 2; }
    using namespace pulse::app;
    const std::wstring exe = L"C:\\Pulse test\\pulse.exe", next = L"D:\\Pulse\\pulse.exe";
    const std::wstring shell = L"Software\\Classes\\Directory\\shell", command = shell + L"\\open\\command";
    const std::wstring win = L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell\\opennewwindow\\command";
    const std::wstring pc = L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell";
    for (const auto kind : {ShellIntegrationKind::Directory, ShellIntegrationKind::Drive,
        ShellIntegrationKind::ThisPc, ShellIntegrationKind::RecycleBin, ShellIntegrationKind::WinE}) {
        Clear();
        Check(ApplyShellIntegration(kind, exe, true), "explicit shell command applies");
        const std::wstring group = kind == ShellIntegrationKind::Directory ? L"Directory" :
            kind == ShellIntegrationKind::Drive ? L"Drive" : kind == ShellIntegrationKind::ThisPc ? L"ThisPc" :
            kind == ShellIntegrationKind::RecycleBin ? L"RecycleBin" : L"WinE";
        const std::wstring key = kind == ShellIntegrationKind::WinE ? win :
            kind == ShellIntegrationKind::ThisPc ? pc + L"\\open\\command" :
            kind == ShellIntegrationKind::RecycleBin ? L"Software\\Classes\\CLSID\\{645FF040-5081-101B-9F08-00AA002F954E}\\shell\\open\\command" :
            L"Software\\Classes\\" + group + L"\\shell\\open\\command";
        const auto current = Read(key);
        auto old = std::wstring(reinterpret_cast<const wchar_t*>(current.bytes.data()));
        const auto marker = old.find(L"--shell-open ");
        Check(marker != std::wstring::npos, "new registrations identify shell origin");
        if (marker == std::wstring::npos) continue;
        old.erase(marker, std::wstring(L"--shell-open ").size());
        if (kind == ShellIntegrationKind::WinE) old = L"\"" + exe + L"\" --win-e";
        Set(key, L"", old);
        Check(SetLegacySnapshotCommand(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\" + group, Read(key)),
            "legacy shell command fixture updates only its owned snapshot");
        Check(ReadShellIntegration(kind, exe), "legacy exact shell command remains enabled");
        Check(ApplyShellIntegration(kind, exe, true) && Read(key) == current,
            "reapplying upgrades legacy command to explicit origin");
        Check(ApplyShellIntegration(kind, exe, false), "upgraded registration preserves restoration snapshot");
    }
    Clear();
    {
        Set(win, L"", L"\"C:\\ThirdParty\\manager.exe\" /open", REG_EXPAND_SZ);
        const Value third_party = Read(win);
        Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true),
              "WinE migration fixture stores original third-party command");
        Set(win, L"", L"\"" + exe + L"\"");
        const auto backup_path = L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\WinE";
        Check(SetLegacySnapshotCommand(backup_path, Read(win)),
              "WinE migration fixture matches real legacy command and written snapshot");
        Check(MigrateLegacyWinECommand(exe) && ReadShellIntegration(ShellIntegrationKind::WinE, exe),
              "WinE legacy command migrates to explicit --win-e entry");
        const Value migrated = Read(win);
        const Value migrated_backup = Read(backup_path, L"Snapshot");
        Check(MigrateLegacyWinECommand(exe) && Read(win) == migrated &&
              Read(backup_path, L"Snapshot") == migrated_backup,
              "WinE migration repeated call preserves command and backup bytes");
        Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, false) && Read(win) == third_party,
              "WinE migrated registration restores original third-party command");
        Clear();
        Set(win, L"", L"\"C:\\Other\\pulse.exe\"");
        const Value other_command = Read(win);
        Check(MigrateLegacyWinECommand(exe) && Read(win) == other_command &&
              !Read(backup_path, L"Snapshot").exists,
              "WinE migration leaves another executable command untouched");
        Clear();
    }
    SetLegacyOrphans();
    Check(HasLegacyShellIntegrationResidue(), "remote seven-value orphan signature is detected without a command or snapshot");
    Check(ApplyShellIntegration(ShellIntegrationKind::ThisPc, exe, false) && HasLegacyShellIntegrationResidue(),
        "ordinary disable does not infer ownership of a legacy orphan");
    Check(!ApplyShellIntegration(ShellIntegrationKind::ThisPc, exe, true) && HasLegacyShellIntegrationResidue() &&
        !Read(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\ThisPc", L"Snapshot").exists,
        "enable requires explicit repair instead of backing up damaged legacy overrides as originals");
    Check(LastShellIntegrationFailure().kind == ShellIntegrationFailureKind::LegacyResidue,
        "legacy residue is reported as its own failure reason");
    Set(shell + L"\\ThirdParty\\command", L"", L"third party command");
    Check(RepairLegacyShellIntegrationResidue() && !HasLegacyShellIntegrationResidue() &&
        !KeyExists(pc) && !KeyExists(win) && !Read(shell).exists &&
        Read(shell + L"\\ThirdParty\\command").exists &&
        Read(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\LegacyOrphanRepair", L"Snapshot").exists,
        "explicit legacy repair backs up seven values and preserves third-party menus");
    Check(!RepairLegacyShellIntegrationResidue() && Read(shell + L"\\ThirdParty\\command").exists,
        "repeated repair makes no changes after residue is gone");
    Clear(); SetLegacyOrphans(); Set(pc + L"\\open\\command", L"", L"foreign command");
    Check(!HasLegacyShellIntegrationResidue() && !RepairLegacyShellIntegrationResidue() && Read(shell).exists,
        "a new command aborts the entire legacy repair before writes");
    Clear(); SetLegacyOrphans(); Set(win, L"DelegateExecute", L"foreign delegate");
    Check(!HasLegacyShellIntegrationResidue() && !RepairLegacyShellIntegrationResidue() && Read(shell).exists,
        "a changed delegate aborts the entire legacy repair before writes");
    Clear(); SetLegacyOrphans();
    Set(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\LegacyOrphanRepair", L"Snapshot", L"different existing backup", REG_BINARY);
    Check(!RepairLegacyShellIntegrationResidue() && HasLegacyShellIntegrationResidue(),
        "an incompatible backup prevents all repair writes");
    Clear();
    Set(command, L"", L"%OTHER%\\manager.exe %1", REG_EXPAND_SZ);
    Set(command, L"DelegateExecute", L"", REG_SZ);
    Set(shell, L"", L"browse", REG_EXPAND_SZ);
    Set(win, L"", L"old win", REG_BINARY);
    Set(pc, L"", L"old pc", REG_BINARY);
    const auto original = Read(command), delegate = Read(command, L"DelegateExecute"), verb = Read(shell), old_win = Read(win), old_pc = Read(pc);
    bool enabled = true;
    for (auto kind : {ShellIntegrationKind::Folders, ShellIntegrationKind::WinE, ShellIntegrationKind::ThisPc}) enabled = ApplyShellIntegration(kind, exe, true) && ReadShellIntegration(kind, exe) && enabled;
    Check(LastShellIntegrationFailure().kind == ShellIntegrationFailureKind::None, "a successful apply clears the failure reason");
    Check(enabled, "enable all associations and read actual state");
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, true), "repeated enable retains original snapshot");
    bool restored = true;
    for (auto kind : {ShellIntegrationKind::Folders, ShellIntegrationKind::WinE, ShellIntegrationKind::ThisPc}) restored = ApplyShellIntegration(kind, exe, false) && restored;
    Check(restored && Read(command)==original && Read(command,L"DelegateExecute")==delegate && Read(shell)==verb && Read(win)==old_win && Read(pc)==old_pc, "restore exact raw types contents and empty values");
    Check(!Read(L"Software\\Classes\\Drive\\shell\\open\\command").exists && !Read(pc+L"\\open\\command").exists, "restore original value absence");
    ApplyShellIntegration(ShellIntegrationKind::Directory, exe, true);
    Set(command,L"DelegateExecute",L"third party"); Set(shell,L"",L"third verb");
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && Read(command)==original && Read(command,L"DelegateExecute")!=delegate && Read(shell)!=verb, "restore preserves independently modified values");
    ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true);
    Set(command,L"",L"\"C:\\Other\\manager.exe\" %1"); Set(command,L"DelegateExecute",L"new owner");
    const auto other=Read(command), other_delegate=Read(command,L"DelegateExecute");
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && Read(command)==other, "external command ownership prevents restoration");
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true) && ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && Read(command)==other && Read(command,L"DelegateExecute")==other_delegate, "reacquire refreshes stale backup");
    Clear(); Set(shell,L"",L"open"); const auto open=Read(shell);
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders,exe,false) && Read(shell)==open, "open default alone is not ownership");
    Set(command,L"",L"\""+exe+L"\" \"%1\""); Set(command,L"DelegateExecute",L"");
    // #81: an empty per-user DelegateExecute still overrides the system handler
    // after Pulse's command has gone. A missing backup must not leave it behind.
    Check(!ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && !KeyExists(shell), "legacy restore removes owned overrides instead of leaving an unusable open verb");
    for (const bool migrate : {false, true}) {
        Clear();
        Set(win, L"", L"\"" + exe + L"\"");
        Set(win, L"DelegateExecute", L"");
        if (migrate) Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true), "legacy Win+E registration migrates");
        Check(!ApplyShellIntegration(ShellIntegrationKind::WinE, exe, false) && !KeyExists(win.substr(0, win.find(L"\\shell"))),
            "legacy Win+E restore removes empty per-user CLSID override with or without migration");
    }
    Clear();
    Set(pc, L"", L"open");
    Set(pc + L"\\open\\command", L"", L"\"" + exe + L"\" \"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\"");
    Set(pc + L"\\open\\command", L"DelegateExecute", L"");
    Check(!ApplyShellIntegration(ShellIntegrationKind::ThisPc, exe, false) && !KeyExists(pc.substr(0, pc.find(L"\\shell"))),
        "legacy This PC restore releases the system CLSID handler");
    {
        // Desktop Recycle Bin: same CLSID verb shape as This PC.
        const std::wstring bin = L"Software\\Classes\\CLSID\\{645FF040-5081-101B-9F08-00AA002F954E}\\shell";
        Clear();
        Check(!ReadShellIntegration(ShellIntegrationKind::RecycleBin, exe) &&
            ApplyShellIntegration(ShellIntegrationKind::RecycleBin, exe, true) &&
            ReadShellIntegration(ShellIntegrationKind::RecycleBin, exe) &&
            HasShellIntegrationOwnership(ShellIntegrationKind::RecycleBin, exe),
            "Recycle Bin takeover applies and reads back");
        const Value bin_command = Read(bin + L"\\open\\command");
        const std::wstring expected = L"\"" + exe + L"\" --shell-open \"::{645FF040-5081-101B-9F08-00AA002F954E}\"";
        Check(bin_command.exists && bin_command.bytes.size() == (expected.size() + 1) * sizeof(wchar_t) &&
            std::wstring(reinterpret_cast<const wchar_t*>(bin_command.bytes.data())) == expected &&
            Read(bin + L"\\open\\command", L"DelegateExecute").exists && Read(bin).exists,
            "Recycle Bin open verb runs Pulse with the parsing name and is the default verb");
        Check(!ReadShellIntegration(ShellIntegrationKind::ThisPc, exe) && !KeyExists(pc),
            "Recycle Bin takeover leaves This PC alone");
        Check(ApplyShellIntegration(ShellIntegrationKind::RecycleBin, exe, false) && !KeyExists(bin.substr(0, bin.find(L"\\shell"))) &&
            !HasShellIntegrationOwnership(ShellIntegrationKind::RecycleBin, exe),
            "Recycle Bin restore removes the per-user CLSID override it created");
        Clear();
        Set(bin, L"", L"empty");
        const Value before = Read(bin);
        Check(ApplyShellIntegration(ShellIntegrationKind::RecycleBin, exe, true) &&
            ApplyShellIntegration(ShellIntegrationKind::RecycleBin, exe, false) && Read(bin) == before &&
            !Read(bin + L"\\open\\command").exists, "Recycle Bin restore brings back an earlier default verb");
    }
    for (const bool reenable : {false, true}) {
        Clear();
        Set(win, L"", L"\"" + exe + L"\""); Set(win, L"DelegateExecute", L"");
        Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true), "capture legacy ownership before partial restoration");
        DeleteValue(win, L""); // Previous releases removed the command but left the override and snapshot.
        if (reenable) Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true), "reenable retains partial restore provenance");
        Check(!ApplyShellIntegration(ShellIntegrationKind::WinE, exe, false) && !KeyExists(win.substr(0, win.find(L"\\shell"))),
            "snapshot-backed partial restore is repairable without preserving the broken override");
    }
    for (const auto kind : {ShellIntegrationKind::WinE, ShellIntegrationKind::ThisPc}) {
        Clear();
        const auto path = kind == ShellIntegrationKind::WinE ? win : pc + L"\\open\\command";
        Check(ApplyShellIntegration(kind, exe, true), "enable isolated namespace override");
        DeleteValue(path, L"");
        Check(HasShellIntegrationOwnership(kind, exe) && !ReadShellIntegration(kind, exe),
            "removed command retains detectable snapshot-backed Explorer override for repair");
        Check(!HasShellIntegrationOwnership(kind, next), "partial restore provenance belongs to the recorded executable");
        Check(ApplyShellIntegration(kind, exe, false) && !KeyExists(path.substr(0, path.find(L"\\shell"))) &&
            !HasShellIntegrationOwnership(kind, exe), "retry clears partial namespace override and repair state");
        Check(ApplyShellIntegration(kind, exe, true), "capture completed restore provenance");
        RegDeleteTreeW(HKEY_CURRENT_USER, path.substr(0, path.find(L"\\shell")).c_str());
        Check(!HasShellIntegrationOwnership(kind, exe), "stale snapshot without remaining overrides is not ownership");
    }
    Clear();
    Set(win, L"", L"\"" + exe + L"\""); Set(win, L"DelegateExecute", L"");
    Check(ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true), "capture legacy ownership for external handler test");
    DeleteValue(win, L""); Set(win, L"DelegateExecute", L"{11111111-2222-3333-4444-555555555555}");
    const auto later_delegate = Read(win, L"DelegateExecute");
    Check(!HasShellIntegrationOwnership(ShellIntegrationKind::WinE, exe), "external COM handler is not reported as a Pulse residual");
    ApplyShellIntegration(ShellIntegrationKind::WinE, exe, false);
    Check(Read(win, L"DelegateExecute") == later_delegate, "partial restore preserves a later external COM handler");
    Clear();
    Set(win,L"",L"\""+exe+L"\""); Set(win,L"DelegateExecute",L"");
    Set(win,L"PulseBackup",L"legacy command"); Set(win,L"PulseBackupDelegateExecute",L"");
    const auto legacy_command=Read(win,L"PulseBackup"), legacy_delegate=Read(win,L"PulseBackupDelegateExecute");
    Check(!ApplyShellIntegration(ShellIntegrationKind::WinE,exe,false) && Read(win)==legacy_command && Read(win,L"DelegateExecute")==legacy_delegate, "legacy text backup is recovered but original type remains unknown");
    Set(win,L"",L"\""+exe+L"\"");
    Check(ApplyShellIntegration(ShellIntegrationKind::WinE,exe,true) && !ApplyShellIntegration(ShellIntegrationKind::WinE,exe,false) && Read(win)==legacy_command, "enable migrates available legacy backup without claiming exact restoration");
    Clear();
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true) && HasShellIntegrationOwnership(ShellIntegrationKind::Folders,exe) && !ReadShellIntegration(ShellIntegrationKind::Folders,exe), "partial Directory ownership is detectable");
    Clear(); Set(command,L"",L"original",REG_BINARY); const auto upgrade_original=Read(command);
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true) && UpgradeShellIntegration(ShellIntegrationKind::Directory,exe,next) && ReadShellIntegration(ShellIntegrationKind::Directory,next) && ApplyShellIntegration(ShellIntegrationKind::Directory,next,false) && Read(command)==upgrade_original, "upgrade executable path keeps original snapshot");
    ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true); Set(command,L"",L"other"); const auto takeover=Read(command);
    Check(UpgradeShellIntegration(ShellIntegrationKind::Directory,exe,next) && Read(command)==takeover, "upgrade preserves later ownership takeover");
    Clear(); Set(win,L"",L"\""+exe+L"\""); Set(win,L"DelegateExecute",L""); Set(win,L"PulseBackup",L"legacy before upgrade");
    const auto upgrade_legacy=Read(win,L"PulseBackup");
    Check(PrepareShellIntegrationUpgrade(ShellIntegrationKind::WinE,exe),"prepare captures legacy backup before old uninstaller consumes it");
    Set(win,L"",L"legacy before upgrade");
    HKEY legacy_key=nullptr; RegOpenKeyExW(HKEY_CURRENT_USER,win.c_str(),0,KEY_SET_VALUE,&legacy_key);
    if(legacy_key) { RegDeleteValueW(legacy_key,L"PulseBackup"); RegCloseKey(legacy_key); }
    Check(UpgradeShellIntegration(ShellIntegrationKind::WinE,exe,next) && ReadShellIntegration(ShellIntegrationKind::WinE,next) && !ApplyShellIntegration(ShellIntegrationKind::WinE,next,false) && Read(win)==upgrade_legacy,"old uninstaller restored value is reacquired with preserved legacy backup");
    Clear(); ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true); PrepareShellIntegrationUpgrade(ShellIntegrationKind::Directory,exe);
    Set(command,L"",L"changed during upgrade"); const auto concurrent=Read(command);
    Check(UpgradeShellIntegration(ShellIntegrationKind::Directory,exe,next) && Read(command)==concurrent,"prepared upgrade still preserves unexpected third-party command");
    Clear(); Set(L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\Directory",L"Snapshot",L"corrupt",REG_BINARY);
    Check(!ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true) && !Read(command).exists, "corrupt snapshot fails without association changes");
    Clear(); Set(command,L"",L"protected original"); const auto protected_original=Read(command);
    HKEY protected_key=nullptr; PACL old_acl=nullptr, denied_acl=nullptr; PSECURITY_DESCRIPTOR descriptor=nullptr;
    BYTE everyone[SECURITY_MAX_SID_SIZE]{}; DWORD everyone_size=sizeof(everyone);
    bool secured=RegOpenKeyExW(HKEY_CURRENT_USER,command.c_str(),0,KEY_ALL_ACCESS,&protected_key)==ERROR_SUCCESS;
    secured=secured && GetSecurityInfo(protected_key,SE_REGISTRY_KEY,DACL_SECURITY_INFORMATION,nullptr,nullptr,&old_acl,nullptr,&descriptor)==ERROR_SUCCESS;
    secured=secured && CreateWellKnownSid(WinWorldSid,nullptr,everyone,&everyone_size);
    EXPLICIT_ACCESSW deny{}; deny.grfAccessPermissions=KEY_SET_VALUE; deny.grfAccessMode=DENY_ACCESS;
    deny.Trustee.TrusteeForm=TRUSTEE_IS_SID; deny.Trustee.ptstrName=reinterpret_cast<LPWSTR>(everyone);
    secured=secured && SetEntriesInAclW(1,&deny,old_acl,&denied_acl)==ERROR_SUCCESS;
    secured=secured && SetSecurityInfo(protected_key,SE_REGISTRY_KEY,DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,denied_acl,nullptr)==ERROR_SUCCESS;
    Check(secured && !ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true) && Read(command)==protected_original && !HasShellIntegrationOwnership(ShellIntegrationKind::Directory,exe), "denied write reports failure and leaves original association");
    if (secured) {
        const auto denied = LastShellIntegrationFailure();
        Check(denied.kind==ShellIntegrationFailureKind::AccessDenied && denied.status==ERROR_ACCESS_DENIED && denied.key==command,
              "denied write is reported as access denied with its key");
    }
    if (secured) Check(SetSecurityInfo(protected_key,SE_REGISTRY_KEY,DACL_SECURITY_INFORMATION|UNPROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,old_acl,nullptr)==ERROR_SUCCESS,"isolated ACL restored");
    if (secured) {
        Check(ApplyShellIntegration(ShellIntegrationKind::Directory,exe,true),"retry succeeds after write access is restored");
        const bool denied_again=SetSecurityInfo(protected_key,SE_REGISTRY_KEY,DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,denied_acl,nullptr)==ERROR_SUCCESS;
        Check(denied_again && !UpgradeShellIntegration(ShellIntegrationKind::Directory,exe,next) && ReadShellIntegration(ShellIntegrationKind::Directory,exe),"failed path upgrade rolls back snapshot and association");
        Check(!ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && HasShellIntegrationOwnership(ShellIntegrationKind::Directory,exe) && !ReadShellIntegration(ShellIntegrationKind::Directory,exe),"failed restoration retains owned anchor and exposes incomplete state");
        const bool restored_acl=SetSecurityInfo(protected_key,SE_REGISTRY_KEY,DACL_SECURITY_INFORMATION|UNPROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,old_acl,nullptr)==ERROR_SUCCESS;
        Check(restored_acl && ApplyShellIntegration(ShellIntegrationKind::Directory,exe,false) && Read(command)==protected_original,"partial restore can be retried without losing original values");
    }
    if (denied_acl) LocalFree(denied_acl); if (descriptor) LocalFree(descriptor); if (protected_key) RegCloseKey(protected_key);
#ifdef PULSE_INTEGRATION_TEST
    for (bool retry_upgrade : {false, true}) {
        Clear(); Set(command, L"", L"original manager.exe %1");
        const auto original_upgrade = Read(command);
        Check(ApplyShellIntegration(ShellIntegrationKind::Directory, exe, true), "upgrade interruption fixture owns original command");
        writes = 0;
        SetIntegrationWriteHookForTesting(InterruptUpgrade);
        bool interrupted = false;
        try { UpgradeShellIntegration(ShellIntegrationKind::Directory, exe, next); }
        catch (const InterruptedUpgrade&) { interrupted = true; }
        SetIntegrationWriteHookForTesting(nullptr);
        Check(interrupted && ReadShellIntegration(ShellIntegrationKind::Directory, exe),
              "interruption after new snapshot commit retains old command and old ownership journal");
        const auto& owner = retry_upgrade ? next : exe;
        const bool recovered = !retry_upgrade || UpgradeShellIntegration(ShellIntegrationKind::Directory, exe, next);
        Check(recovered && ApplyShellIntegration(ShellIntegrationKind::Directory, owner, false) && Read(command) == original_upgrade,
              "interrupted upgrade supports direct restore or upgrade retry without losing original association");
    }
    Clear(); SetLegacyOrphans(); writes = 0;
    SetIntegrationWriteHookForTesting(FailRepairAndRollback);
    const bool repaired_with_failure = RepairLegacyShellIntegrationResidue();
    SetIntegrationWriteHookForTesting(nullptr);
    Check(!repaired_with_failure && HasLegacyShellIntegrationResidue(),
          "partial legacy repair remains discoverable using its exact backup");
    Check(RepairLegacyShellIntegrationResidue() && !HasLegacyShellIntegrationResidue(),
          "retry resumes partial legacy repair without requiring original full signature");
    Clear();
    Set(command, L"", L"third-party.exe %1");
    Set(command, L"DelegateExecute", L"third-party-delegate");
    Set(shell, L"", L"browse");
    const auto rollback_command = Read(command), rollback_delegate = Read(command, L"DelegateExecute");
    writes = 0;
    SetIntegrationWriteHookForTesting(FailEnableAndRollback);
    const bool enabled_with_failure = ApplyShellIntegration(ShellIntegrationKind::Directory, exe, true);
    SetIntegrationWriteHookForTesting(nullptr);
    const auto hook_failure = LastShellIntegrationFailure();
    Check(!enabled_with_failure && HasShellIntegrationOwnership(ShellIntegrationKind::Directory, exe),
          "enable and compensation failures retain command ownership anchor");
    Check(hook_failure.kind == ShellIntegrationFailureKind::WriteError && !hook_failure.key.empty(),
          "the first failed write is reported, not the compensation");
    Check(ApplyShellIntegration(ShellIntegrationKind::Directory, exe, false) &&
          Read(command) == rollback_command && Read(command, L"DelegateExecute") == rollback_delegate,
          "retry after failed enable compensation restores original command and delegate");
#endif
    // Another copy of Pulse (an older install folder, a portable or development
    // build) registered: this copy's switches and its uninstaller give back
    // what was there before, instead of leaving folders opening in Pulse.
    Clear();
    Set(command, L"", L"%OTHER%\\manager.exe %1", REG_EXPAND_SZ);
    const auto before_copies = Read(command);
    const std::wstring copy = L"E:\\Portable\\Pulse\\pulse.exe";
    const std::wstring drive_command = L"Software\\Classes\\Drive\\shell\\open\\command";
    ApplyShellIntegration(ShellIntegrationKind::Folders, copy, true);
    Check(HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe) &&
          !ReadShellIntegration(ShellIntegrationKind::Folders, exe),
          "another Pulse copy's registration is left for this copy to restore");
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, false) && Read(command) == before_copies &&
          !Read(drive_command).exists && !HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe),
          "turning off restores the values from before another Pulse copy registered");
    ApplyShellIntegration(ShellIntegrationKind::Folders, copy, true);
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, true) &&
          ApplyShellIntegration(ShellIntegrationKind::Folders, exe, false) &&
          Read(command) == before_copies && !Read(drive_command).exists,
          "turning on over another Pulse copy keeps the original values, not that copy's command");
    Set(command, L"", L"\"C:\\Other\\manager.exe\" %1");
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, false) &&
          Read(command).bytes.size() > 0 && !HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe),
          "a third-party command is still never taken for Pulse's");
    // #228: a menu cleanup tool hid the open verb Pulse makes the default, so
    // Explorer ran the next verb (Visual Studio). Taking over unhides it, and a
    // hidden one reads as not in effect while Pulse still owns it.
    Clear();
    const std::wstring open_verb = shell + L"\\open", drive_open = L"Software\\Classes\\Drive\\shell\\open";
    Set(open_verb, L"LegacyDisable", L"");
    Set(open_verb, L"ProgrammaticAccessOnly", L"");
    SetDword(open_verb, L"HideBasedOnVelocityId", 0x639bc8);
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, true) &&
          ReadShellIntegration(ShellIntegrationKind::Folders, exe) &&
          !Read(open_verb, L"LegacyDisable").exists && !Read(open_verb, L"ProgrammaticAccessOnly").exists &&
          !Read(open_verb, L"HideBasedOnVelocityId").exists,
          "taking over unhides the open verb Pulse makes the default (#228)");
    // A double-click still opened Explorer: menu tools also mark the verb
    // NeverDefault, Shift-only, browser-window-only or AppliesTo.
    const struct { const wchar_t* name; const wchar_t* value; const char* label; } markers[] = {
        {L"NeverDefault", L"", "a NeverDefault open verb reads as not in effect; taking over clears it"},
        {L"Extended", L"", "a Shift-only open verb reads as not in effect; taking over clears it"},
        {L"OnlyInBrowserWindow", L"", "a browser-window-only open verb reads as not in effect; taking over clears it"},
        {L"AppliesTo", L"System.ItemName:=\"none\"", "an AppliesTo open verb reads as not in effect; taking over clears it"},
    };
    for (const auto& marker : markers) {
        Set(open_verb, marker.name, marker.value);
        const bool hidden = !ReadShellIntegration(ShellIntegrationKind::Folders, exe) &&
            HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe);
        Check(hidden && ApplyShellIntegration(ShellIntegrationKind::Folders, exe, true) &&
              ReadShellIntegration(ShellIntegrationKind::Folders, exe) && !Read(open_verb, marker.name).exists,
              marker.label);
    }
    Set(drive_open, L"LegacyDisable", L"");
    Check(!ReadShellIntegration(ShellIntegrationKind::Folders, exe) &&
          HasShellIntegrationOwnership(ShellIntegrationKind::Folders, exe),
          "a hidden open verb reads as not in effect, still owned by Pulse");
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, true) &&
          ReadShellIntegration(ShellIntegrationKind::Folders, exe) && !Read(drive_open, L"LegacyDisable").exists,
          "enabling again unhides it");
    Check(ApplyShellIntegration(ShellIntegrationKind::Folders, exe, false) && !KeyExists(shell) &&
          !KeyExists(L"Software\\Classes\\Drive\\shell"),
          "turning off then leaves no open verb behind");
    {
        const std::wstring drive = L"Software\\Classes\\Drive\\shell";
        const std::wstring explore = drive + L"\\explore", cmd = explore + L"\\command";
        const std::wstring backups = L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\";
        const std::wstring folder = L"Software\\Classes\\Folder\\shell\\explore";
        const std::wstring dir = shell + L"\\explore";
        // Redirect machine-class probes too, so these cases do not depend on
        // the test host's installed file managers.
        HKEY machine = nullptr;
        if (RegCreateKeyExW(root, L"Machine", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr) ||
            RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine)) return 2;
        auto seed_v1 = [&] {
            if (!ApplyShellIntegration(ShellIntegrationKind::Drive, exe, true)) return false;
            return RegDeleteTreeW(HKEY_CURRENT_USER, explore.c_str()) == ERROR_SUCCESS &&
                RegDeleteTreeW(HKEY_CURRENT_USER, (backups + L"DriveExplore").c_str()) == ERROR_SUCCESS;
        };
        Clear();
        Set(cmd, L"", L"%ALT%\\file-manager /e %L", REG_EXPAND_SZ);
        Set(cmd, L"DelegateExecute", L"{custom delegate}", REG_BINARY);
        Set(explore, L"MUIVerb", L"custom verb label");
        SetDword(explore, L"ProgrammaticAccessOnly", 3);
        const auto old_cmd = Read(cmd), old_delegate = Read(cmd, L"DelegateExecute"), label = Read(explore, L"MUIVerb");
        const auto old_visibility = Read(explore, L"ProgrammaticAccessOnly");
        Check(ApplyShellIntegration(ShellIntegrationKind::Drive, exe, true) &&
              Read(cmd) == Read(drive_command) && Read(cmd, L"DelegateExecute") == Read(drive_command, L"DelegateExecute") &&
              Read(explore, L"ProgrammaticAccessOnly") == Read(cmd, L"DelegateExecute") &&
              !KeyExists(dir) && !KeyExists(folder) && !KeyExists(shell),
              "explicit Drive explore uses the same shell-open command without touching Directory or Folder");
        Check(PrepareShellIntegrationUpgrade(ShellIntegrationKind::Drive, exe) &&
              UpgradeShellIntegration(ShellIntegrationKind::Drive, exe, next) &&
              ReadShellIntegration(ShellIntegrationKind::Drive, next) &&
              ApplyShellIntegration(ShellIntegrationKind::Folders, next, false) &&
              Read(cmd) == old_cmd && Read(cmd, L"DelegateExecute") == old_delegate && Read(explore, L"MUIVerb") == label &&
              Read(explore, L"ProgrammaticAccessOnly") == old_visibility,
              "moved install and uninstall restore exact typed explore values, preserving unrelated metadata");
        Clear();
        bool changed = true;
        Check(MigrateDriveExplore(exe, true, changed) && !changed && !KeyExists(explore),
              "a selected scope without an active Drive open does not register explore");
        Check(seed_v1(), "seed the independent four-field v1 Drive snapshot");
        const auto original_v1 = Read(backups + L"Drive", L"Snapshot");
        DWORD fields = 0;
        if (original_v1.bytes.size() >= 8) std::memcpy(&fields, original_v1.bytes.data() + 4, 4);
        Check(fields == 4 && MigrateDriveExplore(exe, false, changed) && !changed && !KeyExists(explore),
              "disabled profile scope does not backfill even with a fully active old Drive registration");
        Set(cmd, L"DelegateExecute", L"{another handler}");
        const auto handler = Read(cmd, L"DelegateExecute");
        Check(MigrateDriveExplore(exe, true, changed) && !changed && !Read(cmd).exists &&
              !ApplyShellIntegration(ShellIntegrationKind::Drive, exe, true, true) &&
              Read(cmd, L"DelegateExecute") == handler && !KeyExists(backups + L"DriveExplore"),
              "startup and compatibility migration both preserve a third-party explore delegate without a command");
        RegDeleteTreeW(HKEY_CURRENT_USER, explore.c_str());
        Set(folder + L"\\command", L"", L"inherited custom manager");
        Check(MigrateDriveExplore(exe, true, changed) && !changed && !KeyExists(explore),
              "startup migration preserves an inherited user Folder explore override");
        RegDeleteTreeW(HKEY_CURRENT_USER, folder.c_str());
        HKEY machine_verb = nullptr;
        const bool seeded_machine = RegCreateKeyExW(machine, explore.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS,
                                                     nullptr, &machine_verb, nullptr) == ERROR_SUCCESS;
        if (machine_verb) RegCloseKey(machine_verb);
        Check(seeded_machine && MigrateDriveExplore(exe, true, changed) && !changed && !KeyExists(explore),
              "startup migration does not shadow an explicit machine-wide Drive explore");
        RegDeleteTreeW(machine, explore.c_str());
        Check(Set(folder + L"\\command", L"DelegateExecute", L"{another machine-wide delegate}", REG_SZ, machine) &&
              MigrateDriveExplore(exe, true, changed) && !changed && !KeyExists(explore),
              "startup migration does not shadow a machine-wide inherited third-party Folder delegate");
        Check(Set(folder + L"\\command", L"DelegateExecute", L"{11DBB47C-A525-400B-9E80-A54615A090C0}", REG_SZ, machine),
              "seed the stock inherited Windows Explorer delegate");
        Check(MigrateDriveExplore(exe, true, changed) && changed && Read(cmd) == Read(drive_command) &&
              Read(backups + L"Drive", L"Snapshot") == original_v1 && ReadShellIntegration(ShellIntegrationKind::Drive, exe),
              "startup adds only the companion verb; original four-field v1 snapshot bytes remain unchanged");
        const auto companion = Read(backups + L"DriveExplore", L"Snapshot");
        Check(MigrateDriveExplore(exe, true, changed) && !changed &&
              Read(backups + L"DriveExplore", L"Snapshot") == companion,
              "startup backfill is idempotent");
        Set(cmd, L"", L"new manager /explore");
        const auto new_manager = Read(cmd);
        Check(MigrateDriveExplore(exe, true, changed) && !changed && ApplyShellIntegration(ShellIntegrationKind::Drive, exe, false) &&
              Read(cmd) == new_manager && !Read(drive_command).exists,
              "changing the explore owner after enable leaves the new command alone when Drive is disabled");
        Clear();
        Check(seed_v1() && PrepareShellIntegrationUpgrade(ShellIntegrationKind::Drive, exe) &&
              UpgradeShellIntegration(ShellIntegrationKind::Drive, exe, next) && !KeyExists(explore) &&
              MigrateDriveExplore(next, true, changed) && changed &&
              ApplyShellIntegration(ShellIntegrationKind::Drive, next, false) && !KeyExists(drive),
              "move old installation, backfill after profile selection, then remove both verbs without residue");
        Clear();
        Set(cmd, L"", L"\"" + exe + L"\" --custom-user-command");
        const auto manual = Read(cmd);
        Check(!HasShellIntegrationOwnership(ShellIntegrationKind::Drive, exe) &&
              ApplyShellIntegration(ShellIntegrationKind::Drive, exe, false) && Read(cmd) == manual,
              "a manually authored explore command targeting Pulse does not prove ownership");
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
        RegCloseKey(machine);
    }
    RegOverridePredefKey(HKEY_CURRENT_USER,nullptr); RegCloseKey(root);
    const LONG cleanup=RegDeleteTreeW(HKEY_CURRENT_USER,sandbox.c_str());
    Check(cleanup==ERROR_SUCCESS, "isolated registry fixture removed");
    return failures ? 1 : 0;
}
