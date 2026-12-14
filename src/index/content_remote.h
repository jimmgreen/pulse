#pragma once
#include "mounted_scope.h"
#include "../fs/cloud_state.h"

namespace pulse::index::content_remote {
inline bool Unc(std::wstring_view path) { return path.starts_with(L"\\\\"); }
inline std::wstring LiveStamp(const BY_HANDLE_FILE_INFORMATION& info) {
    const auto size = (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    const auto written = (uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    return L"live:" + std::to_wstring(size) + L":" + std::to_wstring(written);
}
inline bool WeakStamp(std::wstring_view value) { return value.starts_with(L"live:"); }

inline std::wstring Native(const std::wstring& path) {
    if (path.starts_with(L"\\\\?\\")) return path;
    return Unc(path) ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
}

inline bool ValidShare(std::wstring_view path) {
    if (mounted::ExplicitUnc(path)) return true;
    if (!Unc(path) || network_share::CanonicalUnc(path) != path) return false;
    const auto name = path.substr(path.find(L'\\', 2) + 1);
    const auto share = name.substr(0, name.find(L'\\'));
    return !(share.size() == 4 && network_share::StartsWith(share, L"IPC$")) &&
        !(share.size() == 5 && network_share::StartsWith(share, L"PIPE$"));
}

// Convert a drive mapping once, before persisting the choice. An ambiguous
// device path must never turn into an empty (= unconstrained) query.
inline bool Normalize(std::wstring& path) {
    if (path.empty()) return true;
    if (auto mount = mounted::Resolve(path); !mount.empty()) {
        path = std::move(mount);
        return true;
    }
    if (auto unc = network_share::ResolveSharePath(path); !unc.empty()) {
        if (!ValidShare(unc)) return false;
        path = std::move(unc);
        return true;
    }
    return !Unc(path) && !path.starts_with(L"//");
}

// GetFileAttributesW can reject a bare share. Check the opened directory
// itself, including the user's list permission. Worker threads only.
inline bool Directory(const std::wstring& path) {
    const HANDLE handle = CreateFileW(Native(path).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(handle, &info);
    const DWORD error = ok ? ERROR_ACCESS_DENIED : GetLastError();
    CloseHandle(handle);
    if (ok && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | fs::kCloudPlaceholderAttrs))) return true;
    SetLastError(error);
    return false;
}

inline bool Accessible(const std::wstring& root) {
    const bool drive = !Unc(root);
    if (drive ? mounted::DeviceKey(root).empty() : !ValidShare(root)) {
        SetLastError(ERROR_BAD_NET_NAME);
        return false;
    }
    // Do not require list access above the selected directory. Users can
    // have traverse permission to a subfolder without access to its siblings.
    const auto share = drive ? 2 : root.find(L'\\', root.find(L'\\', 2) + 1);
    if (share != root.npos) {
        for (auto end = root.find(L'\\', share + 1); end != root.npos; end = root.find(L'\\', end + 1)) {
            const DWORD attr = GetFileAttributesW(Native(root.substr(0, end)).c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) return false;
            if (attr & (FILE_ATTRIBUTE_REPARSE_POINT | fs::kCloudPlaceholderAttrs)) {
                SetLastError(ERROR_ACCESS_DENIED);
                return false;
            }
        }
    }
    return Directory(root);
}
} // namespace pulse::index::content_remote
