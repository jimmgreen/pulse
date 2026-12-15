#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace pulse::preview {

// Saving a new Office/PDF file over the old one can preserve size and mtime.
// Identify the opened file as well as its revision without keeping a handle
// between requests. Callers must not reuse an entry when the stamp is invalid.
struct PreviewFileStamp {
    uint64_t size = 0;
    uint64_t write_time = 0;
    uint64_t file_index = 0;
    DWORD volume = 0;
    bool valid = false;
    bool operator==(const PreviewFileStamp&) const = default;
};

inline PreviewFileStamp ReadPreviewFileStamp(HANDLE file) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return {};
    PreviewFileStamp stamp;
    stamp.size = (uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    stamp.write_time = (uint64_t{info.ftLastWriteTime.dwHighDateTime} << 32) | info.ftLastWriteTime.dwLowDateTime;
    stamp.file_index = (uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow;
    stamp.volume = info.dwVolumeSerialNumber;
    stamp.valid = true;
    return stamp;
}

inline PreviewFileStamp ReadPreviewFileStamp(const std::wstring& path) noexcept {
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    const auto stamp = ReadPreviewFileStamp(file);
    CloseHandle(file);
    return stamp;
}

} // namespace pulse::preview
