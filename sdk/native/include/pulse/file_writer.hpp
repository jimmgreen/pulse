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
    size_t completed = 0;  // Host delivery count, or completed selection entries for SetAttributes.
    std::string error;  // Host diagnostic, if available. Check state even when status == PULSE_OK.
};

// Owned UTF-8 paths and payloads can be captured by value in App::RunTask.
// Directories may be empty. Missing intermediate directories are implicit.
struct FileWriteEntry {
    std::string relative_path;
    std::vector<std::byte> bytes;
    bool directory = false;

    static FileWriteEntry Directory(std::string_view path) {
        return {std::string(path), {}, true};
    }
    static FileWriteEntry Binary(std::string_view path, std::span<const std::byte> data) {
        return {std::string(path), {data.begin(), data.end()}, false};
    }
    static FileWriteEntry Text(std::string_view path, std::string_view text) {
        return Binary(path, std::as_bytes(std::span(text)));
    }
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
    static DWORD PinComponent(const std::wstring& path, Handles& pins, bool stage = false) {
        const DWORD share = FILE_SHARE_READ | (stage ? FILE_SHARE_DELETE : 0);
        Handle pin(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, share, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!pin) return GetLastError();
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(pin.Get(), &info)) return GetLastError();
        if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_ACCESS_DENIED;
        pins.push_back(std::move(pin));
        return ERROR_SUCCESS;
    }
    static DWORD PinDirectory(const std::wstring& path, Handles& pins, bool stage = false) {
        const auto kind = GetDriveTypeW(path.substr(4, 3).c_str());
        if (kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE && kind != DRIVE_RAMDISK) return ERROR_BAD_DEVICE;
        for (size_t end = 6; end != path.npos; end = path.find(L'\\', end + 1)) {
            const auto part = path.substr(0, end == 6 ? 7 : end);
            if (const auto code = PinComponent(part, pins, stage && end + 1 == path.size())) return code;
        }
        return ERROR_SUCCESS;
    }

    static DWORD WriteNew(const TaskProgress& progress, const std::wstring& path, std::span<const std::byte> data) {
        Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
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

    static FileWriteResult Submit(const TaskProgress& progress, StagingClient::Stage& stage, size_t roots) {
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
                const size_t count = state == PULSE_TASK_COMPLETED && !snapshot.completed_items
                    ? roots : static_cast<size_t>(snapshot.completed_items);
                return {state, PULSE_OK, 0, count, std::move(snapshot.error)};
            }
            Sleep(20);
        }
    }

    template<class Writer>
    static FileWriteResult WithStage(const TaskProgress& progress, const StagingClient& staging,
                                     std::string_view destination, size_t roots, Writer write) {
        const auto& api = staging.Table();
        if (!api.create || !api.commit || !api.get || !api.cancel || !api.release)
            return {PULSE_TASK_FAILED, PULSE_ERROR_UNAVAILABLE, 0, 0, {}};
        const auto parent = LocalPath(destination, true);
        if (parent.empty()) return Invalid();
        if (progress.Cancelled()) return Cancelled();
        if (parent.size() > 7 && (destination.ends_with('\\') || destination.ends_with('/')))
            destination.remove_suffix(1);

        StagingClient::Stage stage;
        std::wstring directory;
        size_t directory_bytes = 0;
        PulseStatus created = PULSE_ERROR_STATE;
        // Keep the signal alive until notify_one returns, even if the waiter
        // resumes first. Accepted creates always call back, including on stop.
        auto ready = std::make_shared<std::atomic<bool>>(false);
        const auto accepted = staging.Create(destination,
            [&, ready](PulseStatus status, PulseStageId id, std::string_view path) noexcept {
                stage = staging.Adopt(id);
                created = status;
                directory_bytes = path.size();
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
        {
            Handles pins;
            if (const auto code = PinDirectory(directory, pins, true)) return Failed(code);
            const auto code = write(directory, directory_bytes);
            if (code == ERROR_CANCELLED) return Cancelled();
            if (code) return Failed(code);
        }
        if (progress.Cancelled()) return Cancelled();
        return Submit(progress, stage, roots);
    }

    struct Part {
        std::wstring name;
        size_t prefix_bytes;
        int Compare(const Part& other) const noexcept {
            return CompareStringOrdinal(name.c_str(), -1, other.name.c_str(), -1, TRUE);
        }
    };
    struct Output {
        const FileWriteEntry* entry;
        std::vector<Part> parts;
        size_t shared = 0;
    };
    struct Batch {
        std::vector<Output> outputs;
        size_t roots = 0, nodes = 0, longest = 0;
        uint64_t path_bytes = 0;
    };

    // Component ordering puts every parent before its contiguous subtree.
    // Adjacent paths expose duplicate leaves, case aliases and file parents.
    static bool Plan(const TaskProgress& progress, std::span<const FileWriteEntry> entries, Batch& batch) {
        if (entries.empty() || entries.size() > 2000000) return false;
        batch.outputs.reserve(entries.size());
        for (const auto& entry : entries) {
            const std::string_view path = entry.relative_path;
            if (progress.Cancelled() || path.size() > 131072 || (entry.directory && !entry.bytes.empty())) return false;
            Output out{&entry, {}};
            size_t length = 0;
            for (size_t start = 0;;) {
                const size_t end = path.find_first_of("/\\", start);
                auto name = Wide(path.substr(start, end - start));
                if (!Leaf(name)) return false;
                length += name.size() + (start ? 1 : 0);
                if (length > 32766) return false;
                out.parts.push_back({std::move(name), end == path.npos ? path.size() : end});
                if (end == path.npos) break;
                start = end + 1;
            }
            batch.longest = (std::max)(batch.longest, length);
            batch.outputs.push_back(std::move(out));
        }
        std::sort(batch.outputs.begin(), batch.outputs.end(), [](const Output& a, const Output& b) {
            return std::lexicographical_compare(a.parts.begin(), a.parts.end(), b.parts.begin(), b.parts.end(),
                [](const Part& l, const Part& r) { return l.Compare(r) == CSTR_LESS_THAN; });
        });
        const Output* prev = nullptr;
        for (auto& out : batch.outputs) {
            if (progress.Cancelled()) return false;
            if (prev) {
                while (out.shared < prev->parts.size() && out.shared < out.parts.size()) {
                    const auto& a = prev->parts[out.shared];
                    const auto& b = out.parts[out.shared];
                    if (a.Compare(b) != CSTR_EQUAL) break;
                    if (a.name != b.name) return false;
                    ++out.shared;
                }
                if (out.shared == out.parts.size() ||
                    (out.shared == prev->parts.size() && !prev->entry->directory)) return false;
            }
            if (!out.shared && ++batch.roots > 4096) return false;
            batch.nodes += out.parts.size() - out.shared;
            if (batch.nodes > 2000000) return false;
            for (size_t i = out.shared; i < out.parts.size(); ++i) batch.path_bytes += out.parts[i].prefix_bytes;
            prev = &out;
        }
        return batch.path_bytes <= (uint64_t{1} << 30);
    }

    static DWORD WriteTree(const TaskProgress& progress, const Batch& batch, const std::wstring& stage, size_t bytes) {
        if (stage.size() + batch.longest > 32766 ||
            batch.path_bytes + uint64_t{bytes + 1} * batch.nodes > (uint64_t{1} << 30)) return ERROR_FILENAME_EXCED_RANGE;
        Handles parents;
        size_t done = 0, reported = 0;
        for (const auto& out : batch.outputs) {
            parents.resize(out.shared);
            std::wstring path = stage;
            for (size_t i = 0; i < out.parts.size(); ++i) {
                if (progress.Cancelled()) return ERROR_CANCELLED;
                if (i) path += L'\\';
                path += out.parts[i].name;
                if (i < out.shared) continue;
                if (i + 1 == out.parts.size() && !out.entry->directory) {
                    if (const auto code = WriteNew(progress, path, out.entry->bytes)) return code;
                } else {
                    if (!CreateDirectoryW(path.c_str(), nullptr)) return GetLastError();
                    if (const auto code = PinComponent(path, parents)) return code;
                }
            }
            const auto percent = ++done * 90 / batch.outputs.size();
            if (percent > reported) {
                progress.Report(static_cast<int>(percent));
                reported = percent;
            }
        }
        return ERROR_SUCCESS;
    }

public:
    // Creates a single new file in a host stage. Only the host can deliver it
    // to the destination, after owner confirmation and conflict handling.
    static FileWriteResult Write(const TaskProgress& progress, const StagingClient& staging,
                                 std::string_view destination, std::string_view name,
                                 std::span<const std::byte> data) {
        const auto leaf = Wide(name);
        if (!Leaf(leaf)) return Invalid();
        return WithStage(progress, staging, destination, 1, [&](const std::wstring& directory, size_t) {
            return WriteNew(progress, directory + leaf, data);
        });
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

    // One stage and one host submission for the entire tree. Use relative
    // components separated by '/' or '\', without leading/trailing separators.
    // Nothing is submitted on a preparation failure. After submission, ordinary
    // host conflict handling applies and cancellation can leave partial output.
    static FileWriteResult WriteBatch(const TaskProgress& progress, const StagingClient& staging,
                                      std::string_view destination, std::span<const FileWriteEntry> entries) {
        Batch batch;
        if (!Plan(progress, entries, batch)) return progress.Cancelled() ? Cancelled() : Invalid();
        auto result = WithStage(progress, staging, destination, batch.roots,
            [&](const std::wstring& directory, size_t bytes) { return WriteTree(progress, batch, directory, bytes); });
        if (result.state == PULSE_TASK_COMPLETED) progress.Report(100);
        return result;
    }

    static FileWriteResult CreateFolder(const TaskProgress& progress, const StagingClient& staging,
                                        std::string_view destination, std::string_view relative_path) {
        const auto entry = FileWriteEntry::Directory(relative_path);
        return WriteBatch(progress, staging, destination, std::span(&entry, 1));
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
