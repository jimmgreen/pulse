#include "../native-picker/external_picker.h"
#include <shlobj.h>
#include <filesystem>
#include <string>
#include <vector>

// Public Notepad++ Unicode plugin ABI + window messages; only the official
// menu callbacks below use the picker. Built-in File commands are untouched.
namespace {
namespace fs = std::filesystem;
namespace picker = pulse::external_picker;
struct App { HWND main, first_view, second_view; };
struct MenuCommand { wchar_t caption[64]; void (__cdecl* invoke)(); int id; bool checked; void* shortcut; };
static_assert(sizeof(MenuCommand) == (sizeof(void*) == 8 ? 152 : 144));
constexpr UINT npp = WM_USER + 1000;
constexpr UINT current_buffer = npp + 60, open_path = npp + 77, save_as = npp + 78;
constexpr UINT current_path = WM_USER + 3000 + 1;
HWND editor = nullptr;
bool busy = false;
void Report(DWORD error) {
    wchar_t text[512]{};
    if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, text, 512, nullptr))
        swprintf_s(text, L"0x%08lX", error);
    MessageBoxW(editor, text, L"Pulse", MB_OK | MB_ICONERROR);
}
std::wstring ConfiguredRuntime() {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&editor), &mod)) return {};
    std::vector<wchar_t> path(32768);
    const DWORD n = GetModuleFileNameW(mod, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n >= path.size()) return {};
    const fs::path ini = fs::path(path.data()).replace_extension(L".ini");
    const DWORD count = GetPrivateProfileStringW(L"Pulse", L"Runtime", L"", path.data(), static_cast<DWORD>(path.size()), ini.c_str());
    return count && count < path.size() - 1 ? std::wstring(path.data(), count) : std::wstring{};
}
std::wstring DefaultDirectory() {
    PWSTR raw = nullptr;
    const auto hr = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &raw);
    std::wstring path = SUCCEEDED(hr) && raw ? raw : L"";
    CoTaskMemFree(raw); return path;
}
void Choose(bool save) noexcept {
    if (busy || !IsWindow(editor)) return;
    busy = true; struct Reset { ~Reset() { busy = false; } } reset;
    try {
        const auto host = ConfiguredRuntime();
        if (host.empty()) { Report(ERROR_BAD_CONFIGURATION); return; }
        const auto buffer = SendMessageW(editor, current_buffer, 0, 0);
        std::vector<wchar_t> name(32768);
        const bool named = SendMessageW(editor, current_path, name.size(), reinterpret_cast<LPARAM>(name.data())) != 0;
        const fs::path path(named ? name.data() : L"");
        picker::Options opt;
        opt.action = save ? picker::Action::Save : picker::Action::Open;
        opt.multiple = !save;
        opt.directory = path.is_absolute() ? path.parent_path().wstring() : DefaultDirectory();
        if (save && path.is_absolute()) opt.suggested_name = path.filename().wstring();
        const auto result = picker::Pick(host, editor, opt);
        if (result.status == picker::Status::Cancelled) return;
        if (result.status != picker::Status::Accepted) { Report(result.error); return; }
        // The modal call pumps messages. Never accidentally write a different tab.
        if (!IsWindow(editor)) return;
        if (save && (!buffer || buffer != SendMessageW(editor, current_buffer, 0, 0))) { Report(ERROR_RETRY); return; }
        for (const auto& selected : result.paths) {
            if (!SendMessageW(editor, save ? save_as : open_path, FALSE, reinterpret_cast<LPARAM>(selected.c_str()))) {
                Report(save ? ERROR_WRITE_FAULT : ERROR_READ_FAULT); return;
            }
        }
    } catch (...) { Report(ERROR_GEN_FAILURE); }
}
void __cdecl Open() { Choose(false); }
void __cdecl SaveAs() { Choose(true); }
MenuCommand menus[] = {{L"Open...", Open, 0, false, nullptr}, {L"Save As...", SaveAs, 0, false, nullptr}};
}
extern "C" {
void __cdecl setInfo(App data) { editor = data.main; }
const wchar_t* __cdecl getName() { return L"Pulse Picker"; }
MenuCommand* __cdecl getFuncsArray(int* count) { if (count) *count = 2; return menus; }
void __cdecl beNotified(void*) {}
LRESULT __cdecl messageProc(UINT, WPARAM, LPARAM) { return 0; }
BOOL __cdecl isUnicode() { return TRUE; }
}
