// Run only against a private, non-input desktop. Exercises the COM contract and
// shell results with an actual pulse.exe host; no COM registration or mock UI.
#include "../shell_bridge/file_dialog_wrapper.h"
#include "../shell_bridge/file_dialog_runtime.h"
#include <shlobj.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace sb = pulse::shell_bridge;
namespace {
struct Find { HWND owner, picker = nullptr; };
BOOL CALLBACK Picker(HWND w, LPARAM data) {
    auto& q = *reinterpret_cast<Find*>(data);
    wchar_t cls[64]{};
    GetClassNameW(w, cls, 64);
    if (IsWindowVisible(w) && GetWindow(w, GW_OWNER) == q.owner && wcscmp(cls, L"PulseFolderPickerWindow") == 0) {
        q.picker = w; return FALSE;
    }
    return TRUE;
}
enum class Mode { Rows, Typed, Cancel, Folder, FolderCancel, Save, SaveCancel };
bool Run(const fs::path& host, const fs::path& folder, HDESK desk, IClassFactory* factory, Mode mode) {
    const bool save = mode == Mode::Save || mode == Mode::SaveCancel;
    const bool pick_folder = mode == Mode::Folder || mode == Mode::FolderCancel;
    const bool cancel = mode == Mode::Cancel || mode == Mode::FolderCancel || mode == Mode::SaveCancel;
    const auto kind = save ? sb::DialogFactory::Save : sb::DialogFactory::Open;
    unsigned native = 0;
    sb::FileDialogBridgeServices services;
    services.executable = host.wstring(); services.prefer_bridge = true;
    services.access_policy = sb::AccessPolicy::LocalOpenV1; services.save_access_policy = sb::AccessPolicy::LocalSaveV1;
    services.validation_verified = sb::RuntimeContractCertified;
    services.show_native = [&](IFileDialog*, HWND) { ++native; return E_UNEXPECTED; };
    ComPtr<IFileDialog> mirror, dialog; ComPtr<IFileOpenDialog> open; ComPtr<IShellItem> start;
    if (factory->CreateInstance(nullptr, IID_PPV_ARGS(&mirror)) != S_OK ||
        sb::WrapNativeFileDialog(kind, mirror.Get(), services, IID_PPV_ARGS(&dialog)) != S_OK ||
        (!save && FAILED(dialog.As(&open))) ||
        SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&start)) != S_OK) return false;
    const DWORD flags = FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_DONTADDTORECENT | FOS_PATHMUSTEXIST |
        (pick_folder ? FOS_PICKFOLDERS : save ? FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN : FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT);
    COMDLG_FILTERSPEC spec[] = {{L"Unused", L"*.ignored"}, {L"Build files", L"Makefile*; *.cmake"}};
    COMDLG_FILTERSPEC save_spec{L"Text", L"*.txt"};
    if (dialog->SetOptions(flags) != S_OK || dialog->SetFolder(start.Get()) != S_OK ||
        (save && (dialog->SetFileTypes(1, &save_spec) != S_OK || dialog->SetDefaultExtension(L"txt") != S_OK ||
                  dialog->SetFileName(L"unused-seed") != S_OK)) ||
        (!save && !pick_folder && (dialog->SetFileTypes(2, spec) != S_OK || dialog->SetFileTypeIndex(2) != S_OK))) return false;
    HWND owner = CreateWindowW(L"STATIC", L"Owned family test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 30, 30, 640, 400,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!owner) return false;
    std::atomic<bool> done{false}; bool shown = false, disabled = false, sent = false;
    std::vector<std::wstring> selected_in_editor;
    std::thread drive([&] {
        if (!SetThreadDesktop(desk)) { PostMessageW(owner, WM_CLOSE, 0, 0); return; }
        Find q{owner}; const auto deadline = GetTickCount64() + 12000;
        while (!done && !q.picker && GetTickCount64() < deadline) {
            EnumDesktopWindows(desk, Picker, reinterpret_cast<LPARAM>(&q)); Sleep(30);
        }
        HWND w = q.picker;
        if (!w) { if (!done) PostMessageW(owner, WM_CLOSE, 0, 0); return; }
        DWORD picker_pid = 0; GetWindowThreadProcessId(w, &picker_pid);
        shown = picker_pid && picker_pid != GetCurrentProcessId(); disabled = !IsWindowEnabled(owner);
        HWND edit = nullptr;
        while (!done && GetTickCount64() < deadline) {
            edit = GetDlgItem(w, 102);
            if (edit && IsWindowEnabled(edit) && IsWindowVisible(edit)) break;
            Sleep(30);
        }
        Sleep(250);
        DWORD_PTR result = 0;
        auto key = [&](HWND h, UINT msg, WPARAM wp, LPARAM lp) {
            return SendMessageTimeoutW(h, msg, wp, lp, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &result) != 0;
        };
        if (cancel) sent = PostMessageW(w, WM_CLOSE, 0, 0) != FALSE;
        else if (pick_folder) sent = PostMessageW(w, WM_COMMAND, IDOK, 0) != FALSE;
        else if (save) {
            const wchar_t name[] = L"owned-save";
            wchar_t observed[128]{};
            sent = edit && key(edit, EM_SETSEL, 0, -1);
            for (const auto ch : std::wstring_view(name)) if (sent) sent = key(edit, WM_CHAR, ch, 1);
            sent = sent && key(edit, WM_GETTEXT, ARRAYSIZE(observed), reinterpret_cast<LPARAM>(observed)) &&
                wcscmp(name, observed) == 0 && PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        }
        else if (mode == Mode::Typed) {
            const wchar_t names[] = L"\"manual.dat\" \"Makefile\"";
            wchar_t observed[256]{};
            sent = edit && key(edit, EM_SETSEL, 0, -1) && key(edit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(names)) &&
                key(edit, WM_GETTEXT, 256, reinterpret_cast<LPARAM>(observed)) && wcscmp(names, observed) == 0 &&
                PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        } else {
            const DWORD tid = GetWindowThreadProcessId(w, nullptr);
            if (AttachThreadInput(GetCurrentThreadId(), tid, TRUE)) {
                BYTE old[256]{}, keys[256]{};
                if (GetKeyboardState(old)) {
                    memcpy(keys, old, sizeof(keys)); keys[VK_CONTROL] = 0x80;
                    sent = key(w, WM_KEYDOWN, VK_HOME, 0) && SetKeyboardState(keys) && key(w, WM_KEYDOWN, 'A', 0);
                    SetKeyboardState(old);
                }
                AttachThreadInput(GetCurrentThreadId(), tid, FALSE);
            }
            if (sent) {
                // Ctrl+A follows the actual display order, not an assumed ascending sort.
                // Capture it independently before accepting, then verify both set and order.
                wchar_t display[1024]{};
                if (edit && key(edit, WM_GETTEXT, 1024, reinterpret_cast<LPARAM>(display)) && *display) {
                    int argc = 0; auto argv = CommandLineToArgvW(display, &argc);
                    if (argv) { for (int i = 0; i < argc; ++i) selected_in_editor.push_back((folder / argv[i]).wstring()); LocalFree(argv); }
                }
                sent = PostMessageW(w, WM_COMMAND, IDOK, 0) != FALSE;
            }
        }
        while (!done && GetTickCount64() < deadline) Sleep(30);
        if (!done) PostMessageW(owner, WM_CLOSE, 0, 0);
    });
    const HRESULT hr = dialog->Show(owner); done = true; drive.join();
    ComPtr<IShellItemArray> results; ComPtr<IShellItem> saved;
    const HRESULT got = save ? dialog->GetResult(&saved) : open->GetResults(&results);
    std::vector<std::wstring> actual, expected;
    DWORD count = 0;
    if (saved) {
        PWSTR path = nullptr;
        if (saved->GetDisplayName(SIGDN_FILESYSPATH, &path) == S_OK && path) { actual.emplace_back(path); count = 1; }
        CoTaskMemFree(path);
    }
    if (results && results->GetCount(&count) == S_OK) for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item; PWSTR path = nullptr;
        if (results->GetItemAt(i, &item) == S_OK && item->GetDisplayName(SIGDN_FILESYSPATH, &path) == S_OK && path) actual.emplace_back(path);
        CoTaskMemFree(path);
    }
    if (!cancel) {
        if (pick_folder) expected.push_back(folder.wstring());
        else if (save) expected.push_back((folder / L"owned-save.txt").wstring());
        else if (mode == Mode::Rows) for (const auto* s : {L"Makefile", L"makefileA.Debug", L"probe.cmake"}) expected.push_back((folder/s).wstring());
        else for (const auto* s : {L"manual.dat", L"Makefile"}) expected.push_back((folder/s).wstring());
    }
    if (mode == Mode::Rows) {
        auto members = selected_in_editor;
        std::sort(members.begin(), members.end()); std::sort(expected.begin(), expected.end());
        if (members == expected) expected = selected_in_editor;
        else { sent = false; std::printf("editor row membership mismatch: count=%zu\n", members.size()); }
    }
    if (actual != expected) {
        for (const auto& s : actual) std::printf("  selected: %ls\n", fs::path(s).filename().c_str());
        for (const auto& s : expected) std::printf("  expected: %ls\n", fs::path(s).filename().c_str());
    }
    UINT index = 0;
    const bool correct = shown && disabled && sent && !native && IsWindowEnabled(owner) && actual == expected &&
        (!save || !fs::exists(folder / L"owned-save.txt")) &&
        (cancel ? hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && FAILED(got) && !results && !saved :
            hr == S_OK && got == S_OK && count == expected.size() && (save || pick_folder || (dialog->GetFileTypeIndex(&index) == S_OK && index == 2)));
    std::printf("[%s] bits=%zu case=%d shown=%u native=%u hr=%08lX count=%lu exact=%u filter=%u\n",
        correct ? "PASS" : "FAIL", 8*sizeof(void*), static_cast<int>(mode), shown, native, static_cast<unsigned long>(hr), count, actual == expected, index);
    if (IsWindow(owner)) DestroyWindow(owner);
    return correct;
}
}
int wmain(int argc, wchar_t** argv) {
    const bool repeat_typed = argc == 3 && std::wstring_view(argv[2]) == L"--typed-repeat";
    const bool save_only = argc == 3 && std::wstring_view(argv[2]) == L"--save";
    if ((argc != 2 && !repeat_typed && !save_only) || !fs::path(argv[1]).is_absolute()) return 2;
    const auto tag = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const auto root = fs::absolute(fs::path(L"bench_data") / (L"filter-family-" + tag));
    if (!fs::create_directory(root)) return 3;
    const auto files = {L"Makefile", L"makefileA.Debug", L"probe.cmake", L"manual.dat", L"NotMakefile"};
    for (auto name : files) if (!std::ofstream(root/name, std::ios::binary).put('x')) return 4;
    HDESK desk = CreateDesktopW((L"Pulse.Family." + tag).c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    unsigned errors = 0;
    if (desk) {
        std::thread run([&] {
            if (!SetThreadDesktop(desk) || FAILED(OleInitialize(nullptr))) { ++errors; return; }
            auto mod = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            using Get = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
            auto get = mod ? reinterpret_cast<Get>(GetProcAddress(mod, "DllGetClassObject")) : nullptr;
            ComPtr<IClassFactory> factory;
            if (get && get(save_only ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, IID_PPV_ARGS(&factory)) == S_OK) {
                if (save_only) {
                    for (auto m : {Mode::Save, Mode::SaveCancel}) if (!Run(argv[1], root, desk, factory.Get(), m)) ++errors;
                } else if (repeat_typed) {
                    for (int i = 0; i < 5; ++i) if (!Run(argv[1], root, desk, factory.Get(), Mode::Typed)) ++errors;
                } else {
                    for (auto m : {Mode::Rows, Mode::Typed, Mode::Cancel, Mode::Folder, Mode::FolderCancel})
                        if (!Run(argv[1], root, desk, factory.Get(), m)) ++errors;
                }
            } else ++errors;
            factory.Reset(); if (mod) FreeLibrary(mod); OleUninitialize();
        });
        run.join(); CloseDesktop(desk);
    } else ++errors;
    for (auto name : files) if (!fs::remove(root/name)) ++errors;
    if (!fs::remove(root)) ++errors;
    return errors ? 1 : 0;
}
