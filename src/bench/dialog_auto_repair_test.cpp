#include "../common/dialog_auto_repair.h"
#include "../common/dialog_auto_ownership.h"
#include "../common/dialog_legacy_delivery.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

bool VerifyDeliveryRegistryMigration(const std::wstring&, const std::wstring&, const std::wstring&,
    const std::vector<pulse::dialog_auto::InstalledDialogDll>&);
bool VerifyDesktopDeliveryMigration(const std::wstring&, const std::wstring&, const std::wstring&,
    const std::vector<pulse::dialog_auto::InstalledDialogDll>&);
bool VerifyRegisteredDisabledRetirement(const std::wstring&, const std::wstring&, const std::wstring&);

namespace {
namespace fs = std::filesystem;
using namespace pulse::dialog_auto;
unsigned checks = 0, failures = 0;
void Check(bool okay, const char* name) {
    ++checks; if (!okay) ++failures;
    std::printf("[%s] %s\n", okay ? "PASS" : "FAIL", name); std::fflush(stdout);
}
size_t Index(Architecture a) { return a == Architecture::X64 ? 0 : 1; }
struct Fake {
    std::array<Status, 2> states{};
    std::vector<std::wstring> calls;
    DWORD fail_enable = ERROR_SUCCESS;
    RegistrationApi Api() {
        RegistrationApi api;
        api.inspect = [this](Architecture a) { return states[Index(a)]; };
        api.enable = [this](Architecture a, const std::wstring& p) {
            calls.push_back(L"enable " + p); auto& s = states[Index(a)]; s.enabled = true; s.dll_path = p; return DWORD{0};
        };
        api.enable_if_unclaimed = [this](Architecture a, const std::wstring& p) {
            calls.push_back(L"unclaimed " + p); auto& s = states[Index(a)];
            if (s.enabled || (!s.dll_path.empty() && _wcsicmp(s.dll_path.c_str(), p.c_str()) != 0)) return DWORD{ERROR_ALREADY_EXISTS};
            s.enabled = true; s.dll_path = p; return DWORD{0};
        };
        api.disable_for = [this](Architecture a, const std::wstring& p) {
            calls.push_back(L"disable " + p); auto& s = states[Index(a)];
            if (_wcsicmp(s.dll_path.c_str(), p.c_str()) != 0) return DWORD{ERROR_ALREADY_EXISTS};
            s.enabled = false; return DWORD{0};  // the journal keeps the old path
        };
        api.enable_if_disabled_for = [this](Architecture a, const std::wstring& old_path, const std::wstring& p) {
            calls.push_back(L"rebind " + p); auto& s = states[Index(a)];
            if (fail_enable) return fail_enable;
            if (s.enabled || _wcsicmp(s.dll_path.c_str(), old_path.c_str()) != 0) return DWORD{ERROR_ALREADY_EXISTS};
            s.enabled = true; s.dll_path = p; return DWORD{0};
        };
        api.rebind_active = [this, disable = api.disable_for, enable = api.enable_if_disabled_for](
            Architecture arch, const std::wstring& old_path, const std::wstring& stub) {
            const auto& state = states[Index(arch)];
            if (!state.enabled || state.conflict || state.dll_path != old_path) return DWORD{ERROR_REVISION_MISMATCH};
            if (const DWORD error = disable(arch, old_path)) return error;
            return enable(arch, old_path, stub);
        };
        return api;
    }
};
std::wstring Dll(const fs::path& root, const std::wstring& digest, Architecture a) {
    return (root / L"DialogBridge" / digest / DllNameFor(a)).wstring();
}
}

int wmain(int argc, wchar_t** argv) try {
    const fs::path base = fs::absolute(L"bench_data");
    const fs::path root = base / (L"dialog-rebind-" + std::to_wstring(GetCurrentProcessId()));
    const fs::path foreign = base / (L"dialog-rebind-foreign-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec); fs::remove_all(foreign, ec);
    const std::wstring old_digest(64, L'e'), new64(64, L'3'), new86(64, L'5');
    for (const auto& d : {new64, new86}) fs::create_directories(root / L"DialogBridge" / d);
    const std::vector<InstalledDialogDll> current{{Architecture::X64, Dll(root, new64, Architecture::X64)},
                                                  {Architecture::X86, Dll(root, new86, Architecture::X86)}};
    if ((argc == 3 || argc == 4) && std::wstring_view(argv[1]) == L"--delivery") {
        // Optional archived payload and protected installed stubs; never register them.
        const fs::path delivery(argv[2]);
        const std::wstring sha64 = L"1cf6021fb89bdc29c9230c4dd9ebcf1180deedab06a90bad5cbea4da433f5e83";
        const std::wstring sha32 = L"de27d3f7f8ceb9092a3a2a49b5be08c0d5cfab991619f99a50cb00496a977075";
        const fs::path common(DefaultCommonDialogBridgeRoot());
        const std::vector<InstalledDialogDll> stubs{
            {Architecture::X64, (common / StubDllNameFor(Architecture::X64)).wstring()},
            {Architecture::X86, (common / StubDllNameFor(Architecture::X86)).wstring()}};
        Fake fake;
        fake.states[0] = {true, false, 0, Dll(delivery, sha64, Architecture::X64)};
        fake.states[1] = {true, false, 0, Dll(delivery, sha32, Architecture::X86)};
        const auto original = fake.states;
        Check(fs::is_regular_file(original[0].dll_path) && fs::is_regular_file(original[1].dll_path),
            "archived delivery inputs exist (read-only)");
        const auto moved = RebindStaleRegistration(root.wstring(), stubs, fake.Api());
        Check(!moved.error && moved.rebound == 2 && fake.states[0].enabled && fake.states[1].enabled &&
            fake.states[0].dll_path == stubs[0].dll_path && fake.states[1].dll_path == stubs[1].dll_path,
            "both enabled archived deliveries migrate to protected same-architecture stubs");
        Check(VerifyDeliveryRegistryMigration(root.wstring(), original[0].dll_path, original[1].dll_path, stubs),
            "production journal and CLSID code rebinds both isolated registry views and repeats without writes");
        Check(VerifyDesktopDeliveryMigration(root.wstring(), original[0].dll_path, original[1].dll_path, stubs),
            "desktop HKCU cutover validates installed root, moves both views, skips foreign orphan and opted-out journal");
        fake.states = original; fake.calls.clear();
        const auto untrusted = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(!untrusted.rebound && fake.calls.empty(), "delivery migration declines non-stub destination");
        fake.fail_enable = ERROR_ACCESS_DENIED;
        const auto failed = RebindStaleRegistration(root.wstring(), {stubs[0]}, fake.Api());
        Check(failed.error == ERROR_ACCESS_DENIED && !fake.states[0].enabled &&
            fake.calls.size() == 2 && fake.calls.back() == L"rebind " + stubs[0].dll_path,
            "failed delivery cutover never re-enables a user-writable server");
        fake.states = original; fake.calls.clear();
        auto racer = fake.Api();
        racer.rebind_active = [&, move = racer.rebind_active](Architecture a, const std::wstring& old_path,
            const std::wstring& stub) {
            fake.states[Index(a)].enabled = false;
            return move(a, old_path, stub);
        };
        const auto raced = RebindStaleRegistration(root.wstring(), {stubs[0]}, racer);
        Check(raced.error == ERROR_REVISION_MISMATCH && !fake.states[0].enabled && fake.calls.empty(),
            "concurrent opt-out before cutover is preserved");
        if (argc == 4) {
            // Read-only fixture populated by scripts/test_dialog_delivery_migration.ps1.
            const fs::path local(argv[3]);
            const fs::path tree = local / L"Pulse" / L"DialogBridge";
            const auto candidate = [&](wchar_t id) {
                return tree / (L"1.0.60-delivery-" + std::wstring(32, id));
            };
            pulse::dialog_bundle::BundleLease lease;
            const auto verified = [&](const fs::path& src, Architecture arch = Architecture::X64) {
                return TryLeaseLegacyDelivery(local.wstring(), arch, src.wstring(), lease);
            };
            Check(verified(Dll(candidate(L'1'), sha64, Architecture::X64)), "independent complete fixture authenticates");
            Check(!verified(Dll(candidate(L'2'), sha64, Architecture::X64)), "tampered DLL in pinned manifest folder rejected");
            Check(!verified(Dll(candidate(L'3'), sha64, Architecture::X64)), "junction to genuine release rejected");
            Check(!verified(Dll(candidate(L'4'), sha64, Architecture::X64)), "unrecognized bytes in manifest rejected");
            Check(!verified(original[0].dll_path), "genuine DLL outside supplied Known Folder rejected");
            Check(!verified(Dll(candidate(L'z'), sha64, Architecture::X64)), "nonhex delivery id rejected");
            Check(!verified(Dll(candidate(L'1'), sha64, Architecture::X64), Architecture::X86),
                "opposite architecture registration rejected");
        }
    } else if (argc != 1) return 2;
    {
        Fake fake;  // the field case: both registrations on a version setup already removed
        fake.states[0] = {true, false, 0, Dll(root, old_digest, Architecture::X64)};
        fake.states[1] = {true, false, 0, Dll(root, old_digest, Architecture::X86)};
        const auto result = RebindStaleRegistration(root.wstring(), current, fake.Api());
        Check(!result.error && result.rebound == 2 && fake.states[0].enabled && fake.states[1].enabled &&
            fake.states[0].dll_path == current[0].dll_path && fake.states[1].dll_path == current[1].dll_path,
            "registrations on a removed version move to the current bundles and stay enabled");
        Check(fake.calls.size() >= 4 && fake.calls[0].starts_with(L"disable ") && fake.calls.back().starts_with(L"rebind "),
            "old path is disabled before the guarded rebind");
        const auto again = RebindStaleRegistration(root.wstring(), current, fake.Api());
        Check(!again.error && again.rebound == 0 && again.skipped == 2, "already current registrations are left alone");
    }
    {
        Fake fake;  // owned but still present older version (upgrade before cleanup)
        fs::create_directories(root / L"DialogBridge" / std::wstring(64, L'f'));
        fake.states[0] = {true, false, 0, Dll(root, std::wstring(64, L'f'), Architecture::X64)};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(!result.error && result.rebound == 1 && fake.states[0].dll_path == current[0].dll_path,
            "registration on an older present version of this install is moved");
    }
    {
        Fake fake;
        fake.states[0] = {false, false, 0, Dll(root, old_digest, Architecture::X64)};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(result.rebound == 0 && fake.calls.empty() && !fake.states[0].enabled, "disabled registration is never turned on");
    }
    {
        Fake fake;  // the journal says disabled, but both CLSID overrides are still registered
        const auto old64 = Dll(root, old_digest, Architecture::X64);
        fake.states[0] = {false, false, 0, old64, true};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(!result.error && result.retired == 1 && result.rebound == 0 && result.skipped == 0 &&
            fake.calls.size() == 1 && fake.calls[0] == L"disable " + old64 && !fake.states[0].enabled,
            "registered-but-disabled override on a removed version is retired, never turned on");
    }
    {
        Fake fake;  // registered but disabled, and not this installation's DLL
        fs::create_directories(foreign);
        const auto other = (foreign / DllNameFor(Architecture::X64)).wstring();
        fake.states[0] = {false, false, 0, other, true};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(!result.error && result.retired == 0 && result.skipped == 1 && fake.calls.empty(),
            "registered-but-disabled foreign override is untouched");
    }
    {
        Fake fake;  // x64 is enabled on the old version, x86 is registered but disabled on it
        fake.fail_enable = ERROR_ACCESS_DENIED;
        fake.states[0] = {true, false, 0, Dll(root, old_digest, Architecture::X64)};
        fake.states[1] = {false, false, 0, Dll(root, old_digest, Architecture::X86), true};
        const auto result = RebindStaleRegistration(root.wstring(), current, fake.Api());
        Check(result.error == ERROR_ACCESS_DENIED && result.rebound == 0 && result.retired == 1 &&
            !fake.states[0].enabled && fake.states[0].dll_path == Dll(root, old_digest, Architecture::X64) &&
            !fake.states[1].enabled, "failed rebind leaves every registration off, the retired override included");
    }
    {
        Fake fake;  // another installation whose DLL exists
        fs::create_directories(foreign);
        const auto other = (foreign / DllNameFor(Architecture::X64)).wstring();
        HANDLE h = CreateFileW(other.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        fake.states[0] = {true, false, 0, other};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(result.rebound == 0 && fake.calls.empty() && fake.states[0].dll_path == other, "live foreign registration is untouched");
    }
    {
        Fake fake;
        fake.states[0] = {true, true, 0, Dll(root, old_digest, Architecture::X64)};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(result.rebound == 0 && fake.calls.empty(), "conflicting registration is untouched");
    }
    {
        Fake fake;
        fake.fail_enable = ERROR_ACCESS_DENIED;
        fake.states[0] = {true, false, 0, Dll(root, old_digest, Architecture::X64)};
        const auto result = RebindStaleRegistration(root.wstring(), {current[0]}, fake.Api());
        Check(result.error != ERROR_SUCCESS && result.rebound == 0, "failed rebind is reported, never counted");
    }
    {
        Fake fake;
        fake.states[0] = {true, false, 0, Dll(root, std::wstring(64, L'A'), Architecture::X64)};
        fake.states[1] = {false, false, 0, Dll(root, new86, Architecture::X86)};
        const auto digests = RegisteredBundleDigests(root.wstring(), fake.Api());
        Check(digests.size() == 1 && digests[0] == std::wstring(64, L'a'), "enabled registration digest is reported in lowercase; disabled one is not");
        fake.states[1].registered = true;  // overrides still present although the journal says disabled
        const auto live = RegisteredBundleDigests(root.wstring(), fake.Api());
        Check(live.size() == 2 && live[1] == new86, "digest named by a registered-but-disabled override is protected too");
        fake.states[1].registered = false;
        fake.states[0].dll_path = (foreign / DllNameFor(Architecture::X64)).wstring();
        Check(RegisteredBundleDigests(root.wstring(), fake.Api()).empty(), "registration outside this install names no digest");
    }
    {
        Fake fake;
        const std::wstring common_stub64 = DefaultCommonDialogBridgeRoot() + L"\\" + StubDllNameFor(Architecture::X64);
        const std::wstring common_stub32 = DefaultCommonDialogBridgeRoot() + L"\\" + StubDllNameFor(Architecture::X86);
        fake.states[0] = {true, false, 0, Dll(root, old_digest, Architecture::X64)};
        fake.states[1] = {true, false, 0, Dll(root, old_digest, Architecture::X86)};
        const std::vector<InstalledDialogDll> stubs{{Architecture::X64, common_stub64}, {Architecture::X86, common_stub32}};
        const auto result = RebindStaleRegistration(root.wstring(), stubs, fake.Api());
        Check(!result.error && result.rebound == 2 &&
            fake.states[0].enabled && fake.states[0].dll_path == common_stub64 &&
            fake.states[1].enabled && fake.states[1].dll_path == common_stub32,
            "legacy DialogBridge registrations rebind to fixed-path Common Files Stub DLLs");
        Check(RegisteredBundleDigests(root.wstring(), fake.Api()).empty(),
            "after rebinding to Stub DLLs no legacy DialogBridge digest stays protected");
        const auto again = RebindStaleRegistration(root.wstring(), stubs, fake.Api());
        Check(!again.error && again.rebound == 0 && again.skipped == 2,
            "Stub registrations are recognized as current and skipped on repeat rebind");
    }
    {
        fs::create_directories(root / L"DialogBridge" / old_digest);
        Check(VerifyRegisteredDisabledRetirement(root.wstring(), Dll(root, old_digest, Architecture::X64), current[0].dll_path),
            "production journal and CLSID code retires a registered-but-disabled override and keeps its version until then");
    }
    {
        const fs::path pkg_root = base / (L"dialog-shadow-scan-" + std::to_wstring(GetCurrentProcessId()));
        fs::remove_all(pkg_root, ec);
        const fs::path clean_helium = pkg_root / L"CleanApp_12345" / L"SystemAppData" / L"Helium";
        const fs::path stale_helium = pkg_root / L"StaleApp_67890" / L"SystemAppData" / L"Helium";
        fs::create_directories(clean_helium);
        fs::create_directories(stale_helium);

        auto write_blob = [](const fs::path& p, const std::string& data) {
            HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            DWORD written = 0;
            WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
            CloseHandle(h);
        };
        std::string clean(4096, '\0');
        std::memcpy(clean.data(), "regf", 4);
        write_blob(clean_helium / L"UserClasses.dat", clean);

        std::string stale = clean;
        const std::string owner_ascii = "PulseDialogAutoOwner";
        const std::wstring token_w = L"Pulse.DialogAuto.v1";
        const std::wstring dll_w = L"C:\\Program Files\\Pulse\\DialogBridge\\dead\\PulseDialogAuto64.dll";
        stale.replace(256, owner_ascii.size(), owner_ascii);
        stale.replace(512, token_w.size() * sizeof(wchar_t), reinterpret_cast<const char*>(token_w.data()), token_w.size() * sizeof(wchar_t));
        stale.replace(1024, dll_w.size() * sizeof(wchar_t), reinterpret_cast<const char*>(dll_w.data()), dll_w.size() * sizeof(wchar_t));
        write_blob(stale_helium / L"UserClasses.dat", stale);

        const auto scan = DetectStalePackageDialogShadows(pkg_root.wstring());
        Check(scan.packages_scanned == 2 && scan.stale_packages == 1 && scan.sample_package == L"StaleApp_67890",
            "DetectStalePackageDialogShadows identifies MSIX UserClasses.dat with legacy PulseDialogAuto shadow");
        fs::remove_all(pkg_root, ec);
    }
    fs::remove_all(root, ec); fs::remove_all(foreign, ec);
    std::printf("checks=%u failures=%u\n", checks, failures);
    return failures ? 1 : 0;
} catch (const std::exception& e) {
    std::printf("[FAIL] unexpected exception: %s\n", e.what());
    return 2;
}
