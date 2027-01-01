#include "../common/picker_user_storage.h"
#include "../common/picker_cloud_open.h"
#include "../picker_inprocess/picker_ui_api_v2.h"
#include <cstdio>
#include <filesystem>
#include <objbase.h>
#include <vector>
using namespace pulse::picker_user_storage;
int wmain(int argc, wchar_t** argv) {
    unsigned checks = 0, failures = 0;
    const auto check = [&](bool ok, const char* name) { ++checks; if (!ok) ++failures; std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); };
    Path path;
    check(Parse(L"\\\\?\\UNC\\server\\share\\dir\\file.txt", path) && path.unc && path.root == L"\\\\server\\share\\", "extended UNC has share root");
    std::vector<std::wstring> observed;
    unsigned drive_calls = 0;
    auto drive = [&](const std::wstring&) { ++drive_calls; return UINT{DRIVE_REMOVABLE}; };
    auto attributes = [&](const std::wstring& current, DWORD& flags) {
        observed.push_back(current); flags = current == path.value ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY; return DWORD{ERROR_SUCCESS};
    };
    check(CheckAncestors(path, true, drive, attributes, [] { return false; }) == ERROR_SUCCESS && drive_calls == 0,
        "UNC uses worker metadata rather than local drive classification");
    check(observed == std::vector<std::wstring>{L"\\\\server\\share", L"\\\\server\\share\\dir", L"\\\\server\\share\\dir\\file.txt"}, "UNC checks share and each ancestor once");
    for (const auto* invalid : {L"relative", L"C:relative", L"\\\\.\\pipe\\x", L"\\\\?\\GLOBALROOT\\Device\\x", L"\\\\server", L"\\\\server\\", L"\\\\server\\share\\..\\file", L"C:\\file:stream", L"C:\\a\\\\b"})
        check(!Parse(invalid, path), "device relative ADS and ambiguous paths rejected");
    check(Parse(L"\\\\?\\E:\\dir\\file.txt", path) && path.root == L"E:\\", "extended drive path normalized");
    for (UINT kind : {UINT{DRIVE_FIXED}, UINT{DRIVE_REMOVABLE}, UINT{DRIVE_REMOTE}})
        check(CheckAncestors(path, true, [=](const std::wstring&) { return kind; }, attributes, [] { return false; }) == ERROR_SUCCESS, "fixed removable mapped-network ordinary objects admitted");
    for (UINT kind : {UINT{DRIVE_CDROM}, UINT{DRIVE_RAMDISK}})
        check(CheckAncestors(path, true, [=](const std::wstring&) { return kind; }, attributes, [] { return false; }) == ERROR_NOT_SUPPORTED, "unimplemented storage classes remain unsupported");
    check(CheckAncestors(path, true, [](const std::wstring&) { return UINT{DRIVE_NO_ROOT_DIR}; }, attributes, [] { return false; }) == ERROR_PATH_NOT_FOUND, "removed drive root is unavailable");
    for (DWORD error : {DWORD{ERROR_ACCESS_DENIED}, DWORD{ERROR_NOT_READY}, DWORD{ERROR_BAD_NETPATH}, DWORD{ERROR_NETWORK_UNREACHABLE}})
        check(CheckAncestors(path, true, drive, [=](const std::wstring&, DWORD&) { return error; }, [] { return false; }) == error, "permission and disconnected-media errors preserved");
    for (DWORD flags : {DWORD{FILE_ATTRIBUTE_REPARSE_POINT}, DWORD{FILE_ATTRIBUTE_OFFLINE}, DWORD{0x00040000u}, DWORD{0x00400000u}})
        check(CheckAncestors(path, true, drive, [=](const std::wstring&, DWORD& result) { result = FILE_ATTRIBUTE_DIRECTORY | flags; return DWORD{ERROR_SUCCESS}; }, [] { return false; }) == ERROR_NOT_SUPPORTED, "strict policy still rejects links and recall attributes");
    observed.clear();
    check(CheckAncestors(path, true, drive, attributes, [] { return true; }) == ERROR_CANCELLED && observed.empty(), "cancel before callbacks");
    bool cancelled = false;
    check(CheckAncestors(path, true, drive, [&](const std::wstring&, DWORD& flags) { flags = FILE_ATTRIBUTE_DIRECTORY; cancelled = true; return DWORD{ERROR_ACCESS_DENIED}; }, [&] { return cancelled; }) == ERROR_CANCELLED, "stale generation wins after blocking metadata callback");
    check(SamePath(L"\\\\server\\share\\dir\\file.txt", L"\\\\?\\UNC\\SERVER\\SHARE\\dir\\file.txt"), "UNC final handle spelling compares canonically");
    check(!SamePath(L"\\\\server\\share\\file.txt", L"\\\\?\\UNC\\other\\share\\file.txt"), "changed network identity rejected");
    check(!SamePath(L"E:\\dir\\file.txt", L"E:\\elsewhere\\file.txt"), "redirected final object rejected");
    check(Parse(L"\\\\server\\share\\file.txt", path), "reconnect fixture parses");
    bool connected = false;
    auto reconnect = [&](const std::wstring& current, DWORD& flags) { if (!connected) return DWORD{ERROR_BAD_NETPATH}; flags = current == path.value ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY; return DWORD{ERROR_SUCCESS}; };
    check(CheckAncestors(path, true, drive, reconnect, [] { return false; }) == ERROR_BAD_NETPATH, "disconnected share fails without cached success");
    connected = true;
    check(CheckAncestors(path, true, drive, reconnect, [] { return false; }) == ERROR_SUCCESS, "reconnected share is probed again");
    Path cloud;
    check(Parse(L"D:\\Sync\\Desktop\\sample.zip", cloud), "cloud ZIP path");
    check(LocalOpenDrive(DRIVE_FIXED) && LocalOpenDrive(DRIVE_REMOVABLE) && !LocalOpenDrive(DRIVE_REMOTE),
          "mapped drives keep the network storage policy");
    const DWORD placeholder = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | pulse::fs::kAttrRecallOnDataAccess;
    const auto open = [&](DWORD directory_tag, DWORD leaf_tag, bool probe) {
        return CheckAncestors(cloud, probe, drive, [&](const std::wstring& part, DWORD& flags) {
            flags = part == cloud.value ? OpenAttributes(placeholder, leaf_tag)
                : OpenAttributes(FILE_ATTRIBUTE_DIRECTORY | placeholder, directory_tag);
            return DWORD{ERROR_SUCCESS};
        }, [] { return false; });
    };
    for (bool probe : {false, true}) {
        check(open(0x9000101A, 0x9000001A, probe) == ERROR_SUCCESS, "cloud parents and online-only ZIP");
        check(open(IO_REPARSE_TAG_MOUNT_POINT, 0x9000001A, probe) == ERROR_NOT_SUPPORTED, "reject parent junction");
        check(open(0x9000001A, IO_REPARSE_TAG_SYMLINK, probe) == ERROR_NOT_SUPPORTED, "reject leaf symlink");
        check(open(0x9000001A, 0, probe) == ERROR_NOT_SUPPORTED, "reject unknown tag");
    }
    for (DWORD recall : {DWORD{FILE_ATTRIBUTE_OFFLINE}, pulse::fs::kAttrRecallOnOpen, pulse::fs::kAttrRecallOnDataAccess}) {
        check(OpenAttributes(recall | FILE_ATTRIBUTE_READONLY, 0) == FILE_ATTRIBUTE_READONLY,
              "untagged recall does not remove unrelated file attributes");
        check(OpenAttributes(recall | FILE_ATTRIBUTE_DIRECTORY, 0) == FILE_ATTRIBUTE_DIRECTORY,
              "untagged recall preserves directory type");
    }
    check(OpenAttributes(placeholder | FILE_ATTRIBUTE_DIRECTORY | pulse::fs::kAttrRecallOnOpen, 0x9000F01A) == FILE_ATTRIBUTE_DIRECTORY,
          "cloud directory type survives recall flag removal");
    if (argc == 2) {
        check(std::filesystem::path(argv[1]).is_absolute(), "explicit absolute test provider");
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        HMODULE module = std::filesystem::path(argv[1]).is_absolute() ? LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
        using GetApi = HRESULT (WINAPI*)(uint32_t, uint32_t, PulsePickerUiV2Api*);
        auto get = module ? reinterpret_cast<GetApi>(GetProcAddress(module, "PulsePickerUiGetApiV2")) : nullptr;
        PulsePickerUiV2Api api{};
        check(get && get(2, sizeof(api), &api) == S_OK, "load real provider config validator");
        if (api.Initialize && api.ValidateConfig && api.Shutdown) {
            PulsePickerUiV2Initialize init{}; init.size = sizeof(init); init.version = 2;
            PulsePickerUiV2Session session = 0;
            const HRESULT initialized = api.Initialize(&init, &session);
            check(initialized == S_OK, "initialize real provider without UI");
            if (initialized == S_OK) {
                const std::wstring folder = L"\\\\server\\share";
                PulsePickerUiV2Config config{}; config.size = sizeof(config); config.version = 2;
                config.initial_folder = {folder.data(), static_cast<uint32_t>(folder.size())};
                config.access_policy = PULSE_PICKER_UI_V2_ACCESS_LOCAL_OPEN_V1;
                check(api.ValidateConfig(session, &config) == S_OK, "Open UNC syntax admitted without network I/O");
                {
                    // AutoCAD regression: Open with path-shaped SetFileName (absolute, relative, UNC, extended).
                    const std::wstring open_dir = L"C:\\fixture";
                    const std::wstring drive_root = L"C:\\";
                    const std::wstring computer = L"pulse:computer";
                    PulsePickerUiV2Config open_cfg{};
                    open_cfg.size = sizeof(open_cfg);
                    open_cfg.version = 2;
                    open_cfg.access_policy = PULSE_PICKER_UI_V2_ACCESS_LOCAL_OPEN_V1;
                    open_cfg.open_options = PULSE_PICKER_UI_V2_OPEN_ALLOW_MULTI_SELECT | PULSE_PICKER_UI_V2_OPEN_USE_DEFAULT_EXTENSION;
                    open_cfg.native_options = 0x20001A40u;
                    open_cfg.initial_folder = {open_dir.data(), static_cast<uint32_t>(open_dir.size())};
                    for (const std::wstring& valid_name : {
                             std::wstring(L"D:\\work\\projects\\2026\\floor-plan-v2.dwg"),
                             std::wstring(L"sub\\drawing.dwg"),
                             std::wstring(L"\\\\server\\share\\drawing.dwg"),
                             std::wstring(L"\\\\?\\D:\\work\\drawing.dwg"),
                             std::wstring(L"D:\\\u56fe\u7eb8\\\u65b9\u6848.dwg")}) {
                        open_cfg.filename = {valid_name.data(), static_cast<uint32_t>(valid_name.size())};
                        check(api.ValidateConfig(session, &open_cfg) == S_OK, "Open path-shaped SetFileName validates cleanly");
                    }
                    open_cfg.initial_folder = {drive_root.data(), static_cast<uint32_t>(drive_root.size())};
                    const std::wstring rel = L"sub\\drawing.dwg";
                    open_cfg.filename = {rel.data(), static_cast<uint32_t>(rel.size())};
                    check(api.ValidateConfig(session, &open_cfg) == S_OK, "Open drive-root initial folder + relative filename validates");
                    open_cfg.initial_folder = {computer.data(), static_cast<uint32_t>(computer.size())};
                    const std::wstring abs = L"D:\\work\\drawing.dwg";
                    open_cfg.filename = {abs.data(), static_cast<uint32_t>(abs.size())};
                    check(api.ValidateConfig(session, &open_cfg) == S_OK, "Open This PC initial folder + absolute filename validates");
                    open_cfg.filename = {rel.data(), static_cast<uint32_t>(rel.size())};
                    check(api.ValidateConfig(session, &open_cfg) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
                          "Open This PC initial folder + relative filename rejected");
                    open_cfg.initial_folder = {open_dir.data(), static_cast<uint32_t>(open_dir.size())};
                    for (const std::wstring& invalid_name : {
                             std::wstring(L"*.dwg"),
                             std::wstring(L"D:\\work\\"),
                             std::wstring(L"sub\\..\\drawing.dwg"),
                             std::wstring(L"C:relative.dwg"),
                             std::wstring(L"\\rooted.dwg"),
                             std::wstring(L"D:\\work\\a.dwg:stream"),
                             std::wstring(L"D:/work/a.dwg")}) {
                        open_cfg.filename = {invalid_name.data(), static_cast<uint32_t>(invalid_name.size())};
                        check(api.ValidateConfig(session, &open_cfg) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
                              "Open invalid path-shaped filename rejected");
                    }
                    PulsePickerUiV2Config folder_cfg{};
                    folder_cfg.size = sizeof(folder_cfg);
                    folder_cfg.version = 2;
                    folder_cfg.access_policy = PULSE_PICKER_UI_V2_ACCESS_FOLDER_V1;
                    folder_cfg.initial_folder = {open_dir.data(), static_cast<uint32_t>(open_dir.size())};
                    folder_cfg.filename = {abs.data(), static_cast<uint32_t>(abs.size())};
                    check(api.ValidateConfig(session, &folder_cfg) == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
                          "PickFolders still rejects path-shaped filename");
                }
                config.access_policy = PULSE_PICKER_UI_V2_ACCESS_FOLDER_V1;
                check(api.ValidateConfig(session, &config) == S_OK, "Folder UNC syntax admitted without network I/O");
                config.access_policy = PULSE_PICKER_UI_V2_ACCESS_LOCAL_SAVE_V1;
                config.save_options = PULSE_PICKER_UI_V2_SAVE_OVERWRITE_PROMPT;
                check(api.ValidateConfig(session, &config) == S_OK, "Save UNC folder admitted without network I/O");
                const std::wstring local = L"C:\\", label = L"Share";
                config.initial_folder = {local.data(), static_cast<uint32_t>(local.size())};
                PulsePickerUiV2Place place{}; place.size = sizeof(place);
                place.label = {label.data(), static_cast<uint32_t>(label.size())}; place.path = {folder.data(), static_cast<uint32_t>(folder.size())};
                config.places = &place; config.place_count = 1;
                check(api.ValidateConfig(session, &config) == S_OK, "Save UNC places admitted");
                check(api.Shutdown(session) == S_OK, "shutdown real config validator");
            }
        }
        if (module) FreeLibrary(module);
        if (SUCCEEDED(com)) CoUninitialize();
    }
    std::printf("Checks=%u failures=%u; injected storage only, no real UNC or USB certification\n", checks, failures);
    return failures ? 1 : 0;
}
