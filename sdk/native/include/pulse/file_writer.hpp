// Optional, Windows-only C++20 helpers for App::RunTask workers. Copy the
// StagingClient and Selection on the UI thread before starting the task.
// Use one operation per task. The returned state is the task's final state.
#pragma once
#include "app.hpp"
#include "worker.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::sdk {

struct FileWriteResult {
    PulseTaskState state = PULSE_TASK_FAILED;
    PulseStatus status = PULSE_ERROR_STATE;
    uint32_t system_error = 0;
    size_t completed = 0;
    std::string error;  // Host diagnostic, if available. Check state even when status == PULSE_OK.
};

class FileWriter {
    using Handle = pulse::worker::UniqueHandle;
    using Handles = std::vector<Handle>;

    static FileWriteResult Failed(DWORD code, size_t completed = 0) {
        const PulseTaskState state = completed ? PULSE_TASK_PARTIAL : PULSE_TASK_FAILED;
        return {state, PULSE_ERROR_STATE, code, completed, {}};
    }
    static FileWriteResult Invalid() {
        return {PULSE_TASK_FAILED, PULSE_ERROR_ARGUMENT, ERROR_INVALID_PARAMETER, 0, {}};
    }
    static FileWriteResult Cancelled(size_t completed = 0) {
        return {PULSE_TASK_CANCELLED, PULSE_OK, ERROR_CANCELLED, completed, {}};
    }

    static std::wstring Wide(std::string_view text) {
        if (text.empty() || text.size() > 131072 || text.find('\0') != text.npos) return {};
        const auto size = static_cast<int>(text.size());
        const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
        if (count <= 0) return {};
        std::wstring result(static_cast<size_t>(count), L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, result.data(), count)) return {};
        return result;
    }
    static bool Leaf(std::wstring_view name) {
        if (name.empty() || name.size() > 255 || name.back() == L'.' || name.back() == L' ' ||
            name.find_first_of(L"<>:\"/\\|?*") != name.npos) return false;
        for (const auto c : name) if (c < 32) return false;
        auto stem = name.substr(0, name.find(L'.'));
        while (stem.ends_with(L' ')) stem.remove_suffix(1);
        std::wstring key(stem);
        for (auto& c : key) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
        if (key == L"CON" || key == L"PRN" || key == L"AUX" || key == L"NUL" ||
            key == L"CONIN$" || key == L"CONOUT$" || key == L"CLOCK$") return false;
        return key.size() != 4 || (!key.starts_with(L"COM") && !key.starts_with(L"LPT")) ||
            std::wstring_view(L"0123456789¹²³").find(key.back()) == name.npos;
    }

    // Match pulse.staging's absolute local drive paths. Reject aliases rather
    // than resolving them against the process working directory.
    static std::wstring LocalPath(std::string_view text, bool directory) {
        auto path = Wide(text);
        std::replace(path.begin(), path.end(), L'/', L'\\');
        if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
        if (path.size() < 3 || path.size() > 32762 || path[1] != L':' || path[2] != L'\\') return {};
        if (path[0] >= L'a' && path[0] <= L'z') path[0] -= L'a' - L'A';
        if (path[0] < L'A' || path[0] > L'Z') return {};
        if (directory && !path.ends_with(L'\\')) path += L'\\';
        if (!directory && path.ends_with(L'\\')) return {};
        for (size_t start = 3; start < path.size();) {
            const auto end = path.find(L'\\', start);
            if (!Leaf(std::wstring_view(path).substr(start, end - start))) return {};
            if (end == path.npos) break;
            start = end + 1;
        }
        return L"\\\\?\\" + path;
    }

    // Keep ancestors pinned against replacement and reparse edits. Attribute-
    // only opens do not enforce sharing, so also request FILE_LIST_DIRECTORY.
    // The host already holds DELETE access to its private stage.
    static DWORD PinDirectory(const std::wstring& path, Handles& pins, bool stage = false) {
        const auto kind = GetDriveTypeW(path.substr(4, 3).c_str());
        if (kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE && kind != DRIVE_RAMDISK) return ERROR_BAD_DEVICE;
        for (size_t end = 6; end != path.npos; end = path.find(L'\\', end + 1)) {
            const auto part = path.substr(0, end == 6 ? 7 : end);
            DWORD share = FILE_SHARE_READ;
            if (stage && end + 1 == path.size()) share |= FILE_SHARE_DELETE;
            Handle pin(CreateFileW(part.c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, share, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!pin) return GetLastError();
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(pin.Get(), &info)) return GetLastError();
            if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
            pins.push_back(std::move(pin));
        }
        return ERROR_SUCCESS;
    }

    static DWORD WriteNew(const TaskProgress& progress, const std::wstring& directory,
                          const std::wstring& name, std::span<const std::byte> data) {
        Handles pins;
        if (const auto code = PinDirectory(directory, pins, true)) return code;
        Handle file(CreateFileW((directory + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!file) return GetLastError();
        while (!data.empty()) {
            if (progress.Cancelled()) return ERROR_CANCELLED;
            const auto chunk = static_cast<DWORD>((std::min)(data.size(), size_t{1024 * 1024}));
            DWORD written = 0;
            if (!WriteFile(file.Get(), data.data(), chunk, &written, nullptr)) return GetLastError();
            if (!written) return ERROR_WRITE_FAULT;
            data = data.subspan(written);
        }
        if (!FlushFileBuffers(file.Get())) return GetLastError();
        return ERROR_SUCCESS;
    }

    static FileWriteResult Submit(const TaskProgress& progress, StagingClient::Stage& stage) {
        const auto accepted = stage.Commit();
        if (accepted != PULSE_OK) return {PULSE_TASK_FAILED, accepted, 0, 0, {}};
        bool cancel_sent = false;
        for (;;) {
            if (!cancel_sent && progress.Cancelled()) cancel_sent = stage.Cancel() == PULSE_OK;
            StageSnapshotData snapshot;
            const auto status = stage.Get(snapshot);
            if (status != PULSE_OK || snapshot.id != stage.Id() || snapshot.state > PULSE_STAGE_CANCELLED) {
                (void)stage.Cancel();
                return {PULSE_TASK_FAILED, status == PULSE_OK ? PULSE_ERROR_STATE : status, 0, 0, {}};
            }
            if (snapshot.Terminal()) {
                const PulseTaskState state = snapshot.state == PULSE_STAGE_COMPLETED ? PULSE_TASK_COMPLETED :
                    snapshot.state == PULSE_STAGE_CANCELLED ? PULSE_TASK_CANCELLED :
                    snapshot.state == PULSE_STAGE_PARTIAL ? PULSE_TASK_PARTIAL : PULSE_TASK_FAILED;
                const size_t count = state == PULSE_TASK_COMPLETED || snapshot.completed_items ? 1u : 0u;
                return {state, PULSE_OK, 0, count, std::move(snapshot.error)};
            }
            Sleep(20);
        }
    }

public:
    // Creates a single new file in a host stage. Only the host can deliver it
    // to the destination, after owner confirmation and conflict handling.
    static FileWriteResult Write(const TaskProgress& progress, const StagingClient& staging,
                                 std::string_view destination, std::string_view name,
                                 std::span<const std::byte> data) {
        const auto& api = staging.Table();
        if (!api.create || !api.commit || !api.get || !api.cancel || !api.release)
            return {PULSE_TASK_FAILED, PULSE_ERROR_UNAVAILABLE, 0, 0, {}};
        const auto parent = LocalPath(destination, true);
        const auto leaf = Wide(name);
        if (parent.empty() || !Leaf(leaf)) return Invalid();
        if (progress.Cancelled()) return Cancelled();
        if (parent.size() > 7 && (destination.ends_with('\\') || destination.ends_with('/')))
            destination.remove_suffix(1);

        StagingClient::Stage stage;
        std::wstring directory;
        PulseStatus created = PULSE_ERROR_STATE;
        // Keep the signal alive until notify_one returns, even if the waiter
        // resumes first. Accepted creates always call back, including on stop.
        auto ready = std::make_shared<std::atomic<bool>>(false);
        const auto accepted = staging.Create(destination,
            [&, ready](PulseStatus status, PulseStageId id, std::string_view path) noexcept {
                stage = staging.Adopt(id);
                created = status;
                try { if (status == PULSE_OK) directory = LocalPath(path, true); }
                catch (...) { created = PULSE_ERROR_STATE; }
                ready->store(true);
                ready->notify_one();
            });
        if (accepted != PULSE_OK) return {PULSE_TASK_FAILED, accepted, 0, 0, {}};
        ready->wait(false);
        if (progress.Cancelled()) return Cancelled();
        if (created != PULSE_OK || !stage.Active()) {
            StageSnapshotData snapshot;
            if (stage.Active()) (void)stage.Get(snapshot);
            return {PULSE_TASK_FAILED, created == PULSE_OK ? PULSE_ERROR_STATE : created, 0, 0, std::move(snapshot.error)};
        }
        if (!directory.starts_with(parent) || directory.size() <= parent.size() ||
            directory.find(L'\\', parent.size()) != directory.size() - 1) return Invalid();
        const auto code = WriteNew(progress, directory, leaf, data);
        if (code == ERROR_CANCELLED) return Cancelled();
        if (code) return Failed(code);
        if (progress.Cancelled()) return Cancelled();
        return Submit(progress, stage);
    }

    static FileWriteResult Create(const TaskProgress& progress, const StagingClient& staging,
                                  std::string_view destination, std::string_view name) {
        return Write(progress, staging, destination, name, {});
    }

    // Byte-exact, including embedded NULs. No BOM or newline conversion.
    static FileWriteResult WriteText(const TaskProgress& progress, const StagingClient& staging,
                                     std::string_view destination, std::string_view name, std::string_view text) {
        return Write(progress, staging, destination, name, std::as_bytes(std::span(text)));
    }

    // Direct Win32 metadata edits. Obtain confirmation for this exact Selection
    // before scheduling. All files are pinned before the first change. Cancellation
    // or a subsequent I/O error can leave a completed prefix, without rollback.
    static FileWriteResult SetAttributes(const TaskProgress& progress, const Selection& selection,
                                         uint32_t set_bits, uint32_t clear_bits = 0) {
        constexpr uint32_t allowed = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE;
        if (selection.Empty() || selection.Count() > 4096 || !(set_bits | clear_bits) ||
            ((set_bits | clear_bits) & ~allowed) || (set_bits & clear_bits)) return Invalid();
        const auto directory = LocalPath(selection.directory, true);
        if (directory.empty()) return Invalid();
        if (progress.Cancelled()) return Cancelled();
        Handles pins;
        if (const auto code = PinDirectory(directory, pins)) return Failed(code);
        Handles files;
        files.reserve(selection.Count());
        std::set<std::pair<DWORD, DWORD>> ids;
        for (const auto& item : selection.items) {
            if (progress.Cancelled()) return Cancelled();
            const auto name = Wide(item.name);
            const auto path = LocalPath(item.path, false);
            if (item.directory || !Leaf(name) || path != directory + name) return Invalid();
            Handle file(CreateFileW(path.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!file) return Failed(GetLastError());
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(file.Get(), &info)) return Failed(GetLastError());
            if (GetFileType(file.Get()) != FILE_TYPE_DISK || info.nNumberOfLinks != 1 ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_REPARSE_POINT)))
                return Failed(ERROR_ACCESS_DENIED);
            if (!ids.emplace(info.nFileIndexHigh, info.nFileIndexLow).second) return Invalid();
            files.push_back(std::move(file));
        }

        for (size_t i = 0; i < files.size(); ++i) {
            if (progress.Cancelled()) return Cancelled(i);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(files[i].Get(), &info)) return Failed(GetLastError(), i);
            if (info.nNumberOfLinks != 1 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return Failed(ERROR_ACCESS_DENIED, i);
            const auto next = (info.dwFileAttributes | set_bits) & ~clear_bits & ~FILE_ATTRIBUTE_NORMAL;
            FILE_BASIC_INFO update{};
            update.FileAttributes = next ? next : FILE_ATTRIBUTE_NORMAL;
            if (update.FileAttributes != info.dwFileAttributes &&
                !SetFileInformationByHandle(files[i].Get(), FileBasicInfo, &update, sizeof(update)))
                return Failed(GetLastError(), i);
            progress.Items(i + 1, files.size(), selection.items[i].name);
        }
        return {PULSE_TASK_COMPLETED, PULSE_OK, 0, files.size(), {}};
    }
};

}  // namespace pulse::sdk
