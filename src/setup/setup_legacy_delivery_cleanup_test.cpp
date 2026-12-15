#include "setup_legacy_delivery_cleanup.h"
#include "../dialog_launcher/managed_launch_profile.h"
#include <windows.h>
#include <filesystem>
#include <cstdio>
namespace pulse::setup {
LegacyCleanupReport CleanupLegacyDeliveryTree(const std::wstring&, const std::wstring&);
}
namespace fs = std::filesystem;
int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    const std::wstring mode(argv[1]);
    const auto local = fs::absolute(argv[2]).lexically_normal();
    if (local.parent_path().filename() != L"legacy-delivery-cleanup-20261203" || local.filename() != L"fixture") return 2;
    const auto candidate = local / L"Pulse" / L"DialogBridge" / L"1.0.60-delivery-00000000000000000000000000000000";
    const auto host = candidate / L"DialogBridge" / L"1cf6021fb89bdc29c9230c4dd9ebcf1180deedab06a90bad5cbea4da433f5e83" / L"pulse.exe";
    const auto dll = candidate / L"DialogBridge" / L"de27d3f7f8ceb9092a3a2a49b5be08c0d5cfab991619f99a50cb00496a977075" / L"PulseDialogAuto32.dll";
    const auto app = mode == L"current" ? candidate : local / L"Installed";
    const auto operation = local / L"Pulse" / L"DialogManagement" / L"operations" /
        L"{01234567-0123-4567-89AB-0123456789AB}";
    if (mode == L"profile") {
        fs::create_directories(operation);
        pulse::dialog_launcher::ManagedLaunchProfile p;
        p.format_version = 2; p.machine = IMAGE_FILE_MACHINE_I386;
        p.bundle_root = dll.parent_path().native();
        const auto digest = dll.parent_path().filename().native();
        for (wchar_t ch : digest) p.manifest_digest.push_back(static_cast<char>(ch));
        p.component_root = p.bundle_root; p.host = host.native(); p.runtime = dll.native();
        p.launcher = (dll.parent_path()/L"PulseDialogLauncher.exe").native(); p.target = host.native();
        p.cwd = p.bundle_root; p.control_root = (operation / L"control").native();
        if (pulse::dialog_launcher::SaveProfile((operation/L"launch.profile").native(),p)) return 2;
    }
    HANDLE held = INVALID_HANDLE_VALUE, mapping = nullptr;
    void* mapped = nullptr;
    const std::wstring test_key = L"Software\\PulseLegacyCleanupTest-" + std::to_wstring(GetCurrentProcessId());
    HKEY hive = nullptr;
    DWORD disposition = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, test_key.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
        nullptr, &hive, &disposition) || disposition != REG_CREATED_NEW_KEY || RegOverridePredefKey(HKEY_CURRENT_USER, hive)) return 2;
    if (mode == L"journal" || mode == L"com") {
        const wchar_t* key = mode == L"journal" ? LR"(Software\Pulse\DialogAuto32)" :
            LR"(Software\Classes\CLSID\{DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}\InprocServer32)";
        HKEY sub = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, REG_OPTION_VOLATILE, KEY_SET_VALUE | KEY_WOW64_32KEY,
                nullptr, &sub, nullptr) || RegSetValueExW(sub, mode == L"journal" ? L"DllPath" : nullptr, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(dll.c_str()), static_cast<DWORD>((dll.native().size() + 1) * sizeof(wchar_t)))) return 2;
        RegCloseKey(sub);
    }
    if (mode == L"busy" || mode == L"reader" || mode == L"image") {
        auto path = mode == L"image" ? host : dll;
        held = CreateFileW(path.c_str(), GENERIC_READ, mode == L"busy" ? FILE_SHARE_READ :
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (held == INVALID_HANDLE_VALUE) return 2;
        if (mode == L"image") {
            mapping = CreateFileMappingW(held, nullptr, SEC_IMAGE | PAGE_READONLY, 0, 0, nullptr);
            if (!mapping || !(mapped = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0))) return 2;
            CloseHandle(held); held = INVALID_HANDLE_VALUE;
        }
    }
    const auto r = pulse::setup::CleanupLegacyDeliveryTree(local.native(), app.native());
    if (mode == L"profile") {
        fs::remove(operation / L"launch.profile"); fs::remove(operation);
    }
    if (mapped) UnmapViewOfFile(mapped);
    if (mapping) CloseHandle(mapping);
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
    RegCloseKey(hive);
    RegDeleteTreeW(HKEY_CURRENT_USER, test_key.c_str());
    std::printf("removed=%u retained=%u retryable=%u error=%lu\n",r.removed,r.retained,r.retryable,r.error);
    if (mode == L"remove") return r.removed == 1 && !r.retained && !r.error && !fs::exists(candidate) ? 0 : 1;
    if (mode == L"absent") return !r.removed && !r.retained && !r.error ? 0 : 1;
    const bool busy = mode == L"busy" || mode == L"reader" || mode == L"image";
    const bool reference = mode == L"journal" || mode == L"com" || mode == L"profile" || mode == L"current";
    return !r.removed && r.retained == 1 && (!reference || r.error == ERROR_CURRENT_DIRECTORY) &&
        r.retryable == (busy ? 1u : 0u) && fs::exists(host) && fs::exists(dll) ? 0 : 1;
}
