#include "app_internal.h"
#include "seven_zip_store_probe.h"
#include "extensions/native/command_contributions.h"
#include "extensions/native/staging_adapter_host.h"
#include "../common/json_value.h"
#include "../common/windows_compat.h"
#include <cmath>
#include "../ui/fluent_menu.h"
#include "../ui/folder_picker_dialog.h"
#include "../bench/picker_interaction_test_api.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <windowsx.h>

namespace {
HWND probe_owner = nullptr;
bool hash_dialog = false;
std::wstring dialog_text;
void CALLBACK ProbeDialogTimer(HWND, UINT, UINT_PTR, DWORD) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM) -> BOOL {
        wchar_t name[80]{}; GetClassNameW(hwnd, name, 80);
        if (!wcscmp(name, L"PulseFormDialogWindow") && IsWindowVisible(hwnd)) {
            hash_dialog = true;
            EnumChildWindows(hwnd, [](HWND child, LPARAM) -> BOOL {
                const int count = GetWindowTextLengthW(child);
                std::wstring text(static_cast<size_t>(count) + 1, L'\0');
                GetWindowTextW(child, text.data(), count + 1);
                text.resize(static_cast<size_t>(count));
                dialog_text += text + L"\n";
                return TRUE;
            }, 0);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return TRUE;
    }, 0);
}
void CALLBACK ProbeMenuTimer(HWND, UINT, UINT_PTR timer, DWORD) {
    KillTimer(probe_owner, timer);
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM) -> BOOL {
        wchar_t name[80]{}; GetClassNameW(hwnd, name, 80);
        if (!wcscmp(name, L"PulseFluentMenu") && IsWindowVisible(hwnd)) {
            PostMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(65, 40));
            PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(65, 40));
            PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(65, 40));
        }
        return TRUE;
    }, 0);
}
void CALLBACK ProbeTimeout(HWND, UINT, UINT_PTR timer, DWORD) {
    KillTimer(probe_owner, timer);
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM) -> BOOL {
        wchar_t name[80]{}; GetClassNameW(hwnd,name,80);
        if (!wcscmp(name,L"PulseFluentMenu")) PostMessageW(hwnd,WM_KEYDOWN,VK_ESCAPE,0);
        return TRUE;
    },0);
}
void CALLBACK ProbeAcceptPickerTimer(HWND hwnd, UINT, UINT_PTR timer, DWORD) {
    pulse::ui::PickerInteractionTest inspect;
    if (!SendMessageW(hwnd, pulse::ui::kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&inspect)) ||
        !inspect.ready || inspect.chosen.empty()) return;
    KillTimer(hwnd, timer);
    const auto x = (inspect.primary.left + inspect.primary.right) / 2;
    const auto y = (inspect.primary.top + inspect.primary.bottom) / 2;
    PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
    PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
}
void CALLBACK ProbeCancelPickerTimer(HWND hwnd, UINT, UINT_PTR timer, DWORD) {
    KillTimer(hwnd, timer);
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
}
bool Await(const std::function<bool()>& predicate) {
    const auto until = GetTickCount64() + 30000;
    do {
        if (predicate()) return true;
        MSG message{};
        for (int i=0;i<64 && PeekMessageW(&message,nullptr,0,0,PM_REMOVE);++i) {
            if (message.message==WM_QUIT) {PostQuitMessage(static_cast<int>(message.wParam));return false;}
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        MsgWaitForMultipleObjectsEx(0,nullptr,10,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
    } while(GetTickCount64()<until);
    return predicate();
}
std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path,std::ios::binary); return {std::istreambuf_iterator<char>(in),{}};
}
}
int RunExtensionStoreOperationsTest(pulse::AppState& s, const wchar_t* directory) {
    using namespace pulse;
    namespace fs=std::filesystem;
    if(!s.isolatedTest || !directory) return 2;
    const fs::path root=fs::path(directory)/L"operations";
    fs::create_directories(root);
    std::ofstream log(root/L"operations.log");
    int failures=0;
    auto check=[&](bool ok,const char* what){log<<(ok?"[PASS] ":"[FAIL] ")<<what<<std::endl;if(!ok)++failures;return ok;};
    const auto fixture=root/(L"fixture-"+std::to_wstring(GetTickCount64()));
    fs::create_directories(fixture);
    const bool layout_only = GetEnvironmentVariableW(L"PULSE_TEST_STAGING_PICKER_LAYOUT", nullptr, 0) != 0;
    if (layout_only) {
        constexpr unsigned char empty_zip[22] = {0x50, 0x4b, 0x05, 0x06};
        std::ofstream zip(fixture/L"payload.zip", std::ios::binary);
        zip.write(reinterpret_cast<const char*>(empty_zip), sizeof(empty_zip));
        fs::create_directory(fixture/L"subfolder");
        const int package = store_probe::SevenZipPackage();
        const bool started = package >= 0 && extensions::native::EnsureCommandPackageStarted(s, static_cast<size_t>(package));
        if (!started && package >= 0) log << "plugin start status=" << extensions::native::PackageLastStatus(s.hwnd, static_cast<size_t>(package)) << std::endl;
        if (!check(static_cast<bool>(zip) && started && Await([&]{return store_probe::SevenZipPage(s) != nullptr;}),
                   "load the installed test 7-Zip plugin locally, without contacting the catalog")) return 1;
    } else {
        std::ofstream(fixture/L"payload.txt",std::ios::binary)<<"abc";
    }
    pulse::store_probe::SetSevenZipState(s,"format","1"); pulse::store_probe::SetSevenZipState(s,"level","1");
    pulse::store_probe::SetSevenZipState(s,"mode","1"); pulse::store_probe::SetSevenZipState(s,"location","0");
    pulse::store_probe::SetSevenZipState(s,"placement0","true");
    for(int i=0;i<6;++i)pulse::store_probe::SetSevenZipState(s,"cmd"+std::to_string(i),"true");
    CloseSettings(s);
    NavigateTo(s,fixture.wstring());
    const bool loaded = Await([&] {
        auto* tab = ActiveTab(s);
        std::error_code error;
        return tab && !tab->loading && tab->EntryCount() > 0 && fs::equivalent(fs::path(tab->current_path), fixture, error);
    });
    if (auto* tab = ActiveTab(s)) log << "navigation current=" << json::Utf8(tab->current_path)
        << " expected=" << json::Utf8(fixture.wstring()) << " loading=" << tab->loading << " entries=" << tab->EntryCount() << std::endl;
    if(!check(loaded,"real fixture directory loaded")) { OpenSettingsTab(s,8); return 1; }
    extensions::native::SetStagingConfirmObserver([](HWND window){PostMessageW(window,WM_KEYDOWN,VK_RETURN,0);});
    probe_owner=s.hwnd;
    struct Cleanup{AppState& s;~Cleanup(){extensions::native::SetStagingConfirmObserver({});KillTimer(s.hwnd,0x7345);KillTimer(s.hwnd,0x7346);KillTimer(s.hwnd,0x7347);extensions::native::SetStagingPickerObserver({});extensions::native::SetStagingPickerLayoutStoreForTest({});probe_owner=nullptr;}} cleanup{s};
    auto invoke=[&](const wchar_t* file,const wchar_t* id,bool expect_task=true){
        auto* tab=ActiveTab(s);bool selected=false;
        for(size_t i=0;tab && i<tab->EntryCount();++i)if(tab->EntryAt(i).name==file){tab->SelectOnly(static_cast<int>(i));selected=true;break;}
        if(!check(selected,"select actual fixture file"))return uint64_t{0};
        // Settings commits re-register the plugin's commands asynchronously; wait for this one.
        ui::FluentMenuItem chosen;
        Await([&]{
            for(const auto& row:extensions::native::ContextMenuCommandRows(s))
                if(extensions::native::CommandIdentity(s,row.command)==id){chosen=row;return true;}
            return false;
        });
        log<<"command="<<json::Utf8(id)<<" token="<<chosen.command<<std::endl;
        if(!check(chosen.command!=0 && EnsureMenu(s),"real plugin command is registered"))return uint64_t{0};
        // Keep the production row and click it through the real popup loop.
        chosen.group_start=chosen.group_end=true;
        const uint64_t previous=s.ops.Status().task_id;
        SetTimer(s.hwnd,0x7345,300,ProbeMenuTimer);
        SetTimer(s.hwnd,0x7347,5000,ProbeTimeout);
        const int command=s.menu->TrackPopup(POINT{120,120},{chosen});
        KillTimer(s.hwnd,0x7347);
        check(command==chosen.command,"mouse click returns the native command token");
        DispatchMenuCommand(s,command);
        if (!expect_task) return uint64_t{0};
        uint64_t task=0;
        Await([&]{const auto status=s.ops.Status();if(status.external && status.task_id!=previous)task=status.task_id;return task!=0;});
        check(task!=0,"native command creates an actual external task");
        return task;
    };
    auto finish=[&](uint64_t task){
        const bool done=task && Await([&]{const auto status=s.ops.QueryTask(task);return status && !status->active;});
        const auto status=s.ops.QueryTask(task);
        if(status) log<<"task="<<task<<" outcome="<<static_cast<int>(status->external_outcome)<<" bytes="<<status->transferred_bytes<<" error="<<json::Utf8(status->last_error)<<std::endl;
        return done && status && status->external_outcome==ops::ExternalOutcome::Completed;
    };
    if (!layout_only) {
        const auto compressed=invoke(L"payload.txt",L"native:pulse.7zip:quick-compress");
        check(finish(compressed),"quick compression completes through plugin worker and host publication");
        const auto archive=fixture/L"payload.zip";
        check(fs::exists(archive)&&fs::file_size(archive)>3,"real zip output is published");
        ScheduleFolderRefresh(s);
        Await([&]{auto* tab=ActiveTab(s);for(size_t i=0;tab && i<tab->EntryCount();++i)if(tab->EntryAt(i).name==L"payload.zip")return true;return false;});
        check(finish(invoke(L"payload.zip",L"native:pulse.7zip:test-archive")),"actual archive test completes successfully");
        check(finish(invoke(L"payload.zip",L"native:pulse.7zip:extract")),"actual archive extraction completes successfully");
        check(ReadFile(fixture/L"payload"/L"payload.txt")=="abc","extracted bytes exactly match the source");
        hash_dialog=false;
        SetTimer(s.hwnd,0x7346,200,ProbeDialogTimer);
        const auto hashed=invoke(L"payload.txt",L"native:pulse.7zip:checksums");
        check(finish(hashed),"actual checksum task completes successfully");
        check(Await([&]{return hash_dialog;}),"checksum results dialog is displayed");
        check(dialog_text.find(L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")!=std::wstring::npos,
              "actual checksum result control contains known SHA-256 for abc");
        hash_dialog=false;
        invoke(L"payload.txt",L"native:pulse.7zip:add-to-archive",false);
        check(Await([&]{return hash_dialog;}),"add-to-archive opens real options dialog and cancel closes it");
    }
    bool seeded = false;
    unsigned reads = 0, saves = 0, opens = 0;
    RECT expected{};
    picker_layout::State stored;
    stored.sidebar_width = 251;
    stored.collapsed_mask = 5;
    auto store_factory = [&](const std::wstring& identity) {
        check(identity == L"extension-staging:pulse.7zip", "extract-to chooses only its package-local layout identity");
        return picker_layout::Store{
            [&](int mode, picker_layout::State& state) {
                ++reads;
                check(mode == static_cast<int>(ui::PickerMode::Folder), "extract-to reads Folder mode only");
                state = stored;
                return true;
            },
            [&](int mode, const picker_layout::State& state) {
                ++saves;
                check(mode == static_cast<int>(ui::PickerMode::Folder), "extract-to writes Folder mode only");
                stored = state;
                return true;
            }
        };
    };
    extensions::native::SetStagingPickerLayoutStoreForTest(store_factory);
    extensions::native::SetStagingPickerObserver([&](HWND window) {
        ++opens;
        RECT actual{};
        GetWindowRect(window, &actual);
        if (opens == 1) {
            seeded = SetWindowPos(window, nullptr, actual.left, actual.top,
                actual.right - actual.left - 80, actual.bottom - actual.top - 60, SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
            GetWindowRect(window, &expected);
            seeded = seeded && !EqualRect(&expected, &actual);
            const float scale = static_cast<float>(compat::WindowDpi(window)) / 96.0f;
            const int y = static_cast<int>(std::lround(200.0f * scale));
            const int from = static_cast<int>(std::lround(251.0f * scale));
            const int to = static_cast<int>(std::lround(276.0f * scale));
            SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(from, y));
            check(GetCapture() == window, "mouse grab starts actual picker sidebar resize");
            SendMessageW(window, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(to, y));
            SendMessageW(window, WM_LBUTTONUP, 0, MAKELPARAM(to, y));
        } else {
            if (!EqualRect(&actual, &expected))
                log << "actual rect " << actual.left << "," << actual.top << "," << actual.right << "," << actual.bottom
                    << "; expected " << expected.left << "," << expected.top << "," << expected.right << "," << expected.bottom << std::endl;
            check(EqualRect(&actual, &expected) != FALSE, "reopened extraction picker restores real resized rectangle");
        }
        PostMessageW(window,WM_CLOSE,0,0);
    });
    const auto before_cancel = s.ops.Status().task_id;
    for (unsigned round = 0; round < 2; ++round) {
        invoke(L"payload.zip",L"native:pulse.7zip:extract-to",false);
        Await([&]{return opens > round && saves > round;});
    }
    check(seeded && opens == 2 && reads == 2 && saves == 2 && stored.has_placement,
          "both real destination picker cancellations complete and save layout exactly once");
    log << "final sidebar dip=" << stored.sidebar_width << " section folds=" << stored.collapsed_mask << std::endl;
    check(std::abs(stored.sidebar_width - 276.0f) < 1.0f && stored.collapsed_mask == 5,
          "mouse-adjusted sidebar width and section folds survive picker reopen and save");
    check(s.ops.Status().task_id == before_cancel, "cancelling both extraction pickers starts no extraction");
    if (layout_only) {
        const int package = store_probe::SevenZipPackage();
        const auto caller = package < 0 ? std::nullopt : extensions::CaptureCallerBinding(
            static_cast<size_t>(package), reinterpret_cast<uintptr_t>(s.hwnd));
        if (check(caller.has_value(), "capture live 7-Zip binding for staging acceptance without invoking extraction")) {
            const float before_width = stored.width;
            extensions::native::SetStagingPickerObserver([&](HWND window) {
                RECT actual{};
                GetWindowRect(window, &actual);
                check(EqualRect(&actual,&expected) != FALSE, "accepted-picker round starts at saved rectangle");
                SetWindowPos(window, nullptr, actual.left, actual.top, actual.right - actual.left + 48,
                             actual.bottom - actual.top + 40, SWP_NOACTIVATE | SWP_NOZORDER);
                SetTimer(window, 0x7348, 50, ProbeAcceptPickerTimer);
                SetTimer(window, 0x7349, 10000, ProbeCancelPickerTimer);
            });
            const auto backend = extensions::native::MakeStagingBackend(s.hwnd, *caller);
            const auto [status, path] = backend.choose_destination(fixture.wstring());
            std::error_code error;
            check(status == PULSE_OK && fs::equivalent(fixture, fs::path(path), error),
                  "staging confirmation returns the initial fixture folder without running extraction");
            check(reads == 3 && saves == 3 && stored.width > before_width && std::abs(stored.sidebar_width - 276.0f) < 1.0f,
                  "confirm closes the staging picker and persists the package layout too");
            check(s.ops.Status().task_id == before_cancel, "no extraction task ran during layout test");
        }
    }
    log<<"fixture="<<json::Utf8(fixture.wstring())<<"\nfailures="<<failures<<std::endl;
    if (!layout_only) OpenSettingsTab(s,8);
    return failures?1:0;
}
