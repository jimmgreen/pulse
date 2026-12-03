#include "../native-picker/external_picker.h"
#include <shlobj.h>
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <thread>

namespace {
namespace ep = pulse::external_picker;
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
struct InputWatch {
    Handle stop, cancel;
    std::thread worker;
    bool Start() {
        const HANDLE pipe = GetStdHandle(STD_INPUT_HANDLE);
        if (!pipe || pipe == INVALID_HANDLE_VALUE || GetFileType(pipe) != FILE_TYPE_PIPE) return false;
        stop.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        cancel.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop.value || !cancel.value) return false;
        worker = std::thread([this, pipe] {
            // A parent that closes its private stdin pipe is gone or cancelled.
            // Never read a console or acquire a handle to the parent process.
            while (WaitForSingleObject(stop.value, 60) == WAIT_TIMEOUT) {
                DWORD available = 0;
                if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available) {
                    SetEvent(cancel.value); break;
                }
            }
        });
        return true;
    }
    ~InputWatch() { if (worker.joinable()) { SetEvent(stop.value); worker.join(); } }
};
void Quote(const std::wstring& value) {
    // ASCII JSON is also UTF-8. Escaping individual UTF-16 units preserves
    // supplementary characters without depending on a Windows console codepage.
    std::putchar('"');
    for (wchar_t c : value) {
        if (c == L'"' || c == L'\\') { std::putchar('\\'); std::putchar(static_cast<int>(c)); }
        else if (c >= 0x20 && c < 0x7F) std::putchar(static_cast<int>(c));
        else std::printf("\\u%04x", static_cast<unsigned>(c));
    }
    std::putchar('"');
}
int Emit(const ep::Result& r, bool usage = false) {
    const bool accepted = r.status == ep::Status::Accepted, cancelled = r.status == ep::Status::Cancelled;
    const bool unsupported = r.status == ep::Status::Unsupported;
    std::printf("{\"version\":1,\"status\":\"%s\",\"error\":%lu,\"filterIndex\":",
        accepted ? "accepted" : cancelled ? "cancelled" : unsupported ? "unsupported" : "failed", r.error);
    if (accepted) std::printf("%u", r.filter_index); else std::fputs("null", stdout);
    std::fputs(",\"paths\":[", stdout);
    if (accepted) for (size_t i = 0; i < r.paths.size(); ++i) { if (i) std::putchar(','); Quote(r.paths[i]); }
    std::fputs("]}\n", stdout);
    if (std::fflush(stdout) || std::ferror(stdout)) return 3;
    return accepted ? 0 : cancelled ? 1 : usage ? 2 : unsupported ? 4 : 3;
}
int Error(DWORD code, bool usage = false) { return Emit({ep::Status::Failed, code, {}, 0}, usage); }
bool Index(std::wstring_view s, uint32_t& v) {
    if (s.empty() || s.size() > 2) return false;
    v = 0;
    for (const auto c : s) { if (c < L'0' || c > L'9') return false; v = v * 10 + (c - L'0'); }
    return v < 64;
}
int Main(int argc, wchar_t** argv) {
    if (argc < 4) return Error(ERROR_INVALID_PARAMETER, true);
    ep::Options options;
    const std::wstring_view op = argv[1];
    if (op == L"open") options.action = ep::Action::Open;
    else if (op == L"save") options.action = ep::Action::Save;
    else if (op == L"folder") options.action = ep::Action::Folder;
    else return Error(ERROR_INVALID_PARAMETER, true);
    std::wstring runtime; bool watch = false, has_index = false;
    for (int i = 2; i < argc; ++i) {
        const std::wstring_view key = argv[i];
        if (key == L"--multi" && !options.multiple && options.action != ep::Action::Save) options.multiple = true;
        else if (key == L"--watch-stdin" && !watch) watch = true;
        else if (key == L"--runtime" && runtime.empty() && i+1 < argc && *argv[i+1]) runtime = argv[++i];
        else if (key == L"--directory" && options.directory.empty() && i+1 < argc && *argv[i+1]) options.directory = argv[++i];
        else if (key == L"--name" && options.action == ep::Action::Save && options.suggested_name.empty() && i+1 < argc && *argv[i+1]) options.suggested_name = argv[++i];
        else if (key == L"--ext" && options.action == ep::Action::Save && options.default_extension.empty() && i+1 < argc && *argv[i+1]) options.default_extension = argv[++i];
        else if (key == L"--index" && !has_index && i+1 < argc && Index(argv[++i], options.filter_index)) has_index = true;
        else if (key == L"--filter" && options.action != ep::Action::Folder && options.filters.size() < 64 && i+2 < argc && *argv[i+1] && *argv[i+2]) {
            options.filters.push_back({argv[i+1], argv[i+2]}); i += 2;
        } else return Error(ERROR_INVALID_PARAMETER, true);
    }
    if (runtime.empty() || (has_index && options.filter_index >= options.filters.size())) return Error(ERROR_INVALID_PARAMETER, true);
    if (options.directory.empty()) {
        PWSTR dir = nullptr; const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &dir);
        if (FAILED(hr) || !dir) { CoTaskMemFree(dir); return Error(ERROR_PATH_NOT_FOUND); }
        options.directory.assign(dir); CoTaskMemFree(dir);
    }
    if (!std::filesystem::path(options.directory).is_absolute()) return Error(ERROR_BAD_PATHNAME, true);
    const DWORD attr = GetFileAttributesW(options.directory.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return Error(GetLastError());
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return Error(ERROR_DIRECTORY);
    InputWatch lifetime;
    if (watch && !lifetime.Start()) return Error(ERROR_INVALID_HANDLE, true);
    return Emit(ep::PickCancelable(runtime, nullptr, options, lifetime.cancel.value));
}
}
int wmain(int argc, wchar_t** argv) {
    try { return Main(argc, argv); }
    catch (const std::bad_alloc&) { return Error(ERROR_NOT_ENOUGH_MEMORY); }
    catch (...) { return Error(ERROR_GEN_FAILURE); }
}
