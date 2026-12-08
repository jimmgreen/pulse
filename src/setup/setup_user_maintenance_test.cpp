#define PULSE_USER_MAINTENANCE_TEST
#include "setup_user_maintenance.cpp"
#include <cstdio>

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2; // private NEW fixture directory, synthetic verified runtime
    const fs::path folder = fs::absolute(argv[1]), runtime = fs::absolute(argv[2]);
    const auto image = (runtime / maintenance::kHelper).wstring();
    if (!fs::create_directory(folder)) return 2;
    // Never write a logon hive. Redirections below apply only to this process.
    const auto hive = folder / L"private.hiv";
    HKEY key = nullptr;
    LSTATUS status = RegLoadAppKeyW(hive.c_str(), &key, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0);
    if (!status) status = RegOverridePredefKey(HKEY_CURRENT_USER, key);
    if (!status) status = RegOverridePredefKey(HKEY_LOCAL_MACHINE, key);
    if (status) { printf("[ERROR] private registry hive: %ld\n", status); return 2; }
    int failures = 0, scans = 0, rebinds = 0;
    bool rebound = false;
    DWORD rebind_error = ERROR_SUCCESS;
    auto check = [&](bool ok, const char* name) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); if (!ok) ++failures; };
    auto rebind = [&](const std::wstring&) {
        ++rebinds; rebound = !rebind_error;
        return pulse::dialog_auto::RebindResult{0, 0, rebind_error, 0};
    };
    const auto lock_path = folder / L"locked.dll";
    HANDLE held = CreateFileW(lock_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (held == INVALID_HANDLE_VALUE) return 2;
    auto clean = [&](const std::wstring& root) {
        check(rebound, "desktop registration rebind precedes deletion");
        rebound = false;
        ++scans;
        check(root == runtime.parent_path().parent_path(), "cleanup receives only the committed installation root");
        const HANDLE f = CreateFileW(lock_path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            const auto e = GetLastError();
            return pulse::setup::LegacyCleanupReport{0, 1, unsigned(e == ERROR_SHARING_VIOLATION), e};
        }
        CloseHandle(f);
        return pulse::setup::LegacyCleanupReport{1, 1, 0, ERROR_INVALID_DATA}; // unknown sibling is terminal
    };
    auto run = [&](bool force) { return MaintainRuntime(image, force, rebind, clean); };
    check(run(true) == ERROR_NOT_FOUND && rebinds == 0 && scans == 0, "uncommitted/portable package does not scan or rebind");
    auto receipt = [&](const std::wstring& dir) {
        return RegSetKeyValueW(HKEY_LOCAL_MACHINE, pulse::setup::kUninstallKey, maintenance::kReceipt, REG_SZ,
            dir.c_str(), static_cast<DWORD>((dir.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    if (!receipt(runtime.native())) return 2;
    rebind_error = ERROR_ACCESS_DENIED;
    check(run(true) == ERROR_ACCESS_DENIED && scans == 0, "failed desktop registration rebind never calls cleanup");
    check(run(false) == ERROR_SUCCESS && rebinds == 1 && scans == 0, "terminal rebind failure does not rescan");
    rebind_error = ERROR_BUSY;
    check(run(true) == ERROR_BUSY && scans == 0 && maintenance::Due(maintenance::StateFor(runtime.native()), true),
        "busy registration retry preserves files");
    rebind_error = ERROR_SUCCESS;
    check(run(false) == ERROR_SHARING_VIOLATION && scans == 1, "committed helper reports real sharing lock");
    check(maintenance::Due(maintenance::StateFor(runtime.native()), true), "five-minute worker retries this known busy generation");
    CloseHandle(held);
    check(run(false) == ERROR_INVALID_DATA && scans == 2, "retry observes release and retains unknown sibling");
    check(!maintenance::Due(maintenance::StateFor(runtime.native()), true) &&
        run(false) == ERROR_SUCCESS && scans == 2, "timer and next launch skip the settled generation");
    if (!receipt(runtime.native() + L".old")) return 2;
    check(run(true) == ERROR_NOT_FOUND && scans == 2, "downgrade rejects stale helper even on force");
    check(MaintainRuntime((runtime / L"uninstall.exe").wstring(), true, rebind, clean) == ERROR_BAD_PATHNAME, "uninstaller name never accepted");
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
    RegCloseKey(key);
    return failures != 0;
}
