#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

// Source integration for an application/official plugin. Call on the owner's
// UI thread. No COM registration, application detection, or second dialog.
namespace pulse::external_picker {
enum class Action { Open, Save, Folder };
enum class Status { Accepted, Cancelled, Unsupported, Failed };
struct Filter { std::wstring label, pattern; };
struct Options {
    Action action = Action::Open;
    bool multiple = false;
    std::wstring directory, suggested_name, default_extension;
    std::vector<Filter> filters;
    uint32_t filter_index = 0; // zero-based
};
struct Result {
    Status status = Status::Failed;
    DWORD error = ERROR_GEN_FAILURE;
    std::vector<std::wstring> paths;
    uint32_t filter_index = 0;
};
// runtime_exe is an explicitly trusted absolute path to the actual Pulse
// runtime (not an association or a launcher). Save returns a destination;
// the caller still owns encoding, writing and handling any later I/O error.
Result Pick(const std::wstring& runtime_exe, HWND owner, const Options& options) noexcept;
// Optional borrowed event; keep it valid until the call returns. A cancellation is terminal.
Result PickCancelable(const std::wstring& runtime_exe, HWND owner, const Options& options, HANDLE cancel) noexcept;
} // namespace pulse::external_picker
