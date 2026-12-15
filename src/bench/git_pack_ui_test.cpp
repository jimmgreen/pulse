#include "../common/git_pack_ui_abi.h"
#include <bit>
#include <cstdio>
#include <filesystem>
#include <objbase.h>
#include <thread>

namespace fs = std::filesystem;
using namespace pulse::git_pack;

namespace {
void WINAPI Ignore(void*, UiAction, const wchar_t*, const wchar_t*, const wchar_t*, int) noexcept {}

bool Cycle(const wchar_t* module_path, const wchar_t* repo) {
    HMODULE module = LoadLibraryExW(module_path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) { std::printf("LoadLibrary failed: %lu\n", GetLastError()); return false; }
    const auto get = std::bit_cast<GetUiV1>(GetProcAddress(module, kUiEntryPoint));
    const auto* api = get ? get() : nullptr;
    const HWND owner = CreateWindowExW(0, L"STATIC", L"Git pack fixture", WS_OVERLAPPEDWINDOW,
        50, 50, 900, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    void* session = api && api->size == sizeof(UiV1) && owner ? api->create(Ignore, nullptr) : nullptr;
    bool ok = false;
    if (session) {
        ShowWindow(owner, SW_SHOWNOACTIVATE);
        UiShowV1 request{};
        request.size = sizeof(request);
        request.owner = owner;
        request.root = repo;
        request.focus = L"example.txt";
        request.anchor = {240, 180};
        request.accent = {0.17f, 0.42f, 0.95f, 1.0f};
        request.language = 2; // English, defined by the host's private ABI.
        request.tab = 1;     // History is the initial view.
        request.font_percent = 100;
        request.text_mode = 1; // Stable system rendering for the test.
        const bool window_ok = api->show(session, &request) != FALSE;
        const HWND git_window = FindWindowW(L"PulseGitWindow", nullptr);
        const bool branch_ok = api->branches(session, &request) != FALSE;
        const HWND branch_window = FindWindowW(L"PulseGitBranchPopup", nullptr);
        const auto deadline = GetTickCount64() + 500;
        while (GetTickCount64() < deadline) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        const bool visible = git_window && IsWindowVisible(git_window) &&
                             branch_window && IsWindowVisible(branch_window);
        const bool busy = api->busy(session) != FALSE;
        api->hide(session);
        const bool hidden = !IsWindowVisible(git_window) && !IsWindowVisible(branch_window);
        api->destroy(session);
        const bool destroyed = !IsWindow(git_window) && !IsWindow(branch_window);
        ok = window_ok && branch_ok && visible && !busy && hidden && destroyed;
        std::printf("Git UI window=%d branches=%d visible=%d busy=%d hidden=%d destroyed=%d\n",
            window_ok, branch_ok, visible, busy, hidden, destroyed);
    }
    if (owner) DestroyWindow(owner);
    return FreeLibrary(module) && ok;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3 || !fs::path(argv[1]).is_absolute() || !fs::path(argv[2]).is_absolute() ||
        !fs::is_regular_file(argv[1]) || !fs::exists(fs::path(argv[2]) / L".git")) return 2;
    // Use an unshown desktop. Never call SwitchDesktop or send input to the
    // user's desktop while exercising the real Git HWNDs.
    const auto name = L"PulseGitFixture-" + std::to_wstring(GetCurrentProcessId());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) {
        std::printf("Private desktop unavailable: %lu\n", GetLastError());
        return 3;
    }
    int result = 3;
    std::thread worker([&] {
        if (!SetThreadDesktop(desktop)) {
            std::printf("SetThreadDesktop failed: %lu\n", GetLastError());
            return;
        }
        if (FAILED(OleInitialize(nullptr))) return;
        const bool first = Cycle(argv[1], argv[2]);
        const bool again = Cycle(argv[1], argv[2]);
        OleUninitialize();
        result = first && again ? 0 : 1;
    });
    worker.join();
    CloseDesktop(desktop);
    return result;
}
