#include "diagnostics_exporter.h"
#include "diagnostics_cleanup_io.h"
#include "diagnostics_report.h"
#include "runtime_log.h"
#include "pulse_version.h"
#include "localization.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::diagnostics {
namespace {

std::wstring JoinPath(std::wstring_view left, std::wstring_view right) {
    std::wstring value(left);
    if (!value.empty() && value.back() != L'\\') value.push_back(L'\\');
    value.append(right);
    return value;
}

void SetError(std::wstring* error, const wchar_t* value) {
    if (error) *error = value;
}

bool IsPlainDirectory(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool IsDirectoryEmpty(const std::wstring& path) {
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(JoinPath(path, L"*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool empty = true;
    do {
        if (wcscmp(data.cFileName, L".") != 0 && wcscmp(data.cFileName, L"..") != 0) {
            empty = false;
            break;
        }
    } while (FindNextFileW(find, &data));
    if (empty && GetLastError() != ERROR_NO_MORE_FILES) empty = false;
    FindClose(find);
    return empty;
}

constexpr uint64_t kMaxFileBytes = 64ull * 1024 * 1024;
constexpr uint64_t kMaxTotalBytes = 256ull * 1024 * 1024;
constexpr size_t kMaxFiles = 256;

struct FileRecord {
    std::wstring name;
    uint64_t bytes = 0;
    DWORD error = ERROR_SUCCESS;
    bool missing = false;
    uint64_t rejected_lines = 0;
};

struct FolderSelection {
    std::wstring_view name;
    size_t empty_skipped = 0;
    size_t copied = 0;
    size_t omitted_file_limit = 0;
    size_t omitted_byte_limit = 0;
    size_t failed = 0;
    size_t rejected_unsafe = 0;
    bool scanned = false;
};

struct ExportState {
    std::vector<FileRecord> records;
    uint64_t bytes = 0;
    size_t copied = 0;
    std::array<FolderSelection, 3> folders{{{L"Runtime"}, {L"Perf"}, {L"Crashes"}}};
    bool ok = true;
};

bool IsMissing(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool IsCrashArtifact(std::wstring_view name, bool include_dumps) {
    if (name.ends_with(L".json") || name.ends_with(L".log")) return true;
    return include_dumps && name.ends_with(L".dmp");
}

bool IsRuntimeArtifact(std::wstring_view name) {
    if (name.ends_with(L".1")) name.remove_suffix(2);
    if (!name.ends_with(L".jsonl")) return false;
    name.remove_suffix(6);
    if (name.ends_with(L".critical")) name.remove_suffix(9);
    static constexpr std::wstring_view prefixes[] = {
        L"app-", L"index-", L"index-service-", L"index-helper-", L"network-agent-",
        L"dialog_auto-", L"dialog_runtime-", L"dialog_admin_auto-", L"dialog_user_auto-", L"content-agent-",
        L"preview-", L"shell-", L"test-", L"unknown-", L"launcher-", L"hotkey_broker-"
    };
    const auto prefix = std::find_if(std::begin(prefixes), std::end(prefixes), [name](auto value) {
        return name.starts_with(value) && name.size() > value.size() &&
            name[value.size()] >= L'0' && name[value.size()] <= L'9';
    });
    if (prefix == std::end(prefixes)) return false;
    name.remove_prefix(prefix->size());
    return !name.empty() && std::all_of(name.begin(), name.end(),
        [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
}

bool IsPerfArtifact(std::wstring_view name) {
    if (name.ends_with(L".1")) name.remove_suffix(2);
    if (name.starts_with(L"frame-") && name.ends_with(L".log")) {
        name.remove_prefix(6);
        name.remove_suffix(4);
    } else if (name.starts_with(L"perf-environment-") && name.ends_with(L".json")) {
        name.remove_prefix(17);
        name.remove_suffix(5);
    } else return false;
    return !name.empty() && std::all_of(name.begin(), name.end(),
        [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
}

// Keep source/destination ancestors open without delete sharing while exporting.
// This both rejects junctions and prevents a checked directory being replaced.
struct DirectoryLocks {
    std::vector<HANDLE> handles;
    ~DirectoryLocks() { for (HANDLE handle : handles) CloseHandle(handle); }

    DWORD Lock(const std::wstring& path) {
        const DWORD length = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
        if (!length) return GetLastError();
        std::wstring absolute(length, L'\0');
        const DWORD written = GetFullPathNameW(path.c_str(), length, absolute.data(), nullptr);
        if (!written || written >= length) return ERROR_INVALID_NAME;
        absolute.resize(written);
        size_t root_end = absolute.starts_with(L"\\\\?\\") ? 6 : 2;
        const size_t server_start = absolute.starts_with(L"\\\\?\\UNC\\") ? 8 :
            absolute.starts_with(L"\\\\") && !absolute.starts_with(L"\\\\?\\") ? 2 : 0;
        if (server_start) {
            const size_t server_end = absolute.find(L'\\', server_start);
            const size_t share_end = server_end == std::wstring::npos ? server_end :
                absolute.find(L'\\', server_end + 1);
            root_end = share_end == std::wstring::npos ? absolute.size() : share_end;
        }
        while (absolute.size() > root_end + 1 && absolute.back() == L'\\') absolute.pop_back();
        std::vector<std::wstring> parents;
        for (std::wstring current = absolute;;) {
            parents.push_back(current);
            const auto slash = current.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash <= root_end) break;
            current.resize(slash);
        }
        for (auto it = parents.rbegin(); it != parents.rend(); ++it) {
            HANDLE handle = CreateFileW(it->c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE) return GetLastError();
            BY_HANDLE_FILE_INFORMATION info{};
            const BOOL queried = GetFileInformationByHandle(handle, &info);
            DWORD error = queried ? ERROR_SUCCESS : GetLastError();
            if (queried && (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)))
                error = ERROR_ACCESS_DENIED;
            if (error) { CloseHandle(handle); return error; }
            handles.push_back(handle);
        }
        return ERROR_SUCCESS;
    }
};

void RecordError(ExportState& state, std::wstring name, DWORD error, bool optional = false) {
    const bool missing = optional && IsMissing(error);
    state.records.push_back({std::move(name), 0, error, missing});
    if (!missing) state.ok = false;
}

enum class CopyResult { Copied, Empty, TooLarge, Failed };

CopyResult CopyArtifact(const std::wstring& source, const std::wstring& destination,
                  std::wstring name, ExportState& state, bool optional = false, bool sanitize = false) {
    FileRecord record{std::move(name)};
    HANDLE input = CreateFileW(source.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (input == INVALID_HANDLE_VALUE) {
        RecordError(state, std::move(record.name), GetLastError(), optional);
        return CopyResult::Failed;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandle(input, &info) || !GetFileSizeEx(input, &size))
        record.error = GetLastError();
    else if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        record.error = ERROR_ACCESS_DENIED;
    else if (size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > kMaxFileBytes ||
             static_cast<uint64_t>(size.QuadPart) > kMaxTotalBytes - state.bytes)
        record.error = ERROR_FILE_TOO_LARGE;
    if (!record.error && size.QuadPart == 0) {
        CloseHandle(input);
        return CopyResult::Empty;
    }
    HANDLE output = INVALID_HANDLE_VALUE;
    if (!record.error) {
        output = CreateFileW(destination.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) record.error = GetLastError();
    }
    std::array<char, 64 * 1024> buffer{};
    std::string runtime_text;
    uint64_t consumed = 0;
    // Snapshot the initial length, so an active writer cannot grow the export forever.
    while (!record.error && consumed < static_cast<uint64_t>(size.QuadPart)) {
        const DWORD wanted = static_cast<DWORD>((std::min)(
            static_cast<uint64_t>(buffer.size()), static_cast<uint64_t>(size.QuadPart) - consumed));
        DWORD read = 0;
        if (!ReadFile(input, buffer.data(), wanted, &read, nullptr)) {
            record.error = GetLastError();
            break;
        }
        if (!read) { record.error = ERROR_HANDLE_EOF; break; }
        consumed += read;
        if (sanitize) { runtime_text.append(reinterpret_cast<const char*>(buffer.data()), read); continue; }
        DWORD written = 0;
        const BOOL wrote = WriteFile(output, buffer.data(), read, &written, nullptr);
        record.bytes += written;
        if (!wrote || written != read) record.error = wrote ? ERROR_WRITE_FAULT : GetLastError();
    }
    if (sanitize && !record.error) {
        const auto safe = SanitizeRuntime(runtime_text, record.rejected_lines);
        DWORD written = 0;
        if (safe.size() > kMaxFileBytes || safe.size() > kMaxTotalBytes - state.bytes) record.error = ERROR_FILE_TOO_LARGE;
        else if (!WriteFile(output, safe.data(), static_cast<DWORD>(safe.size()), &written, nullptr) || written != safe.size())
            record.error = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
        record.bytes = written;
    }
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    CloseHandle(input);
    state.bytes += record.bytes;
    if (record.error) state.ok = false;
    else ++state.copied;
    const auto result = !record.error ? CopyResult::Copied :
        record.error == ERROR_FILE_TOO_LARGE ? CopyResult::TooLarge : CopyResult::Failed;
    state.records.push_back(std::move(record));
    return result;
}

struct Candidate {
    std::wstring name;
    FILETIME modified;
    size_t folder;
    unsigned rank; // current process, newest main log, newest in category, other
};

bool EarlierInExport(const Candidate& a, const Candidate& b) {
    if (a.rank != b.rank) return a.rank < b.rank;
    const LONG order = CompareFileTime(&a.modified, &b.modified);
    if (order) return order > 0;
    if (a.folder != b.folder) return a.folder < b.folder;
    return a.name < b.name;
}

void CollectDirectory(const ExportOptions& options, size_t group, ExportState& state,
                      DirectoryLocks& locks, std::vector<Candidate>& candidates) {
    auto& stats = state.folders[group];
    stats.scanned = true;
    const auto folder = stats.name;
    const bool runtime = group == 0;
    const std::wstring source = JoinPath(JoinPath(options.source_root, L"Diagnostics"), folder);
    const DWORD source_error = locks.Lock(source);
    if (source_error) {
        RecordError(state, std::wstring(folder) + L"/", source_error, true);
        return;
    }
    const std::wstring destination = JoinPath(options.destination, folder);
    if (!CreateDirectoryW(destination.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        RecordError(state, std::wstring(folder) + L"/", GetLastError());
        return;
    }
    const DWORD destination_error = locks.Lock(destination);
    if (destination_error) {
        RecordError(state, std::wstring(folder) + L"/", destination_error);
        return;
    }
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(JoinPath(source, L"*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) RecordError(state, std::wstring(folder) + L"/", error);
        return;
    }
    std::vector<Candidate> recent;
    Candidate newest_main{};
    const std::wstring pid_suffix = L"-" + std::to_wstring(GetCurrentProcessId());
    size_t eligible = 0;
    bool reported_large = false, reported_unsafe = false;
    do {
        const std::wstring_view name(data.cFileName);
        if (!(folder == L"Perf" ? IsPerfArtifact(name) :
              runtime ? IsRuntimeArtifact(name) : IsCrashArtifact(name, options.include_dumps)))
            continue;
        // Check the kind first: do not mistake a zero-size link for an empty log.
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (!reported_unsafe) RecordError(state, std::wstring(folder) + L"/" + std::wstring(name), ERROR_ACCESS_DENIED);
            reported_unsafe = true;
            ++stats.rejected_unsafe;
            continue;
        }
        const uint64_t length = (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        if (length == 0) { ++stats.empty_skipped; continue; }
        if (length > kMaxFileBytes) {
            if (!reported_large) RecordError(state, std::wstring(folder) + L"/" + std::wstring(name), ERROR_FILE_TOO_LARGE);
            reported_large = true;
            ++stats.omitted_byte_limit;
            continue;
        }
        auto stem = name;
        if (stem.ends_with(L".1")) stem.remove_suffix(2);
        if (runtime) {
            stem.remove_suffix(6); // .jsonl (validated by IsRuntimeArtifact)
            if (stem.ends_with(L".critical")) stem.remove_suffix(9);
        } else if (group == 1) {
            stem.remove_suffix(stem.ends_with(L".log") ? 4 : 5); // .log or .json
        }
        Candidate item{std::wstring(name), data.ftLastWriteTime, group,
                       group < 2 && stem.ends_with(pid_suffix) ? 0u : 3u};
        if (runtime && name.ends_with(L".jsonl") && !name.ends_with(L".critical.jsonl") &&
            (stem.starts_with(L"app-") || stem.starts_with(L"index-service-")) &&
            (newest_main.name.empty() || CompareFileTime(&item.modified, &newest_main.modified) > 0 ||
             (CompareFileTime(&item.modified, &newest_main.modified) == 0 && item.name < newest_main.name))) {
            newest_main = item;
        }
        ++eligible;
        const auto position = std::lower_bound(recent.begin(), recent.end(), item, EarlierInExport);
        if (recent.size() < kMaxFiles || position != recent.end()) {
            recent.insert(position, std::move(item));
            if (recent.size() > kMaxFiles) recent.pop_back();
        }
    } while (FindNextFileW(find, &data));
    const DWORD enumeration_error = GetLastError();
    FindClose(find);
    if (enumeration_error != ERROR_NO_MORE_FILES)
        RecordError(state, std::wstring(folder) + L"/", enumeration_error);
    if (!newest_main.name.empty()) {
        auto slot = std::find_if(recent.begin(), recent.end(), [&](const Candidate& c) { return c.name == newest_main.name; });
        if (slot != recent.end()) slot->rank = (std::min)(slot->rank, 1u);
        else { newest_main.rank = 1; recent.push_back(std::move(newest_main)); }
    }
    if (!recent.empty()) {
        // The current process may be older than another helper's recent failure.
        auto newest = std::max_element(recent.begin(), recent.end(), [](const Candidate& a, const Candidate& b) {
            const LONG order = CompareFileTime(&a.modified, &b.modified);
            return order ? order < 0 : a.name > b.name;
        });
        newest->rank = (std::min)(newest->rank, 2u);
    }
    stats.omitted_file_limit += eligible - recent.size();
    for (auto& c : recent) candidates.push_back(std::move(c));
}

void CopySelected(const ExportOptions& options, ExportState& state, DirectoryLocks& locks) {
    std::vector<Candidate> candidates;
    CollectDirectory(options, 0, state, locks, candidates);
    CollectDirectory(options, 1, state, locks, candidates);
    if (!options.support_report || options.include_dumps) CollectDirectory(options, 2, state, locks, candidates);
    std::sort(candidates.begin(), candidates.end(), EarlierInExport);
    for (const auto& c : candidates) {
        auto& s = state.folders[c.folder];
        if (state.copied >= kMaxFiles) { ++s.omitted_file_limit; continue; }
        const auto relative = JoinPath(s.name, c.name);
        const auto result = CopyArtifact(JoinPath(JoinPath(options.source_root, L"Diagnostics"), relative),
            JoinPath(options.destination, relative), std::wstring(s.name) + L"/" + c.name,
            state, false, c.folder == 0 && options.support_report);
        switch (result) {
        case CopyResult::Copied: ++s.copied; break;
        case CopyResult::Empty: ++s.empty_skipped; break; // rotated or truncated since enumeration
        case CopyResult::TooLarge: ++s.omitted_byte_limit; break;
        case CopyResult::Failed: ++s.failed; break;
        }
    }
    for (const auto& s : state.folders) {
        if (s.omitted_file_limit) state.ok = false;
    }
}

std::string JsonString(std::wstring_view value) {
    std::string text = "\"";
    for (wchar_t ch : value) {
        if (ch >= 32 && ch < 127 && ch != L'"' && ch != L'\\')
            text.push_back(static_cast<char>(ch));
        else {
            char escaped[7]{};
            snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(ch));
            text += escaped;
        }
    }
    text += '"';
    return text;
}

bool WriteManifest(const ExportOptions& options, const ExportState& state) {
    const std::wstring path = JoinPath(options.destination, L"diagnostics-manifest.json");
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    SYSTEMTIME now{};
    GetSystemTime(&now);
    char timestamp[32]{};
    snprintf(timestamp, sizeof(timestamp), "%04u-%02u-%02uT%02u:%02u:%02uZ",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    std::string text = "{\n  \"schema\":2,\n  \"version\":" + JsonString(PULSE_VERSION_STRING) +
        ",\n  \"build_id\":" + JsonString(PULSE_BUILD_ID) + ",\n  \"utc\":\"" + timestamp +
        "\",\n  \"includes_dumps\":" + (options.include_dumps ? "true" : "false") +
        ",\n  \"complete\":" + (state.ok ? "true" : "false") +
        ",\n  \"copied_files\":" + std::to_string(state.copied) +
        ",\n  \"copied_bytes\":" + std::to_string(state.bytes) +
        ",\n  \"max_files\":" + std::to_string(kMaxFiles) +
        ",\n  \"max_file_bytes\":" + std::to_string(kMaxFileBytes) +
        ",\n  \"max_total_bytes\":" + std::to_string(kMaxTotalBytes) + ",\n  \"selection\":{";
    bool first_folder = true;
    for (const auto& s : state.folders) {
        if (!s.scanned) continue;
        if (!first_folder) text += ',';
        first_folder = false;
        text += "\n    " + JsonString(s.name) + ":{\"empty_skipped\":" + std::to_string(s.empty_skipped) +
            ",\"copied\":" + std::to_string(s.copied) +
            ",\"omitted_nonempty\":" + std::to_string(s.omitted_file_limit + s.omitted_byte_limit + s.failed) +
            ",\"omitted_file_limit\":" + std::to_string(s.omitted_file_limit) +
            ",\"omitted_byte_limit\":" + std::to_string(s.omitted_byte_limit) +
            ",\"failed\":" + std::to_string(s.failed) +
            ",\"rejected_unsafe\":" + std::to_string(s.rejected_unsafe) + "}";
    }
    text += "\n  },\n  \"files\":[";
    bool first = true;
    for (const auto& record : state.records) {
        if (!first) text += ',';
        first = false;
        text += "\n    {\"name\":" + JsonString(record.name) +
            ",\"bytes\":" + std::to_string(record.bytes) +
            ",\"error_code\":" + std::to_string(record.error) +
            ",\"rejected_lines\":" + std::to_string(record.rejected_lines) +
            ",\"status\":\"" + (record.missing ? "missing" : record.error ? "error" : "copied") + "\"}";
    }
    text += "\n  ]\n}\n";
    DWORD written = 0;
    const BOOL ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
    return ok != FALSE && written == text.size();
}

} // namespace

bool Export(const ExportOptions& options, std::wstring* error) {
    if (error) error->clear();
    const bool flushed = options.support_report && runtime::Flush(2000);
    const auto logger_health = runtime::GetHealth();
    DirectoryLocks locks;
    DWORD lock_error = locks.Lock(options.source_root);
    unsigned lock_stage = 1;
    if (!lock_error) { lock_stage = 2; lock_error = locks.Lock(options.destination); }
    if (lock_error) {
        runtime::Event("diagnostics_export_lock_failed", {{"stage", lock_stage}, {"error", lock_error}}, runtime::Level::Error);
        SetError(error, l10n::Pick(L"诊断源目录或目标目录不可用，或包含重解析点。",
            L"The diagnostics source or destination folder is unavailable or contains a reparse point."));
        if (error) *error += L" (" + std::to_wstring(lock_error) + L")";
        return false;
    }
    if (options.require_empty_destination && !IsDirectoryEmpty(options.destination)) {
        runtime::Event("diagnostics_export_nonempty", {{"error", ERROR_DIR_NOT_EMPTY}}, runtime::Level::Error);
        SetError(error, l10n::Pick(L"诊断导出目标必须为空目录。", L"The diagnostics export destination must be an empty folder."));
        return false;
    }
    ExportState state;
    static constexpr std::array<std::wstring_view, 5> logs = {
        L"pulse_crash.log", L"pulse_shell_host.log", L"material.log", L"index-service.log", L"pulse_graphics.log"
    };
    if (!options.support_report) for (const auto name : logs) {
        CopyArtifact(JoinPath(options.source_root, name), JoinPath(options.destination, name),
            std::wstring(name), state, true);
    }
    CopySelected(options, state, locks);
    if (!WriteManifest(options, state)) {
        SetError(error, l10n::Pick(L"无法写入诊断清单。", L"Could not write the diagnostics manifest."));
        return false;
    }
    if (options.support_report && !WriteSupportReport(options, state.ok, flushed, logger_health, error)) return false;
    if (!state.ok) {
        SetError(error, l10n::Pick(L"部分诊断文件未能导出；详情见目标目录中的 diagnostics-manifest.json。",
            L"Some diagnostics files could not be exported; see diagnostics-manifest.json in the destination."));
    }
    return state.ok;
}
bool ClearCrashReports(const std::wstring& source_root, std::wstring* error) {
    return ClearCrashReportsWithIo(source_root, error, CleanupIo{});
}
bool ClearCrashReportsWithIo(const std::wstring& source_root, std::wstring* error, const CleanupIo& io) {
    if (error) error->clear();
    const auto fail = [error](DWORD code) {
        SetError(error, l10n::Pick(L"部分诊断文件无法删除。", L"Some diagnostics files could not be deleted."));
        if (error) *error += L" (" + std::to_wstring(code) + L")";
        return false;
    };
    const std::wstring source = JoinPath(source_root, L"Diagnostics\\Crashes");
    const DWORD attributes = io.attributes(source.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        return IsMissing(code) ? true : fail(code);
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return fail(ERROR_ACCESS_DENIED);
    DirectoryLocks locks;
    const DWORD lock_error = locks.Lock(source);
    if (lock_error != ERROR_SUCCESS) return IsMissing(lock_error) ? true : fail(lock_error);
    WIN32_FIND_DATAW data{};
    HANDLE find = io.first(JoinPath(source, L"*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_NO_MORE_FILES ? true : fail(code);
    }
    DWORD failure = ERROR_SUCCESS;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring_view name(data.cFileName);
        if (!IsCrashArtifact(name, true)) continue;
        if (!DeleteFileW(JoinPath(source, name).c_str())) {
            const DWORD code = GetLastError();
            if (!IsMissing(code) && failure == ERROR_SUCCESS) failure = code;
        }
    } while (io.next(find, &data));
    const DWORD enumeration_error = GetLastError();
    FindClose(find);
    if (enumeration_error != ERROR_NO_MORE_FILES) failure = enumeration_error;
    return failure == ERROR_SUCCESS ? true : fail(failure);
}

} // namespace pulse::diagnostics
