#pragma once
#include "operation_receipt_types.h"
#include <atomic>
#include <vector>

namespace pulse::ops::receipt {
inline std::wstring ApiPath(const std::wstring& path) {
    if (path.size() < 240 || path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\")) return path;
    if (path.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return path.size() >= 3 && path[1] == L':' ? L"\\\\?\\" + path : path;
}

class File {
public:
    File(const std::wstring& path, DWORD access, DWORD share) :
        handle_(CreateFileW(ApiPath(path).c_str(), access | FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {}
    ~File() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    HANDLE Get() const { return handle_; }
    explicit operator bool() const { return handle_ != INVALID_HANDLE_VALUE; }
    Version Read() const { return FromHandle(handle_); }
    static Version FromHandle(HANDLE handle) {
        BY_HANDLE_FILE_INFORMATION id{};
        FILE_BASIC_INFO times{};
        if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &id) ||
            !GetFileInformationByHandleEx(handle, FileBasicInfo, &times, sizeof(times))) return {};
        return {id.dwVolumeSerialNumber, id.nFileIndexHigh, id.nFileIndexLow, id.dwFileAttributes,
            (static_cast<uint64_t>(id.nFileSizeHigh) << 32) | id.nFileSizeLow,
            times.CreationTime.QuadPart, times.LastWriteTime.QuadPart, times.ChangeTime.QuadPart};
    }
private:
    HANDLE handle_;
};

inline Version Read(const std::wstring& path) {
    return File(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE).Read();
}

inline Snapshot Capture(const std::vector<std::wstring>& paths, const std::atomic<bool>* cancel = nullptr) {
    auto result = std::make_shared<Sources>();
    result->reserve(paths.size());
    for (const auto& path : paths) {
        if (cancel && cancel->load()) break;
        result->emplace(path, Read(path));
    }
    return result;
}

inline const Version* Find(const Snapshot& sources, const std::wstring& path) {
    if (!sources) return nullptr;
    const auto found = sources->find(path);
    return found == sources->end() ? nullptr : &found->second;
}

// Deny new writers and renames between validation and disposition. Always operate
// on this handle, including the read-only fallback on older Windows versions.
inline DWORD RemoveFile(const std::wstring& path, const Version& expected, bool permanent) {
    const bool read_only = (expected.attributes & FILE_ATTRIBUTE_READONLY) != 0;
    File file(path, DELETE | (read_only ? FILE_WRITE_ATTRIBUTES : 0), FILE_SHARE_READ);
    if (!file) return GetLastError();
    const auto actual = file.Read();
    if (expected.Directory() || !expected.Same(actual)) return ERROR_FILE_INVALID;
    if (permanent) {
        struct { DWORD flags; } disposition{1u | 2u | 16u}; // DELETE | POSIX_SEMANTICS | IGNORE_READONLY_ATTRIBUTE
        if (SetFileInformationByHandle(file.Get(), static_cast<FILE_INFO_BY_HANDLE_CLASS>(21),
            &disposition, sizeof(disposition))) return ERROR_SUCCESS;
        const DWORD error = GetLastError();
        if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_FUNCTION)
            return error;
    }
    FILE_BASIC_INFO basic{};
    if (actual.attributes & FILE_ATTRIBUTE_READONLY) {
        basic.FileAttributes = actual.attributes & ~FILE_ATTRIBUTE_READONLY;
        if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileInformationByHandle(file.Get(), FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (SetFileInformationByHandle(file.Get(), FileDispositionInfo, &disposition, sizeof(disposition))) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    if (actual.attributes & FILE_ATTRIBUTE_READONLY) {
        basic.FileAttributes = actual.attributes;
        SetFileInformationByHandle(file.Get(), FileBasicInfo, &basic, sizeof(basic));
    }
    return error;
}

inline DWORD FinishMove(const Move& move) {
    // Attribute-only opens do not participate in every share-access check.
    File destination(move.destination, GENERIC_READ, FILE_SHARE_READ);
    if (!destination || !move.copy.Same(destination.Read()) || move.original.bytes != move.copy.bytes ||
        move.copy.Directory() || (move.copy.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_FILE_INVALID;
    return RemoveFile(move.source, move.original, false);
}
} // namespace pulse::ops::receipt
