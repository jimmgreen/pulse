#pragma once
#include "../common/localization.h"
#include <windows.h>
#include <sherrors.h>
#include <winerror.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::ops {

enum class OpsErrorKind : uint8_t {
    Success,
    Cancelled,
    AccessDenied,
    SharingViolation,
    NotFound,
    AlreadyExists,
    InvalidName,
    InvalidParameter,
    PathTooLong,
    WriteProtected,
    LocationUnavailable,
    DeviceFailure,
    DiskFull,
    NotSupported,
    CloudSync,
    IdentityChanged,
    Unknown,
};

enum class OpFailureContext : uint8_t {
    Rename,
    Create,
    Transfer,
};

struct NormalizedError {
    HRESULT hr = S_OK;
    DWORD win32 = ERROR_SUCCESS;
    OpsErrorKind kind = OpsErrorKind::Success;
};

// Map a raw Win32 error code into a domain category without inventing synthetic codes.
inline NormalizedError NormalizeWin32(DWORD code) noexcept {
    NormalizedError out{
        code == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(code),
        code,
        OpsErrorKind::Unknown,
    };
    switch (code) {
    case ERROR_SUCCESS:
        out.kind = OpsErrorKind::Success;
        return out;
    case ERROR_CANCELLED:
    case ERROR_OPERATION_ABORTED:
    case ERROR_REQUEST_ABORTED:
        out.kind = OpsErrorKind::Cancelled;
        return out;
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
    case ERROR_ELEVATION_REQUIRED:
    case ERROR_LOGON_FAILURE:
        out.kind = OpsErrorKind::AccessDenied;
        return out;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_CURRENT_DIRECTORY:
        out.kind = OpsErrorKind::SharingViolation;
        return out;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        out.kind = OpsErrorKind::NotFound;
        return out;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        out.kind = OpsErrorKind::AlreadyExists;
        return out;
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_DIRECTORY:
        out.kind = OpsErrorKind::InvalidName;
        return out;
    case ERROR_INVALID_PARAMETER:
        out.kind = OpsErrorKind::InvalidParameter;
        return out;
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_LABEL_TOO_LONG:
        out.kind = OpsErrorKind::PathTooLong;
        return out;
    case ERROR_WRITE_PROTECT:
        out.kind = OpsErrorKind::WriteProtected;
        return out;
    case ERROR_NOT_READY:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_DEVICE_REMOVED:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_NO_MEDIA_IN_DRIVE:
    case ERROR_MEDIA_CHANGED:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_NETNAME_DELETED:
    case ERROR_UNEXP_NET_ERR:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_SEM_TIMEOUT:
    case ERROR_SHARING_PAUSED:
        out.kind = OpsErrorKind::LocationUnavailable;
        return out;
    case ERROR_GEN_FAILURE:
    case ERROR_IO_DEVICE:
    case ERROR_CRC:
    case ERROR_READ_FAULT:
    case ERROR_WRITE_FAULT:
        out.kind = OpsErrorKind::DeviceFailure;
        return out;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED:
    case ERROR_NOT_ENOUGH_QUOTA:
        out.kind = OpsErrorKind::DiskFull;
        return out;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
    case ERROR_CALL_NOT_IMPLEMENTED:
        out.kind = OpsErrorKind::NotSupported;
        return out;
    case ERROR_FILE_INVALID:
        out.kind = OpsErrorKind::IdentityChanged;
        return out;
    case ERROR_CANT_ACCESS_FILE:
#ifdef ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING
    case ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING:
#endif
#ifdef ERROR_CLOUD_FILE_IN_USE
    case ERROR_CLOUD_FILE_IN_USE:
#endif
#ifdef ERROR_CLOUD_FILE_UNSUCCESSFUL
    case ERROR_CLOUD_FILE_UNSUCCESSFUL:
#endif
        out.kind = OpsErrorKind::CloudSync;
        return out;
    default:
        // Windows Cloud Files API error range (winerror.h 362..399).
        if (code >= 362 && code <= 399) out.kind = OpsErrorKind::CloudSync;
        return out;
    }
}

// Facility-aware HRESULT normalization. Never strips FACILITY_SHELL/STORAGE/COM
// high bits into an unrelated Win32 error or coerces E_FAIL into ERROR_GEN_FAILURE.
inline NormalizedError NormalizeHResult(HRESULT hr) noexcept {
    if (SUCCEEDED(hr)) return {S_OK, ERROR_SUCCESS, OpsErrorKind::Success};

    const int facility = HRESULT_FACILITY(hr);
    const DWORD code = static_cast<DWORD>(HRESULT_CODE(hr));
    if (facility == FACILITY_WIN32) {
        if (code == ERROR_SUCCESS) return {hr, ERROR_SUCCESS, OpsErrorKind::Unknown};
        NormalizedError out = NormalizeWin32(code);
        out.hr = hr;
        return out;
    }

    if (facility == FACILITY_SHELL) {
        switch (static_cast<uint32_t>(hr)) {
        case static_cast<uint32_t>(COPYENGINE_E_USER_CANCELLED):
            return {hr, ERROR_CANCELLED, OpsErrorKind::Cancelled};
        case static_cast<uint32_t>(COPYENGINE_E_REQUIRES_ELEVATION):
        case 0x80270021u:  // COPYENGINE_E_ACCESS_DENIED_SRC
        case 0x80270022u:  // COPYENGINE_E_ACCESS_DENIED_DEST
            return {hr, ERROR_ACCESS_DENIED, OpsErrorKind::AccessDenied};
        case 0x80270027u:  // COPYENGINE_E_SHARING_VIOLATION_SRC
        case 0x80270028u:  // COPYENGINE_E_SHARING_VIOLATION_DEST
            return {hr, ERROR_SHARING_VIOLATION, OpsErrorKind::SharingViolation};
        case 0x80270023u:  // COPYENGINE_E_CANT_REACH_SOURCE
        case 0x80270025u:  // COPYENGINE_E_NET_DISCONNECT_SRC
        case 0x80270026u:  // COPYENGINE_E_NET_DISCONNECT_DEST
            return {hr, ERROR_BAD_NETPATH, OpsErrorKind::LocationUnavailable};
        case 0x8027000Eu:  // COPYENGINE_E_REMOVABLE_FULL
        case 0x80270032u:  // COPYENGINE_E_DISK_FULL
        case 0x80270033u:  // COPYENGINE_E_DISK_FULL_CLEAN
            return {hr, ERROR_DISK_FULL, OpsErrorKind::DiskFull};
        case 0x80270039u:  // COPYENGINE_E_PATH_TOO_DEEP_SRC
        case 0x8027003Au:  // COPYENGINE_E_PATH_TOO_DEEP_DEST
        case 0x8027003Bu:  // COPYENGINE_E_NEWFILE_NAME_TOO_LONG
        case 0x8027003Cu:  // COPYENGINE_E_NEWFOLDER_NAME_TOO_LONG
            return {hr, ERROR_FILENAME_EXCED_RANGE, OpsErrorKind::PathTooLong};
        default:
            return {hr, ERROR_SUCCESS, OpsErrorKind::Unknown};
        }
    }

    if (facility == FACILITY_STORAGE) {
        switch (static_cast<uint32_t>(hr)) {
        case static_cast<uint32_t>(STG_E_FILENOTFOUND):
            return {hr, ERROR_FILE_NOT_FOUND, OpsErrorKind::NotFound};
        case static_cast<uint32_t>(STG_E_PATHNOTFOUND):
            return {hr, ERROR_PATH_NOT_FOUND, OpsErrorKind::NotFound};
        case static_cast<uint32_t>(STG_E_ACCESSDENIED):
            return {hr, ERROR_ACCESS_DENIED, OpsErrorKind::AccessDenied};
        case static_cast<uint32_t>(STG_E_SHAREVIOLATION):
            return {hr, ERROR_SHARING_VIOLATION, OpsErrorKind::SharingViolation};
        case static_cast<uint32_t>(STG_E_LOCKVIOLATION):
            return {hr, ERROR_LOCK_VIOLATION, OpsErrorKind::SharingViolation};
        case static_cast<uint32_t>(STG_E_FILEALREADYEXISTS):
            return {hr, ERROR_FILE_EXISTS, OpsErrorKind::AlreadyExists};
        case static_cast<uint32_t>(STG_E_MEDIUMFULL):
            return {hr, ERROR_DISK_FULL, OpsErrorKind::DiskFull};
        case static_cast<uint32_t>(STG_E_INVALIDNAME):
            return {hr, ERROR_INVALID_NAME, OpsErrorKind::InvalidName};
        case static_cast<uint32_t>(STG_E_INVALIDPARAMETER):
            return {hr, ERROR_INVALID_PARAMETER, OpsErrorKind::InvalidParameter};
        case static_cast<uint32_t>(STG_E_WRITEFAULT):
            return {hr, ERROR_WRITE_FAULT, OpsErrorKind::DeviceFailure};
        case static_cast<uint32_t>(STG_E_READFAULT):
            return {hr, ERROR_READ_FAULT, OpsErrorKind::DeviceFailure};
        default:
            return {hr, ERROR_SUCCESS, OpsErrorKind::Unknown};
        }
    }

    if (hr == E_ABORT) return {hr, ERROR_CANCELLED, OpsErrorKind::Cancelled};
    if (hr == E_NOTIMPL) return {hr, ERROR_NOT_SUPPORTED, OpsErrorKind::NotSupported};
    // Any other COM/facility code (e.g. E_FAIL, E_UNEXPECTED) has win32 = 0.
    return {hr, ERROR_SUCCESS, OpsErrorKind::Unknown};
}

// Lookup FormatMessageW text with lock-free thread-local caching keyed by
// (effective_language, code); never returns "The operation completed successfully"
// for code == 0.
inline std::wstring_view Win32MessageView(DWORD code) {
    if (code == ERROR_SUCCESS) return l10n::Get(l10n::StringId::FileOperationFailed);

    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint8_t>(l10n::effective_language())) << 32) | code;
    struct Slot {
        uint64_t key = 0;
        std::wstring text;
    };
    thread_local std::array<Slot, 32> cache{};
    Slot& slot = cache[static_cast<size_t>((code * 2654435761u) & 31u)];
    if (slot.key == key && !slot.text.empty()) return slot.text;

    wchar_t* raw = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<wchar_t*>(&raw), 0, nullptr);
    std::wstring text = raw ? raw : l10n::Get(l10n::StringId::FileOperationFailed);
    if (raw) LocalFree(raw);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) text.pop_back();
    if (text.empty()) text = l10n::Get(l10n::StringId::FileOperationFailed);

    slot.key = key;
    slot.text = std::move(text);
    return slot.text;
}

inline std::wstring Win32MessageCached(DWORD code) {
    return std::wstring(Win32MessageView(code));
}

inline std::wstring FormatOpFailureText(OpFailureContext ctx, const NormalizedError& err) {
    using l10n::Get;
    using l10n::StringId;
    switch (err.kind) {
    case OpsErrorKind::Cancelled:
        return Get(StringId::Canceled);
    case OpsErrorKind::AccessDenied:
        return Get(ctx == OpFailureContext::Create
            ? StringId::YouDonTHavePermissionToCreateItemsHere
            : StringId::YouMayNeedAdministratorPermissionOrAnotherProgramMayBeUsingT);
    case OpsErrorKind::SharingViolation:
        return Get(StringId::TheItemIsInUseByAnotherProgramCloseItAndTryAgain);
    case OpsErrorKind::NotFound:
        return Get(ctx == OpFailureContext::Create
            ? StringId::ThisFolderNoLongerExistsItMayHaveBeenMovedOrDeletedRefreshAn
            : StringId::TheItemCanTBeFoundItMayHaveBeenMovedRenamedOrDeletedRefreshA);
    case OpsErrorKind::AlreadyExists:
        return Get(ctx == OpFailureContext::Create
            ? StringId::AnItemWithThisNameAlreadyExists
            : StringId::TheTargetNameAlreadyExists);
    case OpsErrorKind::InvalidName:
        return Get(StringId::ThisLocationDoesnTAcceptThatNameChooseADifferentName);
    case OpsErrorKind::InvalidParameter:
        if (ctx != OpFailureContext::Transfer)
            return Get(StringId::ThisLocationDoesnTAcceptThatNameChooseADifferentName);
        return Win32MessageCached(ERROR_INVALID_PARAMETER);
    case OpsErrorKind::PathTooLong:
        return Get(StringId::TheNameIsTooLongOrTheFullPathExceedsTheSystemLimitUseAShorte);
    case OpsErrorKind::WriteProtected:
        return Get(StringId::TheDiskIsWriteProtected);
    case OpsErrorKind::LocationUnavailable:
        return Get(StringId::ThisLocationIsnTAvailableTheDeviceMayBeDisconnectedOrTheNetw);
    case OpsErrorKind::DeviceFailure:
        return Get(StringId::DeviceOrDriverRefusedOperation);
    case OpsErrorKind::DiskFull:
        return Get(StringId::ThereIsnTEnoughDiskSpace);
    case OpsErrorKind::NotSupported:
        return Get(ctx == OpFailureContext::Create
            ? StringId::ThisLocationDoesnTSupportCreatingItems
            : StringId::ThisLocationDoesnTSupportRenaming);
    case OpsErrorKind::CloudSync:
        return Get(StringId::ThisCloudFileCanTBeChangedRightNowMakeSureTheSyncAppIsRunnin);
    case OpsErrorKind::IdentityChanged:
        return Get(StringId::RenameItemChangedExternally);
    case OpsErrorKind::Success:
    case OpsErrorKind::Unknown:
    default:
        if (err.win32 != ERROR_SUCCESS) return Win32MessageCached(err.win32);
        return Get(ctx == OpFailureContext::Rename ? StringId::RenameFailedGeneric : StringId::FileOperationFailed);
    }
}

inline std::wstring FormatOpFailureText(OpFailureContext ctx, HRESULT hr) {
    return FormatOpFailureText(ctx, NormalizeHResult(hr));
}

inline std::wstring FormatWin32OpFailureText(OpFailureContext ctx, DWORD code) {
    return FormatOpFailureText(ctx, NormalizeWin32(code));
}

} // namespace pulse::ops
