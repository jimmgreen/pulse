#pragma once
#include <string>
#include "../fs/cloud_pin.h"
#include "../fs/cloud_state.h"

namespace pulse::picker_user_storage {

inline bool LocalOpenDrive(UINT drive) noexcept {
    return drive == DRIVE_FIXED || drive == DRIVE_REMOVABLE;
}

// Only for file Open. Cloud Files may hide the reparse tag and leave just
// OFFLINE/RECALL. These bits describe availability, not access rights.
inline DWORD OpenAttributes(DWORD flags, DWORD tag) noexcept {
    if (flags == INVALID_FILE_ATTRIBUTES) return flags;
    if ((flags & FILE_ATTRIBUTE_REPARSE_POINT) && !fs::IsCloudReparseTag(tag)) return flags;
    return flags & ~(FILE_ATTRIBUTE_REPARSE_POINT | fs::kCloudPlaceholderAttrs);
}

inline DWORD CheckOpenHandle(HANDLE handle, DWORD& flags) {
    if (flags & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info))) return GetLastError();
        flags = OpenAttributes(info.FileAttributes, info.ReparseTag);
    } else {
        flags = OpenAttributes(flags, 0);
    }
    return ERROR_SUCCESS;
}

// Inspect the point itself, never a link target. Leave non-cloud tags in
// place for the same strict ancestor check as other picker policies.
inline DWORD ReadOpenAttributes(const std::wstring& native, DWORD& flags) {
    flags = GetFileAttributesW(native.c_str());
    if (flags == INVALID_FILE_ATTRIBUTES) return GetLastError();
    if (!(flags & FILE_ATTRIBUTE_REPARSE_POINT)) {
        flags = OpenAttributes(flags, 0);
        return ERROR_SUCCESS;
    }
    const HANDLE handle = CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    const DWORD error = CheckOpenHandle(handle, flags);
    CloseHandle(handle);
    return error;
}

} // namespace pulse::picker_user_storage
