// Exercise the production registry implementation. Only its Win32 registry and
// synchronization backend is replaced; keep both WOW64 views and real PE reads.
#define PULSE_REGISTRATION_ARCH_FIXTURE_ONLY
#define CreateRegistrationMutex DeliveryFixtureRegistrationMutex
#include "dialog_auto_registration_arch_test.cpp"
#undef CreateRegistrationMutex
#include "../common/dialog_auto_repair.h"
#include "../common/dialog_bridge_paths.h"

bool VerifyDeliveryRegistryMigration(const std::wstring& install_root, const std::wstring& old64,
    const std::wstring& old32, const std::vector<pulse::dialog_auto::InstalledDialogDll>& stubs) {
    using namespace pulse::dialog_auto;
    if (Enable(Architecture::X64, old64) || Enable(Architecture::X86, old32)) return false;
    const auto id = fixture::Key(HKEY_CURRENT_USER,
        L"Software\\Classes\\CLSID\\{C0B4E2F3-BA21-4773-8DBA-335EC946EB8B}\\InprocServer32", KEY_WOW64_64KEY);
    const auto server = fixture::nodes.at(id);
    server->values[L"foreign"] = {};
    const auto before = fixture::mutation_calls;
    const auto conflict = RebindStaleRegistration(install_root, {stubs[0]});
    if (conflict.error != ERROR_ALREADY_EXISTS || fixture::mutation_calls != before) return false;
    server->values.erase(L"foreign");
    const auto moved = RebindStaleRegistration(install_root, stubs);
    const auto next64 = Inspect(Architecture::X64), next32 = Inspect(Architecture::X86);
    const auto writes = fixture::mutation_calls;
    const auto repeated = RebindStaleRegistration(install_root, stubs);
    return moved.rebound == 2 && !moved.error && next64.enabled && next32.enabled &&
        !next64.conflict && !next32.conflict && next64.dll_path == stubs[0].dll_path &&
        next32.dll_path == stubs[1].dll_path && !repeated.error && repeated.skipped == 2 &&
        fixture::mutation_calls == writes && fixture::depth == 0;
}

bool VerifyDesktopDeliveryMigration(const std::wstring& scratch, const std::wstring& old64,
    const std::wstring& old32, const std::vector<pulse::dialog_auto::InstalledDialogDll>& stubs) {
    using namespace pulse::dialog_auto;
    namespace bridge = pulse::dialog_bridge_paths;
    const auto x64 = Architecture::X64, x86 = Architecture::X86;
    bridge::ActiveBridgePointer active;
    if (bridge::ReadActiveBridgePointer(bridge::CommonDialogBridgeRoot(), active)) return false;
    if (Disable(x64) || Disable(x86) || Enable(x64, old64) || Enable(x86, old32)) return false;
    const auto before = fixture::mutation_calls;
    const auto mismatch = RebindLegacyDeliveriesForCurrentUser(scratch);
    if (mismatch.error != ERROR_REVISION_MISMATCH || before != fixture::mutation_calls) return false;
    const auto moved = RebindLegacyDeliveriesForCurrentUser(active.install_root);
    if (moved.error || moved.rebound != 2 || Inspect(x64).dll_path != stubs[0].dll_path ||
        Inspect(x86).dll_path != stubs[1].dll_path) return false;
    // Give x64 an *orphaned* registration unrelated to the historical delivery.
    // Generic installer repair would adopt it; desktop maintenance must not.
    const auto foreign = std::filesystem::path(scratch) / DllNameFor(x64);
    std::filesystem::copy_file(old64, foreign);
    if (Disable(x64) || Enable(x64, foreign.wstring()) || !std::filesystem::remove(foreign) ||
        Disable(x86) || Enable(x86, old32) || Disable(x86)) return false;
    const auto writes = fixture::mutation_calls;
    const auto skipped = RebindLegacyDeliveriesForCurrentUser(active.install_root);
    const auto other = Inspect(x64), off = Inspect(x86);
    return !skipped.error && skipped.rebound == 0 && skipped.skipped == 2 && writes == fixture::mutation_calls &&
        other.enabled && other.dll_path == foreign.wstring() && !off.enabled && off.dll_path == old32;
}

bool VerifyRegisteredDisabledRetirement(const std::wstring& install_root, const std::wstring& old64,
    const std::wstring& next64) {
    using namespace pulse::dialog_auto;
    const auto x64 = Architecture::X64;
    Pe(old64, IMAGE_FILE_MACHINE_AMD64, true); Pe(next64, IMAGE_FILE_MACHINE_AMD64, true);
    if (Enable(x64, old64)) return false;
    // Only the journal flag is cleared, which is what an outside edit leaves behind.
    const auto config = fixture::Key(HKEY_CURRENT_USER, L"Software\\Pulse\\DialogAuto", KEY_WOW64_64KEY);
    fixture::nodes.at(config)->values[L"enabled"] = {REG_DWORD, std::vector<BYTE>(sizeof(DWORD), 0)};
    const auto before = Inspect(x64);
    if (before.enabled || before.conflict || !before.registered) return false;
    if (RegisteredBundleDigests(install_root).size() != 1) return false;  // cleanup must keep this version
    const auto moved = RebindStaleRegistration(install_root, {{x64, next64}});
    const auto after = Inspect(x64);
    const auto override_gone = !fixture::nodes.contains(fixture::Key(HKEY_CURRENT_USER,
        L"Software\\Classes\\CLSID\\{DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}", KEY_WOW64_64KEY));
    return !moved.error && moved.retired == 1 && moved.rebound == 0 && override_gone && !after.enabled &&
        !after.registered && !after.conflict && after.dll_path == old64 && RegisteredBundleDigests(install_root).empty();
}
