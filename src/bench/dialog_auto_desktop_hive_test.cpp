#include "../common/dialog_auto_repair.h"
#include "../common/dialog_bridge_paths.h"
#include <cstdio>
#include <filesystem>

namespace {
using namespace pulse::dialog_auto;
namespace fs = std::filesystem;
namespace bridge = pulse::dialog_bridge_paths;
DWORD CheckHive(Architecture arch, const fs::path& file, const fs::path& delivery,
    const std::wstring& install, const std::wstring& common) {
    HKEY hive = nullptr;
    DWORD e = RegLoadAppKeyW(file.c_str(), &hive, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0);
    if (e) return e;
    struct Close { HKEY key; ~Close() { RegCloseKey(key); } } close{hive};
    if ((e = RegOverridePredefKey(HKEY_CURRENT_USER, hive))) return e;
    struct Reset { ~Reset() { if (RegOverridePredefKey(HKEY_CURRENT_USER, nullptr)) std::terminate(); } } reset;
    const auto digest = arch == Architecture::X64
        ? L"1cf6021fb89bdc29c9230c4dd9ebcf1180deedab06a90bad5cbea4da433f5e83"
        : L"de27d3f7f8ceb9092a3a2a49b5be08c0d5cfab991619f99a50cb00496a977075";
    const auto old = (delivery / L"DialogBridge" / digest / DllNameFor(arch)).wstring();
    const auto stub = common + L"\\" + StubDllNameFor(arch);
    if ((e = Enable(arch, old))) return e;
    const auto mismatch = RebindLegacyDeliveriesForCurrentUser(file.parent_path().wstring());
    if (mismatch.error != ERROR_REVISION_MISMATCH || !Inspect(arch).enabled || Inspect(arch).dll_path != old)
        return ERROR_INVALID_DATA;
    const auto moved = RebindLegacyDeliveriesForCurrentUser(install);
    if (moved.error) return moved.error;
    const auto status = Inspect(arch);
    if (moved.rebound != 1 || !status.enabled || status.conflict || status.dll_path != stub)
        return ERROR_INVALID_DATA;
    const auto again = RebindLegacyDeliveriesForCurrentUser(install);
    if (again.error || again.rebound != 0 || again.skipped != 2) return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}
}

int wmain(int argc, wchar_t** argv) try {
    if (argc != 2) return 2;
    const auto common = bridge::CommonDialogBridgeRoot();
    bridge::ActiveBridgePointer active;
    if (bridge::ReadActiveBridgePointer(common, active) || active.install_root.empty()) return 2;
    const auto scratch = fs::absolute(L"bench_data") / (L"desktop-rebind-hives-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(scratch)) return 2;
    unsigned failures = 0;
    for (const auto arch : {Architecture::X64, Architecture::X86}) {
        // Private application hives do not reproduce the Classes redirector.
        // Separate physical hive files exercise each real registry code path.
        const bool x64 = arch == Architecture::X64;
        const auto error = CheckHive(arch, scratch / (x64 ? L"x64.hiv" : L"x86.hiv"),
            fs::path(argv[1]), active.install_root, common);
        std::printf("[%s] private app hive %s opt-in, wrong-root rejection, cutover and idempotence: error=%lu\n",
            error ? "FAIL" : "PASS", x64 ? "x64" : "x86", error);
        failures += error != 0;
    }
    if (!failures) fs::remove_all(scratch);
    return failures ? 1 : 0;
} catch (...) { return 2; }
