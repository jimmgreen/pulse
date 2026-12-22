#include "../picker_inprocess/picker_property_panel.h"
// Explicitly opt in to short-lived, process-owned picker windows with --interaction.
#include "../common/localization.h"
#include "../common/windows_compat.h"
#include "../ui/folder_picker_dialog.h"
#include "picker_interaction_test_api.h"
#include "picker_test_snapshot.h"

#include <commctrl.h>
#include <imm.h>
#pragma comment(lib, "imm32.lib")
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <mutex>

namespace {
using namespace pulse::ui;
constexpr int kPathId = 101;
constexpr int kFilenameId = 102;
constexpr int kSearchId = 103;

HWND OwnPicker() {
    HWND found = nullptr;
    EnumWindows([](HWND hwnd, LPARAM context) -> BOOL {
        DWORD process = 0;
        GetWindowThreadProcessId(hwnd, &process);
        wchar_t name[80]{};
        GetClassNameW(hwnd, name, 80);
        if (process == GetCurrentProcessId() &&
            std::wstring_view(name) == L"PulseFolderPickerWindow") {
            *reinterpret_cast<HWND*>(context) = hwnd;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

HWND OwnConfirmation() {
    HWND hwnd = OwnPicker();
    return hwnd && GetPropW(hwnd, L"Pulse.PickerOverwriteGeneration") ? hwnd : nullptr;
}

bool Send(HWND hwnd, UINT message, WPARAM wparam = 0, LPARAM lparam = 0) {
    DWORD process = 0;
    GetWindowThreadProcessId(hwnd, &process);
    if (process != GetCurrentProcessId()) return false;
    DWORD_PTR result = 0;
    SetLastError(ERROR_SUCCESS);
    const bool sent = SendMessageTimeoutW(hwnd, message, wparam, lparam,
                              SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result) != 0;
    const DWORD send_error = sent ? ERROR_SUCCESS : GetLastError();
    if (!sent) {
        std::printf("[DIAG] Send failed hwnd=%p message=0x%04X error=%lu visible=%d enabled=%d\n",
            static_cast<void*>(hwnd), message, send_error, IsWindowVisible(hwnd), IsWindowEnabled(hwnd));
        std::fflush(stdout);
    }
    return sent;
}

std::wstring Text(HWND hwnd) {
    wchar_t text[32768]{};
    Send(hwnd, WM_GETTEXT, std::size(text), reinterpret_cast<LPARAM>(text));
    return text;
}

bool SetText(HWND hwnd, const std::wstring& text) {
    return Send(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
}

bool Until(const std::function<bool()>& ready, const std::atomic<bool>& done) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (!done.load() && std::chrono::steady_clock::now() < end) {
        if (ready()) return true;
        // Poll a condition, rather than assuming an asynchronous operation has finished.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct Outcome {
    bool picked = false;
    bool driven = false;
    FilePickerResult result;
    FilePickerStatus status = FilePickerStatus::Failed;
    DWORD error = ERROR_SUCCESS;
};
using Driver = std::function<bool(HWND, const std::atomic<bool>&)>;

Outcome Run(const FolderPickerSpec& spec, const Driver& drive, bool legacy = false, HWND owner = nullptr) {
    Outcome outcome;
    const bool dark = GetEnvironmentVariableW(L"PULSE_PICKER_TEST_DARK", nullptr, 0) != 0;
    auto presented_spec = spec;
    if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_PAINTED", nullptr, 0)) presented_spec.pulse_painted_plain_child = true;
    std::atomic<bool> done = false;
    bool ready = false, close_observed = false, cleanup_confirm = false, cleanup_picker = false;
    bool readiness_timeout = false, close_timeout = false;
    DWORD desktop_error = ERROR_SUCCESS;
    const HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    std::thread driver([&] {
        if (!SetThreadDesktop(desktop)) { desktop_error = GetLastError(); return; }
        HWND hwnd = nullptr;
        ready = Until([&] {
                hwnd = OwnPicker();
                return hwnd && IsWindowVisible(hwnd) && GetDlgItem(hwnd, kSearchId) &&
                    (spec.mode == PickerMode::Folder ||
                     (GetDlgItem(hwnd, kFilenameId) && IsWindowEnabled(GetDlgItem(hwnd, kFilenameId))));
            }, done);
        readiness_timeout = !ready && !done.load();
        if (ready) {
            outcome.driven = drive(hwnd, done);
            if (outcome.driven) {
                close_observed = Until([&] { return !IsWindow(hwnd); }, done);
                close_timeout = !close_observed && !done.load();
            }
        }
        if (HWND confirm = OwnConfirmation()) { cleanup_confirm = true; PostMessageW(confirm, WM_CLOSE, 0, 0); }
        if (hwnd && IsWindow(hwnd)) { cleanup_picker = true; PostMessageW(hwnd, WM_CLOSE, 0, 0); }
    });
    if (legacy) {
        std::wstring path;
        outcome.picked = ShowFolderPicker(owner, presented_spec, dark, {0.0f, 0.47f, 0.83f, 1.0f}, path);
        if (outcome.picked) outcome.result.paths.push_back(std::move(path));
    } else {
        auto detail = ShowFilePickerDetailed(owner, presented_spec, dark, {0.0f, 0.47f, 0.83f, 1.0f});
        outcome.status = detail.status;
        outcome.error = detail.error;
        outcome.picked = detail.status == FilePickerStatus::Accepted;
        outcome.result = std::move(detail.result);
    }
    done = true;
    driver.join();
    if (spec.mode == PickerMode::Save) {
        std::printf("[DIAG] SaveRun filename=[%ls] ready=%d driven=%d close_observed=%d cleanup_confirm=%d cleanup_picker=%d desktop_error=%lu status=%d error=%lu paths=%zu cancel_wait=%lu\n",
            spec.filename.c_str(), ready, outcome.driven, close_observed, cleanup_confirm, cleanup_picker, desktop_error,
            static_cast<int>(outcome.status), outcome.error, outcome.result.paths.size(),
            spec.cancel_event ? WaitForSingleObject(spec.cancel_event, 0) : WAIT_FAILED);
        std::printf("[DIAG] SaveRun readiness_timeout=%d close_timeout=%d\n", readiness_timeout, close_timeout);
        for (const auto& path : outcome.result.paths) std::printf("[DIAG] SaveRun path=[%ls]\n", path.c_str());
        std::fflush(stdout);
    }
    return outcome;
}

struct Fixture {
    std::filesystem::path root;
    explicit Fixture(bool in_workspace = false) {
        wchar_t temp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temp);
        root = (in_workspace ? std::filesystem::absolute(L"bench_data") : std::filesystem::path(temp)) /
            (L"PulsePickerInteraction-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
             std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(root / L"nested");
        for (const auto* name : {L"alpha.txt", L"two words.txt", L"blocked.bin", L"background.png",
                                 L"nested\\inside.txt"}) {
            const auto path = root / name;
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("fixture creation");
            CloseHandle(file);
        }
    }
    ~Fixture() { std::error_code error; std::filesystem::remove_all(root, error); }
};

bool HasPaths(const Outcome& outcome, const std::vector<std::wstring>& expected) {
    if (!outcome.driven || !outcome.picked || outcome.result.paths.size() != expected.size())
        return false;
    for (size_t i = 0; i < expected.size(); ++i)
        if (!SamePickerPath(outcome.result.paths[i], expected[i])) return false;
    return true;
}
#include "picker_save_ime_test.inc"
} // namespace

#include "picker_view_switch_test.h"

int RunFilePickerDialogTest(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--view-switch") return RunPickerViewSwitchTest();
    const bool owner_focus_interactive = argc == 3 && std::wstring_view(argv[1]) == L"--owner-focus" && std::wstring_view(argv[2]) == L"--interactive";
    const bool owner_focus = (argc == 2 && std::wstring_view(argv[1]) == L"--owner-focus") || owner_focus_interactive;
    const bool outcomes = argc == 2 && std::wstring_view(argv[1]) == L"--outcomes";
    const bool save_interactive = argc == 3 && std::wstring_view(argv[1]) == L"--save" && std::wstring_view(argv[2]) == L"--interactive";
    const bool save = (argc == 2 && std::wstring_view(argv[1]) == L"--save") || save_interactive;
    const bool mockup_panels = argc == 2 && std::wstring_view(argv[1]) == L"--mockup-panels";
    const bool blank_click = argc == 2 && std::wstring_view(argv[1]) == L"--blank-click";
    const bool create_selection = argc == 2 && std::wstring_view(argv[1]) == L"--create-selection";
    const bool save_ime = argc == 2 && std::wstring_view(argv[1]) == L"--save-ime";
    const bool input_surfaces = argc == 2 && std::wstring_view(argv[1]) == L"--input-surfaces";
    const bool glass = argc == 2 && std::wstring_view(argv[1]) == L"--glass";
    const bool checkboxes = argc == 2 && std::wstring_view(argv[1]) == L"--checkboxes";
    if (!glass && !save_ime && !checkboxes && !create_selection && !blank_click && !mockup_panels && !owner_focus && !save && !outcomes && !input_surfaces && (argc != 2 || std::wstring_view(argv[1]) != L"--interaction")) {
        std::puts("Use --interaction, --input-surfaces, --checkboxes, --outcomes or --owner-focus for scoped file picker regression cases.");
        return 2;
    }
    // Surface regression runs without activating any window on the user's desktop.
    if (glass || save_ime || (owner_focus && !owner_focus_interactive) || checkboxes || create_selection || blank_click || input_surfaces || outcomes || (save && !save_interactive)) {
        const auto name = L"PulsePickerInputs_" + std::to_wstring(GetCurrentProcessId());
        HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desktop || !SetThreadDesktop(desktop)) return 3;
        // Windows releases this process-owned desktop when the test exits.
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 3;
    pulse::compat::EnableDpiAwareness();
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    int failures = 0;
    const auto check = [&](const char* name, bool pass) {
        std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", name);
        std::fflush(stdout);
        if (!pass) ++failures;
    };
    try {
        if (save_ime) { const int result = SaveFolderImeCase(); CoUninitialize(); return result; }
        Fixture fixture(glass || create_selection || blank_click || owner_focus || outcomes || save || mockup_panels);
        if (glass) {
            const auto image = fixture.root / L"known-static.bmp";
            BITMAPFILEHEADER fh{}; BITMAPINFOHEADER bh{};
            fh.bfType=0x4d42; fh.bfOffBits=sizeof(fh)+sizeof(bh); fh.bfSize=fh.bfOffBits+64*64*4;
            bh.biSize=sizeof(bh); bh.biWidth=64; bh.biHeight=64; bh.biPlanes=1; bh.biBitCount=32;
            {
                std::ofstream bytes(image,std::ios::binary);
                bytes.write(reinterpret_cast<const char*>(&fh),sizeof(fh));
                bytes.write(reinterpret_cast<const char*>(&bh),sizeof(bh));
                for (int i=0; i<64*64; ++i) {
                    const uint32_t pixel=(i%64 < 32) ? 0xffe54638 : 0xff268bd2;
                    bytes.write(reinterpret_cast<const char*>(&pixel),sizeof(pixel));
                }
            }
            struct Case { const char* name; int rate, expected; bool menu, painted; };
            for (const auto& tc : {Case{"follow", -1,1,true,false}, Case{"fixed60",60,1,true,false},
                     Case{"painted-child",30,1,true,true}, Case{"static",0,2,true,false}, Case{"disabled",-1,0,false,false}}) {
                FolderPickerSpec spec; spec.mode=PickerMode::File; spec.initial_path=fixture.root.wstring();
                spec.persist_layout=false; spec.window_effect=WindowEffect::LiquidGlass;
                spec.window_glass.rate=tc.rate; spec.window_glass.menus=tc.menu; spec.window_glass.battery=false;
                spec.glass_background_image=image.wstring(); spec.pulse_painted_plain_child=tc.painted;
                PickerInteractionTest observed{};
                const auto outcome=Run(spec,[&](HWND hwnd,const std::atomic<bool>& done){
                    const auto ready=[&] {
                        observed={};
                        return Send(hwnd,kPickerInteractionTestMessage,0,reinterpret_cast<LPARAM>(&observed)) &&
                            observed.ready && observed.rendered_glass_mode==tc.expected && observed.rendered_glass_rate==tc.rate &&
                            observed.native_glass_wash_clear==(tc.expected!=0);
                    };
                    bool rendered=Until(ready,done);
                    if (rendered && tc.expected == 1) {
                        // Wait for the picker to repaint on its own before the optional snapshot invalidates it.
                        const bool dark = GetEnvironmentVariableW(L"PULSE_PICKER_TEST_DARK", nullptr, 0) != 0;
                        rendered = Until([&] { return ready() && observed.glass_luma_repaints != 0; }, done) &&
                            observed.initial_glass_light_ink == dark;
                        if (rendered && !tc.painted && tc.rate == -1) {
                            const auto before = observed.glass_luma_repaints;
                            rendered = Send(hwnd, WM_THEMECHANGED) &&
                                Until([&] { return ready() && observed.glass_luma_repaints > before; }, done);
                        }
                        rendered = rendered && !(dark && observed.saw_light_glass);
                        std::printf("initial_light_ink=%d saw_light_glass=%d luma_repaints=%u\n",
                                    observed.initial_glass_light_ink, observed.saw_light_glass, observed.glass_luma_repaints);
                    }
                    wchar_t capture_dir[MAX_PATH]{};
                    if (rendered && GetEnvironmentVariableW(L"PULSE_PICKER_GLASS_SNAPSHOT_DIR", capture_dir, MAX_PATH)) {
                        const auto png = std::filesystem::path(capture_dir) / (std::string(tc.name) + ".png");
                        const auto atom = GlobalAddAtomW(png.c_str());
                        if (!atom || !SetPropW(hwnd,L"Pulse.PickerTestSnapshot",reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(atom)))) {
                            if (atom) GlobalDeleteAtom(atom);
                            rendered = false;
                        } else {
                            InvalidateRect(hwnd,nullptr,FALSE);
                            rendered = Until([&]{return !GetPropW(hwnd,L"Pulse.PickerTestSnapshot") && std::filesystem::exists(png);},done);
                            // Render consumes the atom. Release it here only if the request never ran.
                            if (RemovePropW(hwnd,L"Pulse.PickerTestSnapshot")) GlobalDeleteAtom(atom);
                        }
                    }
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    return rendered;
                });
                std::printf("picker=%s material=%d rate=%d clear_wash=%d status=%d error=%lu\n",tc.name,
                    observed.rendered_glass_mode,observed.rendered_glass_rate,observed.native_glass_wash_clear,
                    static_cast<int>(outcome.status),outcome.error);
                check(tc.name, outcome.driven && outcome.status==FilePickerStatus::Cancelled);
            }
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (create_selection) {
            int scenario = 0;
            for (const auto mode : {PickerMode::File, PickerMode::Save}) for (const auto view : {ViewMode::Details, ViewMode::MediumIcons}) {
                const auto parent = fixture.root / (L"creation-" + std::to_wstring(++scenario));
                std::filesystem::create_directory(parent);
                for (int i = 0; i < 100; ++i)
                    std::filesystem::create_directory(parent / (L"a-existing-" + std::to_wstring(i)));
                std::ofstream(parent / L"existing.txt") << "preserve";
                FolderPickerSpec spec; spec.mode = mode; spec.initial_path = parent.wstring();
                spec.persist_layout = false; spec.filename = mode == PickerMode::Save ? L"save-target.txt" : L"";
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    const auto read = [&] {
                        query = {};
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(view);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                    const auto directory = [&] {
                        query = {};
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) &&
                            query.directory_ready;
                    };
                    const auto in_folder = [&](const std::filesystem::path& path) {
                        return directory() && SamePickerPath(query.current, path.wstring());
                    };
                    const auto navigate = [&](const std::filesystem::path& path) {
                        PickerInteractionTest address;
                        address.key = 'L'; address.ctrl = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&address)) &&
                            SetText(GetDlgItem(hwnd, kPathId), path.wstring()) &&
                            Send(GetDlgItem(hwnd, kPathId), WM_KEYDOWN, VK_RETURN) &&
                            Until([&] { return in_folder(path) && !query.rename_edit; }, done);
                    };
                    const auto count = [&] {
                        return std::distance(std::filesystem::directory_iterator(parent), std::filesystem::directory_iterator{});
                    };
                    const auto initial = count();
                    const auto draft = [&] {
                        return PostMessageW(hwnd, WM_KEYDOWN, VK_F7, 0) &&
                            Until([&] { return in_folder(parent) && query.rename_edit; }, done);
                    };
                    if (!draft()) return false;
                    const auto first = parent / Text(query.rename_edit);
                    check("F7 shows a visible uncommitted draft in the requested view",
                        query.mode == static_cast<int>(view) && query.selected_visible &&
                        query.selected_paths.empty() && !std::filesystem::exists(first) && count() == initial);
                    if (!Send(query.rename_edit, WM_KEYDOWN, VK_ESCAPE) ||
                        !Until([&] { return in_folder(parent) && !query.rename_edit; }, done)) return false;
                    check("Escape leaves the parent unchanged and clears the draft",
                        query.selected_paths.empty() && !std::filesystem::exists(first) && count() == initial);
                    GUITHREADINFO keyboard{sizeof(GUITHREADINFO)};
                    check("Escape returns keyboard focus to the file list",
                        GetGUIThreadInfo(GetWindowThreadProcessId(hwnd, nullptr), &keyboard) && keyboard.hwndFocus == hwnd);
                    if (!draft()) return false;
                    const auto conflict = parent / L"existing.txt";
                    if (!SetText(query.rename_edit, conflict.filename().wstring()) ||
                        !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) ||
                        !Until([&] { return in_folder(parent) && !query.rename_edit; }, done)) return false;
                    std::string contents;
                    std::ifstream(conflict) >> contents;
                    check("folder name conflict leaves the existing file intact and creates no alternate folder",
                        contents == "preserve" && std::filesystem::is_regular_file(conflict) &&
                        count() == initial && query.selected_paths.empty());
                    if (!draft()) return false;
                    wchar_t edit_capture_base[32768]{};
                    if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", edit_capture_base, ARRAYSIZE(edit_capture_base))) {
                        const auto capture = std::wstring(edit_capture_base) + L"-editing-" + std::to_wstring(scenario) + L".png";
                        SetPropW(hwnd, L"Pulse.PickerTestSnapshot", const_cast<wchar_t*>(capture.c_str()));
                        Send(hwnd, WM_PAINT);
                        RemovePropW(hwnd, L"Pulse.PickerTestSnapshot");
                        check("inline naming visual capture exists", std::filesystem::exists(capture));
                    }
                    const auto renamed = (parent / L"Renamed folder").wstring();
                    if (!SetText(query.rename_edit, L"bad/name") || !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) || !read()) return false;
                    check("invalid name keeps inline editor available for correction",
                        query.rename_edit && query.selected_paths.empty() && !std::filesystem::exists(first) && count() == initial);
                    if (!query.rename_edit) return false;
                    if (!SetText(query.rename_edit, L"Renamed folder") || !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) ||
                        !Until([&] { return in_folder(renamed) && !query.rename_edit; }, done)) return false;
                    check("confirming creates exactly the named directory, enters it and preserves the save name",
                        std::filesystem::is_directory(renamed) && std::filesystem::is_empty(renamed) &&
                        count() == initial + 1 && query.selected_paths.empty() && !std::filesystem::exists(first) &&
                        (mode != PickerMode::Save || Text(GetDlgItem(hwnd, kFilenameId)) == spec.filename));
                    if (!navigate(parent)) return false;
                    PickerInteractionTest create_text; create_text.command = 24;
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&create_text)) ||
                        !Until([&] { return read() && query.rename_edit && query.selected_paths.size() == 1; }, done)) return false;
                    const auto original_text = query.selected_paths.front();
                    check("new text file uses actual completion and starts inline naming in place",
                        query.selected_visible && SamePickerPath(query.current, parent.wstring()) &&
                        std::filesystem::is_regular_file(original_text) && std::filesystem::path(original_text).extension() == L".txt");
                    DWORD begin = 0, end = 0;
                    Send(query.rename_edit, EM_GETSEL, reinterpret_cast<WPARAM>(&begin), reinterpret_cast<LPARAM>(&end));
                    check("new file naming selects its stem and preserves the extension",
                        begin == 0 && end == std::filesystem::path(original_text).stem().wstring().size());
                    const auto renamed_text = (parent / L"Renamed document.txt").wstring();
                    if (!SetText(query.rename_edit, L"Renamed document.txt") || !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) ||
                        !Until([&] { return read() && !query.rename_edit && query.selected_paths == std::vector<std::wstring>{renamed_text}; }, done)) return false;
                    check("new file remains selected and visible after rename",
                        query.selected_visible && std::filesystem::is_regular_file(renamed_text) && !std::filesystem::exists(original_text));
                    wchar_t capture_base[32768]{};
                    if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", capture_base, ARRAYSIZE(capture_base))) {
                        const auto capture = std::wstring(capture_base) + L"-" + std::to_wstring(scenario) + L".png";
                        SetPropW(hwnd, L"Pulse.PickerTestSnapshot", const_cast<wchar_t*>(capture.c_str()));
                        Send(hwnd, WM_PAINT);
                        RemovePropW(hwnd, L"Pulse.PickerTestSnapshot");
                        check("created item visual capture exists", std::filesystem::exists(capture));
                    }
                    if (!draft() || !SetText(query.rename_edit, L"Abandoned") ||
                        !navigate(fixture.root / L"nested")) return false;
                    check("navigation discards a pending draft without affecting committed results",
                        !query.rename_edit && query.selected_paths.empty() &&
                        !std::filesystem::exists(parent / L"Abandoned") && std::filesystem::is_directory(renamed) &&
                        std::filesystem::is_regular_file(renamed_text) && count() == initial + 2);
                    return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
                });
                check("open/save creation cancels without returning a file",
                    outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty());
            }
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (checkboxes) {
            // Item check boxes in the real multi-select Open and Browse pickers:
            // only returnable rows carry one, each toggles its own row (tree
            // children included), the header box selects/clears them, and the
            // ticked rows are what the dialog returns.
            wchar_t snapshot_base[32768]{};
            const bool snapshots = GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", snapshot_base, 32768) != 0;
            const auto root = fixture.root / L"checks";
            for (const auto* dir : {L"FolderA\\Sub", L"FolderB", L"FolderC"}) std::filesystem::create_directories(root / dir);
            for (const auto* name : {L"f1.txt", L"f2.txt", L"f3.txt", L"FolderA\\a1.txt", L"FolderA\\a2.txt", L"FolderA\\Sub\\s1.txt"})
                std::ofstream(root / name) << "x";
            for (const auto mode : {PickerMode::File, PickerMode::Folder}) {
                const bool browse = mode == PickerMode::Folder;
                const wchar_t* tag = browse ? L"browse" : L"open";
                std::printf("[CHECKBOXES] %ls\n", tag);
                FolderPickerSpec spec; spec.mode = mode; spec.initial_path = root.wstring();
                spec.persist_layout = false; spec.allow_multiselect = true;
                const std::vector<std::filesystem::path> top = browse
                    ? std::vector<std::filesystem::path>{root / L"FolderA", root / L"FolderB", root / L"FolderC"}
                    : std::vector<std::filesystem::path>{root / L"f1.txt", root / L"f2.txt", root / L"f3.txt"};
                const std::vector<std::filesystem::path> tree_range = browse
                    ? std::vector<std::filesystem::path>{root / L"FolderA" / L"Sub", root / L"FolderB", root / L"FolderC"}
                    : std::vector<std::filesystem::path>{root / L"FolderA" / L"a1.txt", root / L"FolderA" / L"a2.txt", root / L"f1.txt", root / L"f2.txt"};
                const std::vector<std::filesystem::path> expected = browse
                    ? std::vector<std::filesystem::path>{root / L"FolderA" / L"Sub", root / L"FolderB"}
                    : std::vector<std::filesystem::path>{root / L"FolderA" / L"a1.txt", root / L"f2.txt"};
                const std::filesystem::path non_returnable = browse ? (root / L"f1.txt") : (root / L"FolderA");
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    const auto read = [&] {
                        query = {}; query.inspect_checks = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(ViewMode::Details);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                    const auto find = [&](const std::filesystem::path& path) {
                        for (size_t i = 0; i < query.row_paths.size(); ++i)
                            if (SamePickerPath(query.row_paths[i], path.wstring())) return static_cast<int>(i);
                        return -1;
                    };
                    const auto selected_are = [&](const std::vector<std::filesystem::path>& paths) {
                        if (query.selected_paths.size() != paths.size()) return false;
                        for (const auto& path : paths)
                            if (std::none_of(query.selected_paths.begin(), query.selected_paths.end(),
                                    [&](const std::wstring& item) { return SamePickerPath(item, path.wstring()); })) return false;
                        return true;
                    };
                    const auto dump = [&](const wchar_t* step) {
                        std::printf("[DIAG] %ls %ls header=%ld,%ld checkable=%d checked=%d tags=%d gutter=%.1f hover=%d/%d chosen=%ls\n",
                            tag, step, query.header_check.x, query.header_check.y, query.checkable_count,
                            query.checked_count, query.selected_tag_count, query.check_gutter_dip,
                            query.hover_row, query.hover_pane, query.chosen.c_str());
                        for (size_t i = 0; i < query.row_paths.size(); ++i)
                            std::printf("[DIAG]   %zu %ls folder=%d depth=%d box=%ld,%ld owner=%d\n", i,
                                std::filesystem::path(query.row_paths[i]).filename().c_str(), query.row_folders[i] ? 1 : 0,
                                query.row_depths[i], query.row_checks[i].x, query.row_checks[i].y, query.row_check_owners[i]);
                        for (const auto& path : query.selected_paths) std::printf("[DIAG]   selected %ls\n", path.c_str());
                        std::fflush(stdout);
                    };
                    const auto snapshot = [&](const wchar_t* step) {
                        if (!snapshots) return;
                        const auto path = std::wstring(snapshot_base) + L"-" + tag + L"-" + step + L".png";
                        check("check box visual capture exists", pulse::bench::CapturePickerSnapshot(hwnd, path));
                    };
                    // Boxes sit on returnable rows only and each toggles the row it is drawn on.
                    const auto boxes_match_rows = [&] {
                        bool ok = !query.row_paths.empty();
                        for (size_t i = 0; i < query.row_paths.size(); ++i) {
                            const bool want = query.row_depths[i] >= 0 && (browse ? query.row_folders[i] : !query.row_folders[i]);
                            const bool has = query.row_check_owners[i] >= 0;
                            if (want != has || (has && query.row_check_owners[i] != static_cast<int>(i))) ok = false;
                        }
                        return ok;
                    };
                    const auto click = [&](POINT at, bool shift) {
                        PickerInteractionTest press; press.command = 42; press.item = at; press.shift = shift;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&press));
                    };
                    const auto hover = [&](POINT at) {
                        query = {}; query.command = 43; query.item = at; query.inspect_checks = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    const auto tick = [&](const std::filesystem::path& path, bool shift) {
                        const int row = find(path);
                        return row >= 0 && query.row_checks[static_cast<size_t>(row)].x >= 0 &&
                            click(query.row_checks[static_cast<size_t>(row)], shift);
                    };
                    const auto expect = [&](const char* name, const std::vector<std::filesystem::path>& paths) {
                        const bool pass = Until([&] { return read() && selected_are(paths) &&
                            query.checked_count == static_cast<int>(paths.size()); }, done);
                        check(name, pass);
                        if (!pass) dump(L"failure");
                        return pass;
                    };
                    dump(L"initial");
                    check("only returnable rows carry a check box, each on its own row", boxes_match_rows());
                    check("header select-all box is present", query.header_check.x >= 0 &&
                        query.checkable_count == static_cast<int>(top.size()));
                    if (query.header_check.x < 0) return false;
                    // Hovering a row check box keeps that row hovered; hovering the header check box lights pane 0.
                    const int first_row = find(top.front());
                    const POINT first_box = first_row >= 0 ? query.row_checks[static_cast<size_t>(first_row)] : POINT{-1, -1};
                    const POINT header_box = query.header_check;
                    if (first_row < 0 || !hover(first_box)) return false;
                    check("hovering RowCheck keeps row hovered", query.hover_row == first_row);
                    if (!hover(header_box)) return false;
                    check("hovering HeaderCheck sets hover_pane to pane 0", query.hover_pane == 0);
                    if (!click(query.header_check, false) || !expect("header box ticks every returnable row", top)) return false;
                    check("select-all shows footer selection tags and count",
                        query.selected_tag_count == static_cast<int>(top.size()) &&
                        query.primary_text.find(L"(" + std::to_wstring(top.size()) + L")") != std::wstring::npos);
                    if (!click(query.header_check, false) || !expect("header box again clears them", {})) return false;
                    if (browse) {
                        check("browse uncheck-all reverts chosen to current directory",
                            SamePickerPath(query.chosen, root.wstring()) && query.selected_tag_count == 0);
                    }
                    // Ctrl+A selects all returnable rows in both Open and Browse.
                    PickerInteractionTest select_all; select_all.key = 'A'; select_all.ctrl = true;
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&select_all)) ||
                        !expect("Ctrl+A ticks every returnable row", top)) return false;
                    if (!click(query.header_check, false) || !expect("header box clears Ctrl+A selection", {})) return false;
                    // In Open mode, clicking a non-returnable row body then ticking a check box drops the non-returnable row.
                    const int non_ret_row = find(non_returnable);
                    if (non_ret_row >= 0) {
                        if (!click(query.row_bodies[static_cast<size_t>(non_ret_row)], false) ||
                            !Until([&] { return read() && selected_are({non_returnable}); }, done)) {
                            check("clicking non-returnable row selects it", false); dump(L"non-ret-failure"); return false;
                        }
                        if (!tick(top.front(), false) || !expect("ticking a row box drops prior non-returnable selection", {top.front()})) return false;
                    } else {
                        if (!tick(top.front(), false) || !expect("first row box ticks that row", {top.front()})) return false;
                    }
                    if (!tick(top.back(), false) || !expect("second row box adds without Ctrl", {top.front(), top.back()})) return false;
                    check("two checked rows show two footer tags and (2) on primary button",
                        query.selected_tag_count == 2 && query.primary_text.find(L"(2)") != std::wstring::npos);
                    snapshot(L"two");
                    if (!click(query.header_check, false) || !expect("partial header box completes the selection", top)) return false;
                    if (!click(query.header_check, false) || !expect("header box clears the completed selection", {})) return false;
                    if (!tick(top.front(), false) || !tick(top.back(), true) ||
                        !expect("Shift box range ticks returnable rows only", top)) return false;
                    if (!click(query.header_check, false) || !expect("header box clears the range", {})) return false;
                    // Icon grid must not accept hidden check-box clicks when unhovered/unselected,
                    // and must reveal and keep the box hovered once the tile is hovered.
                    if (!browse) {
                        PickerViewSwitchTest icons; icons.begin = true; icons.mode = static_cast<int>(ViewMode::MediumIcons);
                        if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&icons)) || !Until(read, done)) return false;
                        if (query.blank_ready) hover(query.blank);
                        const int icon_row = find(top.front());
                        check("icon grid hides RowCheck hit-test on unselected unhovered tile",
                            icon_row >= 0 && query.row_check_owners[static_cast<size_t>(icon_row)] < 0);
                        if (icon_row >= 0 && hover(query.row_bodies[static_cast<size_t>(icon_row)])) {
                            const bool revealed = query.hover_row == icon_row &&
                                query.row_check_owners[static_cast<size_t>(icon_row)] == icon_row;
                            check("icon grid reveals RowCheck when tile is hovered", revealed);
                            if (revealed && hover(query.row_checks[static_cast<size_t>(icon_row)])) {
                                check("icon grid keeps tile hovered when moving onto RowCheck", query.hover_row == icon_row);
                            }
                        }
                        if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                        check("switching view mode after clearing checks keeps selection empty",
                            query.checked_count == 0 && query.selected_paths.empty());
                    }
                    PickerInteractionTest toggle; toggle.command = 41; toggle.tree_toggle = (root / L"FolderA").wstring();
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&toggle)) ||
                        !Until([&] { return read() && query.tree_ready && find(expected.front()) >= 0; }, done)) {
                        check("FolderA expands inline", false); dump(L"tree-failure"); return false;
                    }
                    dump(L"tree");
                    check("expanded tree: boxes on returnable child rows, each on its own row", boxes_match_rows());
                    // Shift-ticking across expanded tree children and top-level siblings skips non-returnable rows.
                    if (!tick(tree_range.front(), false) || !tick(tree_range.back(), true) ||
                        !expect("expanded tree Shift box range skips non-returnable rows", tree_range)) return false;
                    // Clear all via header box (complete then clear if partial).
                    if (!click(query.header_check, false) || !read()) return false;
                    if (query.checked_count > 0 && (!click(query.header_check, false) || !expect("header box clears expanded tree selection", {}))) return false;
                    if (!tick(expected.front(), false) || !tick(expected.back(), false) ||
                        !expect("tree child and top-level boxes tick exactly those rows", expected)) return false;
                    snapshot(L"tree");
                    const POINT primary{(query.primary.left + query.primary.right) / 2, (query.primary.top + query.primary.bottom) / 2};
                    const LPARAM at = MAKELPARAM(primary.x, primary.y);
                    return Send(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at) && Send(hwnd, WM_LBUTTONUP, 0, at);
                });
                bool returned = outcome.driven && outcome.picked && outcome.result.paths.size() == expected.size();
                for (const auto& path : expected)
                    if (std::none_of(outcome.result.paths.begin(), outcome.result.paths.end(),
                            [&](const std::wstring& item) { return SamePickerPath(item, path.wstring()); })) returned = false;
                for (const auto& path : outcome.result.paths) std::printf("[DIAG] %ls returned %ls\n", tag, path.c_str());
                std::printf("[DIAG] %ls driven=%d status=%d error=%lu\n", tag, outcome.driven ? 1 : 0,
                    static_cast<int>(outcome.status), outcome.error);
                check("dialog returns exactly the ticked rows", returned);
            }
            // Sub-case 1: folder-only directory in multi-select Open omits both header box and 24-DIP gutter.
            {
                const auto folders_only = fixture.root / L"checks_folders_only";
                std::filesystem::create_directories(folders_only / L"Dir1");
                std::filesystem::create_directories(folders_only / L"Dir2");
                FolderPickerSpec spec; spec.mode = PickerMode::File; spec.initial_path = folders_only.wstring();
                spec.persist_layout = false; spec.allow_multiselect = true;
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    const auto read = [&] {
                        query = {}; query.inspect_checks = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(ViewMode::Details);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                    check("folder-only Open picker has zero checkable rows, no header box, and zero check gutter",
                        query.checkable_count == 0 && query.header_check.x < 0 && query.check_gutter_dip == 0.0f);
                    if (snapshots) {
                        const auto path = std::wstring(snapshot_base) + L"-open-folders-only.png";
                        check("folder-only visual capture exists", pulse::bench::CapturePickerSnapshot(hwnd, path));
                    }
                    return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
                });
                check("folder-only Open picker closes cleanly", outcome.driven && outcome.status == FilePickerStatus::Cancelled);
            }
            // Sub-case 2: 1 folder + 1 file in Open multi-select — click folder, Ctrl+A, Enter returns the file.
            {
                const auto one_each = fixture.root / L"checks_one_each";
                std::filesystem::create_directories(one_each / L"Dir1");
                std::ofstream(one_each / L"only.txt") << "x";
                FolderPickerSpec spec; spec.mode = PickerMode::File; spec.initial_path = one_each.wstring();
                spec.persist_layout = false; spec.allow_multiselect = true;
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    const auto read = [&] {
                        query = {}; query.inspect_checks = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(ViewMode::Details);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                    int dir_row = -1;
                    for (size_t i = 0; i < query.row_paths.size(); ++i)
                        if (SamePickerPath(query.row_paths[i], (one_each / L"Dir1").wstring())) dir_row = static_cast<int>(i);
                    if (dir_row < 0) return false;
                    PickerInteractionTest click_dir; click_dir.command = 42; click_dir.item = query.row_bodies[static_cast<size_t>(dir_row)];
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&click_dir)) || !Until(read, done)) return false;
                    PickerInteractionTest select_all; select_all.key = 'A'; select_all.ctrl = true;
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&select_all)) ||
                        !Until([&] { return read() && query.selected_paths.size() == 1 &&
                            SamePickerPath(query.selected_paths[0], (one_each / L"only.txt").wstring()); }, done)) return false;
                    PickerInteractionTest enter; enter.key = VK_RETURN;
                    return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&enter));
                });
                check("1-folder + 1-file Ctrl+A then Enter returns the file instead of opening the folder",
                    HasPaths(outcome, {(one_each / L"only.txt").wstring()}));
            }
            // Sub-case 3: Browse multi-select — tick FolderA then untick it, click Primary returns root (not FolderA).
            {
                FolderPickerSpec spec; spec.mode = PickerMode::Folder; spec.initial_path = root.wstring();
                spec.persist_layout = false; spec.allow_multiselect = true;
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    const auto read = [&] {
                        query = {}; query.inspect_checks = true;
                        return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready;
                    };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(ViewMode::Details);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done)) return false;
                    int fa = -1;
                    for (size_t i = 0; i < query.row_paths.size(); ++i)
                        if (SamePickerPath(query.row_paths[i], (root / L"FolderA").wstring())) fa = static_cast<int>(i);
                    if (fa < 0 || query.row_checks[static_cast<size_t>(fa)].x < 0) return false;
                    PickerInteractionTest press; press.command = 42; press.item = query.row_checks[static_cast<size_t>(fa)];
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&press)) ||
                        !Until([&] { return read() && query.checked_count == 1; }, done)) return false;
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&press)) ||
                        !Until([&] { return read() && query.checked_count == 0; }, done)) return false;
                    const POINT primary{(query.primary.left + query.primary.right) / 2, (query.primary.top + query.primary.bottom) / 2};
                    const LPARAM at = MAKELPARAM(primary.x, primary.y);
                    return Send(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at) && Send(hwnd, WM_LBUTTONUP, 0, at);
                });
                check("browse untick-all then confirm returns current directory, not unchecked folder",
                    HasPaths(outcome, {root.wstring()}));
            }
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (blank_click) {
            for (const auto mode : {PickerMode::File, PickerMode::Save}) for (const auto view : {ViewMode::Details, ViewMode::MediumIcons}) {
                FolderPickerSpec spec; spec.mode = mode; spec.initial_path = (fixture.root / L"nested").wstring();
                spec.persist_layout = false; spec.blank_click_action = 1;
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                    PickerInteractionTest query;
                    auto read = [&] { query = {}; return Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.ready; };
                    if (!Until(read, done)) return false;
                    PickerViewSwitchTest request; request.begin = true; request.mode = static_cast<int>(view);
                    if (!Send(hwnd, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) || !Until(read, done) || !query.blank_ready) return false;
                    const auto double_at = [&](POINT point) {
                        const LPARAM at = MAKELPARAM(point.x, point.y);
                        return Send(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at) && Send(hwnd, WM_LBUTTONUP, 0, at) &&
                            Send(hwnd, WM_LBUTTONDBLCLK, MK_LBUTTON, at) && Send(hwnd, WM_LBUTTONUP, 0, at);
                    };
                    if (!double_at(query.blank) || !Until([&] { return read() && SamePickerPath(query.current, fixture.root.wstring()); }, done)) return false;
                    check("open/save blank double click reaches parent in details/icons", true);
                    // A folder double-click must enter that folder, never invoke blank navigation.
                    query = {}; query.folder = true;
                    if (!Send(hwnd, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) || !query.ready || !double_at(query.item)) return false;
                    if (!Until([&] { return read() && SamePickerPath(query.current, (fixture.root / L"nested").wstring()); }, done)) return false;
                    check("folder double click opens folder instead of blank navigation", true);
                    if (mode == PickerMode::File) {
                        if (!read() || !double_at(query.item)) return false;
                        return true;
                    }
                    return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
                });
                check("scoped real picker blank gesture completes", mode == PickerMode::File
                    ? HasPaths(outcome, {(fixture.root / L"nested" / L"inside.txt").wstring()})
                    : outcome.driven && outcome.status == FilePickerStatus::Cancelled);
            }
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (mockup_panels) {
            wchar_t snapshot_base[32768]{};
            const bool has_base = GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", snapshot_base, 32768) != 0;
            check("mockup snapshot destination provided", has_base);
            if (has_base) for (bool properties : {false, true}) for (int width : {640, 1000}) {
                FolderPickerSpec spec;
                spec.mode = PickerMode::Save; spec.initial_path = fixture.root.wstring();
                spec.filename = L"alpha"; spec.default_extension = L"txt";
                spec.filters = {{L"Text documents (*.txt)", L"*.txt"}};
                spec.title = properties ? L"Save document with properties" : L"Save text document";
                spec.explicit_title = true;
                auto add = [&](uint32_t kind, uint32_t layout, const wchar_t* label, const wchar_t* text) {
                    PickerCustomControl c;
                    c.kind = kind; c.property_layout = layout; c.state = 3;
                    c.id = static_cast<uint32_t>(spec.custom_controls.size() + 1);
                    c.label = label; c.text = text;
                    spec.custom_controls.push_back(c);
                };
                if (properties) {
                    pulse::picker_inprocess::PropertyPanel panel;
                    panel.fields = {
                        {0, PULSE_PICKER_UI_V2_PROPERTY_SCALAR, L"Title", {L"Quarterly project report"}},
                        {1, PULSE_PICKER_UI_V2_PROPERTY_SCALAR, L"Subject", {L"Progress and next steps"}},
                        {2, PULSE_PICKER_UI_V2_PROPERTY_LIST, L"Authors", {L"Project team"}},
                        {3, PULSE_PICKER_UI_V2_PROPERTY_LIST, L"Tags", {L"Planning"}}
                    };
                    panel.Build(spec.custom_controls);
                } else {
                    add(3, 0, L"Encoding", L"");
                    auto& combo = spec.custom_controls.back();
                    combo.items = {{1, 3, L"UTF-8"}, {2, 3, L"UTF-16"}};
                    combo.has_selected = true; combo.selected_item_id = 1;
                    add(7, 0, L"Use platform line endings", L"");
                    spec.custom_controls.back().checked = true;
                }
                const auto snapshot = std::wstring(snapshot_base) + (properties ? L"-properties-" : L"-simple-") +
                    std::to_wstring(width) + L".png";
                const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>&) {
                    const int dpi = static_cast<int>(pulse::compat::WindowDpi(hwnd));
                    const bool sized = SetWindowPos(hwnd, nullptr, 0, 0, MulDiv(width, dpi, 96),
                        MulDiv(640, dpi, 96), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
                    const bool captured = pulse::bench::CapturePickerSnapshot(hwnd, snapshot);
                    const bool closed = Send(hwnd, WM_CLOSE);
                    return sized && captured && closed;
                });
                check("mockup panel snapshot captured and cancelled without result or file writes",
                    outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty() &&
                    std::filesystem::file_size(fixture.root / L"alpha.txt") == 0 &&
                    !std::filesystem::exists(fixture.root / L"alpha"));
            }
            CoUninitialize();
            return failures ? 1 : 0;
        }

        if (owner_focus) {
            std::printf("[OWNER-FOCUS] desktop=%s; foreground assertions remain mandatory\n",
                owner_focus_interactive ? "interactive opt-in (owned windows only)" : "non-active isolated desktop");
            bool foreground_unavailable=false;
            constexpr UINT activate_owned=WM_APP+202;
            WNDCLASSW wc{};wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"PulsePickerOwnerFocusTest";
            wc.lpfnWndProc=[](HWND hwnd,UINT message,WPARAM wp,LPARAM lp)->LRESULT {
                if(message==WM_APP+202) {
                    SetForegroundWindow(hwnd);SetActiveWindow(hwnd);SetFocus(hwnd);
                    return GetForegroundWindow()==hwnd && GetActiveWindow()==hwnd;
                }
                return DefWindowProcW(hwnd,message,wp,lp);
            };
            RegisterClassW(&wc);
            HWND owner=CreateWindowExW(0,wc.lpszClassName,L"Picker owner fixture",WS_OVERLAPPEDWINDOW|WS_VISIBLE,
                40,40,500,400,nullptr,nullptr,wc.hInstance,nullptr);
            HWND other=CreateWindowExW(0,wc.lpszClassName,L"Other owner fixture",WS_OVERLAPPEDWINDOW|WS_VISIBLE,
                80,80,500,400,nullptr,nullptr,wc.hInstance,nullptr);
            check("two process-owned owner windows created",owner && other);
            if(owner && other) for(int variant=0;variant<3;++variant) {
                std::printf("[OWNER-FOCUS] case=%d (0 accept, 1 cancel, 2 switched cancellation)\n",variant);
                std::fflush(stdout);
                SetForegroundWindow(owner);SetActiveWindow(owner);
                bool picker_foreground=false,owner_disabled=false;
                FolderPickerSpec spec;spec.mode=PickerMode::File;spec.initial_path=fixture.root.wstring();
                spec.on_ready=[&](HWND hwnd) {
                    picker_foreground=GetForegroundWindow()==hwnd;
                    if(!picker_foreground) {
                        foreground_unavailable=true;
                        std::printf("[ENVIRONMENT-UNVERIFIED] picker cannot establish foreground: picker=%p foreground=%p interactive=%d\n",
                            static_cast<void*>(hwnd),static_cast<void*>(GetForegroundWindow()),owner_focus_interactive);
                        std::fflush(stdout);
                    }
                    owner_disabled=!IsWindowEnabled(owner);
                    return S_OK;
                };
                bool switched=false;
                const auto outcome=Run(spec,[&](HWND hwnd,const std::atomic<bool>&) {
                    if(variant==0) return SetText(GetDlgItem(hwnd,kFilenameId),L"alpha.txt") && Send(GetDlgItem(hwnd,kFilenameId),WM_KEYDOWN,VK_RETURN);
                    if(variant==2) {
                        DWORD_PTR activated=0;
                        switched=SendMessageTimeoutW(other,activate_owned,0,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,2000,&activated) && activated==1;
                        if(!switched) return false;
                    }
                    return PostMessageW(hwnd,WM_CLOSE,0,0)!=FALSE;
                },false,owner);
                check("picker initially owns foreground while original owner is disabled",picker_foreground && owner_disabled);
                if(variant==0) check("double-owner confirmation returns exact selected target",HasPaths(outcome,{(fixture.root/L"alpha.txt").wstring()}));
                else check("double-owner cancellation returns no target",outcome.driven && outcome.status==FilePickerStatus::Cancelled && outcome.result.paths.empty());
                check("only original owner modality is restored",IsWindowEnabled(owner) && IsWindowEnabled(other));
                check(variant==2 ? "explicit switch to another window is not stolen back" : "closing picker restores original owner activation",
                    (variant!=2 || switched) && GetForegroundWindow()==(variant==2 ? other : owner) && GetActiveWindow()==(variant==2 ? other : owner));
            }
            if(other) DestroyWindow(other);
            if(owner) DestroyWindow(owner);
            if(foreground_unavailable) std::puts("[UNVERIFIED] foreground restoration was not verified in this environment; assertion failures are retained.");
            CoUninitialize();return foreground_unavailable ? 4 : failures ? 1 : 0;
        }
        if (save) {
            { std::ofstream content(fixture.root / L"alpha.txt", std::ios::binary); content << "save-fixture"; }
            FolderPickerSpec spec;
            spec.mode = PickerMode::Save;
            spec.initial_path = fixture.root.wstring();
            spec.filename = L"new-file";
            spec.default_extension = L"txt";
            spec.filters = {{L"Text", L"*.txt"}};
            // Jump strip sample data (the host fills these in production).
            spec.host_app_name = L"Microsoft Word";
            spec.open_folders = {{fixture.root.wstring(), L"", false}, {fixture.root.parent_path().wstring(), L"", false},
                                 {L"C:\\Windows", L"", true}};
            spec.auto_jump_from = fixture.root.parent_path().wstring();
            spec.app_recent_places = {{fixture.root.wstring(), L"", L"9 次"}, {fixture.root.parent_path().wstring(), L"", L"今天"}};
            auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>&) {
                const HWND edit = GetDlgItem(hwnd, kFilenameId);
                const auto observed_name = Text(edit);
                const bool initial_name = observed_name == spec.filename;
                std::printf("[DIAG] initial filename hwnd=%p expected=[%ls] actual=[%ls] visible=%d enabled=%d\n",
                    static_cast<void*>(edit), spec.filename.c_str(), observed_name.c_str(), IsWindowVisible(edit), IsWindowEnabled(edit));
                check("save native filename edit contains the initial text", initial_name);
                wchar_t snapshot[32768]{};
                if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", snapshot, 32768)) {
                    check("save panel visual capture exists", pulse::bench::CapturePickerSnapshot(hwnd, snapshot));
                    // The jump panel: Alt+D, then a typed name in the address row.
                    Send(hwnd, WM_SYSKEYDOWN, 'D');
                    struct Find { HWND edit = nullptr; } find;
                    EnumChildWindows(hwnd, [](HWND child, LPARAM data) -> BOOL {
                        wchar_t cls[16]{};
                        GetClassNameW(child, cls, 16);
                        if (_wcsicmp(cls, L"Edit") == 0 && IsWindowVisible(child) && GetDlgCtrlID(child) != kFilenameId) {
                            reinterpret_cast<Find*>(data)->edit = child;
                            return FALSE;
                        }
                        return TRUE;
                    }, reinterpret_cast<LPARAM>(&find));
                    if (find.edit) {
                        SendMessageW(find.edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"bench"));
                        const std::wstring jump_shot = std::wstring(snapshot) + L".jump.png";
                        check("jump panel visual capture exists", pulse::bench::CapturePickerSnapshot(hwnd, jump_shot));
                        SendMessageW(find.edit, WM_KEYDOWN, VK_ESCAPE, 0);
                    }
                }
                return initial_name && Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN);
            });
            check("save returns new target with default extension without creating it",
                HasPaths(outcome, {(fixture.root / L"new-file.txt").wstring()}) &&
                !std::filesystem::exists(fixture.root / L"new-file.txt"));
            spec.allow_multiselect = true;
            const auto multiple = ShowFilePickerDetailed(nullptr, spec, false, {0, 0.47f, 0.83f, 1});
            check("save rejects multiselect before showing UI", multiple.status == FilePickerStatus::Failed &&
                multiple.error == ERROR_INVALID_PARAMETER && !OwnPicker());
            spec.allow_multiselect = false;
            spec.filename = L"alpha.txt";
            outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                if (!Send(confirm, WM_KEYDOWN, VK_ESCAPE)) return false;
                if (!Until([&] { return !OwnConfirmation() && IsWindowEnabled(hwnd); }, done)) return false;
                return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
            });
            check("declining overwrite keeps picker open and submits no path",
                outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty());
            outcome = Run(spec, [&check](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                // Inline confirmation defaults to returning to editing; move explicitly to Replace.
                wchar_t snapshot[32768]{};
                if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", snapshot, 32768)) {
                    const std::wstring confirmation_snapshot = std::wstring(snapshot) + L".overwrite.png";
                    check("overwrite panel visual capture exists", pulse::bench::CapturePickerSnapshot(hwnd, confirmation_snapshot));
                }
                return Send(confirm, WM_KEYDOWN, VK_LEFT) && Send(confirm, WM_KEYDOWN, VK_RETURN);
            });
            check("confirming overwrite returns existing target without writing",
                HasPaths(outcome, {(fixture.root / L"alpha.txt").wstring()}) &&
                std::filesystem::file_size(fixture.root / L"alpha.txt") == 12);
            outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                return Send(confirm, WM_KEYDOWN, VK_TAB) && Send(confirm, WM_KEYDOWN, VK_RETURN);
            });
            check("rename save returns a different target without writing either file",
                outcome.driven && outcome.status == FilePickerStatus::Accepted && outcome.result.paths.size() == 1 &&
                std::filesystem::path(outcome.result.paths.front()).parent_path() == fixture.root &&
                std::filesystem::path(outcome.result.paths.front()).extension() == L".txt" &&
                outcome.result.paths.front() != (fixture.root / L"alpha.txt").wstring() &&
                !std::filesystem::exists(outcome.result.paths.front()) &&
                std::filesystem::file_size(fixture.root / L"alpha.txt") == 12);
            bool replaced = false, saw_second_confirmation = false;
            const auto alpha = fixture.root / L"alpha.txt";
            const auto retained = fixture.root / L"retained-alpha.txt";
            outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                const HANDLE old_generation = GetPropW(confirm, L"Pulse.PickerOverwriteGeneration");
                if (!MoveFileW(alpha.c_str(), retained.c_str())) return false;
                { std::ofstream content(alpha, std::ios::binary); content << "save-fixture"; replaced = content.good(); }
                if (!replaced || !Send(confirm, WM_KEYDOWN, VK_LEFT) || !Send(confirm, WM_KEYDOWN, VK_RETURN)) return false;
                HWND second = nullptr;
                saw_second_confirmation = Until([&] {
                    second = OwnConfirmation();
                    return second && GetPropW(second, L"Pulse.PickerOverwriteGeneration") != old_generation;
                }, done);
                return saw_second_confirmation && Send(second, WM_KEYDOWN, VK_LEFT) && Send(second, WM_KEYDOWN, VK_RETURN);
            });
            check("replacing target during overwrite asks again before accepting the replacement",
                replaced && saw_second_confirmation && HasPaths(outcome, {alpha.wstring()}));
            if (std::filesystem::exists(retained)) {
                check("replacement UI fixture restored", DeleteFileW(alpha.c_str()) && MoveFileW(retained.c_str(), alpha.c_str()));
            }
            bool readonly_observed = false;
            outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                if (!SetFileAttributesW(alpha.c_str(), FILE_ATTRIBUTE_READONLY) ||
                    !Send(confirm, WM_KEYDOWN, VK_LEFT) || !Send(confirm, WM_KEYDOWN, VK_RETURN)) return false;
                // The filename edit is disabled for the pending revalidation;
                // enabled again means its error result was handled by the UI.
                readonly_observed = Until([&] { return !OwnConfirmation() && IsWindowEnabled(hwnd) &&
                    IsWindowEnabled(GetDlgItem(hwnd, kFilenameId)); }, done);
                return readonly_observed && PostMessageW(hwnd, WM_CLOSE, 0, 0);
            });
            check("readonly transition after confirmation remains open and returns no path on cancel",
                readonly_observed && outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty());
            check("readonly UI fixture restored", SetFileAttributesW(alpha.c_str(), FILE_ATTRIBUTE_NORMAL) != FALSE);
            bool filename_invalidated = false;
            outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN)) return false;
                HWND confirm = nullptr;
                if (!Until([&] { confirm = OwnConfirmation(); return confirm != nullptr; }, done)) return false;
                const auto changed = L"changed-during-confirmation.txt";
                if (!Send(GetDlgItem(hwnd, kFilenameId), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(changed))) return false;
                filename_invalidated = Until([&] { return !OwnConfirmation() && IsWindowEnabled(hwnd) &&
                    IsWindowEnabled(GetDlgItem(hwnd, kFilenameId)) && Text(GetDlgItem(hwnd, kFilenameId)) == changed; }, done);
                return filename_invalidated && PostMessageW(hwnd, WM_CLOSE, 0, 0);
            });
            check("filename edit during nested confirmation invalidates old consent and submits neither path",
                filename_invalidated && outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty() &&
                !std::filesystem::exists(fixture.root / L"changed-during-confirmation.txt"));
            HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            check("save cancellation fixture created", cancel != nullptr);
            if (cancel) {
                spec.cancel_event = cancel;
                outcome = Run(spec, [cancel](HWND hwnd, const std::atomic<bool>& done) {
                    const auto initial = Text(GetDlgItem(hwnd, kFilenameId));
                    const bool submitted = Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN);
                    const bool confirmation = submitted && Until([] { return OwnConfirmation() != nullptr; }, done);
                    SetLastError(ERROR_SUCCESS);
                    const bool signalled = confirmation && SetEvent(cancel);
                    const DWORD event_error = GetLastError();
                    std::printf("[DIAG] cancel-case filename=[%ls] submit=%d confirm=%d SetEvent=%d error=%lu wait=%lu done=%d\n",
                        initial.c_str(), submitted, confirmation, signalled, event_error, WaitForSingleObject(cancel, 0), done.load());
                    std::fflush(stdout);
                    return submitted && confirmation && signalled;
                });
                check("bridge cancellation closes nested overwrite confirmation and picker",
                    outcome.driven && outcome.status == FilePickerStatus::Cancelled && outcome.result.paths.empty() && !OwnConfirmation());
                CloseHandle(cancel);
                spec.cancel_event = nullptr;
            }
            check("save cases never created a new file", !std::filesystem::exists(fixture.root / L"new-file.txt"));
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (outcomes) {
            FolderPickerSpec spec;
            spec.mode = PickerMode::File;
            spec.initial_path = fixture.root.wstring();
            const HWND invalid_owner = reinterpret_cast<HWND>(static_cast<INT_PTR>(-1));
            const auto invalid = ShowFilePickerDetailed(invalid_owner, spec, false, {0, 0.47f, 0.83f, 1});
            check("invalid owner is failure, not user cancellation",
                invalid.status == FilePickerStatus::Failed && invalid.error == ERROR_INVALID_WINDOW_HANDLE && invalid.result.paths.empty());
            const auto cancelled = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
                return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
            });
            check("closing picker reports explicit cancellation without error or paths",
                cancelled.driven && cancelled.status == FilePickerStatus::Cancelled &&
                cancelled.error == ERROR_SUCCESS && cancelled.result.paths.empty());
            HANDLE cancel = CreateEventW(nullptr, TRUE, TRUE, nullptr);
            check("create isolated bridge cancellation event", cancel != nullptr);
            if (cancel) {
                spec.cancel_event = cancel;
                const auto before_show = ShowFilePickerDetailed(nullptr, spec, false, {0, 0.47f, 0.83f, 1});
                check("pre-cancelled bridge does not show a picker", before_show.status == FilePickerStatus::Cancelled && !OwnPicker());
                ResetEvent(cancel);
                const auto disconnected = Run(spec, [cancel](HWND, const std::atomic<bool>&) {
                    return SetEvent(cancel) != FALSE;
                });
                check("bridge cancellation closes modal picker without a result",
                    disconnected.driven && disconnected.status == FilePickerStatus::Cancelled && disconnected.result.paths.empty());
                spec.cancel_event = nullptr;
                CloseHandle(cancel);
            }
            const auto accepted = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
                HWND filename = GetDlgItem(hwnd, kFilenameId);
                return filename && SetText(filename, L"alpha.txt") && Send(filename, WM_KEYDOWN, VK_RETURN);
            });
            check("typed file reports acceptance and its actual result",
                accepted.status == FilePickerStatus::Accepted && accepted.error == ERROR_SUCCESS &&
                HasPaths(accepted, {(fixture.root / L"alpha.txt").wstring()}));
            CoUninitialize();
            return failures ? 1 : 0;
        }
        if (input_surfaces) {
            FolderPickerSpec spec;
            spec.mode = PickerMode::File;
            spec.initial_path = fixture.root.wstring();
            const auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>&) {
                wchar_t snapshot[32768]{};
                if (GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", snapshot, 32768)) {
                    SetPropW(hwnd, L"Pulse.PickerTestSnapshot", snapshot);
                    Send(hwnd, WM_PAINT);
                    check("embedded picker snapshot is saved", std::filesystem::exists(snapshot));
                }
                bool passed = true;
                for (const int id : {kPathId, kFilenameId, kSearchId}) {
                    HWND edit = GetDlgItem(hwnd, id);
                    DWORD flags = 0;
                    BYTE alpha = 0;
                    const bool redirected = edit && GetLayeredWindowAttributes(edit, nullptr, &alpha, &flags) &&
                        (flags & LWA_ALPHA) && alpha == 255;
                    check("picker input inherits redirected surface from shared control", redirected);
                    const bool typed = edit && SetText(edit, L"Typed 中文") && Text(edit) == L"Typed 中文";
                    check("picker input retains Unicode editing", typed);
                    passed = passed && redirected && typed;
                }
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return passed;
            });
            check("picker input check closes without selecting or changing files", outcome.driven && !outcome.picked);
            const auto picked = Run(spec, [&](HWND hwnd, const std::atomic<bool>&) {
                HWND filename = GetDlgItem(hwnd, kFilenameId);
                return filename && SetText(filename, L"alpha.txt") && Send(filename, WM_KEYDOWN, VK_RETURN);
            });
            check("embedded picker accepts a typed filename", HasPaths(picked, {(fixture.root / L"alpha.txt").wstring()}));
            CoUninitialize();
            return failures ? 1 : 0;
        }
        const auto path = [&](const wchar_t* name) { return (fixture.root / name).wstring(); };
        FolderPickerSpec spec;
        spec.mode = PickerMode::File;
        spec.initial_path = fixture.root.wstring();
        spec.filename = L"alpha.txt";
        spec.filters = {{L"Text files", L"*.txt"}};
        std::mutex folder_mutex;
        std::wstring observed_folder;
        spec.on_dialog_event = [&](HWND, PickerDialogEvent, const PickerDialogSnapshot& snapshot, const std::wstring&) {
            std::lock_guard lock(folder_mutex); observed_folder = snapshot.folder; return S_OK;
        };
        auto folder_is = [&](const std::wstring& expected) {
            std::lock_guard lock(folder_mutex); return SamePickerPath(observed_folder, expected);
        };
        auto outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
            return Until([&] { return folder_is(spec.initial_path); }, done) &&
                Text(GetDlgItem(hwnd, kFilenameId)) == spec.filename &&
                Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN);
        });
        check("initial directory and filename", HasPaths(outcome, {path(L"alpha.txt")}));

        spec.allow_multiselect = true;
        spec.filename = L"\"alpha.txt\" \"two words.txt\"";
        outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
            return Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN);
        });
        check("quoted multiple filenames", HasPaths(outcome,
              {path(L"alpha.txt"), path(L"two words.txt")}));

        spec.filename = L"blocked.bin";
        outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>& done) {
            HWND filename = GetDlgItem(hwnd, kFilenameId);
            return Send(filename, WM_KEYDOWN, VK_RETURN) &&
                Until([&] { return IsWindow(hwnd) && IsWindowEnabled(filename); }, done) &&
                SetText(filename, L"alpha.txt") && Send(filename, WM_KEYDOWN, VK_RETURN);
        });
        check("filter rejects disallowed file and allows retry",
              HasPaths(outcome, {path(L"alpha.txt")}));

        spec.filename = L"nested";
        outcome = Run(spec, [&](HWND hwnd, const std::atomic<bool>& done) {
            HWND filename = GetDlgItem(hwnd, kFilenameId);
            return Send(filename, WM_KEYDOWN, VK_RETURN) &&
                Until([&] { return folder_is(path(L"nested")) && IsWindowEnabled(filename); }, done) &&
                SetText(filename, L"inside.txt") && Send(filename, WM_KEYDOWN, VK_RETURN);
        });
        check("typed directory navigates before file submission",
              HasPaths(outcome, {path(L"nested\\inside.txt")}));

        spec.filename = L"alpha.txt";
        outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
            HWND search = GetDlgItem(hwnd, kSearchId);
            return SetText(search, L"alpha") && Send(search, WM_KEYDOWN, VK_DOWN) &&
                Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_ESCAPE);
        });
        check("search and arrow key do not submit; Escape cancels",
              outcome.driven && !outcome.picked && outcome.result.paths.empty());

        spec.filename = L"blocked.bin";
        outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
            HWND filename = GetDlgItem(hwnd, kFilenameId);
            return Send(filename, WM_KEYDOWN, VK_RETURN) && Send(hwnd, WM_CLOSE);
        });
        check("cancel rejected candidate validation", outcome.driven && !outcome.picked &&
              outcome.result.paths.empty());
        spec.filename = L"two words.txt";
        outcome = Run(spec, [](HWND hwnd, const std::atomic<bool>&) {
            return Send(GetDlgItem(hwnd, kFilenameId), WM_KEYDOWN, VK_RETURN);
        });
        check("new request excludes previous validation result",
              HasPaths(outcome, {path(L"two words.txt")}));

        FolderPickerSpec folder;
        folder.mode = PickerMode::Folder;
        folder.initial_path = fixture.root.wstring();
        outcome = Run(folder, [](HWND hwnd, const std::atomic<bool>& done) {
            // The folder mode has no filename control. Enter is harmless until
            // the directory listing has verified that the current folder exists.
            const bool closed = Until([&] {
                if (!IsWindow(hwnd)) return true;
                Send(hwnd, WM_KEYDOWN, VK_RETURN);
                return !IsWindow(hwnd);
            }, done);
            return closed || done.load();
        }, true);
        check("legacy folder entry confirms current directory",
              HasPaths(outcome, {fixture.root.wstring()}));

        FolderPickerSpec image;
        image.mode = PickerMode::Image;
        image.initial_path = fixture.root.wstring();
        image.filename = L"alpha.txt";
        image.filters = {{L"Text and images", L"*.txt;*.png"}};
        outcome = Run(image, [](HWND hwnd, const std::atomic<bool>& done) {
            HWND filename = GetDlgItem(hwnd, kFilenameId);
            return Send(filename, WM_KEYDOWN, VK_RETURN) &&
                Until([&] { return IsWindow(hwnd) && IsWindowEnabled(filename); }, done) &&
                SetText(filename, L"background.png") && Send(filename, WM_KEYDOWN, VK_RETURN);
        }, true);
        check("legacy image entry rejects text despite filter and accepts image extension",
              HasPaths(outcome, {path(L"background.png")}));
    } catch (const std::exception& error) {
        std::printf("[FAIL] fixture: %s\n", error.what());
        ++failures;
    }
    CoUninitialize();
    return failures ? 1 : 0;
}
