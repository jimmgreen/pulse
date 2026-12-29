#include "hdd_copy_buffer_policy.h"
#include "interactive_name_reservation.h"
#include "interactive_target_walk.h"
#include "interactive_scope.h"
#include "interactive_sibling_listing.h"
#include "interactive_tree_watch.h"
#include "../common/rename_identity.h"
#include "../common/recycle_restore.h"
#include "shell_command_template.h"
// ops_manager.cpp — See ops_manager.h for the contract.
#include "ops_manager.h"
#include "ops_error.h"
#include "operation_receipt.h"
#include "path_prefix_set.h"
#include "archive_open_fallback.h"
#include "controlled_transfer_probe.h"
#include "failed_retry_template.h"
#ifndef PULSE_ELEVATED_HOST
#include "elevated_transfer_client.h"
#endif
#include "../common/runtime_log.h"
#include "../common/preview_diagnostics.h"
#include "operation_presentation.h"
#include "transfer_rate_estimator.h"
#include "transfer_eta_estimator.h"
#include "recursive_eta_estimator.h"
#include "transfer_stage_timing.h"
#include "transfer_diagnostics.h"
#include "transfer_enumeration_cursor.h"
#include "transfer_pool_progress.h"
#include "verification_worker.h"
#include "transfer_device_budget.h"
#include "transfer_features.h"
#include "owned_transfer_output.h"
#include "replacement_backup.h"
#include "../common/preview_file_release.h"
#include "bounded_target_listing.h"
#include "directory_metadata.h"
#include "transfer_engine.h"
#include "large_file_copy.h"
#include "../fs/drive_kind.h"
#include "shell_command.h"
#include "image_open_dispatch.h"
#include "shortcut_launch.h"
#include "elevated_transfer.h"
#include "source_listing.h"
#include "../ipc/shell_client.h"
#include "../common/json_utils.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include "../common/shell_id.h"
#include "../common/rename_filename.h"
#include "../common/utf8_file.h"
#include "recycle_empty.h"
#include "native_recycle.h"
#include <objbase.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <system_error>
#include <memory>
#include <limits>
#include <set>
#include <thread>
#include <unordered_map>
#include <climits>
#include <unordered_set>
#include <utility>
#include <vector>
#include <winioctl.h>
#include <winternl.h>

namespace pulse::ops {

#ifdef PULSE_ELEVATED_TEST_CLIENT
void ObserveTransferScanForReview(OpsManager&, const std::wstring&);
void ObserveTransferStartForReview(OpsManager&, uint64_t);
void ObserveShellCallbacksForReview(const ipc::ShellClient::Callbacks&);
#endif

namespace {
// Session identity for generated containers that may survive undo.
std::vector<std::wstring> GeneratedRecycleCandidates(const std::wstring& original) {
    std::vector<std::wstring> result;
    const auto wanted = recycle::CanonPath(original);
    if (wanted.size() < 3 || wanted[1] != L':') return result;
    const auto sid = CurrentUserSidString();
    if (sid.empty()) return result;
    const auto root = wanted.substr(0, 2) + L"\\$Recycle.Bin\\" + sid;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((root + L"\\$I*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return result;
    do {
        auto index = root + L"\\" + data.cFileName;
        std::wstring path;
        if (!recycle::ReadRecycleOriginal(index, path) || recycle::CanonPath(path) != wanted) continue;
        index[index.find_last_of(L'\\') + 2] = L'R';
        if (GetFileAttributesW(index.c_str()) != INVALID_FILE_ATTRIBUTES) result.push_back(std::move(index));
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return result;
}

std::optional<GeneratedDirectoryReceipt> CaptureGeneratedDirectory(const std::wstring& path) {
    HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(handle, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
    CloseHandle(handle);
    if (!ok) return std::nullopt;
    return GeneratedDirectoryReceipt{path, info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
}


// A resumed write needs a real, unchanged local NTFS directory. Volume
// identity is the normalized volume-GUID path plus directory file ID, not
// the drive letter or volume label. Retry pins the plain directory chain
// against deletion/renaming and reparse changes while the copy is running.
struct CopyRetryTarget {
    std::wstring volume_path;
    GeneratedDirectoryReceipt id;
};

class CopyRetryDirectoryPins {
public:
    CopyRetryDirectoryPins() = default;
    CopyRetryDirectoryPins(const CopyRetryDirectoryPins&) = delete;
    CopyRetryDirectoryPins& operator=(const CopyRetryDirectoryPins&) = delete;
    ~CopyRetryDirectoryPins() { for (HANDLE h : handles_) CloseHandle(h); }
    std::optional<CopyRetryTarget> Open(const std::wstring& dir, bool pin) {
        std::wstring path = dir;
        std::wstring_view dos = path;
        if (dos.starts_with(L"\\\\?\\")) dos.remove_prefix(4);
        if (dos.size() < 3 || !((dos[0] >= L'A' && dos[0] <= L'Z') || (dos[0] >= L'a' && dos[0] <= L'z')) ||
            dos[1] != L':' || dos[2] != L'\\' || dos.find(L'/') != std::wstring_view::npos ||
            dos.find(L':', 2) != std::wstring_view::npos) return {};
        const auto root = std::wstring(dos.substr(0, 3));
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return {};
        std::wstring_view components = dos.substr(3);
        while (!components.empty()) {
            const auto end = components.find(L'\\');
            auto part = components.substr(0, end);
            if (part.empty() || part.back() == L' ' || part.back() == L'.') return {};
            if (end == std::wstring_view::npos) break;
            components.remove_prefix(end + 1);
        }
        const size_t offset = dos.data() - path.data();
        while (path.size() > offset + 3 && path.back() == L'\\') path.pop_back();
        const DWORD share = pin ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        auto open = [&](const std::wstring& name) -> HANDLE {
            // Attribute-only opens are not enough to claim Win32 share modes.
            const DWORD access = FILE_READ_ATTRIBUTES | (pin ? FILE_LIST_DIRECTORY : 0);
            HANDLE h = CreateFileW(pulse::path::ExtendForApi(name).c_str(), access, share, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) return h;
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(h, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                CloseHandle(h);
                return INVALID_HANDLE_VALUE;
            }
            handles_.push_back(h);
            return h;
        };
        if (pin) {
            // Keep all ancestors open, not just the leaf (a replaced
            // ancestor could otherwise redirect a path-based write).
            for (size_t pos = path.find(L'\\', offset + 3); pos != std::wstring::npos; pos = path.find(L'\\', pos + 1))
                if (open(path.substr(0, pos)) == INVALID_HANDLE_VALUE) return {};
        }
        HANDLE h = open(path);
        if (h == INVALID_HANDLE_VALUE) return {};
        wchar_t fs_name[16]{};
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, fs_name, 16) ||
            _wcsicmp(fs_name, L"NTFS") != 0 || !GetFileInformationByHandle(h, &info) ||
            (!info.nFileIndexHigh && !info.nFileIndexLow)) return {};
        wchar_t guid[64]{};
        if (!GetVolumeNameForVolumeMountPointW(root.c_str(), guid, 64)) return {};
        const std::wstring expected = std::wstring(guid) + path.substr(offset + 3);
        std::wstring actual(expected.size() + 2, L'\0');
        const DWORD n = GetFinalPathNameByHandleW(h, actual.data(), static_cast<DWORD>(actual.size()), VOLUME_NAME_GUID);
        if (!n || n >= actual.size()) return {};
        actual.resize(n);
        if (CompareStringOrdinal(actual.c_str(), -1, expected.c_str(), -1, TRUE) != CSTR_EQUAL) return {};
        if (pin) root_handle_ = h;
        return CopyRetryTarget{std::move(actual), {dir, info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow}};
    }
    // Only call under an already pinned parent. A leaf open may not traverse
    // a junction or a mount point, and must stay on the root's verified volume.
    std::optional<GeneratedDirectoryReceipt> PinChild(const std::wstring& path, DWORD volume) {
        const HANDLE h = CreateFileW(pulse::path::ExtendForApi(path).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        return RememberChild(h, path, volume);
    }

    std::optional<GeneratedDirectoryReceipt> CreateChild(const std::wstring& path, const std::wstring& parent,
        bool parent_is_root, const std::wstring& leaf, DWORD volume, DWORD& error) {
        const auto found = children_.find(parent);
        const HANDLE parent_handle = parent_is_root ? root_handle_ :
            found == children_.end() ? INVALID_HANDLE_VALUE : found->second;
        if (parent_handle == INVALID_HANDLE_VALUE || leaf.empty() || leaf.size() > 255 ||
            leaf == L"." || leaf == L".." || leaf.find_first_of(L"\\/:") != std::wstring::npos) {
            error = ERROR_INVALID_NAME;
            return {};
        }
        using Create = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
            PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
        using Convert = ULONG (WINAPI*)(NTSTATUS);
        static const auto create = reinterpret_cast<Create>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
        static const auto convert = reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
        if (!create || !convert) { error = ERROR_NOT_SUPPORTED; return {}; }
        UNICODE_STRING name{};
        name.Buffer = const_cast<PWSTR>(leaf.data());
        name.Length = name.MaximumLength = static_cast<USHORT>(leaf.size() * sizeof(wchar_t));
        OBJECT_ATTRIBUTES attributes{};
        attributes.Length = sizeof(attributes);
        attributes.RootDirectory = parent_handle;
        attributes.ObjectName = &name;
        attributes.Attributes = 0x40; // OBJ_CASE_INSENSITIVE
        IO_STATUS_BLOCK io{};
        HANDLE handle = INVALID_HANDLE_VALUE;
        // Create exclusively and obtain its pin in the same operation; never
        // create by name and then reopen a possibly substituted directory.
        const auto status = create(&handle, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            &attributes, &io, nullptr, FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ,
            2 /* FILE_CREATE */, 0x1 /* FILE_DIRECTORY_FILE */ | 0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */, nullptr, 0);
        if (status < 0) { error = convert(status); return {}; }
        auto receipt = RememberChild(handle, path, volume);
        error = receipt ? ERROR_SUCCESS : ERROR_FILE_INVALID;
        return receipt;
    }
private:
    std::optional<GeneratedDirectoryReceipt> RememberChild(HANDLE handle, const std::wstring& path, DWORD volume) {
        if (handle == INVALID_HANDLE_VALUE) return {};
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY ||
            info.dwVolumeSerialNumber != volume || (!info.nFileIndexHigh && !info.nFileIndexLow)) {
            CloseHandle(handle);
            return {};
        }
        handles_.push_back(handle);
        children_.emplace(path, handle);
        return GeneratedDirectoryReceipt{path, info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    }
    std::vector<HANDLE> handles_;
    std::unordered_map<std::wstring, HANDLE> children_;
    HANDLE root_handle_ = INVALID_HANDLE_VALUE;
};

bool RetryableCopyStop(HRESULT hr) {
    switch (hr) {
    case HRESULT_FROM_WIN32(ERROR_DISK_FULL):
    case HRESULT_FROM_WIN32(ERROR_HANDLE_DISK_FULL):
    case HRESULT_FROM_WIN32(ERROR_DISK_QUOTA_EXCEEDED):
    case HRESULT_FROM_WIN32(ERROR_NOT_READY):
    case HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED):
    case HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST):
    case HRESULT_FROM_WIN32(ERROR_IO_DEVICE):
    case HRESULT_FROM_WIN32(ERROR_NETNAME_DELETED): // source connectivity; target must still be local
        return true;
    default:
        return false;
    }
}

// UndoEntry::recorded_at: the wall clock, shown as HH:MM in the history.
uint64_t UndoClockNow() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

std::wstring FileName(const std::wstring& path) {
    std::wstring_view v = path;
    if (v.size() > 1 && v.back() == L'\\') v.remove_suffix(1);
    auto pos = v.find_last_of(L"\\/");
    if (pos != std::wstring_view::npos) return std::wstring(v.substr(pos + 1));
    return std::wstring(v);
}

// Merged Explorer properties sheet for several items. Runs on its own STA
// thread: the sheet may call back into the data object through COM, so the
// owning apartment must keep pumping messages while the sheet holds it.
void ShowMultiFilePropertiesAsync(std::vector<std::wstring> paths) {
    std::thread([paths = std::move(paths)]() {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return;
        std::vector<PIDLIST_ABSOLUTE> pidls;
        pidls.reserve(paths.size());
        for (const auto& path : paths) {
            const std::wstring shell_path = pulse::path::StripExtendedPathPrefix(path);
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(shell_id::ParseId(shell_path, &pidl)) && pidl)
                pidls.push_back(pidl);
        }
        IDataObject* data = nullptr;
        if (pidls.size() > 1) {
            IShellItemArray* array = nullptr;
            if (SUCCEEDED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(pidls.size()),
                    const_cast<PCIDLIST_ABSOLUTE_ARRAY>(pidls.data()), &array)) && array) {
                array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data));
                array->Release();
            }
        }
        for (auto* pidl : pidls) CoTaskMemFree(pidl);
        bool shown = data && SUCCEEDED(SHMultiFileProperties(data, 0));
        if (!shown) {
            wchar_t message[160]{};
            swprintf_s(message, L"Pulse: SHMultiFileProperties failed for %zu items\n", paths.size());
            OutputDebugStringW(message);
            const std::wstring first = pulse::path::StripExtendedPathPrefix(paths.front());
            SHObjectProperties(nullptr, SHOP_FILEPATH, first.c_str(), nullptr);
        }
        // The sheet may live on this thread (a thread's windows die with it)
        // or on a shell thread that calls back into `data` through COM. Pump
        // while either holds on; a short grace covers asynchronous creation.
        const ULONGLONG started = GetTickCount64();
        while (shown) {
            MsgWaitForMultipleObjectsEx(0, nullptr, 200, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (!IsDialogMessageW(GetActiveWindow(), &msg)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            bool owns_window = false;
            EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM found) -> BOOL {
                if (!IsWindowVisible(hwnd)) return TRUE;
                *reinterpret_cast<bool*>(found) = true;
                return FALSE;
            }, reinterpret_cast<LPARAM>(&owns_window));
            ULONG refs = 1;
            if (data) {
                data->AddRef();
                refs = data->Release();
            }
            if (!owns_window && refs <= 1 && GetTickCount64() - started > 3000) break;
        }
        if (data) data->Release();
        CoUninitialize();
    }).detach();
}

std::wstring ParentOf(const std::wstring& path) {
    std::wstring p = path;
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();

    std::wstring prefix;
    std::wstring_view core = p;
    if (p.starts_with(L"\\\\?\\UNC\\")) {
        prefix = L"\\\\?\\UNC\\";
        core.remove_prefix(8);
    } else if (p.starts_with(L"\\\\?\\")) {
        prefix = L"\\\\?\\";
        core.remove_prefix(4);
    } else if (p.starts_with(L"\\\\")) {
        prefix = L"\\\\";
        core.remove_prefix(2);
    }

    std::wstring temp(core);
    const auto pos = temp.find_last_of(L"\\/");
    if (pos == std::wstring::npos || pos == 0) return path;
    temp.resize(pos);
    if (temp.size() == 2 && temp[1] == L':') temp += L'\\';
    return prefix + temp;
}

// The route names one selected item by itself and several by their folder
// ("del-many", not the first of 120 items).
std::wstring SourceLabelFor(const std::vector<std::wstring>& sources) {
    if (sources.empty()) return L"";
    if (sources.size() == 1) return FileName(sources.front());
    const std::wstring parent = ParentOf(sources.front());
    const std::wstring name = FileName(parent);
    return name.empty() ? parent : name;
}


bool IsVolumeRoot(const std::wstring& path) {
    std::wstring_view view = path;
    while (view.size() > 1 && (view.back() == L'\\' || view.back() == L'/'))
        view.remove_suffix(1);
    if (view.starts_with(L"\\\\?\\UNC\\")) {
        view.remove_prefix(8);
        const auto slash = view.find(L'\\');
        if (slash == std::wstring_view::npos) return true;
        return view.find(L'\\', slash + 1) == std::wstring_view::npos;
    }
    if (view.starts_with(L"\\\\?\\")) view.remove_prefix(4);
    else if (view.starts_with(L"\\\\")) {
        view.remove_prefix(2);
        const auto slash = view.find(L'\\');
        if (slash == std::wstring_view::npos) return true;
        return view.find(L'\\', slash + 1) == std::wstring_view::npos;
    }
    return view.size() == 2 && view[1] == L':';
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\') return dir + name;
    return dir + L"\\" + name;
}

// Long paths get the \\?\ form so Win32 calls accept deep trees. Short
// paths and paths already in that form pass through unchanged.
std::wstring LongPathForApi(const std::wstring& path) {
    return path::ExtendForApi(path);
}

std::wstring DisplayPath(const std::wstring& path) {
    return pulse::path::StripExtendedPathPrefix(path);
}

const wchar_t* OpVerb(OpType t) {
    switch (t) {
    case OpType::Copy: return l10n::Get(l10n::StringId::TrayIntentCopy).c_str();
    case OpType::Move: return l10n::Get(l10n::StringId::TrayIntentMove).c_str();
    case OpType::RemoveEmptyFolder:
    case OpType::RecycleDelete: return l10n::Get(l10n::StringId::Delete).c_str();
    case OpType::RealDelete: return l10n::Get(l10n::StringId::PermanentlyDelete).c_str();
    case OpType::Rename: return l10n::Get(l10n::StringId::Rename).c_str();
    case OpType::CreateFolder: return l10n::Get(l10n::StringId::NewFolder).c_str();
    case OpType::CreateTextFile: return l10n::Get(l10n::StringId::NewTextDocument).c_str();
    case OpType::RestoreRecycle: return l10n::Get(l10n::StringId::Restore).c_str();
    case OpType::EmptyRecycle: return l10n::Get(l10n::StringId::EmptyRecycleConfirmTitle).c_str();
    case OpType::BatchRename: return l10n::Get(l10n::StringId::BatchRename).c_str();
    }
    return l10n::Get(l10n::StringId::Operation).c_str();
}

// English progress wording ("Copying 3 items"); Chinese keeps 正在 + OpVerb.
const wchar_t* OpGerund(OpType t) {
    switch (t) {
    case OpType::Copy: return L"Copying";
    case OpType::Move: return L"Moving";
    case OpType::RemoveEmptyFolder:
    case OpType::RecycleDelete: return L"Deleting";
    case OpType::RealDelete: return L"Permanently deleting";
    case OpType::Rename: return L"Renaming";
    case OpType::CreateFolder: return L"Creating folder";
    case OpType::CreateTextFile: return L"Creating text document";
    case OpType::RestoreRecycle: return L"Restoring";
    case OpType::EmptyRecycle: return L"Emptying Recycle Bin";
    case OpType::BatchRename: return L"Batch renaming";
    }
    return L"Working";
}

std::wstring ProgressSummary(OpType t, size_t count) {
    if (l10n::IsChinese())
        return std::wstring(l10n::Cn(L"正在")) + OpVerb(t) + L" " + std::to_wstring(count) +
               l10n::Cn(L" 个项目");
    return std::wstring(OpGerund(t)) + L" " + std::to_wstring(count) + (count == 1 ? L" item" : L" items");
}

std::wstring LowerFirst(std::wstring text) {
    if (!text.empty() && text[0] >= L'A' && text[0] <= L'Z') text[0] = static_cast<wchar_t>(text[0] - L'A' + L'a');
    return text;
}

std::wstring Describe(const OpRequest& r) {
    std::wstring s = OpVerb(r.type);
    // 新建 entries other than a text document: "新建 新建 Word 文档.docx" would
    // repeat itself, and "新建文本文档" would be wrong.
    if (r.type == OpType::CreateTextFile && !r.sources.empty()) {
        const std::wstring name = FileName(r.sources.front());
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || _wcsicmp(name.c_str() + dot, L".txt") != 0)
            s = l10n::Get(l10n::StringId::Create).c_str();
    }
    if (r.type == OpType::EmptyRecycle) return s;
    s += L" ";
    if (!r.sources.empty()) s += r.display_name.empty() ? FileName(r.sources.front()) : r.display_name;
    if (r.sources.size() > 1) {
        wchar_t buf[32];
        swprintf_s(buf, l10n::Get(l10n::StringId::ZuItems).c_str(), r.sources.size());
        s += buf;
    }
    if (r.type == OpType::Copy || r.type == OpType::Move) {
        s += L" → " + DisplayPath(r.dest_dir);
    } else if (r.type == OpType::Rename) {
        s += L" → " + r.new_name;
    } else if (r.type == OpType::BatchRename && r.sources.size() > 1) {
        wchar_t buf[32];
        swprintf_s(buf, l10n::Get(l10n::StringId::ZuItems_2).c_str(), r.sources.size());
        s += buf;
    }
    return s;
}

// In-place rename avoids the Shell IPC round trip. Failed renames report their
// error directly: the current Shell host suppresses confirmation and can
// overwrite an existing target, so it is not a safe rename fallback.
bool IsRenameComponent(const std::wstring& name) {
    return IsRenameFilename(name);
}

std::wstring Win32Message(DWORD code);

// Says why a name is refused instead of only "invalid".
std::wstring RenameNameText(const std::wstring& name) {
    switch (RenameFilenameProblem(name)) {
    case RenameFilenameIssue::Empty:
        return l10n::Get(l10n::StringId::TheNameCanTBeEmpty).c_str();
    case RenameFilenameIssue::InvalidCharacter:
        return l10n::Get(l10n::StringId::ANameCanTContainAnyOfTheseCharacters).c_str();
    case RenameFilenameIssue::TrailingDotOrSpace:
        return l10n::Get(l10n::StringId::ANameCanTEndWithASpaceOrAPeriod).c_str();
    case RenameFilenameIssue::Reserved:
        return l10n::Get(l10n::StringId::WindowsReservesThisNameLikeCONNULOrCOM1ChooseADifferentName).c_str();
    case RenameFilenameIssue::None:
        break;
    }
    return l10n::Get(l10n::StringId::InvalidName_2).c_str();
}

// The reason a rename failed, in the user's words; never a bare error number.
// "目标名称已存在" stays the key the UI maps to its own localized text.
std::wstring RenameFailureText(DWORD code) {
    return FormatWin32OpFailureText(OpFailureContext::Rename, code);
}

// Why one item of a copy or move failed, in the user's words, without the
// path (the dialog shows the name beside it).
std::wstring TransferFailureText(HRESULT hr) {
    return FormatOpFailureText(OpFailureContext::Transfer, hr);
}

// A catalog prefix such as "无法创建目标目录：" as a reason on its own,
// optionally followed by the system's detail.
std::wstring FailureReason(const std::wstring& prefix, const std::wstring& detail = {}) {
    std::wstring reason = prefix;
    while (!reason.empty() && (reason.back() == L' ' || reason.back() == L'|' ||
                               reason.back() == L':' || reason.back() == L'\xFF1A'))
        reason.pop_back();
    if (reason.empty()) return detail;
    if (!detail.empty()) reason += (l10n::IsChinese() ? L"\xFF1A" : L": ") + detail;
    return reason;
}

// An ops error text ("message | path", or a catalog prefix with the path) as
// a reason without the path.
std::wstring ErrorWithoutPath(const std::wstring& error) {
    const size_t bar = error.rfind(L" | ");
    const std::wstring folder = l10n::Get(l10n::StringId::CouldNotCreateTheDestinationFolder).c_str();
    if (error.starts_with(folder)) {
        const std::wstring not_folder = l10n::Get(l10n::StringId::TheTargetExistsAndIsNotAFolder).c_str();
        std::wstring detail = bar != std::wstring::npos ? error.substr(bar + 3)
            : error.ends_with(not_folder) ? FailureReason(not_folder) : std::wstring{};
        while (!detail.empty() && (detail.front() == L' ' || detail.front() == L'(' ||
                                   detail.front() == L'\xFF08' || detail.front() == L'\xFF0C'))
            detail.erase(detail.begin());
        while (!detail.empty() && (detail.back() == L')' || detail.back() == L'\xFF09'))
            detail.pop_back();
        return FailureReason(folder, detail);
    }
    return bar == std::wstring::npos ? error : error.substr(0, bar);
}

// Why a new folder or text file could not be created. "没有权限" is the key
// the UI maps to its write-permission message.
std::wstring CreateFailureText(DWORD code) {
    return FormatWin32OpFailureText(OpFailureContext::Create, code);
}

// New folder / new text file: the same plain Win32 creation the Shell host
// ran, done here so a busy, restarting or unreachable host can never leave a
// new folder waiting with no progress.
// 新建 entries (ShellNew) reuse the text-file path: a template file is copied
// (CopyFile fails rather than overwrite), Data bytes are written, else the
// file stays empty like NullFile.
bool CreateInProcess(const OpRequest& req, std::wstring* error, DWORD* failure_code) {
    const std::wstring path = req.sources.empty() ? std::wstring{} : req.sources.front();
    const std::wstring api_path = LongPathForApi(path);
    DWORD code = ERROR_SUCCESS;
    if (path.empty()) {
        code = ERROR_INVALID_NAME;
    } else if (GetFileAttributesW(api_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        code = ERROR_FILE_EXISTS;
    } else if (req.type == OpType::CreateFolder) {
        if (!CreateDirectoryW(api_path.c_str(), nullptr)) code = GetLastError();
    } else if (!req.template_file.empty()) {
        const std::wstring api_template = LongPathForApi(req.template_file);
        if (!CopyFileW(api_template.c_str(), api_path.c_str(), TRUE)) {
            code = GetLastError();
        } else {
            // Templates under Program Files are often read-only, and CopyFile
            // keeps the template's date; a new file is read-write and new.
            const DWORD attrs = GetFileAttributesW(api_path.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
                SetFileAttributesW(api_path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
            HANDLE file = CreateFileW(api_path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                FILETIME now{};
                GetSystemTimeAsFileTime(&now);
                SetFileTime(file, &now, &now, &now);
                CloseHandle(file);
            }
        }
    } else {
        HANDLE file = CreateFileW(api_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            code = GetLastError();
        } else {
            DWORD written = 0;
            const bool ok = req.template_data.empty() ||
                (WriteFile(file, req.template_data.data(), static_cast<DWORD>(req.template_data.size()),
                           &written, nullptr) && written == req.template_data.size());
            if (!ok) code = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
            CloseHandle(file);
            if (!ok) DeleteFileW(api_path.c_str());
        }
    }
    if (code != ERROR_SUCCESS && error) *error = CreateFailureText(code);
    if (failure_code) *failure_code = code;
    return code == ERROR_SUCCESS;
}

enum class RenameResult { Completed, Rejected };
RenameResult RenameInProcess(const std::wstring& source, const std::wstring& new_name,
                     std::wstring* error, DWORD* code, const RenameIdentity* identity, const std::function<bool()>& cancelled) {
    if (code) *code = ERROR_SUCCESS;
    if (source.empty() || !IsRenameComponent(new_name)) {
        if (error) *error = source.empty() ? l10n::Get(l10n::StringId::InvalidName_2).c_str() : RenameNameText(new_name);
        return RenameResult::Rejected;
    }
    const std::wstring target = JoinPath(ParentOf(source), new_name);
    if (target.empty()) {
        if (error) *error = l10n::Get(l10n::StringId::InvalidName_2).c_str();
        return RenameResult::Rejected;
    }
    const std::wstring api_source = LongPathForApi(source);
    const std::wstring api_target = LongPathForApi(target);
    // The current shell host suppresses confirmation UI, so sending an existing
    // target there could silently overwrite it. Reject that conflict here.
    if (CompareStringOrdinal(source.c_str(), -1, target.c_str(), -1, TRUE) != CSTR_EQUAL &&
        GetFileAttributesW(api_target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (code) *code = ERROR_ALREADY_EXISTS;
        if (error) *error = l10n::Get(l10n::StringId::TheTargetNameAlreadyExists).c_str();
        return RenameResult::Rejected;
    }
    const auto reader = preview_file::ForMutation(source);
    if (reader && cancelled()) {
        if (code) *code = ERROR_CANCELLED;
        if (error) *error = l10n::Get(l10n::StringId::Canceled);
        return RenameResult::Rejected;
    }
    if (!identity && CompareStringOrdinal(source.c_str(), -1, target.c_str(), -1, FALSE) == CSTR_EQUAL) {
        if (GetFileAttributesW(api_source.c_str()) != INVALID_FILE_ATTRIBUTES)
            return RenameResult::Completed;
        const DWORD missing = GetLastError() ? GetLastError() : ERROR_FILE_NOT_FOUND;
        if (code) *code = missing;
        if (error) *error = RenameFailureText(missing);
        return RenameResult::Rejected;
    }
    const DWORD failure = identity ? RenameIdentified(source, new_name, *identity)
        : MoveFileW(api_source.c_str(), api_target.c_str()) ? ERROR_SUCCESS : GetLastError();
    if (failure != ERROR_SUCCESS) {
        if (code) *code = failure;
        if (error) *error = RenameFailureText(failure);
        return RenameResult::Rejected;
    }
    return RenameResult::Completed;
}

// A drive root ("C:\", "\\?\C:\") as "C:\".
bool DriveRootOf(const std::wstring& path, std::wstring& root) {
    const std::wstring plain = path::StripExtendedPathPrefix(path);
    if (plain.size() < 2 || plain.size() > 3 || plain[1] != L':' || !std::iswalpha(plain[0])) return false;
    if (plain.size() == 3 && plain[2] != L'\\' && plain[2] != L'/') return false;
    root = { static_cast<wchar_t>(std::towupper(plain[0])), L':', L'\\' };
    return true;
}

// This PC rows read "Label (C:)", or "share (\\server) (Z:)" for a network
// drive without a label, and the rename field starts from that text.
std::wstring DriveLabelFromRename(std::wstring name, wchar_t letter) {
    const auto trim = [](std::wstring& text) {
        while (!text.empty() && std::iswspace(text.back())) text.pop_back();
        while (!text.empty() && std::iswspace(text.front())) text.erase(text.begin());
    };
    trim(name);
    size_t open = name.rfind(L" (");
    if (open != std::wstring::npos && name.size() == open + 5 && name[open + 3] == L':' && name.back() == L')' &&
        std::towupper(name[open + 2]) == std::towupper(letter)) {
        name.erase(open);
        trim(name);
    }
    open = name.rfind(L" (\\\\");
    if (open != std::wstring::npos && !name.empty() && name.back() == L')') {
        name.erase(open);
        trim(name);
    }
    return name;
}

// Drives are renamed by label, as in File Explorer (#208): This PC's own
// SetNameOf sets the volume label (asking for elevation the way Explorer
// does) or the Shell's label of a mapped network drive. A drive root cannot
// be moved, so the file rename path always failed for it.
bool RenameDriveLabel(const std::wstring& root, const std::wstring& typed, HWND owner,
                      std::wstring* error, HRESULT* out_hr = nullptr) {
    const std::wstring label = DriveLabelFromRename(typed, root.front());
    PIDLIST_ABSOLUTE pidl = nullptr;
    HRESULT hr = SHParseDisplayName(root.c_str(), nullptr, &pidl, 0, nullptr);
    IShellFolder* parent = nullptr;
    PCUITEMID_CHILD child = nullptr;
    if (SUCCEEDED(hr)) hr = SHBindToParent(pidl, IID_PPV_ARGS(&parent), &child);
    if (SUCCEEDED(hr)) {
        PITEMID_CHILD renamed = nullptr;
        hr = parent->SetNameOf(owner, child, label.c_str(), SHGDN_NORMAL, &renamed);
        if (renamed) CoTaskMemFree(renamed);
        parent->Release();
    }
    if (pidl) CoTaskMemFree(pidl);
    if (SUCCEEDED(hr)) {
        if (out_hr) *out_hr = S_OK;
        return true;
    }
    if (out_hr) *out_hr = hr;
    if (error) {
        *error = hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)
            ? l10n::Get(l10n::StringId::Canceled).c_str()
            : FormatOpFailureText(OpFailureContext::Rename, hr);
    }
    return false;
}

const wchar_t* RenamePathKind(const std::wstring& path) {
    std::wstring root;
    if (DriveRootOf(path, root)) return L"drive_root";
    if (path.starts_with(L"\\\\?\\UNC\\") ||
        (path.starts_with(L"\\\\") && !path.starts_with(L"\\\\?\\") && !path.starts_with(L"\\\\.\\")))
        return L"unc";
    if (path.size() >= 240) return L"long";
    return L"local";
}

void LogRenameFailure(const wchar_t* stage, HRESULT hr, const std::wstring& path) {
    diagnostics::runtime::TextEvent("rename_failed", {
        {"stage", stage},
        {"path_kind", RenamePathKind(path)},
    }, {
        {"hresult", static_cast<uint64_t>(static_cast<uint32_t>(hr))},
    }, diagnostics::runtime::Level::Warning);
}

struct TransferEntry {
    std::wstring source;
    std::wstring destination;
    bool directory = false;
    bool reparse = false;
    bool destination_preexisting = false;
    bool directory_prepared = false;
    bool directory_finalized = false;
    bool renamed = false;  // moved by a same-volume rename while scanning
    // Filled in as items finish, possibly out of order on the copy pool; the
    // completed lists are built from these in entry order afterwards.
    bool completed = false;
    bool source_removed = false;
    bool destination_written = false;  // independent of move/source-deletion success
    bool had_item_failure = false; // progress skips these too; retry must not treat them as user skips
    bool deferred = false;  // a large file moved behind the small ones
    // A subfolder the scan could not list (a denied or vanished subtree): the
    // copy reports it as a failed item and goes on, like any other item.
    DWORD scan_error = ERROR_SUCCESS;
    uint64_t bytes = 0;
    DWORD attributes = FILE_ATTRIBUTE_NORMAL;
    FILETIME created{};
    FILETIME accessed{};
    FILETIME modified{};
};

struct CopyProgressContext {
    std::atomic<bool>* cancel = nullptr;
    std::atomic<bool>* pause = nullptr;
    std::atomic<bool>* skip = nullptr;
    std::function<void(uint64_t, uint64_t)> report;
    bool pause_sent = false;
    std::shared_ptr<VerificationStamp> owned_output;
    ULONGLONG last_report = 0;
};

COPYFILE2_MESSAGE_ACTION CALLBACK CopyProgress(const COPYFILE2_MESSAGE* message,
                                               void* raw) {
    auto* ctx = static_cast<CopyProgressContext*>(raw);
    if (!ctx || !message) return COPYFILE2_PROGRESS_CANCEL;
    if (!ctx->owned_output) {
        HANDLE target = INVALID_HANDLE_VALUE;
        switch (message->Type) {
        case COPYFILE2_CALLBACK_CHUNK_STARTED: target = message->Info.ChunkStarted.hDestinationFile; break;
        case COPYFILE2_CALLBACK_CHUNK_FINISHED: target = message->Info.ChunkFinished.hDestinationFile; break;
        case COPYFILE2_CALLBACK_STREAM_STARTED: target = message->Info.StreamStarted.hDestinationFile; break;
        case COPYFILE2_CALLBACK_STREAM_FINISHED: target = message->Info.StreamFinished.hDestinationFile; break;
        default: break;
        }
        VerificationStamp stamp;
        if (target != INVALID_HANDLE_VALUE && CaptureOwnedOutputStamp(target, stamp))
            ctx->owned_output = std::make_shared<VerificationStamp>(stamp);
    }
    uint64_t transferred = 0;
    uint64_t total = 0;
    // Only these carry byte counts. The start messages report 0 of 0, which
    // must neither publish nor restart the throttle: a chunk-started before
    // every chunk-finished kept the bar at 0% for the whole file.
    bool counted = true;
    switch (message->Type) {
    case COPYFILE2_CALLBACK_CHUNK_FINISHED:
        transferred = message->Info.ChunkFinished.uliTotalBytesTransferred.QuadPart;
        total = message->Info.ChunkFinished.uliTotalFileSize.QuadPart;
        break;
    case COPYFILE2_CALLBACK_STREAM_FINISHED:
        transferred = message->Info.StreamFinished.uliTotalBytesTransferred.QuadPart;
        total = message->Info.StreamFinished.uliTotalFileSize.QuadPart;
        break;
    case COPYFILE2_CALLBACK_ERROR:
        transferred = message->Info.Error.uliTotalBytesTransferred.QuadPart;
        total = message->Info.Error.uliTotalFileSize.QuadPart;
        break;
    default:
        counted = false;
        break;
    }
    const ULONGLONG now = GetTickCount64();
    if (ctx->report && counted &&
        ((total > 0 && transferred == total) || now - ctx->last_report >= 100)) {
        ctx->last_report = now;
        ctx->report(transferred, total);
    }
    if ((ctx->cancel && ctx->cancel->load()) || (ctx->skip && ctx->skip->load())) return COPYFILE2_PROGRESS_CANCEL;
    if (ctx->pause && ctx->pause->load() && !ctx->pause_sent) {
        ctx->pause_sent = true;
        return COPYFILE2_PROGRESS_PAUSE;
    }
    return COPYFILE2_PROGRESS_CONTINUE;
}

bool ReadEntryMetadata(const std::wstring& path, TransferEntry& entry) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(LongPathForApi(path).c_str(), GetFileExInfoStandard, &data)) return false;
    entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    entry.reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    entry.attributes = data.dwFileAttributes;
    entry.created = data.ftCreationTime;
    entry.accessed = data.ftLastAccessTime;
    entry.modified = data.ftLastWriteTime;
    ULARGE_INTEGER size{};
    size.HighPart = data.nFileSizeHigh;
    size.LowPart = data.nFileSizeLow;
    entry.bytes = entry.directory ? 0 : size.QuadPart;
    return true;
}

bool PathExists(const std::wstring& path, bool* directory = nullptr, DWORD* attributes = nullptr) {
    const DWORD attrs = GetFileAttributesW(LongPathForApi(path).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    if (directory) *directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (attributes) *attributes = attrs;
    return true;
}

std::wstring Win32Message(DWORD code) {
    return Win32MessageCached(code);
}

bool IsEmptyPlainDirectory(const std::wstring& dir) {
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExW(JoinPath(LongPathForApi(dir), L"*").c_str(), FindExInfoBasic,
                                   &data, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool empty = true;
    for (;;) {
        const wchar_t* name = data.cFileName;
        if (!(name[0] == L'.' && (name[1] == 0 || (name[1] == L'.' && name[2] == 0)))) {
            empty = false;
            break;
        }
        if (!FindNextFileW(find, &data)) {
            empty = GetLastError() == ERROR_NO_MORE_FILES;
            break;
        }
    }
    FindClose(find);
    return empty;
}

bool EnsureDirectories(const std::wstring& dir, std::wstring& failure, DWORD* existing_attributes = nullptr) {
    if (dir.empty() || IsVolumeRoot(dir)) return true;
    bool is_directory = false;
    if (PathExists(dir, &is_directory, existing_attributes)) {
        if (is_directory) return true;
        failure = l10n::Get(l10n::StringId::CouldNotCreateTheDestinationFolder).c_str() + dir + l10n::Get(l10n::StringId::TheTargetExistsAndIsNotAFolder).c_str();
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(dir), error);
    if (error) {
        failure = l10n::Get(l10n::StringId::CouldNotCreateTheDestinationFolder).c_str() + dir + L" | " + Win32Message(error.value());
        return false;
    }
    return true;
}

std::wstring UniqueCopyPath(const std::wstring& destination, bool directory) {
    if (!PathExists(destination)) return destination;
    const std::wstring parent = ParentOf(destination);
    const std::wstring leaf = FileName(destination);
    std::wstring stem = leaf;
    std::wstring extension;
    if (!directory) {
        const size_t dot = leaf.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) {
            stem = leaf.substr(0, dot);
            extension = leaf.substr(dot);
        }
    }
    for (unsigned index = 1; index < 10000; ++index) {
        // Same suffix as File Explorer in the UI language.
        std::wstring name = stem + l10n::Get(l10n::StringId::Copy_2).c_str();
        if (index > 1) name += L" (" + std::to_wstring(index) + L")";
        std::wstring candidate = JoinPath(parent, name + extension);
        if (!PathExists(candidate)) return candidate;
    }
    return JoinPath(parent, stem + l10n::Get(l10n::StringId::Copy_3).c_str() + std::to_wstring(GetTickCount64()) + extension);
}

// Files below this size are copied straight to a free final name (#60). The
// temporary name costs one extra create and rename per file, which dominates
// batches of small files; large files keep it so a crash mid-copy cannot
// leave a long partial file under the real name.
constexpr uint64_t kDirectCopyMaxBytes = 64ull << 20;

std::wstring UniqueTemporaryPath(const std::wstring& destination,
                                 const wchar_t* marker,
                                 uint64_t task_id,
                                 size_t index) {
    const std::wstring base = destination + marker + std::to_wstring(GetCurrentProcessId())
        + L"-" + std::to_wstring(task_id) + L"-" + std::to_wstring(index);
    if (!PathExists(base)) return base;
    for (unsigned suffix = 2; suffix < 10000; ++suffix) {
        const std::wstring candidate = base + L"-" + std::to_wstring(suffix);
        if (!PathExists(candidate)) return candidate;
    }
    return base + L"-" + std::to_wstring(GetTickCount64());
}

bool SetCopiedDirectoryMetadata(const TransferEntry& entry, DWORD& error) {
    return ApplyDirectoryMetadata(LongPathForApi(entry.destination), entry.created, entry.accessed,
                                  entry.modified, entry.attributes, error);
}

// Removes a moved source directory or reparse item, temporarily clearing
// FILE_ATTRIBUTE_READONLY on the item itself when Windows rejects removal with
// ERROR_ACCESS_DENIED (restoring the original attributes if removal still fails).
bool RemoveMovedSourceItem(const std::wstring& path, bool directory, DWORD& error) {
    const std::wstring api_path = LongPathForApi(path);
    auto remove_once = [&] {
        return directory ? RemoveDirectoryW(api_path.c_str()) : DeleteFileW(api_path.c_str());
    };
    if (remove_once()) {
        error = ERROR_SUCCESS;
        return true;
    }
    error = GetLastError();
    if (error != ERROR_ACCESS_DENIED) return false;

    const auto set_attrs_no_follow = [&](DWORD attrs) -> bool {
        HANDLE handle = CreateFileW(
            api_path.c_str(), FILE_WRITE_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        FILE_BASIC_INFO basic{};
        basic.FileAttributes = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
        const BOOL ok = SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic));
        CloseHandle(handle);
        return ok != FALSE;
    };

    DWORD orig_attrs = INVALID_FILE_ATTRIBUTES;
    bool is_reparse = false;
    {
        HANDLE handle = CreateFileW(
            api_path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            FILE_BASIC_INFO basic{};
            if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) {
                orig_attrs = basic.FileAttributes;
                is_reparse = (orig_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            }
            CloseHandle(handle);
        }
    }
    if (orig_attrs == INVALID_FILE_ATTRIBUTES) {
        orig_attrs = GetFileAttributesW(api_path.c_str());
        if (orig_attrs == INVALID_FILE_ATTRIBUTES) return false;
        is_reparse = (orig_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }
    if (!(orig_attrs & FILE_ATTRIBUTE_READONLY)) return false;

    const DWORD writable_attrs = orig_attrs & ~FILE_ATTRIBUTE_READONLY;
    bool cleared = set_attrs_no_follow(writable_attrs);
    if (!cleared && !is_reparse) {
        cleared = SetFileAttributesW(
            api_path.c_str(), writable_attrs ? writable_attrs : FILE_ATTRIBUTE_NORMAL) != FALSE;
    }
    if (!cleared) return false;

    if (remove_once()) {
        error = ERROR_SUCCESS;
        return true;
    }
    error = GetLastError();
    if (!set_attrs_no_follow(orig_attrs) && !is_reparse) {
        SetFileAttributesW(api_path.c_str(), orig_attrs);
    }
    return false;
}

bool CopyReparsePoint(const TransferEntry& entry, std::wstring& error) {
    HANDLE source = CreateFileW(entry.source.c_str(), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (source == INVALID_HANDLE_VALUE) {
        error = Win32Message(GetLastError()) + L" | " + entry.source;
        return false;
    }
    std::vector<BYTE> buffer(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    DWORD bytes = 0;
    const BOOL read = DeviceIoControl(source, FSCTL_GET_REPARSE_POINT, nullptr, 0,
        buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, nullptr);
    CloseHandle(source);
    if (!read) {
        error = Win32Message(GetLastError()) + L" | " + entry.source;
        return false;
    }

    if (entry.directory) {
        if (!CreateDirectoryW(entry.destination.c_str(), nullptr)) {
            error = Win32Message(GetLastError()) + L" | " + entry.destination;
            return false;
        }
    } else {
        HANDLE placeholder = CreateFileW(entry.destination.c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (placeholder == INVALID_HANDLE_VALUE) {
            error = Win32Message(GetLastError()) + L" | " + entry.destination;
            return false;
        }
        CloseHandle(placeholder);
    }

    HANDLE destination = CreateFileW(entry.destination.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (destination == INVALID_HANDLE_VALUE) {
        error = Win32Message(GetLastError()) + L" | " + entry.destination;
        if (entry.directory) RemoveDirectoryW(entry.destination.c_str());
        else DeleteFileW(entry.destination.c_str());
        return false;
    }
    DWORD written = 0;
    const BOOL set = DeviceIoControl(destination, FSCTL_SET_REPARSE_POINT,
        buffer.data(), bytes, nullptr, 0, &written, nullptr);
    if (set) SetFileTime(destination, &entry.created, &entry.accessed, &entry.modified);
    CloseHandle(destination);
    if (!set) {
        error = Win32Message(GetLastError()) + L" | " + entry.destination;
        if (entry.directory) RemoveDirectoryW(entry.destination.c_str());
        else DeleteFileW(entry.destination.c_str());
        return false;
    }
    DWORD attributes = entry.attributes & ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
    if (attributes == 0) attributes = FILE_ATTRIBUTE_NORMAL;
    SetFileAttributesW(entry.destination.c_str(), attributes);
    return true;
}

bool StartsWithPath(const std::wstring& path, const std::wstring& prefix) {
    if (path.size() < prefix.size() || _wcsnicmp(path.c_str(), prefix.c_str(), prefix.size()) != 0)
        return false;
    return path.size() == prefix.size() || path[prefix.size()] == L'\\' || path[prefix.size()] == L'/';
}

std::wstring JsonString(const std::wstring& value) {
    std::wstring escaped;
    json::Escape(value, escaped);
    return L"\"" + escaped + L"\"";
}

std::wstring StringArrayJson(const std::vector<std::wstring>& values) {
    std::wstring out = L"[";
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) out += L",";
        out += JsonString(values[i]);
    }
    out += L"]";
    return out;
}

std::vector<std::wstring> ExtractObjectArray(const std::wstring& input,
                                             const std::wstring& key) {
    std::vector<std::wstring> result;
    size_t pos = json::ValuePosition(input, key);
    if (pos == std::wstring::npos || pos >= input.size() || input[pos] != L'[') return result;
    ++pos;
    while (pos < input.size()) {
        json::SkipWhitespace(input, pos);
        if (pos >= input.size() || input[pos] == L']') break;
        if (input[pos] == L',') { ++pos; continue; }
        if (input[pos] != L'{') return {};
        const size_t start = pos++;
        int depth = 1;
        bool quoted = false;
        bool escaped = false;
        while (pos < input.size() && depth > 0) {
            const wchar_t c = input[pos++];
            if (quoted) {
                if (escaped) escaped = false;
                else if (c == L'\\') escaped = true;
                else if (c == L'\"') quoted = false;
                continue;
            }
            if (c == L'\"') quoted = true;
            else if (c == L'{') ++depth;
            else if (c == L'}') --depth;
        }
        if (depth != 0) return {};
        result.push_back(input.substr(start, pos - start));
    }
    return result;
}

bool ParseRecoveryEntry(const std::wstring& object, RecoveryEntry& entry) {
    const int type = json::ExtractInt(object, L"type", -1);
    const int policy = json::ExtractInt(object, L"policy", -1);
    if (type < static_cast<int>(OpType::Copy) || type > static_cast<int>(OpType::BatchRename) ||
        policy < static_cast<int>(CollisionPolicy::System) ||
        policy > static_cast<int>(CollisionPolicy::KeepBoth)) return false;
    entry.sequence = _wcstoui64(json::ExtractString(object, L"seq", L"0").c_str(), nullptr, 10);
    entry.was_active = json::ExtractBool(object, L"active", false);
    entry.request.type = static_cast<OpType>(type);
    entry.request.collision_policy = static_cast<CollisionPolicy>(policy);
    entry.request.sources = json::ExtractStringArray(object, L"sources");
    entry.request.dest_dir = json::ExtractString(object, L"dest");
    entry.request.new_name = json::ExtractString(object, L"name");
    entry.request.new_names = json::ExtractStringArray(object, L"names");
    entry.request.is_undo = json::ExtractBool(object, L"undo", false);
    entry.request.duplicate_cleanup = json::ExtractBool(object, L"duplicate_cleanup", false);
    entry.request.only_if_empty = json::ExtractBool(object, L"only_if_empty", false);
    // A schema-1 journal has no object versions or snapshot of bin contents.
    // Keep duplicate/real-delete markers only for the existing recovery warning.
    if (entry.request.type == OpType::EmptyRecycle ||
        (entry.request.type == OpType::RecycleDelete && !entry.request.duplicate_cleanup)) return false;
    return entry.sequence != 0 && !entry.request.sources.empty();
}

void ReconcileTemporaryFiles(const std::wstring& root) {
    // Schema 1 journals do not record artifact identities. A name alone cannot
    // establish ownership; preserve both user files and interrupted backups.
    (void)root;
}

bool SameFileObject(const std::wstring& left, const std::wstring& right) {
    std::error_code error;
    return std::filesystem::equivalent(LongPathForApi(left), LongPathForApi(right), error) && !error;
}

// Undo history keeps the newest kMaxUndoSteps steps, so session.json stops
// growing. A step is one entry, or a run of entries sharing a nonzero group
// (undone together); trimming drops whole steps from the oldest end.
constexpr size_t kMaxUndoSteps = 100;

void TrimUndoHistory(std::deque<UndoEntry>& undo) {
    size_t steps = 0;
    for (size_t i = 0; i < undo.size(); ++i)
        if (i == 0 || undo[i].group == 0 || undo[i].group != undo[i - 1].group) ++steps;
    while (steps > kMaxUndoSteps && !undo.empty()) {
        const uint64_t group = undo.front().group;
        do {
            undo.pop_front();
        } while (group != 0 && !undo.empty() && undo.front().group == group);
        --steps;
    }
}

} // namespace

// See ops_manager.h.
std::wstring VerificationFailureText(const VerificationResult& result, HRESULT hr) {
    switch (result.error) {
    case VerificationError::SourceChanged: return l10n::Get(l10n::StringId::CopyVerificationSourceChanged);
    case VerificationError::TargetChanged: return l10n::Get(l10n::StringId::CopyVerificationTargetChanged);
    case VerificationError::Mismatch: return l10n::Get(l10n::StringId::SHA256VerificationFailed);
    case VerificationError::Provider: return l10n::Get(l10n::StringId::CouldNotInitializeSHA256Verification);
    default: return TransferFailureText(hr);
    }
}

bool IsStopTransferError(HRESULT hr) {
    if (hr == E_OUTOFMEMORY) return true;
    // The Shell's copy engine codes share their low word with unrelated
    // Win32 codes: COPYENGINE_E_SHARING_VIOLATION_SRC (0x80270027) would read
    // as ERROR_HANDLE_DISK_FULL and stop a whole task over one file in use.
    if (HRESULT_FACILITY(hr) == FACILITY_SHELL) {
        switch (static_cast<uint32_t>(hr)) {
        case 0x8027000Eu:  // COPYENGINE_E_REMOVABLE_FULL
        case 0x80270025u:  // COPYENGINE_E_NET_DISCONNECT_SRC
        case 0x80270026u:  // COPYENGINE_E_NET_DISCONNECT_DEST
        case 0x80270032u:  // COPYENGINE_E_DISK_FULL
        case 0x80270033u:  // COPYENGINE_E_DISK_FULL_CLEAN
            return true;
        default:
            return false;
        }
    }
    // Win32 codes, as HRESULTs or bare; STG_E_* mirror them on purpose.
    if ((static_cast<uint32_t>(hr) & 0xFFFF0000u) != 0 && HRESULT_FACILITY(hr) != FACILITY_WIN32 &&
        HRESULT_FACILITY(hr) != FACILITY_STORAGE)
        return false;
    switch (HRESULT_CODE(hr)) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_QUOTA_EXCEEDED:
    case ERROR_NOT_ENOUGH_QUOTA:
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_NOT_READY:
    case ERROR_WRITE_PROTECT:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_DEVICE_REMOVED:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_NO_MEDIA_IN_DRIVE:
    case ERROR_MEDIA_CHANGED:
    case ERROR_IO_DEVICE:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_NETNAME_DELETED:
    case ERROR_UNEXP_NET_ERR:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_SEM_TIMEOUT:
    case ERROR_OPERATION_ABORTED:
    case ERROR_REQUEST_ABORTED:
    case ERROR_CANCELLED:
        return true;
    default:
        return false;
    }
}

OpsManager::~OpsManager() {
    Stop();
}

void OpsManager::SetJournalPath(std::wstring path) {
    if (running_) return;
    journal_path_ = std::move(path);
    LoadRecoveryJournal();
}

void OpsManager::LoadRecoveryJournal() {
    pending_recovery_.clear();
    if (journal_path_.empty()) return;
    std::wstring text;
    if (!ReadUtf8File(journal_path_, text) || json::ExtractInt(text, L"schema", 0) != 1) return;
    for (const auto& object : ExtractObjectArray(text, L"entries")) {
        RecoveryEntry entry;
        if (ParseRecoveryEntry(object, entry)) pending_recovery_.push_back(std::move(entry));
    }
}

RecoverySnapshot OpsManager::PendingRecovery() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RecoverySnapshot result;
    result.entries = pending_recovery_;
    result.has_uncertain_destructive = std::any_of(
        result.entries.begin(), result.entries.end(), [](const RecoveryEntry& entry) {
            return entry.was_active && entry.request.type == OpType::RealDelete;
        });
    return result;
}

bool OpsManager::RetryRecovery() {
    bool all_retryable = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (update_preparing_) return false;
        for (auto& recovery : pending_recovery_) {
            if (!recovery.request.dest_dir.empty())
                recovery_cleanup_roots_.push_back(recovery.request.dest_dir);
            if (recovery.request.type == OpType::RealDelete || recovery.request.type == OpType::RecycleDelete ||
                recovery.request.type == OpType::EmptyRecycle || recovery.request.duplicate_cleanup) {
                all_retryable = false;
                continue;
            }
            QueueItem item;
            item.seq = next_seq_++;
            item.req = std::move(recovery.request);
            queue_.push_back(std::move(item));
        }
        pending_recovery_.clear();
    }
    cv_.notify_all();
    if (notify_) notify_();
    return all_retryable;
}

void OpsManager::DiscardRecovery() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (update_preparing_) return;
        for (const auto& recovery : pending_recovery_) {
            if (!recovery.request.dest_dir.empty())
                recovery_cleanup_roots_.push_back(recovery.request.dest_dir);
        }
        pending_recovery_.clear();
    }
    if (!journal_path_.empty()) DeleteFileW(journal_path_.c_str());
    cv_.notify_all();
}

std::wstring OpsManager::JournalJsonLocked() const {
    std::wstring out = L"{\n  \"schema\":1,\n  \"entries\":[";
    bool first = true;
    auto append = [&](const QueueItem& item, bool active) {
        if (!active && item.cancel_requested) return;
        if (item.req.purge_batch || item.req.copied_move || item.req.lock_retry || item.req.retry_failed_items) return;
        if (item.controlled || item.copy_remainder || item.req.rename_authorized || item.req.generated_output) return; // Session authority must never become path-only recovery requests.
        if (item.req.sources.empty() || item.req.type == OpType::EmptyRecycle ||
            (item.req.type == OpType::RecycleDelete && !item.req.duplicate_cleanup)) return;
        // A phone operation is not resumed after a restart: the device may be
        // gone, and a half-done copy is left for the user to look at.
        if (IsShellTransferRequest(item.req)) return;
        if (!first) out += L",";
        first = false;
        out += L"\n    {\"seq\":" + JsonString(std::to_wstring(item.seq)) +
            L",\"active\":" + (active ? std::wstring(L"true") : std::wstring(L"false")) +
            L",\"type\":" + std::to_wstring(static_cast<int>(item.req.type)) +
            L",\"policy\":" + std::to_wstring(static_cast<int>(item.req.collision_policy)) +
            L",\"undo\":" + (item.req.is_undo ? std::wstring(L"true") : std::wstring(L"false")) +
            L",\"duplicate_cleanup\":" + (item.req.duplicate_cleanup ? std::wstring(L"true") : std::wstring(L"false")) +
            L",\"sources\":" + StringArrayJson(item.req.sources) +
            L",\"dest\":" + JsonString(item.req.dest_dir) +
            L",\"name\":" + JsonString(item.req.new_name) +
            L",\"names\":" + StringArrayJson(item.req.new_names) +
            (item.req.only_if_empty ? std::wstring(L",\"only_if_empty\":true") : std::wstring()) + L"}";
    };
    if (active_item_) append(*active_item_, true);
    for (const auto& lane : lanes_) if (lane.item) append(*lane.item, true);
    for (const auto& item : queue_) append(item, false);
    out += first ? L"]\n}\n" : L"\n  ]\n}\n";
    return out;
}

void OpsManager::PersistJournal() {
    std::lock_guard journal_lock(journal_write_mutex_);
    if (journal_path_.empty()) return;
    std::wstring text;
    bool empty = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        empty = !active_item_ && !AnyLaneBusyLocked() && queue_.empty();
        if (!empty) text = JournalJsonLocked();
    }
    if (empty) DeleteFileW(journal_path_.c_str());
    else WriteUtf8FileAtomic(journal_path_, text);
}

void OpsManager::Start(std::function<void()> notify, bool own_shell_client) {
    if (running_) return;
    own_shell_client_ = own_shell_client;
    notify_ = std::move(notify);
    stopping_ = false;
    running_ = true;
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        menu_running_ = own_shell_client_;
    }
    if (!interactive_child_) {
        native_recycle::EnableBackgroundQuotaCompaction(true);
        native_recycle::SetQuotaCompactionObserver([](const native_recycle::QuotaCompactionEvent& ev) {
            diagnostics::runtime::Event("recycle_quota_compact", {
                {"elapsed_ms", ev.elapsed_ms},
                {"plan_ms", ev.plan_ms},
                {"bin_used_bytes", ev.used_bytes},
                {"bin_used_bytes_upper_bound", ev.used_upper_bound},
                {"victims_planned", ev.victims_planned},
                {"stale_scans", ev.stale_scans},
                {"policy_changed", ev.policy_changed},
                {"freed_bytes", ev.freed_bytes},
                {"victims_removed", ev.victims_removed},
                {"victims_failed", ev.victims_failed},
                {"files_deleted", ev.files_deleted},
                {"first_error", ev.first_error},
                {"stopped", ev.stopped ? 1u : 0u}
            });
        });
        for (size_t index = 0; index < lanes_.size(); ++index) {
            auto executor = std::make_shared<OpsManager>();
            executor->interactive_child_ = true;
            // Each lane draws conflict tokens from its own range, so a choice
            // returns to the lane that asked (ResolveConflict).
            executor->next_conflict_token_ = (uint64_t{1} << 63) | (static_cast<uint64_t>(index) << 56);
            // A lane finishing wakes the scheduler (InteractiveThread) to merge it.
            executor->Start([this] { NotifyStatusChanged(false); cv_.notify_all(); }, false);
            lanes_[index].executor = std::move(executor);
        }
        interactive_thread_ = std::thread([this] { InteractiveThread(); });
    }
    thread_ = std::thread([this] { WorkerThread(); });
#ifndef PULSE_ELEVATED_HOST
    if (own_shell_client_) menu_thread_ = std::thread([this] { MenuThread(); });
    {
        std::lock_guard<std::mutex> lock(open_mutex_);
        open_running_ = own_shell_client_;
    }
    if (own_shell_client_) {
        open_thread_ = std::thread([this] { OpenThread(false); });
        program_thread_ = std::thread([this] { OpenThread(true); });
    }
#endif
}

void OpsManager::Stop() {
    stopping_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [id, task] : external_tasks_) {
            (void)id;
            task.cancelled = true;
            task.status.phase = OpPhase::Cancelling;
        }
    }
    if (!running_) return;
    stopping_ = true;
    item_control_.Cancel();
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        menu_running_ = false;
    }
    menu_cv_.notify_all();
    if (menu_thread_.joinable()) menu_thread_.join();
    {
        std::lock_guard<std::mutex> lock(open_mutex_);
        open_running_ = false;
    }
    open_cv_.notify_all();
    if (open_thread_.joinable()) open_thread_.join();
    if (program_thread_.joinable()) program_thread_.join();
    {
        std::lock_guard lock(open_mutex_);
        archive_open_fallbacks_.clear();
        open_failures_.clear();
        custom_open_fallback_extensions_.clear();
        archive_open_fallback_enabled_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }
    for (const auto& lane : lanes_) {
        if (!lane.executor) continue;
        lane.executor->CancelCurrent();
        std::lock_guard child_lock(lane.executor->mutex_);
        lane.executor->cv_.notify_all();
    }
    uint64_t stopping_task = 0;
    { std::lock_guard lock(mutex_); if (active_item_) stopping_task = active_item_->seq; }
    if (stopping_task) CancelTask(stopping_task);
    else CancelCurrent(); // unblock an in-flight RunShellOp via DONE(cancelled)
    cv_.notify_all();
    done_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (interactive_thread_.joinable()) interactive_thread_.join();
    for (const auto& lane : lanes_) if (lane.executor) lane.executor->Stop();
    if (!interactive_child_) {
        native_recycle::SetQuotaCompactionObserver({});
        native_recycle::ShutdownBackgroundQuotaCompaction();
    }
    std::vector<std::pair<std::function<void(ControlledTransferResult)>, ControlledTransferResult>> rename_notifications;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : queue_) {
            if (!item.open_path.empty()) continue;
            FinishedTask finished;
            if (item.req.delete_report) item.req.delete_report->ready.store(true, std::memory_order_release);
            finished.task_id = item.seq;
            finished.type = item.req.type;
            finished.sources = item.req.sources;
            if (item.controlled) {
                item.controlled->cancelled = true;
                ControlledTransferResult result;
                result.permit_error = extensions::transfer_plan::Error::Cancelled;
                for (const auto& source : item.req.sources) {
                    ControlledTransferItem detail;
                    detail.source = source;
                    detail.state = ControlledTransferState::Cancelled;
                    detail.error = ERROR_CANCELLED;
                    result.items.push_back(std::move(detail));
                }
                item.controlled->status.phase = OpPhase::Failed;
                item.controlled->status.result = result;
                finished.controlled_result = std::move(result);
                RetainControlledLocked(item.controlled);
            }
            if (item.req.rename_completed) {
                ControlledTransferResult result;
                result.error = ERROR_CANCELLED;
                for (size_t i = 0; i < item.req.sources.size(); ++i) {
                    ControlledTransferItem detail;
                    detail.source = item.req.sources[i];
                    if (i < item.req.new_names.size()) detail.destination = JoinPath(ParentOf(detail.source), item.req.new_names[i]);
                    detail.state = ControlledTransferState::Cancelled;
                    detail.error = ERROR_CANCELLED;
                    result.items.push_back(std::move(detail));
                }
                rename_notifications.emplace_back(item.req.rename_completed, std::move(result));
            }
            finished_tasks_.push_back(std::move(finished));
        }
    }
    for (auto& [callback, result] : rename_notifications) callback(std::move(result));
    if (notify_) notify_();
    {
        std::scoped_lock lock(done_mutex_, menu_mutex_);
        shell_request_ids_.clear(); done_results_.clear();
        menu_queue_.clear(); menu_session_by_token_.clear(); menu_token_by_session_.clear();
        ctx_invoke_ids_.clear(); menu_dispatching_ = false;
    }
    PersistJournal();
    // Queued requests were cancelled above. Preserve their recovery journal,
    // but never execute an already-finished task if this manager is restarted.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        interactive_serial_only_.clear();
        primary_target_tree_ = {};
        retained_task_ids_.clear();
        retained_final_statuses_.clear();
        copy_remainders_.clear();
        recent_completions_.clear();
        history_replay_.reset();
    }
}

bool OpsManager::TryPrepareForUpdate(bool continue_shutdown) {
    std::scoped_lock lock(mutex_, menu_mutex_);
    if ((update_preparing_ && !continue_shutdown) || active_item_ || AnyLaneBusyLocked() || !queue_.empty() || !external_tasks_.empty() || status_.active ||
        recovery_cleanup_active_ || !recovery_cleanup_roots_.empty() ||
        menu_dispatching_ || !menu_queue_.empty() || !ctx_invoke_ids_.empty()) return false;
    update_preparing_ = true;
    return true;
}

void OpsManager::CancelUpdatePreparation() {
    std::lock_guard<std::mutex> lock(mutex_);
    update_preparing_ = false;
}

uint64_t OpsManager::Submit(OpRequest req) {
    if (!own_shell_client_ && req.type != OpType::Copy && req.type != OpType::Move &&
        req.type != OpType::Rename && req.type != OpType::RecycleDelete &&
        req.type != OpType::RealDelete && req.type != OpType::CreateFolder &&
        req.type != OpType::CreateTextFile && req.type != OpType::RestoreRecycle) return 0;
    if (!own_shell_client_ && IsShellTransferRequest(req)) return 0;
    QueueItem item;
    if ((req.type == OpType::RealDelete || req.type == OpType::RecycleDelete) &&
        !req.source_versions && !req.duplicate_cleanup && !req.only_if_empty &&
        !req.generated_directory_replay && !IsShellTransferRequest(req)) {
        // The main delete dialog already supplies a snapshot. Other windowed
        // clients (e.g. the picker) must not wait for metadata on their UI thread.
        const HWND owner = UiWindow();
        if (owner && GetWindowThreadProcessId(owner, nullptr) == GetCurrentThreadId()) {
            std::packaged_task<receipt::Snapshot()> capture([paths = req.sources] { return receipt::Capture(paths); });
            item.pending_versions = capture.get_future().share();
            try { std::thread(std::move(capture)).detach(); }
            catch (...) { return 0; }
        } else {
            req.source_versions = receipt::Capture(req.sources);
        }
    }
    item.req = std::move(req);
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (update_preparing_ || stopping_) return 0;
        seq = next_seq_++;
        item.seq = seq;
        queue_.push_back(std::move(item));
        BumpUiRevision();
    }
    if (notify_) notify_();
    cv_.notify_all();
    return seq;
}

bool OpsManager::HasPendingOperations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_item_.has_value() || AnyLaneBusyLocked() || !queue_.empty() || !external_tasks_.empty();
}

uint64_t OpsManager::SubmitControlled(extensions::transfer_plan::ExecutionPermit permit,
                                     extensions::authorization::Registry& registry, bool retain_result) {
    if (!registry.ValidateBinding(permit.Principal())) return 0;
    auto job = std::make_shared<ControlledJob>(std::move(permit), registry);
    QueueItem item;
    item.controlled = job;
    const auto& plan = job->permit.Plan().transfer;
    item.req.type = plan.operation == extensions::transfer_plan::Operation::Move ? OpType::Move : OpType::Copy;
    item.req.dest_dir = plan.target.path;
    for (const auto& source : plan.sources) item.req.sources.push_back(source.path);
    uint64_t id;
    {
        std::lock_guard lock(mutex_);
        if (!running_ || stopping_ || update_preparing_) return 0;
        size_t count = active_item_ && active_item_->controlled ? 1 : 0;
        for (const auto& queued : queue_) if (queued.controlled) ++count;
        if (count >= 32) return 0;
        if (retain_result) {
            const auto same = [&](const std::shared_ptr<ControlledJob>& value) {
                return value && value->retained &&
                    value->permit.Principal().Package() == job->permit.Principal().Package() &&
                    value->permit.Principal().Owner() == job->permit.Principal().Owner();
            };
            size_t retained = active_item_ && same(active_item_->controlled) ? 1 : 0;
            for (const auto& queued : queue_) if (same(queued.controlled)) ++retained;
            for (const auto& finished : controlled_finished_) if (same(finished)) ++retained;
            if (retained >= 32) return 0;
            job->retained = true;
        }
        id = next_seq_++;
        item.seq = id;
        job->status.error = extensions::transfer_plan::Error::None;
        job->status.task_id = id;
        queue_.push_back(std::move(item));
    }
    NotifyStatusChanged();
    cv_.notify_all();
    return id;
}

std::shared_ptr<OpsManager::ControlledJob> OpsManager::FindControlledLocked(uint64_t task_id) const {
    if (active_item_ && active_item_->seq == task_id) return active_item_->controlled;
    for (const auto& item : queue_) if (item.seq == task_id) return item.controlled;
    for (const auto& job : controlled_finished_) if (job->status.task_id == task_id) return job;
    return {};
}

bool OpsManager::OwnsControlled(const ControlledJob& job,
                               const extensions::authorization::PrincipalBinding& expected) const {
    const auto& original = job.permit.Principal();
    return original.Package() == expected.Package() && original.Owner() == expected.Owner() &&
        job.registry.ValidateBinding(original) && job.registry.ValidateBinding(expected);
}

ControlledTaskStatus OpsManager::QueryControlled(uint64_t task_id,
    const extensions::authorization::PrincipalBinding& expected) const {
    std::lock_guard lock(mutex_);
    const auto job = FindControlledLocked(task_id);
    if (!job || !OwnsControlled(*job, expected)) return {};
    auto result = job->status;
    result.cancel_requested = job->cancelled.load();
    if (status_.task_id == task_id) result.progress = status_;
    result.progress.task_id = task_id;
    result.progress.phase = result.phase;
    result.progress.can_pause = false;
    return result;
}

bool OpsManager::CancelControlled(uint64_t task_id,
    const extensions::authorization::PrincipalBinding& expected) {
    {
        std::lock_guard lock(mutex_);
        const auto job = FindControlledLocked(task_id);
        if (!job || job->status.result || !OwnsControlled(*job, expected)) return false;
        job->cancelled = true;
        job->status.phase = OpPhase::Cancelling;
        if (status_.active && status_.task_id == task_id) status_.phase = OpPhase::Cancelling;
    }
    NotifyStatusChanged();
    cv_.notify_all();
    return true;
}

void OpsManager::RetainControlledLocked(const std::shared_ptr<ControlledJob>& job) {
    controlled_finished_.push_back(job);
    TrimControlledLocked();
}

void OpsManager::TrimControlledLocked() {
    size_t ordinary = static_cast<size_t>(std::count_if(controlled_finished_.begin(), controlled_finished_.end(),
        [](const auto& job) { return !job->retained; }));
    for (auto at = controlled_finished_.begin(); at != controlled_finished_.end() && ordinary > 16;) {
        if (!(*at)->retained) {
            at = controlled_finished_.erase(at);
            --ordinary;
        } else ++at;
    }
}

bool OpsManager::ReleaseControlled(uint64_t task_id,
    const extensions::authorization::PrincipalBinding& expected) {
    std::lock_guard lock(mutex_);
    const auto job = FindControlledLocked(task_id);
    // Cleanup remains possible after revocation, but never across package/owner identities.
    if (!job || job->permit.Principal().Package() != expected.Package() ||
        job->permit.Principal().Owner() != expected.Owner()) return false;
    job->retained = false;
    if (job->status.result) {
        const auto at = std::find(controlled_finished_.begin(), controlled_finished_.end(), job);
        if (at != controlled_finished_.end()) controlled_finished_.erase(at);
    }
    return true;
}

void OpsManager::RunControlled(const std::shared_ptr<ControlledJob>& job, uint64_t task_id) {
    auto probe = test::TakeControlledTransferProbe();
    const auto& plan = job->permit.Plan().transfer;
    uint64_t total = 0;
    bool overflow = false;
    for (const auto& source : plan.sources) {
        if (source.identity.size > (std::numeric_limits<uint64_t>::max)() - total) { overflow = true; break; }
        total += source.identity.size;
    }
    if (overflow) total = 0;
    {
        std::lock_guard lock(mutex_);
        job->status.phase = job->cancelled ? OpPhase::Cancelling : OpPhase::Running;
    }
    SetStatus([&](OpStatus& st) {
        const auto completed = st.completed_ops;
        st = {};
        st.completed_ops = completed;
        st.task_id = task_id; st.active = true; st.can_pause = false;
        st.type = plan.operation == extensions::transfer_plan::Operation::Move ? OpType::Move : OpType::Copy;
        st.phase = job->cancelled ? OpPhase::Cancelling : OpPhase::Running;
        st.total_items = plan.sources.size(); st.total_bytes = total; st.speed_basis = OpSpeedBasis::Bytes;
        st.destination_dir = plan.target.path; st.destination_label = FileName(plan.target.path);
        st.summary = ProgressSummary(st.type, plan.sources.size());
    });
    std::vector<uint64_t> bytes(plan.sources.size());
    ControlledTransferResult result;
    if (overflow) {
        result.permit_error = extensions::transfer_plan::Error::InvalidDraft;
        result.error = ERROR_ARITHMETIC_OVERFLOW;
    } else result = ExecuteControlledTransfer(job->permit, job->registry, job->permit.Principal(), job->cancelled,
        [&](const ControlledTransferProgress& progress) {
            if (progress.item >= bytes.size()) return;
            bytes[progress.item] = (std::min)(progress.bytes, plan.sources[progress.item].identity.size);
            uint64_t transferred = 0;
            for (const auto value : bytes) transferred += value;
            SetProgressStatus([&](OpStatus& st) {
                st.transferred_bytes = transferred;
                st.current_item = plan.sources[progress.item].path;
                st.percent = total ? static_cast<float>(100.0 * static_cast<double>(transferred) / static_cast<double>(total)) : 0.0f;
            });
            if (probe) {
                auto checkpoint = std::exchange(probe, {});
                checkpoint(task_id);
            }
        });
    CompletedOperation completed;
    completed.task_id = task_id;
    completed.type = plan.operation == extensions::transfer_plan::Operation::Move ? OpType::Move : OpType::Copy;
    completed.refresh_only = true;
    completed.refresh_directories.push_back(plan.target.path);
    uint64_t completed_count = 0;
    uint64_t retained_count = 0;
    DWORD error = result.error;
    for (const auto& item : result.items) {
        if (!error && item.error) error = item.error;
        if (!error && item.cleanup_error) error = item.cleanup_error;
        if (item.state == ControlledTransferState::DestinationCommittedSourceRetained) ++retained_count;
        if (item.state == ControlledTransferState::Copied || item.state == ControlledTransferState::Moved ||
            item.state == ControlledTransferState::DestinationCommittedSourceRetained) {
            completed.destinations.push_back(item.destination);
            completed.refresh_directories.push_back(ParentOf(item.source));
        }
        if (item.state == ControlledTransferState::Moved) moved_sources_.push_back(item.source);
        if (item.state == ControlledTransferState::Copied || item.state == ControlledTransferState::Moved) ++completed_count;
    }
    SetStatus([&](OpStatus& st) {
        st.active = false; st.phase = result.complete ? OpPhase::Completed : OpPhase::Failed;
        st.completed_ops++; st.completed_items = completed_count;
        if (result.complete) st.percent = 100.0f;
        st.bytes_per_second = 0; st.eta_seconds = 0;
        st.summary = std::wstring(OpVerb(st.type)) + l10n::Get(result.complete ? l10n::StringId::Completed : l10n::StringId::Failed).c_str();
        if (!result.complete) {
            st.last_error = l10n::Get(l10n::StringId::ExtensionTransferPartialSummary);
            const auto replace = [&](std::wstring_view key, uint64_t value) {
                const auto at = st.last_error.find(key);
                if (at != std::wstring::npos) st.last_error.replace(at, key.size(), std::to_wstring(value));
            };
            replace(L"{completed}", completed_count);
            replace(L"{retained}", retained_count);
            replace(L"{pending}", plan.sources.size() - completed_count - retained_count);
            replace(L"{error}", error ? error : result.permit_error == extensions::transfer_plan::Error::None
                ? ERROR_CANCELLED : ERROR_ACCESS_DENIED);
        }
    });
    {
        std::lock_guard lock(mutex_);
        job->status.phase = result.complete ? OpPhase::Completed : OpPhase::Failed;
        job->status.progress = status_;
        job->status.result = std::move(result);
        if (!completed.destinations.empty()) completions_.push_back(std::move(completed));
    }
}

void OpsManager::SetCustomOpenFallbackExtensions(std::vector<std::wstring> extensions) {
    std::lock_guard lock(open_mutex_);
    custom_open_fallback_extensions_ = std::move(extensions);
}

std::vector<std::wstring> OpsManager::TakeArchiveOpenFallbacks() {
    std::lock_guard lock(open_mutex_);
    std::vector<std::wstring> result;
    result.swap(archive_open_fallbacks_);
    return result;
}

namespace {
// "拒绝访问。 (5)": the system text without its line break, then the code.
std::wstring SystemErrorText(DWORD error) {
    wchar_t text[512]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
        error, 0, text, ARRAYSIZE(text), nullptr);
    std::wstring detail = text;
    while (!detail.empty() && (detail.back() == L'\r' || detail.back() == L'\n' || detail.back() == L' '))
        detail.pop_back();
    if (!detail.empty()) detail += L" ";
    return detail + L"(" + std::to_wstring(error) + L")";
}
} // namespace

std::vector<OpsManager::OpenFailure> OpsManager::TakeOpenFailures() {
    std::lock_guard lock(open_mutex_);
    std::vector<OpenFailure> result;
    result.swap(open_failures_);
    return result;
}

bool OpsManager::HasOpenFailures() const {
    std::lock_guard lock(open_mutex_);
    return !open_failures_.empty();
}

void OpsManager::QueueOpenFailure(OpenFailure failure) {
    if (!notify_) {
        // No window to tell (tests, early start): the plain box as before.
        const std::wstring message = failure.title + L"\n" +
            (failure.path.empty() ? std::wstring() : failure.path + L"\n") + failure.detail;
        MessageBoxW(nullptr, message.c_str(), L"Pulse", MB_OK | MB_ICONERROR);
        return;
    }
    {
        std::lock_guard lock(open_mutex_);
        if (open_failures_.size() >= 32) return;
        open_failures_.push_back(std::move(failure));
    }
    notify_();
}

void OpsManager::OpenWith(const std::wstring& path, bool allow_archive_fallback) {
    QueueItem item;
    item.allow_archive_fallback = allow_archive_fallback;
    item.open_path = path;
    // Some registered defaults expose "edit" or a delegated default action.
    // Leave the verb empty so Windows selects the association's default.
    EnqueueOpen(std::move(item));
}

void OpsManager::ShowProperties(const std::wstring& path) {
    ExecuteVerb(path, L"properties");
}

void OpsManager::ShowProperties(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return;
    if (paths.size() == 1) {
        ShowProperties(paths.front());
        return;
    }
    QueueItem item;
    item.open_path = paths.front();
    item.open_paths = paths;
    item.open_verb = L"properties";
    EnqueueOpen(std::move(item));
}

void OpsManager::ExecuteVerb(const std::wstring& path, const std::wstring& verb) {
    QueueItem item;
    item.open_path = path;
    item.open_verb = verb;
    // 打开方式… / 属性 are interactive dialogs: they must answer the click even
    // when a slow open is still in flight, so they go to the front of the queue.
    EnqueueOpen(std::move(item), true);
}

void OpsManager::OpenWithApp(const std::wstring& app_exe, const std::wstring& file) {
    QueueItem item;
    item.open_path = ParentOf(file);      // lpDirectory
    item.open_file = app_exe;
    item.open_verb = L"open";
    item.open_args = L"\"" + pulse::path::StripExtendedPathPrefix(file) + L"\"";
    EnqueueOpen(std::move(item));
}

void OpsManager::ExecuteCommand(const std::wstring& command, const std::wstring& path) {
    std::wstring expanded = ExpandShellCommand(command, path);
    if (expanded.empty()) return;
    QueueItem item;
    item.open_path = ParentOf(path);
    item.open_file = expanded;
    item.open_verb = L"__cmdline";
    EnqueueOpen(std::move(item));
}

void OpsManager::CreateShellNew(const std::wstring& directory, const std::wstring& stem,
                                const std::wstring& extension, const std::wstring& command) {
    QueueItem item;
    item.open_path = directory;
    item.open_verb = L"__shell_new";
    item.open_args = command;
    item.open_paths = {stem, extension};
    EnqueueOpen(std::move(item), true);
}

void OpsManager::OpenTerminal(const std::wstring& dir) {
    QueueItem item;
    item.open_path = dir;
    item.open_file = L"wt.exe";
    item.open_verb = L"__open_terminal";  // with the PowerShell / cmd fallback
    item.open_args = TerminalCommandLine(dir);
    EnqueueOpen(std::move(item));
}

void OpsManager::OpenProgramIn(const std::wstring& exe, const std::wstring& dir,
                               const std::wstring& args) {
    if (exe.empty()) return;
    QueueItem item;
    item.open_path = dir;      // lpDirectory
    item.open_file = exe;
    item.open_verb = L"open";
    if (_wcsicmp(exe.c_str(), L"wt.exe") == 0) {
        item.open_verb = L"__terminal";
        item.open_args = TerminalCommandLine(dir);
        if (!args.empty()) item.open_args += L" " + args;
    } else {
        item.open_args = args;
    }
    EnqueueOpen(std::move(item));
}

void OpsManager::OpenShortcutProgram(const std::wstring& lnk, const std::wstring& program,
                                     const std::wstring& args) {
    if (lnk.empty() || program.empty()) return;
    QueueItem item;
    item.open_path = lnk;      // read on the open thread, then the start-in folder
    item.open_file = program;
    item.open_verb = L"__shortcut";
    item.open_args = args;
    EnqueueOpen(std::move(item));
}

OpsManager::QueueItem* OpsManager::CurrentTransferLocked() {
    QueueItem* item = active_item_ ? &*active_item_ : queue_.empty() ? nullptr : &queue_.front();
    return item && !item->controlled && item->open_path.empty() &&
        (item->req.type == OpType::Copy || item->req.type == OpType::Move) ? item : nullptr;
}

bool OpsManager::SkipCurrentItem(uint64_t task, uint64_t token) {
    if (auto executor = InteractiveExecutor(task)) return executor->SkipCurrentItem(task, token);
    const bool accepted = item_control_.Skip(task, token);
    diagnostics::runtime::Event("operation_skip_requested", {{"task", task}, {"token", token}, {"accepted", accepted}});
    if (accepted) {
        {
            std::scoped_lock lock(mutex_, transfer_control_mutex_);
            if (status_.task_id == task) {
                transfer_pause_.store(false);
                status_.pause_requested = false;
                if (auto* item = CurrentTransferLocked(); item && item->seq == task) item->transfer_paused = false;
            }
        }
        transfer_control_cv_.notify_all();
        SetStatus([&](OpStatus& status) {
            if (status.task_id == task && status.current_item_token == token) status.current_item_token = 0;
        });
    }
    return accepted;
}

void OpsManager::CancelCurrent() {
    if (auto executor = PresentedInteractiveExecutor()) { executor->CancelCurrent(); return; }
    uint64_t external = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_item_ && !AnyLaneBusyLocked() && queue_.empty() && !external_tasks_.empty()) external = external_tasks_.begin()->first;
    }
    if (external) { CancelTask(external); return; }
    bool controlled = false;
    bool transfer = false;
    uint64_t task = 0;
    {
        // The same locks protect request-owned state, engine initialization and
        // pause wait predicates. No startup store can erase an accepted command.
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        auto* current = active_item_ ? &*active_item_ : queue_.empty() ? nullptr : &queue_.front();
        if (current && current->controlled) {
            current->controlled->cancelled = true;
            current->controlled->status.phase = OpPhase::Cancelling;
            if (status_.active && status_.task_id == current->seq) status_.phase = OpPhase::Cancelling;
            controlled = true;
        } else {
            if (current) {
                current->cancel_requested = true;
                shell_cancel_requested_ = true;
            }
            if (auto* item = CurrentTransferLocked()) {
                item->transfer_cancelled = true;
                item->transfer_paused = false;
                task = item->seq;
                transfer = true;
            }
            if (transfer_active_.load()) {
                transfer_cancel_.store(true);
                item_control_.Cancel();
                transfer_pause_.store(false);
                if (!task) task = status_.task_id;
                transfer = true;
            }
            }
    }
    if (controlled) { NotifyStatusChanged(); return; }
    if (transfer) {
        transfer_control_cv_.notify_all();
        SetStatus([&](OpStatus& status) {
            status.pause_requested = false;
            if (status.active && status.task_id == task) status.phase = OpPhase::Cancelling;
        });
    }
    uint32_t id = current_req_id_.load();
    if (id != 0) ipc::ShellClient::Instance().Cancel(id);
}

std::optional<OpStatus> OpsManager::QueryTask(uint64_t task_id) const {
    if (!task_id) return std::nullopt;
    if (auto executor = InteractiveExecutor(task_id)) { if (auto result = executor->QueryTask(task_id)) return result; }
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto task = external_tasks_.find(task_id); task != external_tasks_.end()) return task->second.status;
    for (const auto& final : external_finals_) if (final.task_id == task_id) return final;
    if (const auto retained = retained_final_statuses_.find(task_id); retained != retained_final_statuses_.end())
        return retained->second;
    if (active_item_ && active_item_->seq == task_id) {
        OpStatus result = status_;
        if (result.task_id != task_id) {
            result = {};
            result.active = true;
            result.type = active_item_->req.type;
            result.phase = OpPhase::Queued;
            result.task_id = task_id;
            result.total_items = active_item_->req.sources.size();
        }
        return result;
    }
    for (const auto& item : queue_) {
        if (item.seq != task_id) continue;
        OpStatus result;
        result.active = true;
        result.type = item.req.type;
        result.phase = OpPhase::Queued;
        result.task_id = task_id;
        result.total_items = item.req.sources.size();
        return result;
    }
    for (auto it = final_statuses_.rbegin(); it != final_statuses_.rend(); ++it)
        if (it->task_id == task_id) return *it;
    return std::nullopt;
}

bool OpsManager::RetainTask(uint64_t task_id) {
    if (!task_id) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const bool known = (active_item_ && active_item_->seq == task_id) ||
        std::any_of(lanes_.begin(), lanes_.end(), [task_id](const Lane& lane) { return lane.item && lane.item->seq == task_id; }) ||
        std::any_of(queue_.begin(), queue_.end(), [task_id](const QueueItem& item) { return item.seq == task_id; }) ||
        std::any_of(final_statuses_.begin(), final_statuses_.end(),
            [task_id](const OpStatus& status) { return status.task_id == task_id; }) ||
        retained_final_statuses_.contains(task_id);
    if (!known) return false;
    retained_task_ids_.insert(task_id);
    if (const auto final = std::find_if(final_statuses_.begin(), final_statuses_.end(),
            [task_id](const OpStatus& status) { return status.task_id == task_id; }); final != final_statuses_.end())
        retained_final_statuses_.insert_or_assign(task_id, *final);
    return true;
}

void OpsManager::ReleaseTask(uint64_t task_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    retained_task_ids_.erase(task_id);
    retained_final_statuses_.erase(task_id);
}

bool OpsManager::CancelTask(uint64_t task_id) {
    if (auto executor = InteractiveExecutor(task_id)) return executor->CancelTask(task_id);
    if (!task_id) return false;
    bool external = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto task = external_tasks_.find(task_id); task != external_tasks_.end()) {
            task->second.cancelled = true;
            task->second.status.phase = OpPhase::Cancelling;
            external = true;
        }
        for (const auto& final : external_finals_) if (final.task_id == task_id) return false;
    }
    if (external) { NotifyStatusChanged(); return true; }
    bool controlled = false;
    bool active = false;
    uint64_t transfer_task = 0;
    uint32_t shell_request = 0;
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        QueueItem* target = nullptr;
        if (active_item_ && active_item_->seq == task_id) {
            target = &*active_item_;
            active = true;
        } else {
            const auto queued = std::find_if(queue_.begin(), queue_.end(),
                [task_id](const QueueItem& item) { return item.seq == task_id; });
            if (queued != queue_.end()) target = &*queued;
        }
        if (!target) return false;
        if (target->controlled) {
            if (target->controlled->status.result) return false;
            target->controlled->cancelled = true;
            target->controlled->status.phase = OpPhase::Cancelling;
            if (active && status_.active && status_.task_id == task_id)
                status_.phase = OpPhase::Cancelling;
            controlled = true;
        } else {
            target->cancel_requested = true;
            // Still queued: a transfer reads only this flag when it starts, so
            // without it the cancelled copy or move would run once its turn came.
            if (!active) {
                // A cancelled queued delete has no completed items. Publish here
                // even when the scheduler retires it without starting a worker.
                if (auto report = std::move(target->req.delete_report))
                    report->ready.store(true, std::memory_order_release);
                target->transfer_cancelled = true;
                target->transfer_paused = false;
                queued_cancel_pending_ = true;
                BumpUiRevision();
            }
            if (active) {
                shell_cancel_requested_ = true;
                shell_request = current_req_id_.load();
                if (auto* transfer = CurrentTransferLocked(); transfer && transfer->seq == task_id) {
                    transfer->transfer_cancelled = true;
                    transfer->transfer_paused = false;
                    transfer_task = task_id;
                }
                if (transfer_active_.load()) {
                    transfer_cancel_.store(true);
                    item_control_.Cancel();
                    transfer_pause_.store(false);
                    if (!transfer_task) transfer_task = task_id;
                }
            }
        }
    }
    if (controlled) {
        NotifyStatusChanged();
        return true;
    }
    if (transfer_task) {
        transfer_control_cv_.notify_all();
        SetStatus([&](OpStatus& status) {
            if (status.active && status.task_id == task_id) {
                status.pause_requested = false;
                status.phase = OpPhase::Cancelling;
            }
        });
    }
    if (shell_request) ipc::ShellClient::Instance().Cancel(shell_request);
    cv_.notify_all();
    return true;
}

void OpsManager::PauseCurrent() { PauseTask(Status().task_id); }

bool OpsManager::PauseTask(uint64_t task_id) {
    if (!task_id) return false;
    if (auto executor = InteractiveExecutor(task_id)) return executor->PauseTask(task_id);
    if (SetQueuedPaused(task_id, true)) return true;
    bool requested = false;
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        // Taken by the worker, transfer not started yet: it reads this flag when it starts.
        if (active_item_ && active_item_->seq == task_id && !transfer_active_.load() &&
            status_.task_id != task_id && !active_item_->transfer_cancelled && !active_item_->cancel_requested) {
            active_item_->transfer_paused = true;
            return true;
        }
        auto* current = CurrentTransferLocked();
        if (!active_item_ || !current || current->seq != task_id || current->transfer_cancelled ||
            !status_.active || status_.task_id != task_id || transfer_cancel_.load()) return false;
        if (auto* item = CurrentTransferLocked(); item && !item->transfer_cancelled)
            item->transfer_paused = true;
        if (transfer_active_.load() && !transfer_cancel_.load()) {
            transfer_pause_.store(true);
            // Shown at once: a buffered write can sit in the cache manager's
            // dirty-page throttle for seconds before the next progress callback
            // reaches the pause check.
            requested = status_.active && !status_.pause_requested;
            if (requested) status_.pause_requested = true;
        }
    }
    if (requested) NotifyStatusChanged();
    return true;
}

void OpsManager::ResumeCurrent() { ResumeTask(Status().task_id); }

bool OpsManager::ResumeTask(uint64_t task_id) {
    if (!task_id) return false;
    if (auto executor = InteractiveExecutor(task_id)) return executor->ResumeTask(task_id);
    if (SetQueuedPaused(task_id, false)) return true;
    bool changed = false;
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        if (active_item_ && active_item_->seq == task_id && !transfer_active_.load() && status_.task_id != task_id) {
            active_item_->transfer_paused = false;
            return true;
        }
        auto* current = CurrentTransferLocked();
        if (!active_item_ || !current || current->seq != task_id || current->transfer_cancelled ||
            !status_.active || status_.task_id != task_id || transfer_cancel_.load()) return false;
        if (auto* item = CurrentTransferLocked()) item->transfer_paused = false;
        if (transfer_active_.load()) transfer_pause_.store(false);
        changed = status_.pause_requested;
        status_.pause_requested = false;
    }
    transfer_control_cv_.notify_all();
    if (changed) NotifyStatusChanged();
    return true;
}

// A copy, move or delete still waiting in the queue (not the one the main
// worker is taking): paused, it does not take a lane, and starts paused if
// the main worker reaches it first.
bool OpsManager::SetQueuedPaused(uint64_t task_id, bool paused) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_item_ && active_item_->seq == task_id) return false;
        const auto it = std::find_if(queue_.begin(), queue_.end(), [&](const QueueItem& item) { return item.seq == task_id; });
        if (it == queue_.end() || it->cancel_requested || !it->open_path.empty() || !it->open_paths.empty()) return false;
        if (it->transfer_paused == paused) return true;
        it->transfer_paused = paused;
        interactive_serial_only_.erase(task_id);
        BumpUiRevision();
    }
    cv_.notify_all();
    NotifyStatusChanged();
    return true;
}

std::optional<ConflictItemInfo> OpsManager::PendingConflict() const {
    if (auto executor = PresentedInteractiveExecutor()) return executor->PendingConflict();
    std::lock_guard<std::mutex> lock(transfer_control_mutex_);
    return pending_conflict_;
}

void OpsManager::ResolveConflict(uint64_t token, ConflictChoice choice, bool apply_to_all) {
    if (token & (uint64_t{1} << 63)) {
        const size_t index = static_cast<size_t>((token >> 56) & 0x7F);
        if (index < lanes_.size() && lanes_[index].executor) {
            lanes_[index].executor->ResolveConflict(token, choice, apply_to_all);
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lock(transfer_control_mutex_);
        if (!pending_conflict_ || pending_conflict_->token != token) return;
        diagnostics::runtime::Event("operation_conflict_resolved", {{"task", pending_conflict_->task_id},
            {"token", token}, {"choice", static_cast<uint64_t>(choice)}, {"apply_all", apply_to_all}});
        resolved_conflict_token_ = token;
        resolved_conflict_choice_ = choice;
        resolved_conflict_apply_all_ = apply_to_all;
    }
    transfer_control_cv_.notify_all();
}

// --- Locked items (B站 #12) ---------------------------------------------------
// Runs on the ops worker after a failed delete/move/copy. Restart Manager may
// take a moment, which is why this never happens on the UI thread.
LockReport OpsManager::ProbeLock(const OpRequest& req, uint64_t task_id, HRESULT hr,
                                 const std::wstring& error) {
    LockReport report;
    const bool lockable = req.type == OpType::Copy || req.type == OpType::Move
        || req.type == OpType::RecycleDelete || req.type == OpType::RealDelete
        || req.type == OpType::Rename;
    if (lockable) {
        report = ProbeLockFailure(hr, error, req.sources, CurrentModuleDirectory());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (report.Empty()) {
        lock_retries_.erase(task_id);
        report.path.clear();
        return report;
    }
    LockRetry retry;
    retry.task_id = task_id;
    retry.req = req;
    retry.req.close_first.clear();
    retry.owners = report.owners;
    retry.path = report.path;
    lock_retries_.insert_or_assign(task_id, std::move(retry));
    while (lock_retries_.size() > 16) lock_retries_.erase(lock_retries_.begin());
    return report;
}

namespace {
bool IsSkippableSource(const OpRequest& req, const std::wstring& path) {
    if (req.sources.size() < 2 || path.empty()) return false;
    if (req.type == OpType::Rename || req.type == OpType::BatchRename) return false;
    return std::any_of(req.sources.begin(), req.sources.end(), [&](const std::wstring& source) {
        return _wcsicmp(source.c_str(), path.c_str()) == 0;
    });
}
}

bool OpsManager::CanSkipLockedItem(uint64_t task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = lock_retries_.find(task_id);
    return found != lock_retries_.end() && IsSkippableSource(found->second.req, found->second.path);
}

bool OpsManager::RetryLockedOperation(uint64_t task_id, bool close_owners, bool skip_item) {
    OpRequest req;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = lock_retries_.find(task_id);
        if (!running_ || stopping_ || update_preparing_ || found == lock_retries_.end()) return false;
        auto& retry = found->second;
        if (skip_item && !IsSkippableSource(retry.req, retry.path)) return false;
        req = std::move(retry.req);
        if (req.collision_policy == CollisionPolicy::Replace) req.collision_policy = CollisionPolicy::System;
        req.lock_retry = true;
        if (skip_item) {
            const std::wstring skipped = retry.path;
            std::erase_if(req.sources, [&](const std::wstring& source) {
                return _wcsicmp(source.c_str(), skipped.c_str()) == 0;
            });
            close_owners = false;
        }
        if (close_owners) {
            for (const auto& owner : retry.owners)
                if (owner.closable) req.close_first.push_back(owner);
        }
        QueueItem item;
        item.seq = next_seq_++;
        item.req = std::move(req);
        queue_.push_back(std::move(item));
        lock_retries_.erase(found);
        std::erase_if(failed_retries_, [task_id](const auto& entry) { return entry.task_id == task_id; });
        BumpUiRevision();
    }
    if (notify_) notify_();
    cv_.notify_all();
    return true;
}

std::optional<OpStatus> OpsManager::FinalStatus(uint64_t task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& final : external_finals_) if (final.task_id == task_id) return final;
    for (auto it = final_statuses_.rbegin(); it != final_statuses_.rend(); ++it)
        if (it->task_id == task_id) return *it;
    return std::nullopt;
}

std::vector<OpStatus> OpsManager::RecentStatuses() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<OpStatus> results(final_statuses_.rbegin(), final_statuses_.rend());
    results.insert(results.end(), external_finals_.rbegin(), external_finals_.rend());
    std::stable_sort(results.begin(), results.end(), [](const OpStatus& a, const OpStatus& b) { return a.terminal_sequence > b.terminal_sequence; });
    return results;
}

bool OpsManager::CanRetryCopyRemainder(uint64_t task_id) const {
    std::lock_guard lock(mutex_);
    return running_ && !stopping_ && !update_preparing_ &&
        std::any_of(copy_remainders_.begin(), copy_remainders_.end(),
                    [&](const auto& retry) { return retry.first == task_id; });
}

uint64_t OpsManager::RetryCopyRemainder(uint64_t task_id) {
    uint64_t seq = 0;
    {
        std::lock_guard lock(mutex_);
        if (!running_ || stopping_ || update_preparing_) return 0;
        const auto known = std::find_if(copy_remainders_.begin(), copy_remainders_.end(),
            [&](const auto& retry) { return retry.first == task_id; });
        if (known == copy_remainders_.end()) return 0;
        QueueItem item;
        item.copy_remainder = known->second;
        item.req.type = OpType::Copy;
        item.req.sources = item.copy_remainder->sources;
        item.req.dest_dir = item.copy_remainder->directory;
        // Previous "replace all" never authorizes overwriting files now
        // present at the target, including ones created after interruption.
        item.req.collision_policy = CollisionPolicy::System;
        item.seq = seq = next_seq_++;
        queue_.push_back(std::move(item));
        copy_remainders_.erase(known);
        BumpUiRevision();
    }
    if (notify_) notify_();
    cv_.notify_all();
    return seq;
}

std::vector<OpsManager::RetrySpawn> OpsManager::RetryFailedItems(uint64_t task_id,
                                                                const std::vector<size_t>& indices) {
    std::vector<OpRequest> requests;
    std::vector<RetrySpawn> spawns;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto retry = std::find_if(failed_retries_.begin(), failed_retries_.end(),
            [&](const FailedItemsRetry& known) { return known.task_id == task_id; });
        if (!running_ || stopping_ || update_preparing_ || retry == failed_retries_.end()) return {};
        const auto& failures = retry->failures;
        std::vector<size_t> chosen = indices;
        if (chosen.empty())
            for (size_t i = 0; i < failures.size(); ++i) chosen.push_back(i);
        // Each item goes back to the folder it was meant for, under the name
        // it was meant to have; items for one folder under their own names
        // share a request. A delete's items all share one.
        const bool deleting = retry->req.type == OpType::RecycleDelete || retry->req.type == OpType::RealDelete;
        for (size_t i : chosen) {
            if (i >= failures.size()) continue;
            const OpFailure& failed = failures[i];
            if (failed.source.empty()) continue;
            if (deleting) {
                if (requests.empty()) {
                    OpRequest request = retry->req;
                    request.sources.clear();
                    request.lock_retry = false;
                    request.close_first.clear();
                    request.is_undo = false;
                    request.undo_group = 0;
                    requests.push_back(std::move(request));
                    spawns.push_back({0, {}});
                }
                requests.front().sources.push_back(failed.source);
                spawns.front().items.push_back(i);
                continue;
            }
            if (failed.destination.empty()) continue;
            const std::wstring folder = ParentOf(failed.destination);
            const bool renamed = _wcsicmp(FileName(failed.source).c_str(),
                                          FileName(failed.destination).c_str()) != 0;
            size_t shared = requests.size();
            if (!renamed && !failed.copied_move) {
                for (size_t r = 0; r < requests.size(); ++r)
                    if (!requests[r].copied_move && requests[r].new_name.empty() && _wcsicmp(requests[r].dest_dir.c_str(), folder.c_str()) == 0)
                        shared = r;
            }
            if (shared < requests.size()) {
                auto& sources = requests[shared].sources;
                if (std::none_of(sources.begin(), sources.end(), [&](const std::wstring& known) {
                        return _wcsicmp(known.c_str(), failed.source.c_str()) == 0; }))
                    sources.push_back(failed.source);
                spawns[shared].items.push_back(i);
                continue;
            }
            OpRequest request = retry->req;
            request.sources = {failed.source};
            request.copied_move = failed.copied_move;
            request.dest_dir = folder;
            request.new_name = renamed ? FileName(failed.destination) : std::wstring{};
            request.lock_retry = false;
            request.close_first.clear();
            request.is_undo = false;
            request.undo_group = 0;
            requests.push_back(std::move(request));
            spawns.push_back({0, {i}});
        }
        if (requests.empty()) return {};
        for (size_t r = 0; r < requests.size(); ++r) {
            auto& request = requests[r];
            request.retry_failed_items = true;
            if (request.collision_policy == CollisionPolicy::Replace) request.collision_policy = CollisionPolicy::System;
            QueueItem item;
            spawns[r].task_id = item.seq = next_seq_++;
            item.req = std::move(request);
            queue_.push_back(std::move(item));
        }
        if (indices.empty()) failed_retries_.erase(retry);
        lock_retries_.erase(task_id);
        BumpUiRevision();
    }
    if (notify_) notify_();
    cv_.notify_all();
    return spawns;
}

// Both retry entry points must still refer to the objects that failed. A
// missing source is not proof that a move reached its intended destination.
bool OpsManager::PrepareLockRetry(OpRequest& req, uint64_t task_id) {
    const std::vector<LockOwner> owners = std::move(req.close_first);
    req.close_first.clear();
    const auto check_sources = [&]() -> std::wstring {
        for (const auto& source : req.sources) {
            const auto* expected = receipt::Find(req.source_versions, source);
            if (!expected || !expected->Same(receipt::Read(source)))
                return Win32Message(ERROR_FILE_INVALID) + L" | " + source;
        }
        return {};
    };
    std::wstring failure = check_sources();
    bool owner_failure = false;
    if (!owners.empty() && failure.empty()) {
        SetStatus([&](OpStatus& st) {
            st.active = true;
            st.type = req.type;
            st.task_id = task_id;
            st.phase = OpPhase::Running;
            st.percent = -1.0f;
            st.summary = l10n::Get(l10n::StringId::EndingTheProcessesThatAreUsingTheFiles).c_str();
            st.last_error.clear();
            st.last_error_hr = S_OK;
            st.locked_path.clear();
            st.lock_owners.clear();
        });
    }
    for (const auto& owner : owners) {
        if (!failure.empty()) break;
        DWORD error = ERROR_SUCCESS;
        const CloseOwnerResult result = CloseLockOwner(owner, 5000, &error);
        if (result == CloseOwnerResult::Closed || result == CloseOwnerResult::AlreadyGone) continue;
        owner_failure = true;
        failure = l10n::Get(l10n::StringId::CouldNotEndProcess).c_str() + DescribeLockOwner(owner);
        if (result == CloseOwnerResult::TimedOut) failure += l10n::Get(l10n::StringId::TheProcessDidNotExitInTime).c_str();
        else if (error != ERROR_SUCCESS) failure += L" | " + Win32Message(error);
        break;
    }
    if (!owners.empty() && failure.empty()) failure = check_sources();
    if (failure.empty()) return true;
    SetStatus([&](OpStatus& st) {
        st.active = false;
        st.type = req.type;
        st.task_id = task_id;
        st.current_item.clear();
        st.locked_path.clear();
        st.lock_owners.clear();
        st.bytes_per_second = st.peak_bytes_per_second = 0.0;
        st.items_per_second = st.peak_items_per_second = 0.0;
        st.speed_basis = SpeedBasisFor(req.type);
        st.eta_seconds = 0;
        st.completed_ops++;
        st.phase = OpPhase::Failed;
        st.percent = -1.0f;
        st.failures.clear();
        st.failed_items = 0;
        st.completed_items = 0;
        st.total_items = req.sources.size();
        st.last_error = failure;
        st.last_error_hr = owner_failure ? E_FAIL : HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
        st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Failed).c_str();
    });
    return false;
}

OpStatus OpsManager::ExecutionStatus() const {
    std::lock_guard lock(mutex_);
    return status_;
}

OpStatus OpsManager::StatusLocked() const {
    if (status_.active || active_item_ || AnyLaneBusyLocked() || !queue_.empty()) {
        // A plugin task waiting on this operation (its staged output being written) stands
        // in for it, so one window shows both steps. Permission prompts stay the operation's.
        if (status_.active && status_.task_id && status_.authorization == AuthorizationState::None) {
            for (const auto& [id, task] : external_tasks_)
                if (task.status.external_linked == status_.task_id) return task.status;
            if (active_item_ && active_item_->req.generated_output && !active_item_->req.is_undo &&
                external_tasks_.size() == 1) {
                OpStatus staged = external_tasks_.begin()->second.status;
                staged.external_linked = status_.task_id;
                return staged;
            }
        }
        return PresentOperationStatus(status_);
    }
    if (!external_tasks_.empty()) return external_tasks_.begin()->second.status;
    if (!external_finals_.empty() && external_finals_.back().terminal_sequence > status_.terminal_sequence)
        return external_finals_.back();
    return PresentOperationStatus(status_);
}

OpStatus OpsManager::Status() const {
    if (auto executor = PresentedInteractiveExecutor()) return executor->Status();
    std::lock_guard<std::mutex> lock(mutex_);
    return StatusLocked();
}

void OpsManager::AcknowledgeNotify() const {
    notify_pending_since_.store(0, std::memory_order_release);
    for (const auto& lane : lanes_) if (lane.executor) lane.executor->AcknowledgeNotify();
}

OpsManager::UiStatusSnapshot OpsManager::CaptureUiSnapshot(bool include_history_rows) const {
    UiStatusSnapshot snap;
    // Sample revision before reading state so a concurrent mutation leaves a
    // newer revision and forces a refresh on the next UI check.
    snap.revision = ui_revision_.load(std::memory_order_acquire);
    auto interactive = PresentedInteractiveExecutor();
    if (interactive) snap.status = interactive->Status();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!interactive) snap.status = StatusLocked();
    const bool idle = !history_replay_ && !active_item_ && !AnyLaneBusyLocked() && queue_.empty() && !update_preparing_;
    const auto latest_undo = std::find_if(undo_.rbegin(), undo_.rend(), [](const auto& e) { return e.supported; });
    snap.can_undo = idle && latest_undo != undo_.rend();
    snap.can_redo = idle && !redo_.empty();
    snap.can_undo_status_task = idle && snap.status.task_id != 0 &&
        latest_undo != undo_.rend() && latest_undo->task_id == snap.status.task_id;
    snap.history_progress = {!undo_.empty() || !redo_.empty(),
        history_replay_.has_value() || active_item_.has_value() || AnyLaneBusyLocked() || !queue_.empty(),
        history_completed_sequence_, history_completed_steps_,
        history_completed_redo_, history_completed_success_};
    if (snap.status.active) {
        snap.queued_transfers = static_cast<size_t>(std::count_if(queue_.begin(), queue_.end(), [](const QueueItem& item) {
            return item.open_path.empty() && item.open_paths.empty() && !item.cancel_requested;
        }));
        // The pill's "+N" counts every other operation, running beside this one or waiting.
        const size_t running = (active_item_ ? 1u : 0u) +
            static_cast<size_t>(std::count_if(lanes_.begin(), lanes_.end(), [](const Lane& lane) { return lane.item.has_value(); }));
        snap.queued_transfers += running > 0 ? running - 1 : 0;
    }
    snap.undo_summary.reserve(include_history_rows ? undo_.size() + redo_.size() : 1);
    const UndoEntry* newest = nullptr;
    if (!include_history_rows) {
        for (const auto& entry : undo_)
            if (entry.supported && (!newest || entry.task_id > newest->task_id)) newest = &entry;
    }
    const auto append = [&](const auto& entries, bool undone) {
        for (const auto& entry : entries) {
            if (!include_history_rows && &entry != newest) continue;
            UndoHistorySummaryItem item;
            item.type = entry.type;
            item.task_id = entry.task_id;
            item.label = entry.label;
            item.source_count = entry.sources.size();
            item.destination_count = entry.destinations.size();
            if (!entry.sources.empty()) item.first_source = entry.sources.front();
            if (!entry.destinations.empty()) item.first_destination = entry.destinations.front();
            item.supported = entry.supported;
            item.undone = undone;
            item.redo_cleared = entry.redo_cleared;
            item.recorded_at = entry.recorded_at;
            snap.undo_summary.push_back(std::move(item));
        }
    };
    append(undo_, false);
    if (include_history_rows) append(redo_, true);
    if (snap.undo_summary.size() > 1) {
        std::stable_sort(snap.undo_summary.begin(), snap.undo_summary.end(), [](const auto& a, const auto& b) {
            return a.task_id > b.task_id;
        });
    }
    return snap;
}

constexpr ULONGLONG kNotifyPendingMs = 250;

void OpsManager::NotifyStatusChanged(bool urgent) {
    BumpUiRevision();
    if (!notify_) return;
    const ULONGLONG now = GetTickCount64();
    if (urgent) {
        notify_pending_since_.store(now, std::memory_order_release);
        last_status_notify_.store(now, std::memory_order_release);
        notify_();
        return;
    }
    ULONGLONG pending = notify_pending_since_.load(std::memory_order_acquire);
    do {
        if (pending != 0 && now - pending < kNotifyPendingMs) return;
    } while (!notify_pending_since_.compare_exchange_weak(pending, now, std::memory_order_acq_rel));
    last_status_notify_.store(now, std::memory_order_release);
    notify_();
}

void OpsManager::SetStatus(const std::function<void(OpStatus&)>& fn) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t previous_task = status_.task_id;
        const bool previously_active = status_.active;
        const auto previous_phase = status_.phase;
        const auto previous_authorization = status_.authorization;
        fn(status_);
        if (status_.task_id != previous_task && status_.active) {
            status_.native_handoff_directory.clear();
            status_.started_tick = GetTickCount64();
            status_.ended_tick = 0;
        }
        if (!status_.active && (previously_active || previous_task != status_.task_id)) {
            const ULONGLONG now_tick = GetTickCount64();
            if (status_.started_tick == 0) status_.started_tick = now_tick;
            status_.ended_tick = now_tick;
            status_.terminal_sequence = ++terminal_sequence_;
        }
        if (previous_task != status_.task_id || previous_phase != status_.phase || previous_authorization != status_.authorization) {
            diagnostics::runtime::Event("operation_state", {{"task", status_.task_id},
                {"type", static_cast<uint64_t>(status_.type)}, {"from_phase", static_cast<uint64_t>(previous_phase)},
                {"phase", static_cast<uint64_t>(status_.phase)}, {"authorization", static_cast<uint64_t>(status_.authorization)},
                {"active", status_.active}, {"bytes", status_.transferred_bytes}, {"items", status_.completed_items}});
        }
        if (!status_.active) status_.current_item_token = 0;
        if (status_.task_id != previous_task) status_.enumeration_complete = true;
        if (status_.active && !status_.enumeration_complete) {
            status_.percent = -1.0f;
            status_.eta_seconds = 0;
            if (status_.phase == OpPhase::Running)
                status_.summary = l10n::Get(l10n::StringId::OpScanningAndCopying);
        }
        ApplyUndoSummaryLocked();
        SampleSpeedLocked();
    }
    NotifyStatusChanged();
}

// An undo that went through reads as what it reversed (已撤销复制), not as
// its inverse (删除完成): the pill and the card show it right away.
void OpsManager::ApplyUndoSummaryLocked() {
    if (!active_item_ || !active_item_->req.undo_of || active_item_->seq != status_.task_id) return;
    if (status_.active || status_.phase != OpPhase::Completed || !status_.last_error.empty()) return;
    l10n::StringId id = l10n::StringId::OpUndone;
    switch (*active_item_->req.undo_of) {
    case OpType::Copy: id = l10n::StringId::OpUndoneCopy; break;
    case OpType::Move: id = l10n::StringId::OpUndoneMove; break;
    case OpType::Rename:
    case OpType::BatchRename: id = l10n::StringId::OpUndoneRename; break;
    case OpType::RemoveEmptyFolder:
    case OpType::RecycleDelete: id = l10n::StringId::OpUndoneDelete; break;
    case OpType::CreateFolder:
    case OpType::CreateTextFile: id = l10n::StringId::OpUndoneCreate; break;
    default: break;
    }
    status_.summary = l10n::Get(id).c_str();
}

void OpsManager::SampleSpeedLocked() {
    if (status_.task_id != speed_graph_task_) {
        speed_graph_.Reset();
        speed_graph_task_ = status_.task_id;
    }
    // Same gate as the card: only a running, unpaused transfer moves the line.
    if (status_.phase != OpPhase::Running || status_.pause_requested) return;
    if (status_.speed_basis == OpSpeedBasis::None) return;
    const uint64_t now = GetTickCount64();
    if (!speed_graph_.Due(now)) return;
    speed_graph_.Sample(now, status_.percent, status_.speed_basis == OpSpeedBasis::Items
        ? status_.items_per_second : status_.bytes_per_second);
}

OpSpeedGraph OpsManager::SpeedGraph(uint64_t task_id) const {
    if (auto executor = InteractiveExecutor(task_id)) return executor->SpeedGraph(task_id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_id == 0) return {};
    if (task_id == speed_graph_task_) return speed_graph_;
    if (const auto it = external_tasks_.find(task_id); it != external_tasks_.end()) return it->second.speed_graph;
    for (auto it = external_graphs_.rbegin(); it != external_graphs_.rend(); ++it)
        if (it->first == task_id) return it->second;
    return {};
}

constexpr ULONGLONG kProgressNotifyMs = 80;
// Tasks this small show every finished item; it costs nothing at that count.
constexpr uint64_t kEveryItemMaxTotal = 64;
// Below this size CopyFile2 runs without a progress callback, and on the
// copy pool when there are at least kPoolMinFiles such files.
constexpr uint64_t kProgressCallbackMinBytes = 1024 * 1024;
constexpr size_t kPoolMinFiles = 16;

void OpsManager::SetProgressStatus(const std::function<void(OpStatus&)>& fn) {
    bool item_finished = false;
    bool item_started = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t items_before = status_.completed_items;
        const uint64_t token_before = status_.current_item_token;
        const uint64_t previous_task = status_.task_id;
        fn(status_);
        item_started = status_.current_item_token && status_.current_item_token != token_before;
        if (status_.task_id != previous_task) status_.enumeration_complete = true;
        if (status_.active && !status_.enumeration_complete) {
            status_.percent = -1.0f;
            status_.eta_seconds = 0;
            // SetStatus owns scanning/phase summaries. Numeric progress updates
            // preserve that text without taking the localization lock per file.
        }
        ApplyUndoSummaryLocked();
        SampleSpeedLocked();
        BumpUiRevision();
        item_finished = status_.completed_items != items_before &&
            status_.total_items <= kEveryItemMaxTotal;
    }
    // A new skip target may block on I/O before the next progress tick. Notify
    // promptly unless the UI already has a pending snapshot to read.
    if (item_started || item_finished || GetTickCount64() - last_status_notify_.load(std::memory_order_acquire) >= kProgressNotifyMs)
        NotifyStatusChanged(item_finished);
}

bool OpsManager::CanUndo() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !history_replay_ && !active_item_ && !AnyLaneBusyLocked() && queue_.empty() && !update_preparing_ &&
        std::any_of(undo_.begin(), undo_.end(), [](const auto& e) { return e.supported; });
}

bool OpsManager::CanUndoTask(uint64_t task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto latest = std::find_if(undo_.rbegin(), undo_.rend(), [](const auto& e) { return e.supported; });
    return !history_replay_ && !active_item_ && !AnyLaneBusyLocked() && queue_.empty() && !update_preparing_ &&
        task_id && latest != undo_.rend() && latest->task_id == task_id;
}

std::wstring OpsManager::UndoLabel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto latest = std::find_if(undo_.rbegin(), undo_.rend(), [](const auto& e) { return e.supported; });
    if (latest == undo_.rend()) return L"";
    const UndoEntry& e = *latest;
    if (e.supported && !e.label.empty())
        return l10n::IsChinese() ? std::wstring(l10n::Cn(L"撤销")) + e.label : L"Undo " + LowerFirst(e.label);
    if (!e.supported) {
        if (l10n::IsChinese())
            return std::wstring(l10n::Cn(L"撤销")) + OpVerb(e.type) + l10n::Cn(L"（不支持）");
        return L"Undo " + LowerFirst(OpVerb(e.type)) + L" (not supported)";
    }
    OpRequest r;
    r.type = e.type;
    r.sources = e.sources;
    r.dest_dir = e.dest_dir;
    r.new_name = e.new_name;
    if (l10n::IsChinese()) return std::wstring(l10n::Cn(L"撤销")) + Describe(r);
    return L"Undo " + LowerFirst(Describe(r));
}

void OpsManager::InsertUndoLocked(UndoEntry entry) {
    // Concurrent requests finish out of order. History and its top action
    // consistently use acceptance order, the task IDs shown by the UI.
    const auto position = std::upper_bound(undo_.begin(), undo_.end(), entry.task_id,
        [](uint64_t task, const UndoEntry& existing) { return task < existing.task_id; });
    undo_.insert(position, std::move(entry));
}

void OpsManager::PushUndo(const OpRequest& req, uint64_t task_id,
                          const std::vector<std::wstring>* actual_destinations) {
    const bool recycle = req.type == OpType::RecycleDelete;
    const auto save_receipts = [&](UndoEntry& entry) {
        if (!recycle || !actual_destinations || actual_destinations->size() != req.sources.size()) return;
        for (size_t i = 0; i < req.sources.size(); ++i)
            if (!(*actual_destinations)[i].empty())
                entry.recycle_payloads.insert_or_assign(req.sources[i], (*actual_destinations)[i]);
    };
    CompletedOperation completed;
    completed.task_id = task_id;
    completed.type = req.type;
    completed.sources = req.sources;
    completed.refresh_directories = req.refresh_directories;
    if (req.type == OpType::CreateFolder || req.type == OpType::CreateTextFile)
        completed.destinations = req.sources;
    if (actual_destinations && !recycle) {
        completed.destinations = *actual_destinations;
    } else if (req.type == OpType::Rename && !req.sources.empty()) {
        completed.destinations.push_back(JoinPath(ParentOf(req.sources.front()), req.new_name));
    } else if (req.type == OpType::BatchRename) {
        for (size_t i = 0; i < req.sources.size(); ++i) {
            const std::wstring name = i < req.new_names.size() ? req.new_names[i] : req.new_name;
            completed.destinations.push_back(JoinPath(ParentOf(req.sources[i]), name));
        }
    } else if (req.type == OpType::Copy || req.type == OpType::Move) {
        for (const auto& source : req.sources)
            completed.destinations.push_back(JoinPath(req.dest_dir,
                req.type == OpType::Move && req.sources.size() == 1 && !req.new_name.empty()
                    ? req.new_name : FileName(source)));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        completions_.push_back(std::move(completed));
    }
    if (req.is_undo) {
        // Redo sends the restored item to the bin again; the old payload is gone.
        if (recycle) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (history_replay_ && history_replay_->redo && history_replay_->active_task == task_id) {
                const auto step = history_replay_->steps[history_replay_->step];
                for (auto& entry : redo_) if (entry.task_id == step && entry.type == OpType::RecycleDelete) {
                    save_receipts(entry);
                    break;
                }
            }
        }
        return;
    }
    UndoEntry e;
    save_receipts(e);
    e.type = req.generated_output ? OpType::Copy : req.type;
    e.generated_output = req.generated_output;
    e.generated_backups = req.generated_backups;
    e.generated_directories = req.generated_directories;
    e.generated_directory_receipts = req.generated_directory_receipts;
    e.sources = req.sources;
    if (actual_destinations && !recycle) e.destinations = *actual_destinations;
    else if (req.type == OpType::BatchRename)
        for (size_t i = 0; i < req.sources.size(); ++i)
            e.destinations.push_back(JoinPath(ParentOf(req.sources[i]), i < req.new_names.size() ? req.new_names[i] : req.new_name));
    e.dest_dir = req.dest_dir;
    e.new_name = req.new_name;
    e.group = req.undo_group;
    e.label = req.undo_label;
    e.task_id = task_id;
    e.recorded_at = UndoClockNow();
    if (req.type == OpType::RealDelete) e.supported = false;
    if (req.type == OpType::RestoreRecycle) return;
    if (req.type == OpType::EmptyRecycle) return;
    std::lock_guard<std::mutex> lock(mutex_);
    ClearRedoLocked();
    e.redo_cleared = std::exchange(redo_cleared_pending_, false);
    const auto existing = std::find_if(undo_.begin(), undo_.end(),
        [task_id](const auto& entry) { return task_id && entry.task_id == task_id; });
    if (existing != undo_.end()) {
        existing->sources.insert(existing->sources.end(), e.sources.begin(), e.sources.end());
        existing->destinations.insert(existing->destinations.end(), e.destinations.begin(), e.destinations.end());
        existing->recycle_payloads.merge(e.recycle_payloads);
        existing->generated_directory_receipts.insert(existing->generated_directory_receipts.end(), e.generated_directory_receipts.begin(), e.generated_directory_receipts.end());
        existing->generated_directories.insert(existing->generated_directories.end(), e.generated_directories.begin(), e.generated_directories.end());
        existing->generated_backups.insert(existing->generated_backups.end(), e.generated_backups.begin(), e.generated_backups.end());
        existing->redo_cleared = existing->redo_cleared || e.redo_cleared;
        existing->json.text.reset();  // its persisted paths changed
    } else InsertUndoLocked(std::move(e));
    TrimUndoHistory(undo_);
    ++undo_json_revision_;
    BumpUiRevision();
}

std::vector<CompletedOperation> OpsManager::DrainCompletions() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CompletedOperation> out;
    out.reserve(completions_.size());
    while (!completions_.empty()) {
        const auto& completed = completions_.front();
        if (completed.task_id) {
            auto found = std::find_if(recent_completions_.begin(), recent_completions_.end(),
                [&](const CompletedOperation& entry) { return entry.task_id == completed.task_id; });
            if (found == recent_completions_.end()) {
                recent_completions_.push_back(completed);
            } else {
                found->sources.insert(found->sources.end(), completed.sources.begin(), completed.sources.end());
                found->destinations.insert(found->destinations.end(), completed.destinations.begin(), completed.destinations.end());
            }
            while (recent_completions_.size() > 16) recent_completions_.pop_front();
            size_t characters = 0;
            for (const auto& entry : recent_completions_) {
                for (const auto& path : entry.sources) characters += path.size();
                for (const auto& path : entry.destinations) characters += path.size();
            }
            // Bound older history, but keep the newest task intact so a large
            // transfer never silently loses some of its reveal targets.
            while (characters > 4 * 1024 * 1024 && recent_completions_.size() > 1) {
                const auto& entry = recent_completions_.front();
                for (const auto& path : entry.sources) characters -= path.size();
                for (const auto& path : entry.destinations) characters -= path.size();
                recent_completions_.pop_front();
            }
        }
        out.push_back(std::move(completions_.front()));
        completions_.pop_front();
    }
    return out;
}

CompletedOperation OpsManager::TaskLocations(uint64_t task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    CompletedOperation result;
    result.task_id = task_id;
    if (!task_id) return result;
    const auto append = [&](const auto& entries) {
        for (const auto& entry : entries) {
            if (entry.task_id != task_id) continue;
            result.type = entry.type;
            result.sources.insert(result.sources.end(), entry.sources.begin(), entry.sources.end());
            result.destinations.insert(result.destinations.end(), entry.destinations.begin(), entry.destinations.end());
        }
    };
    append(recent_completions_);
    append(completions_);
    if (result.sources.empty() && active_item_ && active_item_->seq == task_id)
        result.sources = active_item_->req.sources;
    for (const auto& lane : lanes_)
        if (result.sources.empty() && lane.item && lane.item->seq == task_id) result.sources = lane.item->req.sources;
    return result;
}

std::vector<FinishedTask> OpsManager::DrainFinishedTasks() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<FinishedTask> out;
    out.reserve(finished_tasks_.size());
    while (!finished_tasks_.empty()) {
        out.push_back(std::move(finished_tasks_.front()));
        finished_tasks_.pop_front();
    }
    return out;
}

bool OpsManager::GroupPendingLocked(uint64_t group) const {
    if (!group) return false;
    if (active_item_ && active_item_->req.undo_group == group) return true;
    for (const auto& lane : lanes_) if (lane.item && lane.item->req.undo_group == group) return true;
    return std::any_of(queue_.begin(), queue_.end(), [group](const QueueItem& item) {
        return item.req.undo_group == group;
    });
}

void OpsManager::Undo() { UndoNewest(nullptr); }

bool OpsManager::UndoTask(uint64_t task_id) {
    return task_id && UndoNewest(nullptr, task_id) == GroupUndo::Started;
}

uint64_t OpsManager::TopUndoGroup() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return undo_.empty() ? 0 : undo_.back().group;
}

OpsManager::GroupUndo OpsManager::UndoGroup(uint64_t group) {
    return group ? UndoNewest(&group) : GroupUndo::NotOnTop;
}

void OpsManager::RecordExternalCreate(const std::wstring& path, uint64_t group, std::wstring label) {
    // Refresh only: no task of ours made it, so no arrival selection or
    // rename intent applies.
    CompletedOperation completed;
    completed.type = OpType::CreateTextFile;
    completed.sources.push_back(path);
    completed.destinations.push_back(path);
    completed.refresh_only = true;
    UndoEntry e;
    e.type = OpType::CreateTextFile;
    e.sources.push_back(path);
    e.destinations.push_back(path);
    e.group = group;
    e.label = std::move(label);
    e.recorded_at = UndoClockNow();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (update_preparing_) return;
        completions_.push_back(std::move(completed));
        e.task_id = next_seq_++;
        ClearRedoLocked();
        e.redo_cleared = std::exchange(redo_cleared_pending_, false);
        undo_.push_back(std::move(e));
        TrimUndoHistory(undo_);
        ++undo_json_revision_;
    }
    NotifyStatusChanged();
}

void OpsManager::ClearRedoLocked() {
    if (!redo_.empty()) redo_cleared_pending_ = true;
    redo_.clear();
    std::erase_if(history_progress_, [](const auto& item) { return item.first.second; });
}

UndoHistoryProgress OpsManager::HistoryProgress() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {!undo_.empty() || !redo_.empty(),
        history_replay_.has_value() || active_item_.has_value() || AnyLaneBusyLocked() || !queue_.empty(),
        history_completed_sequence_, history_completed_steps_,
        history_completed_redo_, history_completed_success_};
}

UndoHistorySnapshot OpsManager::UndoHistory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    UndoHistorySnapshot result;
    result.busy = history_replay_.has_value() || active_item_.has_value() || AnyLaneBusyLocked() || !queue_.empty();
    result.completed_sequence = history_completed_sequence_;
    result.completed_steps = history_completed_steps_;
    result.completed_redo = history_completed_redo_;
    result.completed_success = history_completed_success_;
    for (const auto& entry : undo_) result.entries.push_back({entry, false, entry.redo_cleared});
    for (const auto& entry : redo_) result.entries.push_back({entry, true, entry.redo_cleared});
    std::stable_sort(result.entries.begin(), result.entries.end(), [](const auto& a, const auto& b) {
        return a.entry.task_id > b.entry.task_id;
    });
    return result;
}

std::vector<UndoHistorySummaryItem> OpsManager::UndoHistorySummary(bool include_rows) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<UndoHistorySummaryItem> result;
    result.reserve(include_rows ? undo_.size() + redo_.size() : 1);
    const UndoEntry* newest = nullptr;
    if (!include_rows) {
        for (const auto& entry : undo_)
            if (entry.supported && (!newest || entry.task_id > newest->task_id)) newest = &entry;
    }
    const auto append = [&](const auto& entries, bool undone) {
        for (const auto& entry : entries) {
            if (!include_rows && &entry != newest) continue;
            UndoHistorySummaryItem item;
            item.type = entry.type;
            item.task_id = entry.task_id;
            item.label = entry.label;
            item.source_count = entry.sources.size();
            item.destination_count = entry.destinations.size();
            if (!entry.sources.empty()) item.first_source = entry.sources.front();
            if (!entry.destinations.empty()) item.first_destination = entry.destinations.front();
            item.supported = entry.supported;
            item.undone = undone;
            item.redo_cleared = entry.redo_cleared;
            item.recorded_at = entry.recorded_at;
            result.push_back(std::move(item));
        }
    };
    append(undo_, false);
    if (include_rows) append(redo_, true);
    std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.task_id > b.task_id;
    });
    return result;
}

size_t OpsManager::UndoHistoryCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return undo_.size() + redo_.size();
}

size_t OpsManager::QueuedTransferCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<size_t>(std::count_if(queue_.begin(), queue_.end(), [](const QueueItem& item) {
        return item.open_path.empty() && item.open_paths.empty() && !item.cancel_requested;
    }));
}

std::vector<std::wstring> OpsManager::UndoHistoryPreviewPaths(uint64_t task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : undo_) if (entry.task_id == task_id)
        return entry.destinations.empty() ? entry.sources : entry.destinations;
    for (const auto& entry : redo_) if (entry.task_id == task_id) return entry.sources;
    return {};
}

bool OpsManager::CanRedo() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !history_replay_ && !active_item_ && !AnyLaneBusyLocked() && queue_.empty() && !update_preparing_ && !redo_.empty();
}

bool OpsManager::Redo() {
    bool started;
    { std::lock_guard<std::mutex> lock(mutex_); started = StartHistoryLocked(true, 0, false); }
    if (started) { cv_.notify_all(); NotifyStatusChanged(); }
    return started;
}

bool OpsManager::UndoTo(uint64_t task_id) {
    bool started;
    { std::lock_guard<std::mutex> lock(mutex_); started = task_id && StartHistoryLocked(false, task_id, true); }
    if (started) { cv_.notify_all(); NotifyStatusChanged(); }
    return started;
}

bool OpsManager::RedoTo(uint64_t task_id) {
    bool started;
    { std::lock_guard<std::mutex> lock(mutex_); started = task_id && StartHistoryLocked(true, task_id, true); }
    if (started) { cv_.notify_all(); NotifyStatusChanged(); }
    return started;
}

OpsManager::GroupUndo OpsManager::UndoNewest(const uint64_t* required_group, uint64_t required_task) {
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto latest = std::find_if(undo_.rbegin(), undo_.rend(), [](const auto& entry) { return entry.supported; });
        if (latest == undo_.rend() || update_preparing_) return GroupUndo::Unavailable;
        if ((required_task && latest->task_id != required_task) ||
            (required_group && latest->group != *required_group)) return GroupUndo::NotOnTop;
        if (GroupPendingLocked(latest->group)) {
            if (!required_group) deferred_undo_group_ = latest->group;
            return GroupUndo::Pending;
        }
        started = StartHistoryLocked(false, 0, false);
    }
    if (started) { cv_.notify_all(); NotifyStatusChanged(); }
    return started ? GroupUndo::Started : GroupUndo::Unavailable;
}

bool OpsManager::StartHistoryLocked(bool redo, uint64_t target, bool through_target) {
    if (!running_ || stopping_ || update_preparing_ || history_replay_ || active_item_ || AnyLaneBusyLocked() || !queue_.empty()) return false;
    const auto& entries = redo ? redo_ : undo_;
    HistoryReplay replay; replay.redo = redo;
    uint64_t group = 0;
    bool found = !target;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (!it->supported) continue;
        if (!through_target && !replay.steps.empty() && (!group || it->group != group)) break;
        // Empty payload means deletion completed but its receipt was ambiguous.
        // Never retry that deletion against a subsequently recreated pathname.
        if (it->generated_output && std::any_of(it->recycle_payloads.begin(),
            it->recycle_payloads.end(), [](const auto& value) { return value.second.empty(); })) return false;
        if (replay.steps.empty()) group = it->group;
        replay.steps.push_back(it->task_id);
        if (target && it->task_id == target) { found = true; break; }
    }
    if (!found || replay.steps.empty()) return false;
    history_replay_ = std::move(replay);
    const uint64_t completed_before = history_completed_sequence_;
    QueueHistoryRequestLocked();
    // A retried recycle undo whose items were all put back completes here.
    return history_replay_.has_value() ||
        (history_completed_sequence_ != completed_before && history_completed_success_);
}

namespace {
// Originals per recycle-undo restore request: one Recycle Bin index scan each.
constexpr size_t kRecycleUndoBatch = 512;
bool IsBatchedRecycleUndo(const UndoEntry& e, bool redo) {
    return !redo && e.type == OpType::RecycleDelete && !e.generated_output;
}
}  // namespace

void OpsManager::QueueHistoryRequestLocked() {
    if (!history_replay_) return;
    auto& replay = *history_replay_;
    auto& entries = replay.redo ? redo_ : undo_;
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& value) {
        return value.task_id == replay.steps[replay.step];
    });
    if (entry == entries.end()) { history_replay_.reset(); return; }
    if (replay.requests.empty() && IsBatchedRecycleUndo(*entry, replay.redo)) {
        // Each restore request scans the Recycle Bin index once; one request
        // per item cost items x bin size (1000 items: 53 s instead of 0.12 s).
        const auto& e = *entry;
        const auto done = history_restored_.find(e.task_id);
        OpRequest request;
        request.type = OpType::RestoreRecycle;
        request.is_undo = true;
        request.undo_of = e.type;
        for (size_t ordinal = 0; ordinal < e.sources.size(); ++ordinal) {
            const auto& source = e.sources[e.sources.size() - 1 - ordinal];
            if (done != history_restored_.end() && done->second.contains(source)) continue;
            request.sources.push_back(source);
            if (request.sources.size() == kRecycleUndoBatch) {
                replay.requests.push_back(request);
                request.sources.clear();
            }
        }
        if (!request.sources.empty()) replay.requests.push_back(std::move(request));
        replay.request = 0;
        // An earlier attempt already put every item back: only the step remains.
        if (replay.requests.empty()) {
            if (CompleteHistoryStepLocked()) QueueHistoryRequestLocked();
            return;
        }
    } else if (replay.requests.empty()) {
        const auto& e = *entry;
        for (size_t ordinal = 0; ordinal < e.sources.size(); ++ordinal) {
            const size_t i = replay.redo ? ordinal : e.sources.size() - 1 - ordinal;
            const auto& source = e.sources[i];
            std::wstring destination = i < e.destinations.size() ? e.destinations[i] :
                e.type == OpType::Rename || e.type == OpType::BatchRename ? JoinPath(ParentOf(source), e.new_name) :
                e.type == OpType::CreateFolder || e.type == OpType::CreateTextFile ? source : JoinPath(e.dest_dir, FileName(source));
            OpRequest request; request.is_undo = true;
            if (!replay.redo) request.undo_of = e.type;
            switch (e.type) {
            case OpType::Move:
                request.type = OpType::Move;
                request.sources = {replay.redo ? source : destination};
                request.dest_dir = ParentOf(replay.redo ? destination : source);
                request.new_name = FileName(replay.redo ? destination : source);
                break;
            case OpType::Rename:
            case OpType::BatchRename:
                request.type = OpType::Rename;
                request.sources = {replay.redo ? source : destination};
                request.new_name = FileName(replay.redo ? destination : source);
                break;
            case OpType::Copy:
            case OpType::CreateFolder:
            case OpType::CreateTextFile:
                request.type = replay.redo ? OpType::RestoreRecycle : OpType::RecycleDelete;
                request.sources = {destination};
                break;
            case OpType::RemoveEmptyFolder:
                // Network shares have no local recycle payload. Recreate the
                // wrapper before replaying the grouped moves into it.
                request.type = replay.redo ? OpType::RemoveEmptyFolder : OpType::CreateFolder;
                request.sources = {source};
                break;
            case OpType::RecycleDelete:
                request.type = replay.redo ? OpType::RecycleDelete : OpType::RestoreRecycle;
                request.sources = {source};
                break;
            default: history_replay_.reset(); return;
            }
            request.generated_output = e.generated_output;
            if (e.generated_output && replay.redo && request.type == OpType::RestoreRecycle) {
                const auto payload = e.recycle_payloads.find(destination);
                if (payload != e.recycle_payloads.end()) request.sources = {payload->second};
            }
            if (e.generated_output && std::find(e.generated_directories.begin(),
                e.generated_directories.end(), destination) != e.generated_directories.end()) {
                request.only_if_empty = !replay.redo;
                const auto receipt = std::find_if(e.generated_directory_receipts.begin(), e.generated_directory_receipts.end(),
                    [&](const auto& value) { return value.path == destination; });
                if (receipt == e.generated_directory_receipts.end()) { history_replay_.reset(); return; }
                request.generated_directory_replay = *receipt;
            }
            if (e.generated_output) {
                const auto old = std::find_if(e.generated_backups.begin(), e.generated_backups.end(),
                    [&](const auto& backup) { return _wcsicmp(backup.first.c_str(), destination.c_str()) == 0; });
                if (old != e.generated_backups.end()) {
                    OpRequest restore; restore.type = OpType::Move; restore.is_undo = true;
                    restore.generated_output = true;
                    restore.sources = {replay.redo ? destination : old->second};
                    restore.dest_dir = ParentOf(replay.redo ? old->second : destination);
                    restore.new_name = FileName(replay.redo ? old->second : destination);
                    restore.collision_policy = CollisionPolicy::System;
                    if (replay.redo) replay.requests.push_back(std::move(restore));
                    else {
                        replay.requests.push_back(std::move(request));
                        replay.requests.push_back(std::move(restore));
                        continue;
                    }
                }
            }
            replay.requests.push_back(std::move(request));
        }
        replay.request = history_progress_[{entry->task_id, replay.redo}];
    }
    if (replay.request >= replay.requests.size()) { history_replay_.reset(); return; }
    QueueItem item;
    item.req = replay.requests[replay.request];
    item.seq = next_seq_++;
    replay.active_task = item.seq;
    queue_.push_front(std::move(item));
}

void OpsManager::FinishHistoryRequestLocked(uint64_t task_id, bool success) {
    if (!history_replay_ || history_replay_->active_task != task_id) return;
    auto& replay = *history_replay_;
    const auto original = replay.steps[replay.step];
    if (replay.request < replay.requests.size() && replay.requests[replay.request].type == OpType::RestoreRecycle &&
        replay.requests[replay.request].undo_of == OpType::RecycleDelete && !replay.redo &&
        !replay.requests[replay.request].generated_output)
        history_restored_[original].insert(restored_by_last_request_.begin(), restored_by_last_request_.end());
    restored_by_last_request_.clear();
    if (!success) {
        ++history_completed_sequence_;
        history_completed_steps_ = replay.step;
        history_completed_redo_ = replay.redo;
        history_completed_success_ = false;
        history_replay_.reset(); return;
    }
    history_progress_[{original, replay.redo}] = ++replay.request;
    if (replay.request == replay.requests.size() && !CompleteHistoryStepLocked()) return;
    QueueHistoryRequestLocked();
}

// The current step's requests all succeeded: move its entry to the other
// stack. False when the replay ended (last step, or the entry vanished).
bool OpsManager::CompleteHistoryStepLocked() {
    auto& replay = *history_replay_;
    const auto original = replay.steps[replay.step];
    auto& from = replay.redo ? redo_ : undo_;
    auto& to = replay.redo ? undo_ : redo_;
    const auto entry = std::find_if(from.begin(), from.end(), [&](const auto& value) { return value.task_id == original; });
    if (entry == from.end()) { history_replay_.reset(); return false; }
    if (!replay.redo && entry->type == OpType::RecycleDelete) {
        // Redo targets what undo actually restored, never a replacement at the original name.
        if (!entry->destinations.empty()) entry->sources.swap(entry->destinations);
        entry->destinations.clear();
        entry->recycle_payloads.clear();
        entry->json.text.reset();
    }
    to.push_back(std::move(*entry)); from.erase(entry);
    ++undo_json_revision_;
    history_progress_.erase({original, replay.redo});
    if (!replay.redo) history_restored_.erase(original);
    if (++replay.step == replay.steps.size()) {
        ++history_completed_sequence_;
        history_completed_steps_ = replay.step;
        history_completed_redo_ = replay.redo;
        history_completed_success_ = true;
        history_replay_.reset(); return false;
    }
    replay.requests.clear(); replay.request = 0;
    return true;
}

// ---------------------------------------------------------------------------
// Worker thread: serialized queue -> ShellClient -> event wait.
// ---------------------------------------------------------------------------

void OpsManager::EnqueueOpen(QueueItem item, bool front) {
    {
        std::lock_guard<std::mutex> lock(open_mutex_);
        if (!open_running_) return;
        item.seq = next_seq_++;
        item.enqueued_at = GetTickCount64();
        const bool program = item.open_verb.empty() && item.open_file.empty() && item.open_args.empty() &&
            item.open_paths.empty() && IsProgramFile(item.open_path);
        auto& queue = program ? program_queue_ : open_queue_;
        if (front) queue.push_front(std::move(item));
        else queue.push_back(std::move(item));
        const auto& queued = front ? queue.front() : queue.back();
        diagnostics::runtime::Event("shell_open_queued", {{"task", queued.seq},
            {"default_verb", queued.open_verb.empty()}, {"explicit_app", !queued.open_file.empty()},
            {"program_lane", program},
            {"path_chars", static_cast<uint64_t>(queued.open_path.size())},
            {"queue_size", static_cast<uint64_t>(queue.size())}});
    }
    open_cv_.notify_all();
}

void OpsManager::OpenThread(bool program_lane) {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    auto& queue = program_lane ? program_queue_ : open_queue_;
    for (;;) {
        QueueItem item;
        {
            std::unique_lock<std::mutex> lock(open_mutex_);
            open_cv_.wait(lock, [&] { return !queue.empty() || !open_running_; });
            if (!open_running_ && queue.empty()) break;
            if (queue.empty()) continue;
            item = std::move(queue.front());
            queue.pop_front();
        }

        // Dialogs and association errors belong to the Pulse window, the way
        // Explorer parents them to the folder window. The fallback covers a UI
        // thread that has not registered its HWND yet.
        HWND dialog_owner = ui_hwnd_.load();
        if (!dialog_owner || !IsWindow(dialog_owner)) dialog_owner = GetForegroundWindow();

        const bool any_terminal = _wcsicmp(item.open_verb.c_str(), L"__open_terminal") == 0;
        if (any_terminal || _wcsicmp(item.open_verb.c_str(), L"__terminal") == 0) {
            const auto started = GetTickCount64();
            // "Open in terminal" falls back to PowerShell / cmd when Windows
            // Terminal is not installed; a pinned wt.exe runs only itself.
            std::wstring launched = item.open_file;
            const auto result = any_terminal
                ? LaunchTerminalOrShell(item.open_args, item.open_path, dialog_owner, {}, &launched)
                : LaunchTerminal(item.open_file, item.open_args, item.open_path, dialog_owner);
            diagnostics::runtime::Event("terminal_launch_result", {{"task", item.seq},
                {"fallback", launched != L"wt.exe"},
                {"open_error", result.open_error}, {"error", result.error},
                {"cancelled", result.error == ERROR_CANCELLED},
                {"elevation_requested", result.elevation_requested}, {"elapsed_ms", GetTickCount64() - started}});
            if (result.error && result.error != ERROR_CANCELLED) {
                OpenFailure failure;
                failure.title = l10n::Get(l10n::StringId::CouldNotOpenTheTerminal).c_str();
                failure.path = item.open_path;
                failure.detail = SystemErrorText(result.error);
                failure.error = result.error;
                QueueOpenFailure(std::move(failure));
            }
            continue;
        }

        const bool shell_new = _wcsicmp(item.open_verb.c_str(), L"__shell_new") == 0;
        if (shell_new || _wcsicmp(item.open_verb.c_str(), L"__cmdline") == 0) {
            const auto started = GetTickCount64();
            const auto result = shell_new
                ? ShellCommandResult{LaunchShellNew(item.open_path, item.open_paths[0], item.open_paths[1],
                    item.open_args)}
                : LaunchShellCommand(item.open_file, item.open_path, dialog_owner);
            diagnostics::runtime::Event(shell_new ? "shell_new_result" : "shell_command_result", {{"task", item.seq},
                {"create_error", result.create_error}, {"error", result.error},
                {"elevation_requested", result.elevation_requested}, {"elapsed_ms", GetTickCount64() - started}});
            if (result.error && result.error != ERROR_CANCELLED) {
                const auto title = shell_new && path::EqualInsensitive(item.open_paths[1], L".lnk")
                    ? l10n::StringId::CannotCreateShortcut : l10n::StringId::CouldNotLaunchThisMenuCommand;
                OpenFailure failure;
                failure.title = l10n::Get(title).c_str();
                failure.path = item.open_path;
                failure.detail = SystemErrorText(result.error);
                failure.error = result.error;
                QueueOpenFailure(std::move(failure));
            }
            continue;
        }

        if (_wcsicmp(item.open_verb.c_str(), L"openas") == 0 ||
            _wcsicmp(item.open_verb.c_str(), L"openwith") == 0) {
            const std::wstring shell_path =
                pulse::path::StripExtendedPathPrefix(item.open_path);
            OPENASINFO info{};
            info.pcszFile = shell_path.c_str();
            info.oaifInFlags = OAIF_ALLOW_REGISTRATION | OAIF_REGISTER_EXT | OAIF_EXEC;
            const ULONGLONG dialog_started = GetTickCount64();
            const HRESULT hr = SHOpenWithDialog(dialog_owner, &info);
            if (item.enqueued_at != 0) {
                // Queue wait and dialog cost need different fixes, so report both
                // (DebugView) instead of guessing which one the user feels.
                wchar_t timing[192]{};
                swprintf_s(timing, L"Pulse: open-with queued %llu ms, dialog %llu ms\n",
                           dialog_started - item.enqueued_at,
                           GetTickCount64() - dialog_started);
                OutputDebugStringW(timing);
            }
            if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                SHELLEXECUTEINFOW fallback{sizeof(fallback)};
                fallback.hwnd = dialog_owner;
                fallback.lpVerb = L"openas";
                fallback.lpFile = shell_path.c_str();
                fallback.nShow = SW_SHOWNORMAL;
                fallback.fMask = SEE_MASK_INVOKEIDLIST;
                const BOOL opened = ShellExecuteExW(&fallback);
                if (!opened) {
                    // Used to fail silently, which read as a dead menu row.
                    wchar_t message[320]{};
                    swprintf_s(message,
                        L"Pulse: open-with failed for %ls (SHOpenWithDialog 0x%08lX, "
                        L"shell error %lu)\n",
                        shell_path.c_str(), static_cast<unsigned long>(hr), GetLastError());
                    OutputDebugStringW(message);
                }
            }
            continue;
        }

        if (_wcsicmp(item.open_verb.c_str(), L"properties") == 0 && item.open_paths.size() > 1) {
            ShowMultiFilePropertiesAsync(std::move(item.open_paths));
            continue;
        }

        if (_wcsicmp(item.open_verb.c_str(), L"properties") == 0) {
            const std::wstring shell_path = pulse::path::StripExtendedPathPrefix(item.open_path);
            bool shown = SHObjectProperties(dialog_owner, SHOP_FILEPATH,
                                            shell_path.c_str(), nullptr) != FALSE;
            if (!shown) {
                SHELLEXECUTEINFOW fallback{sizeof(fallback)};
                fallback.lpVerb = L"properties";
                fallback.lpFile = shell_path.c_str();
                fallback.nShow = SW_SHOWNORMAL;
                fallback.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_NOASYNC;
                shown = ShellExecuteExW(&fallback) != FALSE;
            }
            if (!shown) {
                const DWORD error = GetLastError();
                wchar_t message[256]{};
                swprintf_s(message, L"Pulse: SHObjectProperties failed for %ls (error %lu)\n",
                           shell_path.c_str(), error);
                OutputDebugStringW(message);
            }
            continue;
        }

        if (_wcsicmp(item.open_verb.c_str(), L"__shortcut") == 0) {
            // Dropped on a program shortcut: what the .lnk adds to its program.
            ShortcutLaunch link;
            const bool read = ReadShortcutLaunch(item.open_path, link);
            item.open_args = CombineShortcutArguments(read ? link.arguments : std::wstring(), item.open_args);
            item.open_path = !link.directory.empty() ? link.directory : ParentOf(item.open_file);
            item.open_verb = link.run_as ? L"runas" : L"open";
        }

        // Association work stays on the dedicated STA, never the UI/transfer
        // thread. Complete handoff here because the idle worker does not pump.
        const ULONGLONG started = GetTickCount64();
        diagnostics::runtime::Event("shell_open_begin", {{"task", item.seq},
            {"default_verb", item.open_verb.empty()}, {"explicit_app", !item.open_file.empty()},
            {"queue_ms", item.enqueued_at ? started - item.enqueued_at : 0},
            {"com_hresult", static_cast<uint32_t>(com_hr)}});
        const std::wstring shell_path = pulse::path::StripExtendedPathPrefix(item.open_path);
        const std::wstring target = item.open_file.empty() ? shell_path : item.open_file;
        const std::wstring item_dir = item.open_file.empty()
            ? ShellOpenWorkingDirectory(item.open_path) : shell_path;
        std::vector<std::wstring> custom_exts;
        if (item.allow_archive_fallback && archive_open_fallback_enabled_ && item.open_verb.empty() && item.open_file.empty()) {
            std::lock_guard lock(open_mutex_);
            custom_exts = custom_open_fallback_extensions_;
        }
        if (item.allow_archive_fallback && archive_open_fallback_enabled_ && item.open_verb.empty() &&
            item.open_file.empty() &&
            (archive_open::NeedsFallback(shell_path) ||
             (!custom_exts.empty() && archive_open::NeedsCustomFallback(shell_path, custom_exts)))) {
            bool queued = false;
            {
                std::lock_guard lock(open_mutex_);
                if (archive_open_fallbacks_.size() < 64) {
                    archive_open_fallbacks_.push_back(item.open_path); queued = true;
                }
            }
            if (queued) {
                diagnostics::runtime::Event("archive_open_fallback_queued", {{"task", item.seq}});
                if (notify_) notify_();
                continue;
            }
        }
        // As Explorer does: the started program, or the running instance it hands
        // off to, may take the foreground at once instead of flashing in the taskbar.
        if (program_lane) AllowSetForegroundWindow(ASFW_ANY);
        const ULONGLONG prepared = GetTickCount64();
        const auto opened = LaunchImageOrShellItem(target, item.open_verb, item.open_args, item_dir,
            dialog_owner, !item.open_file.empty());
        if (opened.neighbor_attempted) diagnostics::runtime::Event("image_neighbor_launch", {{"task", item.seq},
            {"launched", opened.neighbor_launched}, {"hr", static_cast<uint32_t>(opened.neighbor_error)},
            {"stage", static_cast<uint32_t>(opened.neighbor_stage)},
            {"photos_protocol", opened.photos_protocol_attempted},
            {"photos_protocol_hr", static_cast<uint32_t>(opened.photos_protocol_error)},
            {"shell_fallback", !opened.neighbor_launched && opened.neighbor_error != HRESULT_FROM_WIN32(ERROR_CANCELLED)}});
        const auto& result = opened.shell;
        diagnostics::runtime::Event("shell_open_result", {{"task", item.seq},
            {"default_verb", item.open_verb.empty()}, {"explicit_app", !item.open_file.empty()},
            {"error", result.error}, {"cancelled", result.error == ERROR_CANCELLED},
            {"process_id", result.process_id}, {"shell_mask", result.mask},
            {"working_dir_ms", prepared - started}, {"shell_ms", GetTickCount64() - prepared},
            {"elapsed_ms", GetTickCount64() - started}});
        if (result.error && result.error != ERROR_CANCELLED) {
            OpenFailure failure;
            failure.title = item.open_verb.empty()
                ? l10n::Get(l10n::StringId::CouldNotOpenThisFileWithItsDefaultApplication).c_str()
                : l10n::Get(l10n::StringId::CouldNotCompleteThisOpenOperation).c_str();
            failure.path = target;
            failure.detail = SystemErrorText(result.error);
            failure.error = result.error;
            // The default app of a file would not start: another app may.
            const DWORD attrs = GetFileAttributesW(target.c_str());
            failure.offer_open_with = item.open_verb.empty() && item.open_file.empty() &&
                attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
            QueueOpenFailure(std::move(failure));
        }
    }
    if (SUCCEEDED(com_hr)) CoUninitialize();
}

void OpsManager::RecordShellDone(uint32_t id, uint32_t hr, bool cancelled, std::wstring error) {
        {
            std::unique_lock<std::mutex> lock(menu_mutex_);
            if (const auto verb = shell_verb_ids_.find(id); verb != shell_verb_ids_.end()) {
                const bool refresh = verb->second;
                shell_verb_ids_.erase(verb);
                if (FAILED(static_cast<HRESULT>(hr)) && !cancelled)
                    shell_verb_error_ = error.empty() ? l10n::Get(l10n::StringId::OpFailed).c_str() : error;
                lock.unlock();
                // Copy / open / properties change nothing on the phone: no
                // re-listing of a big DCIM for them.
                if (refresh) ctx_invoke_done_.fetch_add(1, std::memory_order_acq_rel);
                if (notify_) notify_();
                return;
            }
        }
        if (ConsumeCtxInvokeDone(id)) {
            if (FAILED(static_cast<HRESULT>(hr)) && !cancelled) {
                wchar_t code_text[16]{};
                swprintf_s(code_text, L"0x%08X", static_cast<unsigned>(hr));
                error = std::wstring(l10n::Get(l10n::StringId::OpFailed).c_str()) + L" | " +
                    FormatOpFailureText(OpFailureContext::Transfer, static_cast<HRESULT>(hr)) +
                    L" (" + code_text + L")";
                std::lock_guard<std::mutex> lock(menu_mutex_);
                shell_verb_error_ = std::move(error);
            }
            ctx_invoke_done_.fetch_add(1, std::memory_order_acq_rel);
            if (notify_) notify_();
            return;
        }
        if (ConsumeCtxQueryDone(id)) return;
        {
            std::lock_guard<std::mutex> lock(done_mutex_);
            if (!shell_request_ids_.contains(id) || done_results_.contains(id)) return;
            done_results_.emplace(id, ShellDoneResult{hr, cancelled, std::move(error)});
            shell_activity_tick_ = GetTickCount64();
        }
        done_cv_.notify_all();
    }

void OpsManager::ConfigureShellCallbacks() {
#ifndef PULSE_ELEVATED_HOST
    ipc::ShellClient::Callbacks cb;
    // Item operations (delete, restore) only ever report item counts — the shell has no
    // byte callback for them — so their speed comes from counting items per second.
    // The estimator lives with the callback because that outlives any single task, and
    // it resets whenever the task id changes.
    auto shell_item_rate = std::make_shared<TransferRateEstimator>();
    // Deleting a folder tree runs well under one item per second and still deserves a
    // countdown, so this estimator drops the byte-transfer floor.
    shell_item_rate->SetEtaFloor(0.0);
    auto shell_rate_task = std::make_shared<uint64_t>(0);
    // A phone transfer (RunShellTransfer) reports a percent of its bytes.
    auto shell_byte_rate = std::make_shared<TransferRateEstimator>();
    auto shell_byte_task = std::make_shared<uint64_t>(0);
    cb.progress = [this, shell_item_rate, shell_rate_task, shell_byte_rate, shell_byte_task](
                      uint32_t id, float pct, std::wstring item,
                      uint32_t items_done, uint32_t total_items) {
        if (id != current_req_id_.load()) return;
        shell_activity_tick_ = GetTickCount64();
        SetStatus([&](OpStatus& st) {
            st.percent = pct;
            // The Shell reports full paths; the card names the item like other operations do.
            st.current_item = item.empty() ? item : FileName(item);
            if (total_items > 0) st.total_items = total_items;
            st.completed_items = (std::min)(static_cast<uint64_t>(items_done),
                                             st.total_items);
            if (st.speed_basis == OpSpeedBasis::Items) {
                const ULONGLONG now = GetTickCount64();
                if (*shell_rate_task != st.task_id) {
                    *shell_rate_task = st.task_id;
                    shell_item_rate->Reset(now, st.completed_items);
                }
                shell_item_rate->Observe(now, st.completed_items, st.total_items);
                st.items_per_second = shell_item_rate->speed();
                st.peak_items_per_second = (std::max)(st.peak_items_per_second,
                                                      st.items_per_second);
                st.eta_seconds = shell_item_rate->eta_seconds();
            } else if (st.speed_basis == OpSpeedBasis::Bytes && st.total_bytes > 0 && pct >= 0.0f) {
                const double share = (std::min)(100.0, static_cast<double>(pct)) / 100.0;
                st.transferred_bytes = static_cast<uint64_t>(static_cast<double>(st.total_bytes) * share);
                const ULONGLONG now = GetTickCount64();
                if (*shell_byte_task != st.task_id) {
                    *shell_byte_task = st.task_id;
                    shell_byte_rate->Reset(now, st.transferred_bytes);
                }
                shell_byte_rate->Observe(now, st.transferred_bytes, st.total_bytes);
                st.bytes_per_second = shell_byte_rate->speed();
                st.peak_bytes_per_second = (std::max)(st.peak_bytes_per_second, st.bytes_per_second);
                st.eta_seconds = shell_byte_rate->eta_seconds();
            }
            if (!item.empty()) {
                std::wstring base = st.summary;
                auto sep = base.find(L"  (");
                if (sep != std::wstring::npos) base.erase(sep);
                wchar_t buf[32];
                swprintf_s(buf, L"  (%.0f%%)", pct);
                st.summary = base + buf;
            }
        });
    };
    // Ownership is registered before Submit can emit any callback. Menu query
    // failures and invoke completions must never become file-op terminal data.
    cb.done = [this](uint32_t id, uint32_t hr, bool cancelled, std::wstring error) {
        RecordShellDone(id, hr, cancelled, std::move(error));
    };
    cb.ctx_items = [this](uint32_t id, std::vector<ipc::CtxMenuItem> items, bool partial,
                          ipc::CtxItemsExtra extra) {
        std::vector<ShellMenuItem> out;
        out.reserve(items.size());
        for (auto& it : items) {
            ShellMenuItem m;
            m.id = it.id;
            m.enabled = it.enabled;
            m.separator_after = it.separator_after;
            m.has_children = it.has_children;
            m.child = it.child;
            m.depth = it.depth;
            m.verb = std::move(it.verb);
            m.text = std::move(it.text);
            m.clsid = std::move(it.clsid);
            m.handler = std::move(it.handler);
            m.mnemonic = it.mnemonic;
            m.icon = std::move(it.icon);
            out.push_back(std::move(m));
        }
        ShellMenuAnswer answer;
        answer.slow_clsids = std::move(extra.slow_clsids);
        answer.handlers.reserve(extra.handlers.size());
        for (auto& h : extra.handlers) {
            ShellMenuHandlerStatus status;
            status.clsid = std::move(h.clsid);
            status.done = (h.flags & ipc::CTX_HANDLER_DONE) != 0;
            status.duplicate = (h.flags & ipc::CTX_HANDLER_DUPLICATE) != 0;
            status.elapsed_ms = h.elapsed_ms;
            status.rows = h.rows;
            answer.handlers.push_back(std::move(status));
        }
        OnCtxItems(id, std::move(out), partial, std::move(answer));
    };
#ifdef PULSE_ELEVATED_TEST_CLIENT
    ObserveShellCallbacksForReview(cb);
#endif
    if (own_shell_client_) ipc::ShellClient::Instance().Start(cb, ipc::ShellClient::StartMode::OnDemand);
#endif
}

void OpsManager::WorkerThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    ConfigureShellCallbacks();

    // The journal write that drops a finished item is folded into the write
    // that marks the next item active, when that item starts at once: both
    // describe the same queue, and the start write still lands before the next
    // item mutates anything. Otherwise (idle, an open, a cleanup, shutdown) the
    // pending write is made before the worker moves on. Each write is a
    // write-through replace (~2.5-3.4 ms on a SATA SSD), so a queue of Q items
    // costs Q+1 journal updates instead of 2Q.
    bool journal_end_pending = false;
    for (;;) {
        QueueItem item;
        std::wstring cleanup_root;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (journal_end_pending &&
                !(running_ && (AnyLaneBusyLocked() || recovery_cleanup_roots_.empty()) && !queue_.empty() &&
                  !InteractiveBlocksLocked(queue_.front()) && queue_.front().open_path.empty())) {
                lock.unlock();
                PersistJournal();
                journal_end_pending = false;
                lock.lock();
            }
            cv_.wait(lock, [this] {
                return !running_ || (!AnyLaneBusyLocked() && !recovery_cleanup_roots_.empty()) ||
                    (!queue_.empty() && !InteractiveBlocksLocked(queue_.front()));
            });
            if (!running_) break;
            if (!recovery_cleanup_roots_.empty() && !AnyLaneBusyLocked()) {
                cleanup_root = std::move(recovery_cleanup_roots_.front());
                recovery_cleanup_roots_.pop_front();
                recovery_cleanup_active_ = true;
            } else {
                item = std::move(queue_.front());
                queue_.pop_front();
                interactive_serial_only_.clear(); // A new primary has a different dependency footprint.
                primary_cleared_seq_ = 0;
                primary_checked_seq_ = 0;
                primary_target_tree_ = {};
                if (item.open_path.empty()) active_item_ = item;
                BumpUiRevision();
                cv_.notify_all();
            }
        }

        if (!cleanup_root.empty()) {
            if (std::exchange(journal_end_pending, false)) PersistJournal();
            ReconcileTemporaryFiles(cleanup_root);
            std::lock_guard<std::mutex> lock(mutex_);
            recovery_cleanup_active_ = false;
            continue;
        }

        if (item.open_path.empty() || journal_end_pending) PersistJournal();
        journal_end_pending = false;

        // Opens/verbs run on OpenThread — never block transfers.
        if (!item.open_path.empty()) continue;

        bool generated_directory_skip = false, generated_directory_failed = false;
        if (item.req.generated_directory_replay) {
            const auto& expected = *item.req.generated_directory_replay;
            const auto actual = CaptureGeneratedDirectory(expected.path);
            if (actual) {
                const bool same = actual->volume == expected.volume && actual->index_high == expected.index_high && actual->index_low == expected.index_low;
                generated_directory_failed = !same;
                generated_directory_skip = same && item.req.type == OpType::RestoreRecycle;
            } else {
                const DWORD attributes = GetFileAttributesW(expected.path.c_str());
                const DWORD error = GetLastError();
                const bool missing = attributes == INVALID_FILE_ATTRIBUTES && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
                generated_directory_failed = !missing || item.req.type != OpType::RestoreRecycle;
            }
        }
        // Resolve this on the worker after the move, never on the UI thread.
        // Ordinary deletes and generated-output replay retain their bin policy.
        if (item.req.type == OpType::RecycleDelete && item.req.only_if_empty &&
            !item.req.generated_output && !item.req.is_undo && item.req.sources.size() == 1) {
            const auto plain = path::StripExtendedPathPrefix(item.req.sources.front());
            if ((plain.starts_with(L"\\\\") && !plain.starts_with(L"\\\\?\\") && !plain.starts_with(L"\\\\.\\")) ||
                (plain.size() >= 3 && plain[1] == L':' && GetDriveTypeW(plain.substr(0, 3).c_str()) == DRIVE_REMOTE))
                item.req.type = OpType::RemoveEmptyFolder;
        }
        if (!generated_directory_failed && item.req.type == OpType::RecycleDelete && item.req.only_if_empty) {
            auto& sources = item.req.sources;
            sources.erase(std::remove_if(sources.begin(), sources.end(), [](const std::wstring& path) {
                std::error_code error;
                return !std::filesystem::is_directory(path, error) || !std::filesystem::is_empty(path, error) || error;
            }), sources.end());
        }
        const bool skip = generated_directory_skip || (item.req.only_if_empty && item.req.sources.empty());
        if (skip || generated_directory_failed) {
            SetStatus([&](OpStatus& status) {
                status.task_id = item.seq;
                status.active = false;
                status.phase = generated_directory_failed ? OpPhase::Failed : OpPhase::Completed;
                status.last_error = generated_directory_failed ? Win32Message(ERROR_FILE_INVALID) : std::wstring{};
                status.total_items = item.req.sources.size();
                status.completed_items = generated_directory_failed ? 0 : status.total_items;
                ++status.completed_ops;
            });
        }
        std::map<std::wstring, std::vector<std::wstring>> recycle_before;
        if (item.req.generated_output && item.req.is_undo && item.req.type == OpType::RecycleDelete && !skip && !generated_directory_failed)
            for (const auto& source : item.req.sources) recycle_before.emplace(source, GeneratedRecycleCandidates(source));
        const bool retrying = item.req.lock_retry || item.req.retry_failed_items || !item.req.close_first.empty();
        if (item.pending_versions.valid()) {
            try { item.req.source_versions = item.pending_versions.get(); }
            catch (...) { item.req.source_versions = std::make_shared<receipt::Sources>(); }
        }
        if (!retrying && !item.req.source_versions && !item.controlled && !item.copy_remainder &&
            !item.req.generated_output && !item.req.duplicate_cleanup && !item.req.only_if_empty &&
            (item.req.type == OpType::Move || item.req.type == OpType::Copy || item.req.type == OpType::Rename ||
             item.req.type == OpType::RealDelete || item.req.type == OpType::RecycleDelete) &&
            !IsShellTransferRequest(item.req))
            item.req.source_versions = receipt::Capture(item.req.sources, &stopping_);
        const bool run = !skip && !generated_directory_failed && (!retrying ||
                         PrepareLockRetry(item.req, item.seq));
        moved_sources_.clear();
        recycle_refused_.clear();
        recycle_refusal_ = RecycleRefusal::None;
        const auto diagnostic_started = GetTickCount64();
        diagnostics::runtime::Event("file_operation_begin", {{"task", item.seq},
            {"type", static_cast<uint64_t>(item.req.type)}, {"sources", item.req.sources.size()},
            {"undo", item.req.is_undo}, {"run", run}});
        if (!run) {
            // PrepareLockRetry already published the outcome.
        } else if (item.controlled) {
            RunControlled(item.controlled, item.seq);
        } else if (item.req.type == OpType::Copy || item.req.type == OpType::Move) {
            RunTransfer(item.req, item.seq, item.copy_remainder);
        } else {
            RunShellOp(item.req, item.seq);
        }
        std::map<std::wstring, std::wstring> recycled_payloads;
        for (const auto& [source, before] : recycle_before) {
            auto after = GeneratedRecycleCandidates(source);
            std::erase_if(after, [&](const auto& value) { return std::find(before.begin(), before.end(), value) != before.end(); });
            if (after.size() == 1) recycled_payloads.emplace(source, after.front());
            else if (ExecutionStatus().phase == OpPhase::Completed) {
                recycled_payloads.emplace(source, std::wstring{});
                OutputDebugStringW((L"Pulse generated recycle receipt unresolved; replay blocked: " + source + L"\n").c_str());
                SetStatus([&](OpStatus& status) {
                    status.phase = OpPhase::Failed;
                    status.last_error = Win32Message(ERROR_FILE_INVALID);
                });
            }
        }
        const auto diagnostic_status = ExecutionStatus();
        bool run_deferred_undo = false;
        diagnostics::runtime::Event("file_operation_end", {{"task", item.seq},
            {"phase", static_cast<uint64_t>(diagnostic_status.phase)}, {"items", diagnostic_status.completed_items},
            {"bytes", diagnostic_status.transferred_bytes}, {"has_error", !diagnostic_status.last_error.empty()},
            {"elapsed_ms", GetTickCount64() - diagnostic_started}});
        {
            std::lock_guard<std::mutex> lock(mutex_);
            FinishedTask finished;
            if (item.req.delete_report) item.req.delete_report->ready.store(true, std::memory_order_release);
            finished.task_id = item.seq;
            finished.type = item.req.type;
            finished.is_undo = item.req.is_undo;
            finished.sources = item.req.sources;
            finished.success = diagnostic_status.phase == OpPhase::Completed;
            if (!finished.success && !diagnostic_status.active && diagnostic_status.task_id == item.seq)
                finished.final_status = diagnostic_status;
            if (item.controlled) {
                finished.controlled_result = item.controlled->status.result;
                RetainControlledLocked(item.controlled);
            }
            if (finished.success && !recycle_refused_.empty() && item.req.offer_permanent_on_refusal) {
                finished.recycle_refused = std::move(recycle_refused_);
                finished.refused_versions = item.req.source_versions;
            }
            finished.recycle_refusal = recycle_refusal_;
            recycle_refused_.clear();
            if (!moved_sources_.empty()) {
                // One set instead of a search per source: a move of n items
                // compared n * n paths here.
                std::unordered_set<std::wstring> moved;
                moved.reserve(moved_sources_.size());
                for (const auto& path : moved_sources_) moved.insert(pulse::path::FoldedKey(path));
                for (const auto& source : item.req.sources)
                    if (moved.contains(pulse::path::FoldedKey(source))) finished.moved_sources.push_back(source);
            }
            finished_tasks_.push_back(std::move(finished));
            if (!diagnostic_status.active && diagnostic_status.task_id == item.seq) {
                final_statuses_.push_back(diagnostic_status);
                while (final_statuses_.size() > 16) final_statuses_.pop_front();
                if (retained_task_ids_.contains(item.seq))
                    retained_final_statuses_.insert_or_assign(item.seq, diagnostic_status);
            }
            active_item_.reset();
            primary_target_tree_ = {};
            BumpUiRevision();
            cv_.notify_all();
            if (history_replay_ && !history_replay_->redo && history_replay_->active_task == item.seq) {
                const auto original = history_replay_->steps[history_replay_->step];
                for (auto& entry : undo_) if (entry.task_id == original)
                    for (const auto& [source, payload] : recycled_payloads)
                        entry.recycle_payloads.insert_or_assign(source, payload);
            }
            FinishHistoryRequestLocked(item.seq, diagnostic_status.task_id == item.seq &&
                diagnostic_status.phase == OpPhase::Completed && diagnostic_status.last_error.empty() &&
                diagnostic_status.completed_items >= item.req.sources.size());
            if (deferred_undo_group_ && !GroupPendingLocked(deferred_undo_group_)) {
                deferred_undo_group_ = 0;
                run_deferred_undo = true;
            }
        }
        // Prepare the immutable persistence payload on the operation worker.
        // A concurrent UI reader may also build it; publication keeps one identity.
        (void)UndoJsonSnapshot();
        if (run_deferred_undo) Undo();
        if (notify_) notify_();
        journal_end_pending = true;
    }
    if (journal_end_pending) PersistJournal();

#ifndef PULSE_ELEVATED_HOST
    if (own_shell_client_) ipc::ShellClient::Instance().Stop();
#endif
    CoUninitialize();
}

// ---------------------------------------------------------------------------
// Context-menu forwarding thread: keeps ShellClient::Submit (which may spawn
// or reconnect to pulse_shell) off the UI thread and out of the transfer queue.
// ---------------------------------------------------------------------------
void OpsManager::SetShellMenuCallback(ShellMenuCallback cb) {
    std::lock_guard<std::mutex> lock(menu_mutex_);
    menu_cb_ = std::move(cb);
}

uint32_t OpsManager::QueryShellMenu(std::vector<std::wstring> paths, void* owner_hwnd,
                                    bool background, bool extended,
                                    std::vector<std::wstring> disabled_clsids) {
    MenuJob job;
    job.kind = MenuJob::Kind::Query;
    job.owner_hwnd = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(owner_hwnd));
    job.background = background;
    job.extended = extended;
    job.paths = std::move(paths);
    job.disabled_clsids = std::move(disabled_clsids);
    uint32_t token = 0;
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        if (!menu_running_) return 0;
        token = next_menu_token_++;
        job.token = token;
        menu_queue_.push_back(std::move(job));
    }
    menu_cv_.notify_all();
    return token;
}

void OpsManager::InvokeShellMenu(uint32_t token, uint32_t item_id,
                                 std::wstring verb, std::wstring text) {
    MenuJob job;
    job.kind = MenuJob::Kind::Invoke;
    job.token = token;
    job.item_id = item_id;
    job.verb = std::move(verb);
    job.text = std::move(text);
    {
        std::scoped_lock lock(mutex_, menu_mutex_);
        if (update_preparing_ || !menu_running_) return;
        menu_queue_.push_back(std::move(job));
    }
    menu_cv_.notify_all();
}

void OpsManager::CloseShellMenu(uint32_t token) {
    MenuJob job;
    job.kind = MenuJob::Kind::Close;
    job.token = token;
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        if (!menu_running_) return;
        menu_queue_.push_back(std::move(job));
    }
    menu_cv_.notify_all();
}

bool OpsManager::RunShellVerb(std::vector<std::wstring> shell_ids, std::wstring verb, bool background,
                              void* owner_hwnd) {
    if (shell_ids.empty() || std::any_of(shell_ids.begin(), shell_ids.end(),
                                         [](const std::wstring& id) { return id.empty(); }))
        return false;
    MenuJob job;
    job.kind = MenuJob::Kind::Verb;
    job.owner_hwnd = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(owner_hwnd));
    job.background = background;
    job.paths = std::move(shell_ids);
    job.verb = std::move(verb);
    {
        std::scoped_lock lock(mutex_, menu_mutex_);
        if (update_preparing_ || !menu_running_) return false;
        menu_queue_.push_back(std::move(job));
    }
    menu_cv_.notify_all();
    return true;
}

bool OpsManager::RenameShellItem(std::wstring shell_id, std::wstring new_name) {
    if (shell_id.empty() || new_name.empty()) return false;
    MenuJob job;
    job.kind = MenuJob::Kind::Rename;
    job.paths.push_back(std::move(shell_id));
    job.text = std::move(new_name);
    {
        std::scoped_lock lock(mutex_, menu_mutex_);
        if (update_preparing_ || !menu_running_) return false;
        menu_queue_.push_back(std::move(job));
    }
    menu_cv_.notify_all();
    return true;
}

std::wstring OpsManager::TakeShellVerbError() {
    std::lock_guard<std::mutex> lock(menu_mutex_);
    return std::exchange(shell_verb_error_, std::wstring());
}

bool OpsManager::ConsumeCtxQueryDone(uint32_t id) {
    ShellMenuCallback cb;
    uint32_t token = 0;
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        const auto it = menu_token_by_session_.find(id);
        if (it == menu_token_by_session_.end()) return false;
        token = it->second;
        menu_token_by_session_.erase(it);
        menu_session_by_token_.erase(token);
        cb = menu_cb_;
    }
    // An empty final response ends the UI token, including synchronous failures.
    if (cb) cb(token, {}, false, {});
    return true;
}

bool OpsManager::ConsumeCtxInvokeDone(uint32_t id) {
    std::lock_guard<std::mutex> lock(menu_mutex_);
    return ctx_invoke_ids_.erase(id) != 0;
}

bool OpsManager::TakeCtxInvokeDone() {
    return ctx_invoke_done_.exchange(0, std::memory_order_acq_rel) != 0;
}

void OpsManager::OnCtxItems(uint32_t client_id, std::vector<ShellMenuItem> items,
                            bool partial, ShellMenuAnswer answer) {
    ShellMenuCallback cb;
    uint32_t token = 0;
    {
        std::lock_guard<std::mutex> lock(menu_mutex_);
        auto it = menu_token_by_session_.find(client_id);
        if (it == menu_token_by_session_.end()) return; // session already closed
        token = it->second;
        cb = menu_cb_;
        if (!partial) {
            // Keep token mapping until close/invoke; partial must not drop it.
        }
    }
    if (cb) cb(token, std::move(items), partial, std::move(answer));
}

void OpsManager::DispatchMenuJob(const MenuJob& job) {
    auto& client = ipc::ShellClient::Instance();
    switch (job.kind) {
    case MenuJob::Kind::Query: {
        const uint32_t id = client.QueryContextMenu(
            job.paths, job.owner_hwnd, job.background, job.extended,
            job.disabled_clsids, [this, token = job.token](uint32_t request) {
                std::lock_guard<std::mutex> lock(menu_mutex_);
                menu_session_by_token_[token] = request;
                menu_token_by_session_[request] = token;
            });
        if (id == 0) {
            ShellMenuCallback cb;
            { std::lock_guard<std::mutex> lock(menu_mutex_); cb = menu_cb_; }
            if (cb) cb(job.token, {}, false, {});
        }
        break;
    }
    case MenuJob::Kind::Invoke: {
        uint32_t session = 0;
        {
            std::lock_guard<std::mutex> lock(menu_mutex_);
            auto it = menu_session_by_token_.find(job.token);
            if (it == menu_session_by_token_.end()) {
                shell_verb_error_ = std::wstring(l10n::Get(l10n::StringId::OpFailed).c_str()) + L" | " +
                    FormatOpFailureText(OpFailureContext::Transfer, HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE));
            } else {
                session = it->second;
                menu_session_by_token_.erase(it);
                menu_token_by_session_.erase(session);
            }
        }
        if (session == 0) {
            if (notify_) notify_();
            break;
        }
        const uint32_t id = client.InvokeContextMenu(session, job.item_id,
            job.verb, job.text, [this](uint32_t request) {
                std::lock_guard<std::mutex> lock(menu_mutex_);
                ctx_invoke_ids_.insert(request);
            });
        if (id == 0) {
            {
                std::lock_guard<std::mutex> lock(menu_mutex_);
                shell_verb_error_ = l10n::Get(l10n::StringId::TheFileOperationServiceIsNotRunning).c_str();
                if (shell_verb_error_.empty())
                    shell_verb_error_ = FormatOpFailureText(OpFailureContext::Transfer,
                        HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE));
            }
            ctx_invoke_done_.fetch_add(1, std::memory_order_acq_rel);
            if (notify_) notify_();
        }
        break;
    }
    case MenuJob::Kind::Close: {
        uint32_t session = 0;
        {
            std::lock_guard<std::mutex> lock(menu_mutex_);
            auto it = menu_session_by_token_.find(job.token);
            if (it == menu_session_by_token_.end()) break;
            session = it->second;
            menu_session_by_token_.erase(it);
            menu_token_by_session_.erase(session);
        }
        client.CloseContextMenu(session);
        break;
    }
    case MenuJob::Kind::Verb:
    case MenuJob::Kind::Rename: {
        const bool refresh = job.kind == MenuJob::Kind::Rename || _wcsicmp(job.verb.c_str(), L"delete") == 0 ||
                             _wcsicmp(job.verb.c_str(), L"paste") == 0 ||
                             _wcsnicmp(job.verb.c_str(), L"drop:", 5) == 0;
        const auto accepted = [this, refresh](uint32_t request) {
            std::lock_guard<std::mutex> lock(menu_mutex_);
            shell_verb_ids_[request] = refresh;
        };
        const uint32_t id = job.kind == MenuJob::Kind::Verb
            ? client.ShellVerb(job.paths, job.owner_hwnd, job.background, job.verb, accepted)
            : client.Rename(job.paths.front(), job.text, accepted);
        if (id == 0) {
            {
                std::lock_guard<std::mutex> lock(menu_mutex_);
                shell_verb_error_ = l10n::Get(l10n::StringId::TheFileOperationServiceIsNotRunning).c_str();
            }
            if (notify_) notify_();
        }
        break;
    }
    }
}

void OpsManager::MenuThread() {
    for (;;) {
        MenuJob job;
        {
            std::unique_lock<std::mutex> lock(menu_mutex_);
            menu_cv_.wait(lock, [this] { return !menu_queue_.empty() || !menu_running_; });
            if (!menu_running_) break; // drop queued jobs; sessions die with the host
            job = std::move(menu_queue_.front());
            menu_queue_.pop_front();
            menu_dispatching_ = true;
        }
        DispatchMenuJob(job);
        {
            std::lock_guard<std::mutex> lock(menu_mutex_);
            menu_dispatching_ = false;
        }
    }
}

namespace {

// System.FileName / System.Size / System.DateModified (propkey.h), kept in
// this file: the many targets built from it need no propsys import.
constexpr PROPERTYKEY kKeyFileName{{0x41CF5AE0, 0xF75A, 0x4806, {0xBD, 0x87, 0x59, 0xC7, 0xD9, 0x24, 0x8E, 0xB9}}, 100};
constexpr PROPERTYKEY kKeySize{{0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}}, 12};
constexpr PROPERTYKEY kKeyDateModified{{0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}}, 14};

// ---------------------------------------------------------------------------
// Phone operations (IsShellTransferRequest): what Pulse reads itself before
// handing the transfer to the shell host. The worker thread is an STA, as
// the WPD shell folders want; every call here may wait on the device.
// ---------------------------------------------------------------------------
struct ShellEntry {
    std::wstring name;        // leaf name with its extension (System.FileName)
    bool directory = false;
    uint64_t bytes = 0;
    FILETIME modified{};
};

class ShellItemRef {
public:
    ShellItemRef() = default;
    ShellItemRef(const ShellItemRef&) = delete;
    ShellItemRef& operator=(const ShellItemRef&) = delete;
    ~ShellItemRef() { if (item_) item_->Release(); }
    IShellItem* get() const { return item_; }
    IShellItem** put() { if (item_) { item_->Release(); item_ = nullptr; } return &item_; }
private:
    IShellItem* item_ = nullptr;
};

std::wstring ShellParsingName(const std::wstring& path) {
    return IsShellItemId(path) ? path : pulse::path::StripExtendedPathPrefix(path);
}

HRESULT OpenShellItem(const std::wstring& path, ShellItemRef& out) {
    return shell_id::CreateItem(ShellParsingName(path), IID_PPV_ARGS(out.put()));
}

std::wstring ShellItemName(IShellItem* item, SIGDN form) {
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(form, &raw)) || !raw) return {};
    std::wstring text(raw);
    CoTaskMemFree(raw);
    return text;
}

ShellEntry ReadShellEntry(IShellItem* item) {
    ShellEntry entry;
    SFGAOF attrs = 0;
    item->GetAttributes(SFGAO_FOLDER | SFGAO_STREAM, &attrs);
    entry.directory = (attrs & SFGAO_FOLDER) && !(attrs & SFGAO_STREAM);
    IShellItem2* item2 = nullptr;
    if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&item2))) && item2) {
        PWSTR raw = nullptr;
        if (SUCCEEDED(item2->GetString(kKeyFileName, &raw)) && raw) {
            entry.name = raw;
            CoTaskMemFree(raw);
        }
        ULONGLONG size = 0;
        if (!entry.directory && SUCCEEDED(item2->GetUInt64(kKeySize, &size))) entry.bytes = size;
        item2->GetFileTime(kKeyDateModified, &entry.modified);
        item2->Release();
    }
    if (entry.name.empty()) entry.name = ShellItemName(item, SIGDN_PARENTRELATIVEEDITING);
    if (entry.name.empty()) entry.name = ShellItemName(item, SIGDN_NORMALDISPLAY);
    return entry;
}

std::wstring LowerName(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(std::towlower(c));
    return text;
}

// The children of a phone folder by lower-case name: what a copy into it
// would collide with.
std::unordered_map<std::wstring, ShellEntry> ListShellChildren(IShellItem* folder,
                                                               const std::atomic<bool>& cancel) {
    std::unordered_map<std::wstring, ShellEntry> out;
    IEnumShellItems* children = nullptr;
    if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&children))) || !children)
        return out;
    for (;;) {
        if (cancel.load()) break;
        IShellItem* child = nullptr;
        if (children->Next(1, &child, nullptr) != S_OK || !child) break;
        ShellEntry entry = ReadShellEntry(child);
        child->Release();
        if (!entry.name.empty()) out.emplace(LowerName(entry.name), std::move(entry));
    }
    children->Release();
    return out;
}

// Whether `item` sits right in `folder`. Compared as shell items: a phone
// item's id is its ID list, with no path to cut a parent from.
bool ShellItemInFolder(IShellItem* item, IShellItem* folder) {
    if (!item || !folder) return false;
    IShellItem* parent = nullptr;
    if (FAILED(item->GetParent(&parent)) || !parent) return false;
    int order = 1;
    const bool same = SUCCEEDED(parent->Compare(folder, SICHINT_CANONICAL, &order)) && order == 0;
    parent->Release();
    return same;
}

// 保留两者 in a phone folder: the name File Explorer would give the copy
// (\"a - 副本.jpg\", \"a - 副本 (2).jpg\"), checked against the folder's names.
std::wstring KeepBothShellName(const std::wstring& name, bool directory,
                               const std::function<bool(const std::wstring&)>& taken) {
    std::wstring stem = name;
    std::wstring extension;
    if (!directory) {
        const size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0) {
            stem = name.substr(0, dot);
            extension = name.substr(dot);
        }
    }
    // The name the shell gives a kept copy (FOF_RENAMEONCOLLISION), as in
    // Explorer's 保留两个文件: "a (2).jpg", "a (3).jpg"...
    for (unsigned index = 2; index < 10000; ++index) {
        std::wstring candidate = stem + L" (" + std::to_wstring(index) + L")" + extension;
        if (!taken(candidate)) return candidate;
    }
    return stem + L" (" + std::to_wstring(GetTickCount64()) + L")" + extension;
}

} // namespace

void OpsManager::CompleteShellRequest(const OpRequest& req, uint64_t task_id,
                                      std::vector<std::wstring> destinations) {
    CompletedOperation completed;
    completed.task_id = task_id;
    completed.type = req.type;
    // Local targets of a copy off the phone are real paths: the arrivals are
    // selected like any paste. Shell ids are never remapped as paths.
    completed.refresh_only = destinations.empty();
    if (!completed.refresh_only) {
        for (const auto& source : req.sources) completed.sources.push_back(source);
        completed.destinations = std::move(destinations);
    }
    completed.refresh_directories = req.refresh_directories;
    if (!IsShellItemId(req.dest_dir) && !req.dest_dir.empty())
        completed.refresh_directories.push_back(req.dest_dir);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        completions_.push_back(std::move(completed));
    }
    // The pane on the phone folder re-lists itself (like a phone verb).
    ctx_invoke_done_.fetch_add(1, std::memory_order_acq_rel);
}

void OpsManager::RunShellTransfer(const OpRequest& req, uint64_t task_id) {
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        const auto* item = active_item_ && active_item_->seq == task_id ? &*active_item_ : nullptr;
        transfer_cancel_.store(item && item->transfer_cancelled);
        transfer_pause_.store(false);
        pending_conflict_.reset();
        resolved_conflict_token_ = 0;
        transfer_active_.store(true);
        shell_cancel_requested_ = item && item->cancel_requested;
    }
    shell_activity_tick_ = GetTickCount64();
    SetStatus([&](OpStatus& st) {
        st.active = true;
        st.can_pause = false;  // the shell's copy cannot pause
        st.pause_requested = false;
        st.authorization = AuthorizationState::None;
        st.can_skip_authorization = false;
        st.type = req.type;
        st.task_id = task_id;
        st.phase = OpPhase::Scanning;
        st.percent = -1.0f;
        st.failures.clear();
        st.failed_items = 0;
        st.summary = l10n::IsChinese()
            ? std::wstring(l10n::Cn(L"正在准备")) + OpVerb(req.type) + L"…"
            : std::wstring(OpGerund(req.type)) + L" \u2014 preparing\u2026";
        st.last_error.clear();
        st.last_error_hr = S_OK;
        st.locked_path.clear();
        st.lock_owners.clear();
        st.source_label.clear();
        st.destination_label.clear();
        st.destination_dir = IsShellItemId(req.dest_dir) ? std::wstring() : req.dest_dir;
        st.current_item.clear();
        st.total_bytes = st.transferred_bytes = 0;
        st.total_items = st.completed_items = 0;
        st.bytes_per_second = st.peak_bytes_per_second = 0.0;
        st.items_per_second = st.peak_items_per_second = 0.0;
        st.speed_basis = OpSpeedBasis::Bytes;
        st.eta_seconds = 0;
    });
    const auto stop_requested = [&] {
        return transfer_cancel_.load() || shell_cancel_requested_.load() || stopping_.load();
    };
    OpRequest shown = req;  // names instead of shell ids, for the summaries
    const auto finish = [&](OpPhase phase, std::wstring error) {
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.pause_requested = false;
            st.completed_ops++;
            st.bytes_per_second = 0.0;
            st.eta_seconds = 0;
            st.phase = phase;
            if (phase == OpPhase::Completed) {
                st.percent = 100.0f;
                st.transferred_bytes = st.total_bytes;
                st.completed_items = (std::max)(st.completed_items, st.total_items);
                st.summary = Describe(shown) + l10n::Get(l10n::StringId::Completed).c_str();
                st.last_error.clear();
                st.last_error_hr = S_OK;
            } else if (error.empty()) {
                st.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
                st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Canceled_2).c_str();
            } else {
                st.last_error = std::move(error);
                st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Failed).c_str();
            }
        });
        {
            std::lock_guard<std::mutex> lock(transfer_control_mutex_);
            pending_conflict_.reset();
        }
        transfer_active_.store(false);
        current_req_id_.store(0);
        shell_cancel_requested_ = false;
    };

    ShellItemRef dest;
    const bool dest_shell = IsShellItemId(req.dest_dir);
    HRESULT hr = req.dest_dir.empty() ? E_INVALIDARG : OpenShellItem(req.dest_dir, dest);
    if (FAILED(hr)) {
        diagnostics::runtime::Event("shell_transfer_failed", {{"stage", 1},
            {"hresult", static_cast<uint32_t>(hr)}, {"dest_shell", dest_shell}});
        finish(OpPhase::Failed, FormatOpFailureText(OpFailureContext::Transfer, hr));
        return;
    }
    shown.dest_dir = dest_shell ? ShellItemName(dest.get(), SIGDN_DESKTOPABSOLUTEEDITING) : req.dest_dir;
    if (shown.dest_dir.empty()) shown.dest_dir = ShellItemName(dest.get(), SIGDN_NORMALDISPLAY);
    std::unordered_map<std::wstring, ShellEntry> dest_children;
    if (dest_shell) dest_children = ListShellChildren(dest.get(), transfer_cancel_);
    const auto dest_entry = [&](const std::wstring& name, ShellEntry* out) {
        if (dest_shell) {
            const auto found = dest_children.find(LowerName(name));
            if (found == dest_children.end()) return false;
            if (out) *out = found->second;
            return true;
        }
        const std::wstring path = JoinPath(req.dest_dir, name);
        bool directory = false;
        if (!PathExists(path, &directory)) return false;
        if (out) {
            TransferEntry metadata;
            out->name = name;
            out->directory = directory;
            if (ReadEntryMetadata(path, metadata)) {
                out->bytes = metadata.bytes;
                out->modified = metadata.modified;
            }
        }
        return true;
    };

    struct Planned {
        std::wstring source;
        ShellEntry entry;
        std::wstring display;      // where the dialog says it comes from
        bool conflict = false;
        bool self_copy = false;    // copied into its own folder: \"a - 副本\"
        bool keep_both = false;    // 保留两者: the shell names it \"a (2)\"
        std::wstring new_name;     // the name it is expected to get
    };
    std::vector<Planned> planned;
    planned.reserve(req.sources.size());
    for (const auto& source : req.sources) {
        if (stop_requested()) break;
        ShellItemRef item;
        hr = OpenShellItem(source, item);
        if (FAILED(hr)) {
            diagnostics::runtime::Event("shell_transfer_failed", {{"stage", 2},
                {"hresult", static_cast<uint32_t>(hr)}, {"dest_shell", dest_shell}});
            finish(OpPhase::Failed, FormatOpFailureText(OpFailureContext::Transfer, hr) + L" | " +
                                        (IsShellItemId(source) ? std::wstring() : source));
            return;
        }
        Planned p;
        p.source = source;
        p.entry = ReadShellEntry(item.get());
        p.display = IsShellItemId(source) ? ShellItemName(item.get(), SIGDN_DESKTOPABSOLUTEEDITING) : source;
        if (p.display.empty()) p.display = p.entry.name;
        const bool same_folder = ShellItemInFolder(item.get(), dest.get());
        if (same_folder) {
            if (req.type == OpType::Move) continue;  // already there
            p.self_copy = true;
        } else {
            p.conflict = dest_entry(p.entry.name, nullptr);
        }
        planned.push_back(std::move(p));
    }
    diagnostics::runtime::Event("shell_transfer_plan", {{"items", planned.size()},
        {"self_copy", static_cast<uint64_t>(std::count_if(planned.begin(), planned.end(),
                                                         [](const Planned& p) { return p.self_copy; }))},
        {"conflicts", static_cast<uint64_t>(std::count_if(planned.begin(), planned.end(),
                                                         [](const Planned& p) { return p.conflict; }))},
        {"dest_shell", dest_shell}});
    if (stop_requested()) {
        finish(OpPhase::Failed, {});
        return;
    }
    shown.sources.clear();
    for (const auto& p : planned) shown.sources.push_back(p.entry.name);
    if (shown.sources.empty() && !req.sources.empty()) shown.sources.push_back(FileName(req.sources.front()));
    SetStatus([&](OpStatus& st) {
        st.source_label = shown.sources.empty() ? std::wstring() : shown.sources.front();
        st.destination_label = FileName(shown.dest_dir);
        if (st.destination_label.empty()) st.destination_label = shown.dest_dir;
    });

    // Pulse's own conflict dialog, one item at a time (全部应用 repeats it).
    size_t conflicts_left = static_cast<size_t>(std::count_if(planned.begin(), planned.end(),
        [](const Planned& p) { return p.conflict; }));
    size_t conflicts_asked = 0;
    bool apply_all = false;
    ConflictChoice repeated = ConflictChoice::Replace;
    bool cancelled = false;
    std::vector<Planned> run;
    run.reserve(planned.size());
    for (auto& p : planned) {
        if (!p.conflict) {
            run.push_back(std::move(p));
            continue;
        }
        ConflictChoice choice = repeated;
        if (!apply_all) {
            ConflictItemInfo info;
            info.task_id = task_id;
            info.source = p.display;
            info.destination = JoinPath(shown.dest_dir, p.entry.name);
            info.source_size = p.entry.bytes;
            info.source_modified = p.entry.modified;
            info.source_is_directory = p.entry.directory;
            ShellEntry existing;
            if (dest_entry(p.entry.name, &existing)) {
                info.destination_size = existing.bytes;
                info.destination_modified = existing.modified;
                info.destination_is_directory = existing.directory;
            }
            info.remaining = conflicts_left;
            info.ordinal = ++conflicts_asked;
            info.type = req.type;
            info.keep_both_name = KeepBothShellName(p.entry.name, p.entry.directory,
                [&](const std::wstring& name) { return dest_entry(name, nullptr); });
            {
                std::lock_guard<std::mutex> lock(transfer_control_mutex_);
                info.token = next_conflict_token_++;
                pending_conflict_ = info;
                diagnostics::runtime::Event("operation_conflict_wait", {{"task", task_id}, {"token", info.token},
                    {"directory", info.source_is_directory}, {"remaining", info.remaining}});
                resolved_conflict_token_ = 0;
            }
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::WaitingForConflict;
                st.current_item = p.entry.name;
                st.summary = l10n::Get(l10n::StringId::WaitingForFileConflictsToBeResolved).c_str();
            });
            bool selected_apply_all = false;
            {
                std::unique_lock<std::mutex> lock(transfer_control_mutex_);
                transfer_control_cv_.wait(lock, [&] {
                    return transfer_cancel_.load() || stopping_.load() || resolved_conflict_token_ == info.token;
                });
                if (transfer_cancel_.load() || stopping_.load()) {
                    pending_conflict_.reset();
                    cancelled = true;
                    break;
                }
                choice = resolved_conflict_choice_;
                selected_apply_all = resolved_conflict_apply_all_;
                pending_conflict_.reset();
            }
            if (choice == ConflictChoice::Cancel) {
                cancelled = true;
                transfer_cancel_.store(true);
                item_control_.Cancel();
                break;
            }
            if (selected_apply_all) {
                apply_all = true;
                repeated = choice;
            }
        }
        --conflicts_left;
        if (choice == ConflictChoice::Skip) continue;
        if (choice == ConflictChoice::KeepBoth) {
            p.keep_both = true;
            p.new_name = KeepBothShellName(p.entry.name, p.entry.directory,
                [&](const std::wstring& name) {
                    if (dest_entry(name, nullptr)) return true;
                    return std::any_of(run.begin(), run.end(), [&](const Planned& other) {
                        return _wcsicmp(other.new_name.c_str(), name.c_str()) == 0;
                    });
                });
        }
        run.push_back(std::move(p));
    }
    if (cancelled || stop_requested()) {
        finish(OpPhase::Failed, {});
        return;
    }
    if (run.empty()) {
        finish(OpPhase::Completed, {});
        return;
    }

    uint64_t total_bytes = 0;
    bool has_directory = false;
    for (const auto& p : run) {
        total_bytes += p.entry.bytes;
        has_directory = has_directory || p.entry.directory;
    }
    SetStatus([&](OpStatus& st) {
        st.phase = OpPhase::Running;
        st.percent = 0.0f;
        st.total_items = run.size();
        st.completed_items = 0;
        // A folder's size is not known without walking the phone: count
        // items then; plain files show bytes, speed and the time left.
        st.speed_basis = has_directory || total_bytes == 0 ? OpSpeedBasis::Items : OpSpeedBasis::Bytes;
        st.total_bytes = st.speed_basis == OpSpeedBasis::Bytes ? total_bytes : 0;
        st.summary = ProgressSummary(req.type, run.size());
        st.current_item = run.front().entry.name;
    });

    // Plain, replaced and kept (保留两者) items go in one operation: a kept
    // one is given its \"a (2)\" name, which the shell also picks itself where
    // the original name is taken (Explorer's 保留两个文件). Copies into their
    // own folder go in a second with FOF_RENAMEONCOLLISION: \"a - 副本\", as a
    // paste in the same folder in Explorer.
    auto& client = ipc::ShellClient::Instance();
    const uint32_t op = req.type == OpType::Move ? ipc::STO_MOVE : ipc::STO_COPY;
    std::wstring failure;
    bool any_done = false;
    for (int pass = 0; pass < 2 && failure.empty() && !cancelled; ++pass) {
        std::vector<std::wstring> sources;
        std::vector<std::wstring> names;
        for (const auto& p : run) {
            if (p.self_copy != (pass == 1)) continue;
            sources.push_back(ShellParsingName(p.source));
            names.push_back(p.keep_both ? p.new_name : std::wstring());
        }
        if (sources.empty()) continue;
        // A phone (WPD) refuses a copy into the item's own folder with
        // FOF_RENAMEONCOLLISION (ERROR_NOT_SUPPORTED); Explorer pastes there
        // through the folder's drop target, which names it "a - 副本".
        const bool shell_paste = pass == 1 && dest_shell;
        if (shell_paste) sources.insert(sources.begin(), ShellParsingName(req.dest_dir));
        const auto accepted = [this](uint32_t request) { RegisterShellRequest(request); };
        const uint32_t id = shell_paste
            ? client.ShellVerb(sources, 0, true, L"drop:copy", accepted)
            : client.ShellTransfer(op, pass == 1 ? ipc::STF_RENAME_ON_COLLISION : 0u,
                                   ShellParsingName(req.dest_dir), sources, names, accepted);
        if (id == 0) {
            failure = l10n::Get(l10n::StringId::TheFileOperationServiceIsNotRunning).c_str();
            break;
        }
        if (stop_requested()) client.Cancel(id);
        uint32_t result = 0;
        bool request_cancelled = false;
        std::wstring error;
        if (!WaitShellDone(id, result, request_cancelled, error)) {
            // WaitShellDone published the interruption; end the task with it.
            transfer_active_.store(false);
            return;
        }
        diagnostics::runtime::Event("file_operation_shell_transfer", {{"task", task_id},
            {"request", id}, {"hresult", result}, {"cancelled", request_cancelled},
            {"items", sources.size()}, {"pass", static_cast<uint64_t>(pass)}, {"drop", shell_paste}});
        if (request_cancelled) cancelled = true;
        else if (FAILED(static_cast<HRESULT>(result)))
            failure = error.empty() ? l10n::Get(l10n::StringId::OpFailed).c_str() : error;
        else any_done = true;
    }
    if (any_done || cancelled || !failure.empty()) {
        // Even a cancelled or failed copy may have written part of it.
        std::vector<std::wstring> destinations;
        if (any_done && !dest_shell && failure.empty() && !cancelled)
            for (const auto& p : run)
                if (!p.self_copy) destinations.push_back(JoinPath(req.dest_dir, p.new_name.empty() ? p.entry.name : p.new_name));
        CompleteShellRequest(req, task_id, std::move(destinations));
    }
    if (cancelled) finish(OpPhase::Failed, {});
    else if (!failure.empty()) finish(OpPhase::Failed, failure);
    else finish(OpPhase::Completed, {});
}

void OpsManager::RunShellItemOp(const OpRequest& req, uint64_t task_id) {
    const bool create = req.type == OpType::CreateFolder || req.type == OpType::CreateTextFile;
    {
        std::lock_guard lock(mutex_);
        shell_cancel_requested_ = active_item_ && active_item_->seq == task_id && active_item_->cancel_requested;
    }
    shell_activity_tick_ = GetTickCount64();
    OpRequest shown = req;
    if (create) {
        shown.sources = {req.new_name};
    } else {
        // The summary names the first item, not its shell id.
        shown.sources.clear();
        for (size_t i = 0; i < req.sources.size(); ++i) {
            std::wstring name;
            if (i == 0) {
                ShellItemRef item;
                if (SUCCEEDED(OpenShellItem(req.sources[i], item))) name = ReadShellEntry(item.get()).name;
            }
            shown.sources.push_back(name.empty() ? FileName(req.sources[i]) : name);
        }
    }
    SetStatus([&](OpStatus& st) {
        st.active = true;
        st.can_pause = false;
        st.authorization = AuthorizationState::None;
        st.can_skip_authorization = false;
        st.type = req.type;
        st.task_id = task_id;
        st.phase = OpPhase::Running;
        st.percent = 0.0f;
        st.summary = Describe(shown);
        st.last_error.clear();
        st.last_error_hr = S_OK;
        st.failures.clear();
        st.failed_items = 0;
        st.locked_path.clear();
        st.lock_owners.clear();
        st.source_label = shown.sources.empty() ? L"" : shown.sources.front();
        st.destination_label.clear();
        st.current_item = st.source_label;
        st.total_bytes = st.transferred_bytes = 0;
        st.total_items = create ? 1 : req.sources.size();
        st.completed_items = 0;
        st.bytes_per_second = st.peak_bytes_per_second = 0.0;
        st.items_per_second = st.peak_items_per_second = 0.0;
        st.speed_basis = create ? OpSpeedBasis::None : OpSpeedBasis::Items;
        st.eta_seconds = 0;
    });
    const uint32_t op = req.type == OpType::CreateFolder ? ipc::STO_NEW_FOLDER
                      : req.type == OpType::CreateTextFile ? ipc::STO_NEW_FILE
                      : ipc::STO_DELETE;
    std::vector<std::wstring> sources;
    if (!create)
        for (const auto& source : req.sources) sources.push_back(ShellParsingName(source));
    const uint32_t id = shell_cancel_requested_.load() || stopping_.load() ? 0u
        : ipc::ShellClient::Instance().ShellTransfer(op, 0u, create ? ShellParsingName(req.dest_dir) : std::wstring(),
              sources, create ? std::vector<std::wstring>{req.new_name} : std::vector<std::wstring>{},
              [this](uint32_t request) { RegisterShellRequest(request); });
    uint32_t hr = 0;
    bool cancelled = shell_cancel_requested_.load() || stopping_.load();
    std::wstring error;
    if (id != 0) {
        if (shell_cancel_requested_.load()) ipc::ShellClient::Instance().Cancel(id);
        if (!WaitShellDone(id, hr, cancelled, error)) return;
    } else if (!cancelled) {
        hr = static_cast<uint32_t>(E_FAIL);
        error = l10n::Get(l10n::StringId::TheFileOperationServiceIsNotRunning).c_str();
    }
    const bool ok = id != 0 && SUCCEEDED(static_cast<HRESULT>(hr)) && !cancelled;
    // A new folder is named by its Pulse path (the phone folder's, plus the
    // leaf), so the rename-in-place intent finds the row once it is listed.
    std::vector<std::wstring> destinations;
    if (create && ok && !req.refresh_directories.empty())
        destinations.push_back(JoinPath(req.refresh_directories.front(), req.new_name));
    if (id != 0) CompleteShellRequest(req, task_id, std::move(destinations));
    current_req_id_.store(0);
    shell_cancel_requested_ = false;
    SetStatus([&](OpStatus& st) {
        st.active = false;
        st.percent = -1.0f;
        st.completed_ops++;
        if (ok) {
            st.phase = OpPhase::Completed;
            st.completed_items = st.total_items;
            st.summary = Describe(shown) + l10n::Get(l10n::StringId::Completed).c_str();
        } else if (cancelled) {
            st.phase = OpPhase::Failed;
            st.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
        } else {
            st.phase = OpPhase::Failed;
            st.last_error = error.empty() ? l10n::Get(l10n::StringId::OpFailed).c_str() : error;
        }
    });
}

void OpsManager::RunTransfer(const OpRequest& req, uint64_t task_id, const CopyRemainderPtr& remainder) {
    const uint64_t receipt_epoch = RecentCopyHints().BeginMutation();
    // A phone's items have no path for Pulse's engine: Explorer's does it.
    if (IsShellTransferRequest(req)) {
        RunShellTransfer(req, task_id);
        return;
    }
    struct TimingReport {
        uint64_t task;
        uint64_t conflict_count_probes = 0;
        uint64_t pool_threads = 0, pooled_files = 0;
        bool medium_pool_enabled = false;
        bool enabled = diagnostics::runtime::Enabled();
        std::chrono::steady_clock::duration serial_copy_work_ms{}, source_hash_work_ms{}, target_hash_work_ms{}, commit_work_ms{};
        std::chrono::steady_clock::duration directory_create_work{}, directory_metadata_work{}, device_lookup_work{};
        size_t inherited_device_lookups = 0, checked_merge_topology_dirs = 0;
        TransferStageTiming timing{GetTickCount64()};
        ~TimingReport() {
            if (!enabled) return;
            const auto now = GetTickCount64();
            diagnostics::runtime::Event("file_transfer_pool", {{"task", task},
                {"pool_threads", pool_threads}, {"medium_pool_enabled", medium_pool_enabled},
                {"pooled_files", pooled_files}});
            const auto us = [](auto duration) {
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
            };
            diagnostics::runtime::Event("copy_directory_stages", {{"task", task},
                {"create_us", us(directory_create_work)}, {"metadata_us", us(directory_metadata_work)},
                {"device_lookup_us", us(device_lookup_work)}, {"inherited_device_lookups", inherited_device_lookups},
                {"checked_merge_topology_dirs", checked_merge_topology_dirs}});
            diagnostics::runtime::Event("file_transfer_stages", {{"task", task},
                {"preparation_ms", timing.PreparationMs(now)},
                {"preparation_complete", timing.preparation_complete},
                {"execution_wall_ms", timing.ExecutionWallMs(now)},
                {"first_copy_callback_seen", timing.copy_callback_seen},
                {"first_copy_callback_ms", timing.FirstCopyCallbackMs()},
                {"worker_total_ms", now - timing.started},
                {"conflict_count_probes", conflict_count_probes},
                {"serial_copy_work_ms", static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(serial_copy_work_ms).count())}, {"source_hash_work_ms", static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(source_hash_work_ms).count())},
                {"target_hash_work_ms", static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(target_hash_work_ms).count())}, {"staged_commit_work_ms", static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(commit_work_ms).count())}});
        }
    } stage_report{task_id};
    // Includes callback/pause work within each API call; excludes pooled copies.
    auto measure_work = [&](std::chrono::steady_clock::duration& accumulated, auto&& work) {
        if (!stage_report.enabled) return work();
        const auto started = std::chrono::steady_clock::now();
        const auto result = work();
        const DWORD error = GetLastError();
        accumulated += std::chrono::steady_clock::now() - started;
        SetLastError(error);
        return result;
    };
#ifdef PULSE_ELEVATED_TEST_CLIENT
    ObserveTransferStartForReview(*this, task_id);
#endif
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        const auto* item = active_item_ && active_item_->seq == task_id ? &*active_item_ : nullptr;
        transfer_cancel_.store(item && item->transfer_cancelled);
        transfer_pause_.store(item && item->transfer_paused && !item->transfer_cancelled);
        pending_conflict_.reset();
        resolved_conflict_token_ = 0;
        transfer_active_.store(true);
    }

    SetStatus([&](OpStatus& st) {
        st.active = true;
        st.can_pause = true;
        st.pause_requested = transfer_pause_.load();
        st.authorization = AuthorizationState::None;
        st.can_skip_authorization = false;
        st.type = req.type;
        st.task_id = task_id;
        st.eta_detail = {};
        st.phase = OpPhase::Scanning;
        st.percent = -1.0f;
        st.failures.clear();
        st.failed_items = 0;
        st.summary = l10n::IsChinese()
            ? std::wstring(l10n::Cn(L"正在准备")) + OpVerb(req.type) + L"…"
            : std::wstring(OpGerund(req.type)) + L" \u2014 preparing\u2026";
        st.last_error.clear();
        st.last_error_hr = S_OK;
        st.locked_path.clear();
        st.lock_owners.clear();
        st.source_label = SourceLabelFor(req.sources);
        st.destination_label = FileName(req.dest_dir);
        if (st.destination_label.empty()) st.destination_label = req.dest_dir;
        st.destination_dir = req.dest_dir;
        st.current_item.clear();
        st.total_bytes = st.transferred_bytes = 0;
        st.total_items = st.completed_items = 0;
        st.bytes_per_second = st.peak_bytes_per_second = 0.0;
        st.items_per_second = st.peak_items_per_second = 0.0;
        st.speed_basis = OpSpeedBasis::Bytes;
        st.eta_seconds = 0;
    });

    TransferDiagnosticMonitor diagnostic_monitor(task_id, [this, task_id] {
        TransferDiagnosticSnapshot value;
        value.paused = transfer_pause_.load();
        value.cancelled = transfer_cancel_.load();
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock() || status_.task_id != task_id) return value;
        value.available = true;
        value.bytes = status_.transferred_bytes;
        value.total = status_.total_bytes;
        value.items = status_.completed_items;
        value.phase = static_cast<uint64_t>(status_.phase);
        return value;
    });

    // Time spent paused or waiting on a conflict. The rate clock skips it, so
    // after a resume the speed and estimate carry on where they were instead
    // of dropping to 0 and warming up again.
    std::shared_ptr<LargeCopyEtaEstimator> phase_eta;
    std::optional<LargeCopyPlan> phase_eta_plan;
    ULONGLONG phase_eta_held_ms = 0;
    bool eta_publish_pending = false;
    std::atomic<ULONGLONG> held_ms{ 0 };
    const auto rate_now = [&] { return GetTickCount64() - held_ms.load(); };
    std::wstring failure;
    HRESULT failure_hr = S_OK;   // lets a lock-style failure be traced to its owner
    std::optional<LockReport> move_lock_report;
    bool cancelled = transfer_cancel_.load() || stopping_.load();
    const auto stop_requested = [&] {
        cancelled = cancelled || transfer_cancel_.load() || stopping_.load();
        if (!cancelled && transfer_pause_.load()) {
            if (phase_eta) phase_eta->Invalidate();
            const auto previous = ExecutionStatus();
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Paused;
                st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Paused).c_str();
                st.bytes_per_second = 0.0;
                st.eta_seconds = 0;
            });
            const ULONGLONG held_from = GetTickCount64();
            std::unique_lock lock(transfer_control_mutex_);
            transfer_control_cv_.wait(lock, [&] {
                return transfer_cancel_.load() || stopping_.load() || !transfer_pause_.load();
            });
            cancelled = transfer_cancel_.load() || stopping_.load();
            lock.unlock();
            held_ms += GetTickCount64() - held_from;
            if (!cancelled) SetStatus([&](OpStatus& st) {
                st.phase = previous.phase;
                st.summary = previous.summary;
                st.bytes_per_second = previous.bytes_per_second;
                // A retired phase estimate must not reappear after resume.
                st.eta_seconds = phase_eta ? 0 : previous.eta_seconds;
                eta_publish_pending = phase_eta != nullptr;
            });
        }
        return cancelled;
    };
    if (!req.new_name.empty() && (req.type != OpType::Move || req.sources.size() != 1 ||
        !pulse::IsRenameFilename(req.new_name))) {
        failure_hr = E_INVALIDARG;
        failure = l10n::Get(l10n::StringId::TheMoveDestinationNameIsInvalid).c_str();
    }
    const auto root_name = [&](const std::wstring& source) {
        return req.new_name.empty() ? FileName(source) : req.new_name;
    };
    // Reject a folder targeted at itself or its own subtree before any fast
    // rename or authorization probe: MoveFileEx reports that as access denied.
    if (failure.empty() && !req.dest_dir.empty()) {
        for (const auto& source : req.sources) {
            std::wstring folder = source;
            while (folder.size() > 3 && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
            if (!folder.empty() && StartsWithPath(req.dest_dir, folder)) {
                failure_hr = HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER);
                failure = l10n::Get(l10n::StringId::CannotCopyOrMoveAFolderIntoItself).c_str() + source;
                break;
            }
        }
    }
    CopyRetryDirectoryPins copy_retry_pins;
    if (req.copied_move && failure.empty() && !stop_requested()) {
        // The previous attempt committed the bytes. Replaying the transfer
        // would run conflict handling a second time and create another copy.
        const auto& pending = *req.copied_move;
        const auto reader = preview_file::ForMutation(pending.source);
        const bool bound = req.type == OpType::Move && req.sources.size() == 1 &&
            req.sources.front() == pending.source && JoinPath(req.dest_dir, root_name(pending.source)) == pending.destination;
        const DWORD code = !bound ? ERROR_FILE_INVALID : stop_requested() ? ERROR_CANCELLED : receipt::FinishMove(pending);
        LockReport report;
        std::vector<OpFailure> failures;
        if (code == ERROR_SUCCESS) {
            moved_sources_ = req.sources;
            const std::vector<std::wstring> destinations{pending.destination};
            PushUndo(req, task_id, &destinations);
        } else if (code != ERROR_CANCELLED) {
            const HRESULT hr = HRESULT_FROM_WIN32(code);
            failure = FailureReason(l10n::Get(l10n::StringId::MoveCopiedSourceKept).c_str(), TransferFailureText(hr));
            failures.push_back({pending.source, pending.destination, failure, hr, req.copied_move});
            report = ProbeLock(req, task_id, hr, failure + L" | " + pending.source);
            std::lock_guard lock(mutex_);
            failed_retries_.push_back({task_id, MakeFailedRetryTemplate(req), failures});
            while (failed_retries_.size() > 8) failed_retries_.pop_front();
        } else {
            failure = l10n::Get(l10n::StringId::Canceled);
        }
        SetStatus([&](OpStatus& st) {
            st.active = st.pause_requested = false;
            st.phase = code ? OpPhase::Failed : OpPhase::Completed;
            st.total_items = 1;
            st.completed_items = code ? 0 : 1;
            st.percent = code ? -1.0f : 100.0f;
            st.last_error = failure;
            st.last_error_hr = HRESULT_FROM_WIN32(code);
            st.locked_path = report.path;
            st.lock_owners = report.owners;
            st.failed_items = failures.size();
            st.failures = std::move(failures);
            st.summary = Describe(req) + l10n::Get(!code ? l10n::StringId::Completed :
                code == ERROR_CANCELLED ? l10n::StringId::Canceled_2 : l10n::StringId::Failed).c_str();
            ++st.completed_ops;
        });
        transfer_active_.store(false);
        return;
    }
    const bool tree_replay = remainder && !remainder->tree_source.empty();
    bool retry_target_unavailable = false;
    std::optional<CopyRetryTarget> remainder_target;
    const auto reject_retry_target = [&] {
        retry_target_unavailable = true;
        failure_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
        failure = l10n::Get(l10n::StringId::OpCopyRemainderTargetUnavailable);
        // A missing language resource must never turn denial into permission.
        if (failure.empty()) failure = L"The original copy destination cannot be verified. No files were written.";
    };
    if (remainder && failure.empty() && !stop_requested()) {
        const auto target = copy_retry_pins.Open(req.dest_dir, true);
        if (!target || target->volume_path != remainder->volume_path ||
            target->id.volume != remainder->directory_id.volume ||
            target->id.index_high != remainder->directory_id.index_high ||
            target->id.index_low != remainder->directory_id.index_low) {
            reject_retry_target();
        } else {
            remainder_target = target;
        }
    }
    // Decide before the fast move mutates any source. A whole-request retry
    // after partial completion could duplicate copies or move items twice.
#ifndef PULSE_ELEVATED_HOST
    if (failure.empty() && !stop_requested() &&
        !remainder && !req.generated_output && !req.sources.empty() && !req.dest_dir.empty() &&
        NeedsShellTransfer(req.sources, req.dest_dir, req.type == OpType::Move, req.new_name)) {
        RunAuthorizedTransfer(req, task_id);
        return;
    }
#endif


    std::vector<TransferEntry> entries;
    std::vector<std::wstring> completed_sources;
    std::vector<std::wstring> completed_destinations;
    using ReplacementBackup = BoundReplacementBackup;
    std::vector<ReplacementBackup> replacement_backups;

    if (req.sources.empty() || req.dest_dir.empty()) {
        failure = l10n::Get(l10n::StringId::TheCopyOrMoveRequestIsMissingASourceOrDestination).c_str();
    }
    if (failure.empty() && !stop_requested() && req.is_undo && req.type == OpType::Move) {
        // A merged move can remove the now-empty source directories. Its
        // per-file undo must recreate them before attempting the fast rename.
        EnsureDirectories(req.dest_dir, failure);
    }

    // Source folders a rename into dest_dir has found on another volume.
    // Whether a rename can work depends only on the two parent folders, so
    // the other items of such a folder go straight to the per-file path
    // instead of each paying for a rename that fails the same way.
    std::unordered_set<std::wstring> rename_other_volume;
    // A single unobstructed same-volume move is an atomic rename and should
    // not be expanded into per-file work.
    if (failure.empty() && !stop_requested() && req.type == OpType::Move && req.sources.size() == 1) {
        const std::wstring destination = JoinPath(req.dest_dir, root_name(req.sources.front()));
        if (!PathExists(destination) && !stop_requested()) {
            const auto reader = preview_file::ForMutation(req.sources.front());
            if (!stop_requested() && MoveFileExW(req.sources.front().c_str(), destination.c_str(), 0)) {
                completed_sources = req.sources;
                moved_sources_ = req.sources;
                completed_destinations.push_back(destination);
                PushUndo(req, task_id, &completed_destinations);
                SetStatus([&](OpStatus& st) {
                    st.active = false;
                    st.pause_requested = false;
                    st.phase = OpPhase::Completed;
                    st.percent = 100.0f;
                    st.total_items = st.completed_items = 1;
                    st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
                    st.completed_ops++;
                });
                transfer_active_.store(false);
                return;
            }
            const DWORD move_error = GetLastError();
#ifndef PULSE_ELEVATED_HOST
            if (move_error == ERROR_ACCESS_DENIED || move_error == ERROR_PRIVILEGE_NOT_HELD ||
                move_error == ERROR_ELEVATION_REQUIRED) {
                // A locked descendant also makes a directory rename return access
                // denied. Elevation cannot release that handle; retain lock retry.
                move_lock_report = ProbeLock(req, task_id, HRESULT_FROM_WIN32(move_error),
                    Win32Message(move_error) + L" | " + req.sources.front());
                if (move_lock_report->Empty()) {
                    RunAuthorizedTransfer(req, task_id);
                    return;
                }
            }
#endif
            if (move_error != ERROR_NOT_SAME_DEVICE) {
                failure_hr = HRESULT_FROM_WIN32(move_error);
                failure = Win32Message(move_error) + L" | " + req.sources.front();
            } else {
                rename_other_volume.insert(pulse::path::FoldedKey(ParentOf(req.sources.front())));
            }
        }
    }

    namespace fsys = std::filesystem;
    const auto dir_key = [](const std::wstring& dir) {
        std::wstring key = dir;
        while (key.size() > 3 && key.back() == L'\\') key.pop_back();
        if (!key.empty()) CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
        return key;
    };
    std::optional<TargetListing> precheck_target_listing;
    std::unordered_map<std::wstring, GeneratedDirectoryReceipt> current_tree_dirs;
    PathPrefixSet intentionally_skipped_tree_dirs;
    std::wstring tree_source = tree_replay ? remainder->tree_source : std::wstring{};
    std::wstring tree_destination = tree_replay ? remainder->tree_destination : std::wstring{};
    // Keep the cost of a recoverable tree bounded and never hold unbounded
    // directory handles or large duplicate allocation in the undo history.
    constexpr size_t kMaxCopyRemainderEntries = 65536;
    constexpr size_t kMaxCopyRemainderDirectories = 2048;
    constexpr size_t kMaxCopyRemainderPathChars = 4 * 1024 * 1024;
    bool tree_binding_safe = true;
    std::unordered_set<std::wstring> allowed_empty_roots;
    bool primary_tree_published = false;
    bool primary_tree_safe_without_walk = false;
    bool target_tree_downgraded = false;
    const auto downgrade_target_tree = [&] {
        if (target_tree_downgraded || !primary_tree_published) return;
        target_tree_downgraded = true;
        primary_tree_safe_without_walk = false;
        std::lock_guard<std::mutex> lock(mutex_);
        if (primary_target_tree_.task_id == task_id) {
            primary_target_tree_.safe_without_walk = false;
            primary_target_tree_.unsafe = true;
        }
    };
    if (!tree_replay && failure.empty() && !stop_requested() && !req.is_undo && !req.generated_output &&
        !req.generated_directory_replay && !req.sources.empty() && !req.dest_dir.empty()) {
        if (req.sources.size() >= SourceListing::kMinSourcesPerFolder)
            precheck_target_listing.emplace(req.dest_dir, req.sources.size());
        PrimaryTargetTreeState proof;
        proof.task_id = task_id;
        std::unordered_set<std::wstring> seen_leaves;
        seen_leaves.reserve(req.sources.size());
        bool fallback_to_walk = false;
        for (const auto& source : req.sources) {
            if (stop_requested()) {
                fallback_to_walk = true;
                break;
            }
            const std::wstring leaf = root_name(source);
            if (leaf.empty() || !seen_leaves.insert(pulse::path::FoldedKey(leaf)).second) {
                fallback_to_walk = true;
                break;
            }
            if (precheck_target_listing && precheck_target_listing->SurelyAbsent(leaf)) continue;
            const std::wstring dest = JoinPath(req.dest_dir, leaf);
            const DWORD attrs = GetFileAttributesW(LongPathForApi(dest).c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                const DWORD error = GetLastError();
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
                fallback_to_walk = true;
                break;
            }
            if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                proof.unsafe = true;
                break;
            }
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                const bool same_location = _wcsicmp(source.c_str(), dest.c_str()) == 0 ||
                    SameFileObject(source, dest);
                if (same_location) continue;
                if (IsEmptyPlainDirectory(dest)) {
                    allowed_empty_roots.insert(dir_key(dest));
                    continue;
                }
                if (proof.preexisting_dirs.size() >= 65536) {
                    fallback_to_walk = true;
                    break;
                }
                proof.preexisting_dirs.push_back(dest);
            }
        }
        if (!fallback_to_walk) {
            proof.ready = true;
            proof.safe_without_walk = !proof.unsafe && proof.preexisting_dirs.empty();
            primary_tree_published = true;
            primary_tree_safe_without_walk = proof.safe_without_walk;
            std::lock_guard<std::mutex> lock(mutex_);
            primary_target_tree_ = std::move(proof);
        }
    }

    // Where each source's own entry is (npos: nothing to do for it). The
    // commit below looks roots up here instead of searching every entry.
    std::vector<size_t> root_entries(req.sources.size(), std::wstring::npos);
    std::unique_ptr<TransferEnumerationCursor> enumeration;
    bool enumeration_complete = true;
    size_t enumeration_batch_start = 0;
    const auto append_enumerated = [&](size_t limit) {
        TransferEnumerationCursor::Item item;
        while (limit-- && !stop_requested() && enumeration->Next(item)) {
            TransferEntry child;
            child.source = std::move(item.source); child.destination = std::move(item.destination);
            const auto& data = item.metadata;
            child.attributes = data.dwFileAttributes;
            child.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            child.reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            child.created = data.ftCreationTime; child.accessed = data.ftLastAccessTime;
            child.modified = data.ftLastWriteTime;
            child.bytes = child.directory ? 0 : (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
#ifdef PULSE_ELEVATED_TEST_CLIENT
            ObserveTransferScanForReview(*this, child.source);
#endif
            entries.push_back(std::move(child));
        }
        enumeration_complete = enumeration->Complete();
        if (enumeration->Error() != ERROR_SUCCESS) {
            failure_hr = HRESULT_FROM_WIN32(enumeration->Error());
            failure = l10n::Get(l10n::StringId::CouldNotScanTheSourceFolder).c_str() +
                enumeration->ErrorPath() + L" | " + Win32Message(enumeration->Error());
            enumeration_complete = false;
        }
    };
    wchar_t streaming_option[8]{};
    const bool streaming_requested = GetEnvironmentVariableW(L"PULSE_STREAMING_ENUMERATION", streaming_option, 8) == 1 && streaming_option[0] == L'1';
    if (!tree_replay && streaming_requested && failure.empty() && !stop_requested() && req.type == OpType::Copy &&
        !req.is_undo && req.sources.size() == 1 && !StartsWithPath(req.dest_dir, req.sources.front())) {
        TransferEntry root;
        root.source = req.sources.front(); root.destination = JoinPath(req.dest_dir, root_name(root.source));
        if (!PathExists(root.destination) && ReadEntryMetadata(root.source, root) && root.directory && !root.reparse) {
            enumeration = std::make_unique<TransferEnumerationCursor>();
            enumeration_complete = false;
            root_entries[0] = 0;
            entries.push_back(root);
#ifdef PULSE_ELEVATED_TEST_CLIENT
            ObserveTransferScanForReview(*this, root.source);
#endif
            enumeration->Start(root.source, root.destination);
            append_enumerated(TransferEnumerationCursor::InitialBatchLimit - 1);
            diagnostics::runtime::Event("file_transfer_streaming", {{"task", task_id}, {"initial_batch_limit", TransferEnumerationCursor::InitialBatchLimit},
                {"refill_batch_limit", TransferEnumerationCursor::RefillBatchLimit}});
        }
    }
    if (tree_replay && failure.empty() && !stop_requested()) {
        const auto base_key = dir_key(req.dest_dir);
        for (const auto& recorded : remainder->tree_directories) {
            if (stop_requested()) break;
            const auto parent_key = dir_key(ParentOf(recorded.path));
            if (parent_key != base_key && !current_tree_dirs.contains(parent_key)) {
                reject_retry_target();
                break;
            }
            const auto actual = copy_retry_pins.PinChild(recorded.path, remainder_target->id.volume);
            if (!actual || actual->volume != recorded.volume ||
                actual->index_high != recorded.index_high || actual->index_low != recorded.index_low) {
                reject_retry_target();
                break;
            }
            current_tree_dirs.emplace(dir_key(recorded.path), *actual);
        }
        std::unordered_set<std::wstring> checked_source_dirs;
        std::unordered_set<std::wstring> planned_target_dirs;
        const auto reject_source = [&](const std::wstring& source) {
            failure_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            failure = std::wstring(l10n::Get(l10n::StringId::OpCopyRemainderSourceChanged)) + L" | " + source;
        };
        for (size_t i = 0; i < req.sources.size() && failure.empty() && !stop_requested(); ++i) {
            TransferEntry entry;
            entry.source = req.sources[i];
            entry.destination = remainder->tree_destinations[i];
            const auto& original = remainder->versions[i];
            // Probe only selected pending paths and their source ancestors.
            // Do not enumerate completed subtrees or admit new source items.
            for (auto parent = ParentOf(entry.source); StartsWithPath(parent, tree_source) &&
                    checked_source_dirs.insert(parent).second; parent = ParentOf(parent)) {
                const auto attrs = GetFileAttributesW(LongPathForApi(parent).c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES ||
                    (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
                    reject_source(parent);
                    break;
                }
                if (parent == tree_source) break;
            }
            if (!failure.empty()) break;
            if (!ReadEntryMetadata(entry.source, entry) || entry.reparse || entry.directory != original.directory ||
                entry.bytes != original.bytes || CompareFileTime(&original.created, &entry.created) != 0 ||
                (!entry.directory && CompareFileTime(&original.modified, &entry.modified) != 0)) {
                reject_source(entry.source);
                break;
            }
            const auto parent_key = dir_key(ParentOf(entry.destination));
            if (parent_key != base_key && !current_tree_dirs.contains(parent_key) &&
                !planned_target_dirs.contains(parent_key)) {
                reject_retry_target();
                break;
            }
            if (entry.directory) {
                const auto key = dir_key(entry.destination);
                if (!current_tree_dirs.contains(key)) {
                    const auto attrs = GetFileAttributesW(LongPathForApi(entry.destination).c_str());
                    const auto error = GetLastError();
                    if (attrs != INVALID_FILE_ATTRIBUTES || (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)) {
                        reject_retry_target();
                        break;
                    }
                    planned_target_dirs.insert(key);
                }
                // Metadata is part of the old plan, not of a changed listing.
                entry.accessed = original.accessed;
                entry.modified = original.modified;
                entry.attributes = original.attributes;
            }
            root_entries[i] = entries.size();
            entries.push_back(std::move(entry));
        }
        if (failure.empty() && !cancelled)
            diagnostics::runtime::Event("copy_remainder_tree_replay", {{"task", task_id}, {"entries", entries.size()},
                {"known_directories", current_tree_dirs.size()}, {"new_directories", planned_target_dirs.size()}});
    }
    if (!tree_replay && !enumeration && failure.empty() && !stop_requested()) {
        const SourceListing listing(req.sources);
        // Names a rename below brings in are added, so a later source with
        // the same name still finds its target taken.
        if (!precheck_target_listing) precheck_target_listing.emplace(req.dest_dir, req.sources.size());
        TargetListing& target_listing = *precheck_target_listing;
        for (size_t source_index = 0; source_index < req.sources.size(); ++source_index) {
            const std::wstring& source = req.sources[source_index];
#ifdef PULSE_ELEVATED_TEST_CLIENT
            ObserveTransferScanForReview(*this, source);
#endif
            if (stop_requested()) break;
            TransferEntry root;
            root.source = source;
            root.destination = JoinPath(req.dest_dir, root_name(source));
            if (const ListedSource* listed = listing.Find(source)) {
                root.directory = (listed->attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                root.reparse = (listed->attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                root.attributes = listed->attributes;
                root.created = listed->created;
                root.accessed = listed->accessed;
                root.modified = listed->modified;
                root.bytes = root.directory ? 0 : listed->bytes;
            } else if (!ReadEntryMetadata(source, root)) {
                {
                    const DWORD code = GetLastError();
                    failure_hr = HRESULT_FROM_WIN32(code);
                    failure = Win32Message(code) + L" | " + source;
                }
                break;
            }
            // Opening both ends to compare them is only needed when the target
            // name is taken; most targets are new.
            bool destination_exists = !target_listing.SurelyAbsent(root_name(source)) &&
                PathExists(root.destination);
            const bool same_location =
                _wcsicmp(root.source.c_str(), root.destination.c_str()) == 0 ||
                (destination_exists && SameFileObject(root.source, root.destination));
            if (same_location && req.type == OpType::Move) {
                // Dropping an item onto its current folder is a no-op, like Explorer.
                continue;
            }
            if (remainder) {
                const auto& original = remainder->versions[source_index];
                if (root.directory || root.reparse || same_location || original.bytes != root.bytes ||
                    CompareFileTime(&original.created, &root.created) != 0 ||
                    CompareFileTime(&original.modified, &root.modified) != 0) {
                    failure_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
                    failure = std::wstring(l10n::Get(l10n::StringId::OpCopyRemainderSourceChanged)) + L" | " + source;
                    break;
                }
            }
            if (same_location && req.type == OpType::Copy) {
                root.destination = UniqueCopyPath(root.destination, root.directory);
                destination_exists = PathExists(root.destination);
            }
            if (root.directory && StartsWithPath(req.dest_dir, root.source)) {
                failure = l10n::Get(l10n::StringId::CannotCopyOrMoveAFolderIntoItself).c_str() + source;
                break;
            }
            root.destination_preexisting = destination_exists;
            // On one volume a move is a rename however many items are dropped
            // (#60). Recorded as completed at once so a later failure still
            // offers undo for it; anything a rename cannot do (another volume,
            // a lock) takes the per-file path below.
            if (stop_requested()) break;
            if (req.type == OpType::Move && !root.destination_preexisting) {
                std::wstring parent_key = pulse::path::FoldedKey(ParentOf(source));
                if (!rename_other_volume.contains(parent_key)) {
                    const auto reader = preview_file::ForMutation(source);
                    if (!stop_requested() && MoveFileExW(source.c_str(), root.destination.c_str(), 0)) {
                        target_listing.Added(root_name(source));
                        root.renamed = true;
                        root.completed = true;
                        root.source_removed = true;
                        root_entries[source_index] = entries.size();
                        entries.push_back(root);
                        continue;
                    }
                    if (GetLastError() == ERROR_NOT_SAME_DEVICE) rename_other_volume.insert(std::move(parent_key));
                }
            }
            root_entries[source_index] = entries.size();
            entries.push_back(root);
            if (!root.directory || root.reparse) continue;

            // One FindFirstFileEx pass per folder: attributes, size and times
            // arrive with the listing, so nothing is queried per entry. Depth
            // first and pre-order, a folder before what it contains, which the
            // copy loop and the keep-both rename below rely on. Links are
            // copied as links and never entered.
            struct OpenFolder {
                HANDLE find = INVALID_HANDLE_VALUE;
                std::wstring source;
                std::wstring destination;
                size_t entry = std::wstring::npos;  // its TransferEntry; npos for the root
            };
            std::vector<OpenFolder> folders;
            WIN32_FIND_DATAW pending_find{};
            bool has_pending_find = false;
            const auto open_folder = [&](const std::wstring& folder_source,
                                         const std::wstring& folder_destination, bool is_root,
                                         size_t folder_entry = std::wstring::npos) {
                WIN32_FIND_DATAW data{};
                const std::wstring pattern = JoinPath(LongPathForApi(folder_source), L"*");
                HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                                               FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (find == INVALID_HANDLE_VALUE) {
                    const DWORD code = GetLastError();
                    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_NO_MORE_FILES) return true;  // empty
                    // A subfolder that cannot be listed (access denied, removed
                    // meanwhile) fails as one item instead of the whole task, as
                    // Explorer skips it; only the selected folder itself, or an
                    // error about the volume, still stops the scan.
                    if (!is_root && folder_entry < entries.size() && !IsStopTransferError(HRESULT_FROM_WIN32(code))) {
                        entries[folder_entry].scan_error = code;
                        return true;
                    }
                    failure_hr = HRESULT_FROM_WIN32(code);
                    failure = (is_root ? l10n::Get(l10n::StringId::CouldNotReadTheSourceFolder).c_str()
                                       : l10n::Get(l10n::StringId::CouldNotScanTheSourceFolder).c_str()) +
                        folder_source + L" | " + Win32Message(code);
                    return false;
                }
                folders.push_back({find, folder_source, folder_destination, folder_entry});
                // The first result is consumed by the loop below.
                pending_find = data;
                has_pending_find = true;
                return true;
            };
            bool scan_ok = open_folder(source, root.destination, true);
            while (scan_ok && !folders.empty()) {
                if (stop_requested()) break;
                WIN32_FIND_DATAW data{};
                if (has_pending_find) {
                    data = pending_find;
                    has_pending_find = false;
                } else if (!FindNextFileW(folders.back().find, &data)) {
                    const DWORD code = GetLastError();
                    FindClose(folders.back().find);
                    const size_t folder_entry = folders.back().entry;
                    if (code != ERROR_NO_MORE_FILES && folder_entry < entries.size() &&
                        !IsStopTransferError(HRESULT_FROM_WIN32(code))) {
                        // Listing broke off inside a subfolder: that folder fails
                        // as one item (with what was listed of it), the rest goes on.
                        entries[folder_entry].scan_error = code;
                        folders.pop_back();
                        continue;
                    }
                    if (code != ERROR_NO_MORE_FILES) {
                        failure_hr = HRESULT_FROM_WIN32(code);
                        failure = l10n::Get(l10n::StringId::CouldNotScanTheSourceFolder).c_str() +
                            folders.back().source + L" | " + Win32Message(code);
                        folders.pop_back();
                        scan_ok = false;
                        break;
                    }
                    folders.pop_back();
                    continue;
                }
                const wchar_t* name = data.cFileName;
                if (name[0] == L'.' && (name[1] == 0 || (name[1] == L'.' && name[2] == 0))) continue;
                TransferEntry child;
                child.source = JoinPath(folders.back().source, name);
                child.destination = JoinPath(folders.back().destination, name);
#ifdef PULSE_ELEVATED_TEST_CLIENT
                ObserveTransferScanForReview(*this, child.source);
#endif
                child.attributes = data.dwFileAttributes;
                child.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                child.reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                child.created = data.ftCreationTime;
                child.accessed = data.ftLastAccessTime;
                child.modified = data.ftLastWriteTime;
                child.bytes = child.directory ? 0
                    : (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
                const bool descend = child.directory && !child.reparse;
                entries.push_back(std::move(child));
                if (descend) {
                    const TransferEntry& folder = entries.back();
                    scan_ok = open_folder(folder.source, folder.destination, false, entries.size() - 1);
                }
            }
            for (auto& folder : folders) FindClose(folder.find);
            folders.clear();
            if (!failure.empty() || cancelled) break;
        }
    }

    if (!remainder && failure.empty() && !stop_requested() && req.type == OpType::Copy &&
        !req.generated_output && !req.is_undo && !req.lock_retry && req.new_name.empty() &&
        !entries.empty() && entries.size() <= kMaxCopyRemainderEntries && !enumeration) {
        const bool flat = req.sources.size() == entries.size() &&
            std::all_of(entries.begin(), entries.end(), [](const auto& entry) { return !entry.directory && !entry.reparse; });
        const bool tree = TransferFeatureEnabled(L"PULSE_COPY_TREE_REMAINDER") &&
            req.sources.size() == 1 && entries.front().directory && !entries.front().reparse &&
            !entries.front().source.ends_with(L'\\') && !entries.front().source.ends_with(L'/') &&
            entries.front().destination == JoinPath(req.dest_dir, FileName(req.sources.front())) &&
            std::none_of(entries.begin(), entries.end(), [](const auto& entry) { return entry.reparse || entry.scan_error; }) &&
            std::count_if(entries.begin(), entries.end(), [](const auto& entry) { return entry.directory; }) <=
                static_cast<ptrdiff_t>(kMaxCopyRemainderDirectories);
        if (flat || tree) {
            CopyRetryDirectoryPins probe;
            remainder_target = probe.Open(req.dest_dir, false);
            if (tree && remainder_target) {
                tree_source = entries.front().source;
                tree_destination = entries.front().destination;
            }
        }
    }
    stage_report.timing.EndPreparation(GetTickCount64());
    diagnostics::runtime::Event("copy_preparation_end", {{"task", task_id},
        {"elapsed_ms", stage_report.timing.PreparationMs(GetTickCount64())}});

    // Accidental same-folder drops leave zero work. Do not flash the status bar
    // with "移动 foo → dest 完成" for a no-op Explorer already ignores.
    if (failure.empty() && !stop_requested() && entries.empty()) {
        SetStatus([&](OpStatus& st) {
            st.completed_ops++;
            st.active = false;
            st.pause_requested = false;
            st.phase = OpPhase::Completed;
            st.percent = 100.0f;
            st.summary.clear();
            st.last_error.clear();
            st.last_error_hr = S_OK;
            st.current_item.clear();
            st.total_bytes = st.transferred_bytes = 0;
            st.total_items = st.completed_items = 0;
            st.bytes_per_second = st.peak_bytes_per_second = 0.0;
            st.eta_seconds = 0;
        });
        transfer_active_.store(false);
        return;
    }

    uint64_t total_bytes = 0;
    TransferWork eta_total;
    for (const auto& entry : entries) {
        total_bytes += entry.bytes;
        // Ordinary directories are prepared now and finalized after their children.
        if (entry.directory && !entry.reparse) eta_total.directories += 2;
        else ++eta_total.files;
    }
    SetStatus([&](OpStatus& st) {
        st.total_bytes = total_bytes;
        st.total_items = entries.size();
        st.enumeration_complete = enumeration_complete;
        if (failure.empty() && !cancelled) {
            st.phase = OpPhase::Running;
            st.percent = 0.0f;
            st.summary = ProgressSummary(req.type, entries.size());
        }
    });

    bool apply_all = req.collision_policy != CollisionPolicy::System;
    ConflictChoice repeated = req.collision_policy == CollisionPolicy::KeepBoth
        ? ConflictChoice::KeepBoth : ConflictChoice::Replace;
    // Skipped folders: their descendants are skipped too. A set, not a list:
    // the per-entry check stays O(path) when many folders are skipped
    // (101000 entries, 1000 skipped folders: 2167 ms as a list scan).
    PathPrefixSet skipped_prefixes;
    std::vector<std::wstring> skipped_sources;
    uint64_t committed_bytes = 0;
    uint64_t published_bytes = 0;
    TransferPoolProgress pool_progress;
    const TransferEntry* active_serial_entry = nullptr;
    uint64_t active_serial_bytes = 0;
    uint64_t processed_items = 0;
    TransferRateEstimator rate;
    rate.Reset(rate_now(), 0);
    TransferEtaEstimator eta;
    TransferWork eta_completed;
    bool eta_reset_pending = false;
    bool eta_parallel = false;
    uint64_t transfer_eta_seconds = 0;
    eta.Reset(rate_now());
    const auto complete_eta_item = [&](const TransferEntry& entry) {
        if (entry.directory && !entry.reparse) {
            ++eta_completed.directories;
            if (entry.renamed) --eta_total.directories; // no later directory finalization
        } else ++eta_completed.files;
        if (entry.renamed || (req.generated_output && req.type == OpType::Move)) eta_reset_pending = true;
    };
    const auto observe_eta = [&](uint64_t bytes) {
        eta_completed.bytes = bytes;
        const uint64_t tick = rate_now(); // the existing clock excludes pause and conflict waits
        if (eta_reset_pending) {
            if (phase_eta) phase_eta->Invalidate();
            eta.Reset(tick, eta_completed);
            eta_reset_pending = false;
        }
        eta.Observe(tick, {eta_completed, {total_bytes, eta_total.files, eta_total.directories}, enumeration_complete}, eta_parallel);
        transfer_eta_seconds = eta.seconds();
        if (phase_eta) {
            if (held_ms.load() != phase_eta_held_ms || transfer_pause_.load() || transfer_cancel_.load())
                phase_eta->Invalidate();
            // The phase model replaces, never adds to, the aggregate estimate.
            // Keep the existing unknown-total and stall gates authoritative.
            if (transfer_eta_seconds && enumeration_complete) {
                if (const uint64_t phased = phase_eta->Seconds(GetTickCount64())) transfer_eta_seconds = phased;
            }
        }
    };
    ULONGLONG last_progress_publish_ms = 0;
    uint64_t eta_poll_tick = 0;
    const auto poll_eta = [&] {
        const uint64_t now = rate_now();
        if (now - eta_poll_tick < TransferEtaEstimator::kSampleMs) return;
        eta_poll_tick = now;
        uint64_t bytes = committed_bytes;
        for (uint64_t pending : {pool_progress.Total(), active_serial_bytes})
            bytes = pending > UINT64_MAX - bytes ? UINT64_MAX : bytes + pending;
        const uint64_t previous = transfer_eta_seconds;
        observe_eta((std::min)(bytes, total_bytes));
        if (transfer_eta_seconds != previous || eta_publish_pending) {
            eta_publish_pending = false;
            SetProgressStatus([&](OpStatus& st) { st.eta_seconds = transfer_eta_seconds; });
        }
    };
    uint64_t progress_publishes_sent = 0;
    uint64_t progress_publishes_suppressed = 0;
    bool data_progress_published = false;

    auto publish_progress = [&](const TransferEntry& entry, uint64_t file_done,
                                uint64_t file_total, uint64_t completed_items, bool force = false) {
        const uint64_t bounded_file_done = file_total > 0
            ? (std::min)(file_done, file_total) : file_done;
        uint64_t overall = committed_bytes + bounded_file_done;
        if (overall < committed_bytes) overall = UINT64_MAX;
        const uint64_t concurrent = pool_progress.Total();
        overall = concurrent > UINT64_MAX - overall ? UINT64_MAX : overall + concurrent;
        if (active_serial_entry && active_serial_entry != &entry)
            overall = active_serial_bytes > UINT64_MAX - overall ? UINT64_MAX : overall + active_serial_bytes;
        const uint64_t eta_bytes = (std::min)(overall, total_bytes);
        overall = (std::max)(published_bytes, overall);
        if (total_bytes > 0) overall = (std::min)(overall, total_bytes);
        published_bytes = overall;
        const ULONGLONG now_tick = GetTickCount64();
        const bool first_data = !data_progress_published && overall > 0;
        if (!force && !first_data && entries.size() > kEveryItemMaxTotal &&
            last_progress_publish_ms != 0 && now_tick - last_progress_publish_ms < kProgressNotifyMs) {
            ++progress_publishes_suppressed;
            return;
        }
        last_progress_publish_ms = now_tick;
        ++progress_publishes_sent;
        rate.Observe(rate_now(), overall, total_bytes);
        observe_eta(eta_bytes);
        const auto update_progress = [&](OpStatus& st) {
            st.current_item = FileName(st.current_item_token && active_serial_entry ? active_serial_entry->source : entry.source);
            st.total_bytes = total_bytes;
            st.transferred_bytes = overall;
            st.completed_items = completed_items;
            st.bytes_per_second = rate.speed();
            st.peak_bytes_per_second = (std::max)(st.peak_bytes_per_second, rate.speed());
            st.eta_seconds = transfer_eta_seconds;
            if (st.total_bytes > 0) {
                st.percent = static_cast<float>((std::min)(99.0,
                    static_cast<double>(overall) * 100.0 / st.total_bytes));
            } else if (st.total_items > 0) {
                st.percent = static_cast<float>((std::min)(99.0, completed_items * 100.0 / st.total_items));
            }
        };
        if (first_data) {
            data_progress_published = true;
            SetStatus(update_progress);
        } else {
            SetProgressStatus(update_progress);
        }
    };

    auto mark_skipped = [&](const TransferEntry& entry) {
        skipped_sources.push_back(entry.source);
        total_bytes -= (std::min)(total_bytes, entry.bytes);
        if (entry.directory && !entry.reparse) eta_total.directories -= (std::min)(eta_total.directories, uint64_t{2});
        else eta_total.files -= (std::min)(eta_total.files, uint64_t{1});
        ++processed_items;
        rate.Observe(rate_now(), published_bytes, total_bytes);
        eta_reset_pending = true; // discarded partial work and skips are not successful throughput
        const uint64_t pooled = pool_progress.Total();
        observe_eta((std::min)(total_bytes, pooled > UINT64_MAX - committed_bytes ? UINT64_MAX : committed_bytes + pooled));
        SetProgressStatus([&](OpStatus& st) {
            st.total_bytes = total_bytes;
            st.transferred_bytes = published_bytes;
            st.completed_items = processed_items;
            st.current_item = FileName(entry.source);
            st.eta_seconds = transfer_eta_seconds;
            if (st.total_bytes > 0) {
                st.percent = static_cast<float>((std::min)(99.0,
                    static_cast<double>(published_bytes) * 100.0 / st.total_bytes));
            } else if (st.total_items > 0) {
                st.percent = static_cast<float>((std::min)(99.0, processed_items * 100.0 / st.total_items));
            }
        });
    };

    const bool directory_cache_enabled = TransferFeatureEnabled(L"PULSE_DIRECTORY_CACHE");
#ifdef PULSE_CONFLICT_SNAPSHOT_BASELINE
    const bool conflict_snapshot_enabled = false;
#else
    const bool conflict_snapshot_enabled = TransferFeatureEnabled(L"PULSE_CONFLICT_SNAPSHOT");
#endif
    size_t conflicts_asked = 0;
    // Informational snapshot only; execution still probes the actual target.
    // Each target is counted at most once, then retired in execution order.
    std::vector<unsigned char> known_conflicts;
    size_t pending_known_conflicts = 0;
    const auto retire_known_conflict = [&](size_t index) {
        if (!known_conflicts.empty() && known_conflicts[index]) {
            known_conflicts[index] = 0;
            --pending_known_conflicts;
        }
    };
    const auto snapshot_conflicts = [&](size_t start) {
        if (!known_conflicts.empty()) return;
        known_conflicts.resize(entries.size());
        BoundedTargetListing target_hints;
        for (size_t j = start; j < entries.size(); ++j) {
            if (stop_requested()) return;
            if (entries[j].renamed) continue;
            if (directory_cache_enabled && target_hints.SnapshotAbsent(ParentOf(entries[j].destination), FileName(entries[j].destination))) continue;
            if (stage_report.enabled) ++stage_report.conflict_count_probes;
            bool dest_dir = false;
            if (PathExists(entries[j].destination, &dest_dir) &&
                !(entries[j].directory && !entries[j].reparse && dest_dir)) {
                known_conflicts[j] = 1;
                ++pending_known_conflicts;
            }
        }
    };

    // Folders this task created (nothing inside can pre-exist, so the
    // per-entry existence and same-object probes are skipped) and folders
    // known to exist (no EnsureDirectories walk up the tree per file).
    std::unordered_set<std::wstring> fresh_dirs;
    std::unordered_set<std::wstring> ready_dirs;
    if (tree_replay) {
        ready_dirs.insert(dir_key(req.dest_dir));
        for (const auto& directory : current_tree_dirs) ready_dirs.insert(directory.first);
    }
    // False: `error` says why (message | folder).
    const auto ensure_parent = [&](const std::wstring& dir, std::wstring& error) {
        std::wstring key = dir_key(dir);
        if (ready_dirs.contains(key)) return true;
        if (tree_replay) {
            error = L"Unverified parent in directory copy retry | " + dir;
            return false;
        }
        if (!EnsureDirectories(dir, error)) return false;
        ready_dirs.insert(std::move(key));
        return true;
    };

    // Storage budgets are conservative across every selected root; an unrelated
    // SSD source must not grant concurrency to an HDD, unknown disk or share.
    const bool verify_requested = remainder ? remainder->verify : verify_copies_.load();
    // Conservative first application: an entirely known queue of sibling large
    // files. Real overlap, waits, fallback or changed work invalidate the model.
    if (enumeration_complete && req.type == OpType::Copy && !verify_requested &&
        !req.generated_output && entries.size() >= 3 && eta_total.files == entries.size() &&
        eta_total.directories == 0) {
        const auto source_parent = ParentOf(entries.front().source);
        const auto target_parent = ParentOf(entries.front().destination);
        const bool homogeneous = !source_parent.empty() && !target_parent.empty() &&
            std::all_of(entries.begin(), entries.end(), [&](const TransferEntry& item) {
                return !item.directory && !item.reparse && !item.renamed && item.bytes >= kDirectCopyMaxBytes &&
                    ParentOf(item.source) == source_parent && ParentOf(item.destination) == target_parent;
            });
        if (homogeneous) {
            phase_eta = std::make_shared<LargeCopyEtaEstimator>(total_bytes, eta_total.files);
            phase_eta_held_ms = held_ms.load();
        }
    }
    const auto match_phase_plan = [&](const LargeCopyPlan* plan) {
        if (!phase_eta) return;
        if (!plan || (phase_eta_plan && (phase_eta_plan->chunk != plan->chunk || phase_eta_plan->overlap != plan->overlap)))
            phase_eta->Invalidate();
        else if (!phase_eta_plan) phase_eta_plan = *plan;
    };
    const bool bounded_verification = verify_requested && TransferFeatureEnabled(L"PULSE_BOUNDED_VERIFICATION") && req.type == OpType::Copy;
    const auto scheduler_config = ReadTransferSchedulerConfig();
    const bool overlap_large_verification = bounded_verification && scheduler_config.enabled &&
        TransferFeatureEnabled(L"PULSE_LARGE_VERIFY_OVERLAP");
    auto& device_budget = SharedTransferDeviceBudget();
    const auto budget_task = scheduler_config.enabled ? TransferDeviceBudget::CreateTask() : TransferDeviceBudget::TaskToken{};
    // Identity of this operation for disk turns (spindle_gate.h), shared by its
    // serial copies and every pool worker.
    const auto turn_task = budget_task ? budget_task : TransferDeviceBudget::CreateTask();
    TransferDeviceIdentityCache device_identities;
    std::unordered_map<std::wstring, TransferDeviceIdentity> parent_devices;
    const auto source_device = [&](const TransferEntry& entry) {
        const std::wstring key = entry.directory || entry.reparse ? entry.source : ParentOf(entry.source);
        if (const auto found = parent_devices.find(key); found != parent_devices.end()) return found->second;
        auto identity = device_identities.Resolve(entry.source);
        if (parent_devices.size() >= 256) parent_devices.clear();
        parent_devices.emplace(key, identity);
        return identity;
    };
    std::unordered_map<std::wstring, TransferDeviceIdentity> destination_devices;
    const auto target_device = [&](const std::wstring& parent) {
        if (const auto found = destination_devices.find(parent); found != destination_devices.end()) return found->second;
        auto identity = device_identities.Resolve(parent);
        if (destination_devices.size() >= 256) destination_devices.clear();
        destination_devices.emplace(parent, identity);
        return identity;
    };
    std::unordered_map<std::wstring, std::shared_ptr<const TransferDevicePair>> device_pairs;
    std::unordered_map<size_t, std::wstring> verified_staging;
    std::unique_ptr<SHA256VerificationWorker> serial_verifier;
    std::shared_ptr<SmallCopyPhaseProfile> phase_profile;
    if (diagnostics::runtime::Enabled() && TransferFeatureEnabled(L"PULSE_COPY_PHASE_PROFILE", false))
        phase_profile = std::make_shared<SmallCopyPhaseProfile>();
    uint64_t profiled_refills = 0;
    std::unique_ptr<SmallCopyPool> pool;
    bool medium_pool_enabled = false;
    std::unordered_set<std::wstring> pooled_destinations;
    size_t discovered_small_files = 0, discovered_medium_files = 0;
    size_t pool_discovery_end = 0;
    unsigned pool_threads = 0;
    const auto update_pool = [&](const auto& drain) {
        if (verify_requested && !bounded_verification) return;
        for (; pool_discovery_end < entries.size(); ++pool_discovery_end) {
            const auto& candidate = entries[pool_discovery_end];
            if (candidate.directory || candidate.reparse || candidate.renamed) continue;
            if (candidate.bytes < kProgressCallbackMinBytes) ++discovered_small_files;
            else if (req.type == OpType::Copy && (candidate.bytes < kDirectCopyMaxBytes ||
                (scheduler_config.enabled && TransferFeatureEnabled(L"PULSE_LARGE_COPY_POOL")))) ++discovered_medium_files;
        }
        const size_t small_files = discovered_small_files, medium_files = discovered_medium_files;
        unsigned small_threads = 1, medium_threads = 1;
        if (!req.sources.empty() && (small_files >= kPoolMinFiles || medium_files >= 2)) {
            small_threads = UINT_MAX;
            medium_threads = UINT_MAX;
            std::unordered_map<std::wstring, std::pair<unsigned, unsigned>> source_budgets;
            std::unordered_map<std::wstring, std::pair<unsigned, unsigned>> parent_budgets;
            std::vector<wchar_t> volume_root(32768);
            for (size_t source_index = 0; source_index < req.sources.size(); ++source_index) {
                if (stop_requested()) break;
                const auto& source = req.sources[source_index];
                const size_t entry_index = root_entries[source_index];
                // Ordinary siblings share their containing volume. Directory sources
                // may themselves be mount points and must resolve their own volume.
                // Exact keys also keep distinct case-sensitive directories separate.
                const bool ordinary_file = entry_index < entries.size() &&
                    !entries[entry_index].directory && !entries[entry_index].reparse &&
                    !entries[entry_index].renamed;
                const std::wstring parent = ordinary_file ? ParentOf(source) : std::wstring{};
                const auto sibling = parent_budgets.find(parent);
                std::pair<unsigned, unsigned> budget;
                if (!parent.empty() && sibling != parent_budgets.end()) {
                    budget = sibling->second;
                } else {
                    const bool shared_lookup = ordinary_file && req.sources.size() >= kPoolMinFiles &&
                        source.size() > 3 && source.size() < MAX_PATH && source[1] == L':' && source[2] == L'\\' &&
                        source.find(L'/') == std::wstring::npos && source.find(L"\\..\\") == std::wstring::npos;
                    const std::wstring root = shared_lookup ? device_identities.FileVolumeRoot(source) :
                        (GetVolumePathNameW(source.c_str(), volume_root.data(), static_cast<DWORD>(volume_root.size()))
                            ? std::wstring(volume_root.data()) : std::wstring{});
                    const auto cached = source_budgets.find(root);
                    if (!root.empty() && cached != source_budgets.end()) {
                        budget = cached->second;
                    } else {
                        budget.first = small_files >= kPoolMinFiles ? TransferThreadCount(source, req.dest_dir) : 1;
                        budget.second = medium_files >= 2 || bounded_verification ? MediumTransferThreadCount(source, req.dest_dir) : 1;
                        if (!root.empty() && source_budgets.size() < 256) source_budgets.emplace(root, budget);
                    }
                    if (!parent.empty() && parent_budgets.size() < 256) parent_budgets.emplace(parent, budget);
                }
                small_threads = (std::min)(small_threads, budget.first);
                medium_threads = (std::min)(medium_threads, budget.second);
            }
        }
        if (small_files < kPoolMinFiles) small_threads = 1;
        if (medium_files < 2 && !bounded_verification) medium_threads = 1;
        const bool want_medium = req.type == OpType::Copy && !cancelled && medium_threads > 1 &&
            (bounded_verification || TransferFeatureEnabled(L"PULSE_MEDIUM_COPY_POOL"));
        const unsigned threads = want_medium
            ? (small_files >= kPoolMinFiles ? (std::min)(small_threads, medium_threads) : medium_threads)
            : small_threads;
        if (threads <= 1 || (pool && pool_threads == threads && medium_pool_enabled == want_medium)) return;
        // Drain with the old mode before replacing the pool: every admitted job
        // must publish its result and retire its progress slot exactly once.
        drain();
        if (!failure.empty() || stop_requested()) return;
        diagnostics::runtime::Event("copy_pool_reconfigure", {{"task", task_id},
            {"old_threads", pool_threads}, {"new_threads", threads},
            {"old_medium", medium_pool_enabled}, {"new_medium", want_medium},
            {"discovered_small", small_files}, {"discovered_medium", medium_files}});
        pool.reset();
        medium_pool_enabled = want_medium;
        pool = std::make_unique<SmallCopyPool>(threads, transfer_cancel_, transfer_pause_,
            transfer_control_mutex_, transfer_control_cv_, medium_pool_enabled, phase_profile, turn_task);
        pool_threads = threads;
        eta_parallel = threads > 1;
        if (stage_report.enabled) {
            stage_report.pool_threads = threads;
            stage_report.medium_pool_enabled = medium_pool_enabled;
        }
    };
    update_pool([] {});
    const bool budgeted_task = scheduler_config.enabled;
    // The enumerator never descends into a source reparse point. The target
    // chain must likewise be newly created or observed to be a plain directory
    // at each step. This scheduling hint grants no filesystem authority.
    const bool inherit_tree_topology = budgeted_task && pool && !enumeration && req.type == OpType::Copy &&
        !verify_requested && !req.is_undo && !req.generated_output && !req.generated_directory_replay &&
        req.sources.size() == 1 && root_entries[0] == 0 && !entries.empty() &&
        entries.front().directory && !entries.front().reparse &&
        TransferFeatureEnabled(L"PULSE_COPY_FRESH_TREE_TOPOLOGY");
    const bool inherit_merge_topology = inherit_tree_topology &&
        TransferFeatureEnabled(L"PULSE_COPY_MERGE_TREE_TOPOLOGY");
    std::vector<size_t> topology_ancestors;
    std::shared_ptr<const TransferDevicePair> tree_devices;
    bool tried_tree_devices = false;
    const auto devices_for = [&](const TransferEntry& entry, const std::wstring& parent) -> std::shared_ptr<const TransferDevicePair> {
        if (!budgeted_task) return {};
        const bool tiny = !verify_requested && entry.bytes < kProgressCallbackMinBytes;
        std::wstring key = ParentOf(entry.source);
        key += L"\n"; key += parent; key += tiny ? L"\nT" : L"\nM";
        if (const auto found = device_pairs.find(key); found != device_pairs.end()) return found->second;
        auto origin = source_device(entry);
        auto destination = target_device(parent);
        if (tiny) {
            // Physical-device and opt-in UNC-server policies remain explicit;
            // ordinary/verified files keep the endpoint's conservative capacity.
            for (auto* endpoint : {&origin, &destination}) endpoint->capacity = endpoint->tiny_capacity;
        }
        auto pair = std::make_shared<TransferDevicePair>(std::move(origin), std::move(destination), device_budget);
        if (device_pairs.size() >= 256) device_pairs.clear();
        device_pairs.emplace(std::move(key), pair);
        return pair;
    };
    diagnostics::runtime::Event("copy_pipeline_policy", {{"task", task_id},
        {"scheduler", budgeted_task}, {"verify", verify_requested}, {"bounded_verify", bounded_verification}, {"large_verify_overlap", overlap_large_verification},
        {"streaming", enumeration != nullptr}, {"directory_cache", directory_cache_enabled},
        {"conflict_snapshot", conflict_snapshot_enabled}, {"parallel_pool", medium_pool_enabled},
        {"large_pool", TransferFeatureEnabled(L"PULSE_LARGE_COPY_POOL")}, {"backend", 0}});

    // Items that failed while the task went on (partial failure). A failure
    // about the target rather than the item (IsStopTransferError), or a run
    // of failures with no success between while the target or a source folder
    // is unreachable, stops the task instead.
    std::vector<OpFailure> item_failures;
    const auto failed_versions = std::make_shared<receipt::Sources>();
    std::unordered_map<size_t, receipt::Move> move_receipts;
    uint64_t failed_items = 0;
    size_t failures_in_a_row = 0;
    constexpr size_t kStopAfterFailuresInARow = 64;
    std::vector<std::wstring> transfer_ends;
    const auto transfer_ends_reachable = [&] {
        // Only a run of failures needs this list. Keep destination-first probe
        // order without comparing every pair of parents in a search selection.
        if (transfer_ends.empty()) {
            const auto less = [](const std::wstring& a, const std::wstring& b) {
                return _wcsicmp(a.c_str(), b.c_str()) < 0;
            };
            std::set<std::wstring, decltype(less)> seen(less);
            seen.insert(req.dest_dir);
            transfer_ends.push_back(req.dest_dir);
            for (const auto& source : req.sources) {
                auto parent = ParentOf(source);
                if (seen.insert(parent).second) transfer_ends.push_back(std::move(parent));
            }
        }
        return std::all_of(transfer_ends.begin(), transfer_ends.end(), [](const std::wstring& folder) {
            bool directory = false;
            return folder.empty() || (PathExists(folder, &directory) && directory);
        });
    };
    std::wstring kept_backup_note;
    // A replaced item whose replacement failed gets its original back now; the
    // task's end would otherwise discard the backup as committed.
    const auto restore_backup = [&](const std::wstring& destination) {
        const auto found = std::find_if(replacement_backups.begin(), replacement_backups.end(),
            [&](const ReplacementBackup& backup) {
                return _wcsicmp(backup.original.c_str(), destination.c_str()) == 0;
            });
        if (found == replacement_backups.end()) return;
        DWORD error = ERROR_SUCCESS;
        RestoreBoundReplacementBackup(*found, error);
        if (error != ERROR_SUCCESS) {
            kept_backup_note += l10n::Get(l10n::StringId::CouldNotRestore).c_str() + found->original +
                l10n::Get(l10n::StringId::OriginalKeptAt).c_str() + found->backup + L" | " + Win32Message(error);
        }
        replacement_backups.erase(found);  // restored, or kept where the note says
    };
    // Records the failed item and returns true to go on; false: stop (the
    // failure is the task's, as before).
    const auto item_failed = [&](TransferEntry& entry, HRESULT hr, std::wstring reason,
                                 const std::wstring& path) -> bool {
        if (cancelled || transfer_cancel_.load()) { cancelled = true; return false; }
        bool stop = IsStopTransferError(hr);
        // A run of item failures (a deep node_modules folder, a locked or
        // denied subtree) stops the task only when the run is about its ends:
        // the target folder or a source folder no longer answers.
        if (!stop && ++failures_in_a_row >= kStopAfterFailuresInARow) {
            stop = !transfer_ends_reachable();
            failures_in_a_row = 0;
        }
        if (stop) {
            if (failure.empty()) {
                failure_hr = hr;
                failure = reason + L" | " + path;
            }
            return false;
        }
        restore_backup(entry.destination);
        if (item_failures.size() < kMaxReportedFailures) {
            // A failed descendant is retried independently of its selected
            // parent. Keep only its own original version, not the whole tree.
            const auto* selected = receipt::Find(req.source_versions, entry.source);
            const auto move = move_receipts.find(static_cast<size_t>(&entry - entries.data()));
            auto original = selected ? *selected : move != move_receipts.end() ?
                move->second.original : receipt::Read(entry.source);
            if (!selected && !entry.directory &&
                (original.bytes != entry.bytes || static_cast<uint64_t>(original.written) !=
                    ((static_cast<uint64_t>(entry.modified.dwHighDateTime) << 32) | entry.modified.dwLowDateTime)))
                original = {};
            failed_versions->try_emplace(entry.source, original);
            item_failures.push_back({entry.source, entry.destination, std::move(reason), hr});
        }
        ++failed_items;
        entry.had_item_failure = true;
        if (entry.directory) skipped_prefixes.Add(entry.source);
        mark_skipped(entry);
        return true;
    };

    // Moves whose copy is written out but whose source is still there. The
    // sources go in batches, after one flush per volume has made every copy
    // in the batch durable (FlushCopyToDisk): a power cut leaves a moved file
    // in one place or both, never in neither.
    std::vector<size_t> pending_moves;
    ULONGLONG pending_since = 0;
    std::wstring last_volume_parent, last_volume_root;
    const auto volume_of = [&](const std::wstring& file) {
        const std::wstring parent = ParentOf(file);
        if (_wcsicmp(parent.c_str(), last_volume_parent.c_str()) != 0) {
            std::vector<wchar_t> root(32768);
            last_volume_root = GetVolumePathNameW(LongPathForApi(file).c_str(), root.data(),
                                                  static_cast<DWORD>(root.size())) ? root.data() : parent;
            last_volume_parent = parent;
        }
        return last_volume_root;
    };
    const auto commit_moves = [&]() -> bool {
        if (pending_moves.empty()) return true;
        const std::vector<size_t> batch = std::move(pending_moves);
        pending_moves.clear();
        std::vector<std::pair<std::wstring, size_t>> volumes;  // volume -> a copy on it
        for (size_t i : batch) {
            if (entries[i].attributes & FILE_ATTRIBUTE_READONLY) continue; // synced before stamping
            const std::wstring volume = volume_of(entries[i].destination);
            if (std::none_of(volumes.begin(), volumes.end(), [&](const auto& known) {
                    return _wcsicmp(known.first.c_str(), volume.c_str()) == 0; }))
                volumes.emplace_back(volume, i);
        }
        for (const auto& [volume, i] : volumes) {
            DWORD flush_error = 0;
            if (!FlushCopyToDisk(LongPathForApi(entries[i].destination), entries[i].attributes, flush_error, true)) {
                if (!flush_error) flush_error = ERROR_WRITE_FAULT;
                diagnostics::runtime::Event("move_commit_failed", {{"task", task_id}, {"stage", 2},
                    {"error", flush_error}, {"source", preview::DiagnosticPathId(entries[i].source)},
                    {"destination", preview::DiagnosticPathId(entries[i].destination)}});
                if (failure.empty()) {
                    failure_hr = HRESULT_FROM_WIN32(flush_error);
                    failure = l10n::Get(l10n::StringId::MoveKeptSourceNotFlushed).c_str() + entries[i].destination +
                              L" | " + Win32Message(flush_error);
                }
                return false;  // every source of the batch stays
            }
        }
        bool ok = true;
        for (size_t i : batch) {
            auto& moved = entries[i];
            auto record = move_receipts.extract(i);
            const DWORD code = record.empty() ? ERROR_FILE_INVALID : receipt::FinishMove(record.mapped());
            if (code != ERROR_SUCCESS) {
                diagnostics::runtime::Event("move_commit_failed", {{"task", task_id}, {"stage", 3},
                    {"error", code}, {"source", preview::DiagnosticPathId(moved.source)},
                    {"destination", preview::DiagnosticPathId(moved.destination)}});
                const HRESULT hr = HRESULT_FROM_WIN32(code);
                std::wstring reason = FailureReason(l10n::Get(l10n::StringId::MoveCopiedSourceKept).c_str(),
                                                    TransferFailureText(hr));
                if (IsStopTransferError(hr)) {
                    if (failure.empty()) {
                        failure_hr = hr;
                        failure = reason + L" | " + moved.source;
                    }
                    ok = false;
                    continue;
                }
                // Both copies stay; the item is listed, the task goes on.
                if (item_failures.size() < kMaxReportedFailures) {
                    auto pending = std::make_shared<receipt::Move>();
                    if (!record.empty()) *pending = std::move(record.mapped());
                    failed_versions->try_emplace(moved.source, pending->original);
                    item_failures.push_back({moved.source, moved.destination, std::move(reason), hr, std::move(pending)});
                }
                ++failed_items;
                skipped_sources.push_back(moved.source);
                continue;
            }
            moved.source_removed = true;
            moved.completed = true;
        }
        return ok;
    };
    const auto queue_move = [&](size_t index, const VerificationStamp* owned) -> bool {
        auto& record = move_receipts.at(index);
        const auto& entry = entries[index];
        DWORD flush_error = 0;
        // Flushing a read-only output temporarily changes attributes. Do it
        // before recording the final change time, never at a later pathname.
        if ((entry.attributes & FILE_ATTRIBUTE_READONLY) &&
            !FlushCopyToDisk(LongPathForApi(entry.destination), entry.attributes, flush_error, true)) {
            failure_hr = HRESULT_FROM_WIN32(flush_error ? flush_error : ERROR_WRITE_FAULT);
            failure = l10n::Get(l10n::StringId::MoveKeptSourceNotFlushed).c_str() + entry.destination;
            return false;
        }
        const auto target = receipt::Read(entry.destination);
        if (owned && owned->volume == target.volume && owned->index_high == target.high &&
            owned->index_low == target.low && target.bytes == record.original.bytes)
            record.copy = target;
        if (pending_moves.empty()) pending_since = GetTickCount64();
        pending_moves.push_back(index);
        if (pending_moves.size() >= 512 || GetTickCount64() - pending_since >= 2000) return commit_moves();
        return true;
    };
    const auto apply_pooled = [&](std::vector<SmallCopyResult> results) {
        std::chrono::steady_clock::time_point apply_started{};
        if (phase_profile) apply_started = std::chrono::steady_clock::now();
        const TransferEntry* last_completed = nullptr;
        for (const auto& result : results) {
            pool_progress.Retire(result.index);
            if (result.buffering_fallback_error)
                diagnostics::runtime::Event("copy_pool_fallback", {{"task", task_id},
                    {"error", static_cast<uint32_t>(result.buffering_fallback_error)}, {"cleanup_error", result.buffering_cleanup_error},
                    {"buffered_retry", result.buffered_retry}});
            if (!result.ran) continue;
            auto& done = entries[result.index];
            HRESULT completed_hr = result.hr;
            if (result.verification) {
                stage_report.source_hash_work_ms += std::chrono::nanoseconds(result.verification->source_wall_ns);
                stage_report.target_hash_work_ms += std::chrono::nanoseconds(result.verification->target_wall_ns);
            }
            if (const auto staged = verified_staging.find(result.index); staged != verified_staging.end()) {
                if (SUCCEEDED(completed_hr)) {
                    DWORD commit_error = ERROR_INVALID_HANDLE;
                    if (!result.owned_output || !CommitVerifiedOutput(LongPathForApi(staged->second), LongPathForApi(done.destination),
                                                                      *result.owned_output, commit_error))
                        completed_hr = HRESULT_FROM_WIN32(commit_error);
                }
                if (FAILED(completed_hr) && result.owned_output) {
                    DWORD cleanup_error = ERROR_SUCCESS;
                    if (!DeleteVerifiedOutput(LongPathForApi(staged->second), *result.owned_output, cleanup_error) &&
                        cleanup_error != ERROR_FILE_NOT_FOUND && cleanup_error != ERROR_PATH_NOT_FOUND)
                        diagnostics::runtime::Event("copy_cleanup_retained", {{"task", task_id}, {"error", cleanup_error}});
                }
                verified_staging.erase(staged);
            }
            const DWORD code = FAILED(completed_hr) ? HRESULT_CODE(completed_hr) : result.delete_error;
            if (SUCCEEDED(completed_hr)) done.destination_written = true;
            if (code != ERROR_SUCCESS) {
                const HRESULT hr = FAILED(completed_hr) ? completed_hr : HRESULT_FROM_WIN32(code);
                if (result.not_flushed) {
                    diagnostics::runtime::Event("move_commit_failed", {{"task", task_id}, {"stage", 1},
                        {"error", code}, {"source", preview::DiagnosticPathId(done.source)},
                        {"destination", preview::DiagnosticPathId(done.destination)}});
                    if (failure.empty()) {
                        failure_hr = hr;
                        failure = l10n::Get(l10n::StringId::MoveKeptSourceNotFlushed).c_str() + done.destination +
                                  L" | " + Win32Message(code);
                    }
                    pool->Stop();
                } else if (!item_failed(done, hr, result.verification ? VerificationFailureText(*result.verification, hr) : TransferFailureText(hr), done.source)) {
                    pool->Stop();
                }
                continue;
            }
            failures_in_a_row = 0;
            if (result.bytes != done.bytes) {
                if (result.bytes > done.bytes) total_bytes += result.bytes - done.bytes;
                else total_bytes -= (std::min)(total_bytes, done.bytes - result.bytes);
                done.bytes = result.bytes;
            }
            if (result.move_pending) {
                if (!queue_move(result.index, result.owned_output.get())) pool->Stop();
            } else {
                done.completed = true;
                done.source_removed = result.source_removed;
            }
            ++processed_items;
            complete_eta_item(done);
            committed_bytes += done.bytes;
            last_completed = &done;
        }
        if (last_completed) {
            publish_progress(*last_completed, 0, 0, processed_items);
        }
        if (phase_profile) {
            const DWORD error = GetLastError();
            phase_profile->apply_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - apply_started).count());
            ++phase_profile->apply_calls;
            if (results.empty()) ++phase_profile->apply_empty_calls;
            phase_profile->apply_results += results.size();
            SetLastError(error);
        }
    };
    const auto poll_pool = [&](bool wait) {
        if (!pool) return;
        if (!medium_pool_enabled) {
            apply_pooled(pool->Take(wait));
            poll_eta();
            return;
        }
        for (const auto& progress : pool->TakeProgress()) {
            // CopyFile2 totals include ADS; logical default-stream size remains
            // the denominator until the successful result confirms its size.
            const uint64_t bytes = (std::min)(progress.bytes, entries[progress.index].bytes);
            if (!pool_progress.Update(progress.index, bytes)) continue;
            if (stage_report.enabled && !stage_report.timing.copy_callback_seen)
                stage_report.timing.ObserveCopyCallback(GetTickCount64(), bytes);
            publish_progress(entries[progress.index], 0, 0, processed_items);
            if (progress.verifying) SetProgressStatus([&](OpStatus& st) {
                st.phase = OpPhase::Verifying;
                st.summary = l10n::Get(l10n::StringId::Verifying) + FileName(entries[progress.index].source);
                st.percent = st.percent < 0.0f ? st.percent : (std::min)(st.percent, 99.0f);
                st.eta_seconds = 0;
            });
        }
        apply_pooled(pool->Take(wait));
        poll_eta();
    };
    const auto drain_pool = [&] {
        while (pool && pool->Outstanding() > 0) {
            // The coordinator publishes Paused while workers wait in callbacks.
            // Cancellation still stops and consumes every admitted result.
            if (stop_requested() || !failure.empty()) pool->Stop();
            poll_pool(true);
        }
    };

    // Large files with no conflict wait until every small file has gone to
    // the pool, then copy here while the pool works: one ISO does not hold
    // up thousands of small files, and they do not chop it up.
    std::vector<size_t> deferred_large;
    // Large files bypass the cache when it cannot absorb them (the copy
    // would stall flushing at the end) or the target is a share or a
    // removable drive. A same-volume copy that can block-clone keeps the
    // cached path, which clones.
    TransferTarget target = DescribeTransferTarget(
        req.sources.empty() ? std::wstring{} : req.sources.front(), req.dest_dir);
    // Clone eligibility depends on the source volume, not only the destination.
    if (req.sources.size() != 1) target.block_clone = false;
    // Spinning disks this operation reads or writes: operations sharing one
    // take turns on it instead of making its head jump between them.
    const auto task_spindles = std::make_shared<const std::vector<long>>(
        (req.type == OpType::Copy || req.type == OpType::Move) && !req.sources.empty() && !req.dest_dir.empty()
            ? SpinningDisksFor(LongPathForApi(req.sources.front()), LongPathForApi(req.dest_dir)) : std::vector<long>{});
    // Moves within one volume rename what has a free target (see the loop).
    bool rename_moves = req.type == OpType::Move && !req.sources.empty() && [&] {
        std::vector<wchar_t> a(32768), b(32768);
        return GetVolumePathNameW(LongPathForApi(req.sources.front()).c_str(), a.data(), static_cast<DWORD>(a.size())) &&
            GetVolumePathNameW(LongPathForApi(req.dest_dir).c_str(), b.data(), static_cast<DWORD>(b.size())) &&
            _wcsicmp(a.data(), b.data()) == 0;
    }();
    size_t renamed_in_merge = 0;
    std::optional<LargeCopyPlan> big_chunk_plan;  // chosen at the first large unbuffered file
    bool big_chunk_local = false;                 // both ends on local fixed disks
    bool big_chunk_one_spindle = false;
    // Unbuffered big-chunk copies (large_file_copy.h) between local fixed disks:
    // the plan is chosen once per task, from its first large file. Null: CopyFile2.
    const auto chunk_plan_for = [&](const std::wstring& api_source, const std::wstring& parent) -> const LargeCopyPlan* {
        if (target.slow || target.block_clone || !TransferFeatureEnabled(L"PULSE_BIG_CHUNK_COPY", true)) return nullptr;
        if (!big_chunk_plan) {
            LargeCopyPlan plan;
            const std::wstring api_parent = LongPathForApi(parent);
            const bool same_disk = SamePhysicalDisk(api_source, api_parent);
            // The target must be a local fixed disk: a share keeps CopyFile2, and so
            // does a USB stick as target (measured: big unbuffered writes ran 30-50%
            // slower on a FAT32 stick). A stick as source reads faster in big chunks.
            const auto drive_type = [](const std::wstring& path) -> UINT {
                std::vector<wchar_t> root(32768);
                if (::pulse::fs::IsRemoteLikeDrive(path) ||
                    !GetVolumePathNameW(path.c_str(), root.data(), static_cast<DWORD>(root.size()))) return DRIVE_UNKNOWN;
                return GetDriveTypeW(root.data());
            };
            const UINT source_type = drive_type(api_source);
            big_chunk_local = drive_type(api_parent) == DRIVE_FIXED &&
                (source_type == DRIVE_FIXED || source_type == DRIVE_REMOVABLE);
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            const uint64_t available = GlobalMemoryStatusEx(&memory) ? memory.ullAvailPhys : 0;
            // One spinning disk: read a chunk, then write it, so the head moves
            // once per chunk. Otherwise both ends are kept busy at once.
            big_chunk_one_spindle = same_disk && target.spinning;
            // Bigger chunks mean fewer head trips; the buffer is freed after each file.
            const size_t spindle_chunk = available >= (8ull << 30) ? (256u << 20) :
                available >= (4ull << 30) ? (128u << 20) : (64u << 20);
            plan.chunk = big_chunk_one_spindle ? spindle_chunk : (32u << 20);
            plan.overlap = !big_chunk_one_spindle;
            big_chunk_plan = plan;
            diagnostics::runtime::Event("copy_big_chunk_plan", {{"task", task_id}, {"same_disk", same_disk},
                {"local", big_chunk_local}, {"chunk_mb", static_cast<uint64_t>(plan.chunk >> 20)},
                {"overlap", plan.overlap}});
        }
        return big_chunk_local ? &*big_chunk_plan : nullptr;
    };
    uint64_t large_remaining = 0;
    for (const auto& candidate : entries)
        if (!candidate.directory && !candidate.reparse && !candidate.renamed &&
            candidate.bytes >= kDirectCopyMaxBytes) large_remaining += candidate.bytes;

    for (size_t step = 0; failure.empty() && !cancelled &&
         (step < entries.size() + deferred_large.size() || !enumeration_complete); ++step) {
        if (enumeration && !enumeration_complete && step == entries.size()) {
            // Worker jobs own their paths and retain indices, not journal references.
            // Only this coordinator consumes results; clear the finished serial view
            // before vector growth and let enumeration overlap outstanding copies.
            active_serial_entry = nullptr;
            active_serial_bytes = 0;
            poll_pool(false);
            if (!failure.empty() || stop_requested()) break;
            SmallCopyQueueSnapshot before_refill{};
            std::chrono::steady_clock::time_point refill_started{};
            if (phase_profile) {
                if (pool) before_refill = pool->QueueSnapshot();
                refill_started = std::chrono::steady_clock::now();
            }
            for (size_t j = enumeration_batch_start; j < entries.size(); ++j)
                if (entries[j].directory && !entries[j].reparse)
                    enumeration->RemapDirectory(entries[j].source, entries[j].destination);
            enumeration_batch_start = entries.size();
            append_enumerated(TransferEnumerationCursor::RefillBatchLimit);
            for (size_t j = enumeration_batch_start; j < entries.size(); ++j) {
                total_bytes += entries[j].bytes;
                if (entries[j].directory && !entries[j].reparse) eta_total.directories += 2;
                else ++eta_total.files;
                if (!entries[j].directory && !entries[j].reparse && entries[j].bytes >= kDirectCopyMaxBytes)
                    large_remaining += entries[j].bytes;
            }
            if (!known_conflicts.empty()) known_conflicts.resize(entries.size());
            SetStatus([&](OpStatus& st) {
                st.total_items = entries.size(); st.total_bytes = total_bytes;
                st.enumeration_complete = enumeration_complete;
                if (!enumeration_complete) { st.percent = -1.0f; st.eta_seconds = 0; }
            });
            if (phase_profile) {
                const auto wall_us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - refill_started).count());
                const auto after_refill = pool ? pool->QueueSnapshot() : SmallCopyQueueSnapshot{};
                diagnostics::runtime::Event("copy_refill_profile", {{"task", task_id}, {"refill", ++profiled_refills},
                    {"added", entries.size() - enumeration_batch_start}, {"wall_us", wall_us},
                    {"queued_before", before_refill.queued}, {"inflight_before", before_refill.in_flight}, {"done_before", before_refill.done},
                    {"queued_after", after_refill.queued}, {"inflight_after", after_refill.in_flight}, {"done_after", after_refill.done},
                    {"complete", enumeration_complete}, {"includes_pause", true}});
            }
            if (!failure.empty() || stop_requested()) break;
            update_pool(drain_pool);
            if (!failure.empty() || stop_requested()) break;
            if (step >= entries.size() + deferred_large.size()) break;
        }
        const size_t index = step < entries.size() ? step : deferred_large[step - entries.size()];
        active_serial_entry = nullptr;
        active_serial_bytes = 0;
        poll_pool(false);
        if (!failure.empty() || stop_requested()) break;
        auto& entry = entries[index];
        retire_known_conflict(index);
        if (entry.renamed) {
            ++processed_items;
            complete_eta_item(entry);
            publish_progress(entry, entry.bytes, entry.bytes, processed_items);
            committed_bytes += entry.bytes;
            continue;
        }
        if (transfer_cancel_.load()) { cancelled = true; break; }
        if (skipped_prefixes.Covers(entry.source)) {
            mark_skipped(entry);
            continue;
        }
        if (entry.scan_error != ERROR_SUCCESS) {
            // Not created at the target: a copy would look complete while
            // missing what the folder holds. A move keeps the source folder.
            const HRESULT hr = HRESULT_FROM_WIN32(entry.scan_error);
            if (!item_failed(entry, hr, FailureReason(l10n::Get(l10n::StringId::CouldNotScanTheSourceFolder).c_str(),
                                                      TransferFailureText(hr)), entry.source)) break;
            continue;
        }
        const std::wstring parent_dir = ParentOf(entry.destination);
        const std::wstring parent_key = dir_key(parent_dir);
        const bool fresh_parent = fresh_dirs.contains(parent_key);
        bool proven_topology_parent = false;
        while (!topology_ancestors.empty()) {
            const std::wstring& ancestor = entries[topology_ancestors.back()].destination;
            if (parent_dir == ancestor) { proven_topology_parent = true; break; }
            if (parent_dir.starts_with(ancestor) && parent_dir[ancestor.size()] == L'\\') break;
            topology_ancestors.pop_back();
        }
        // Two sources with one target name (a multi-folder selection): the
        // first may still be copying; let it land so this one sees a conflict.
        if (pool && !fresh_parent && pooled_destinations.contains(dir_key(entry.destination))) {
            drain_pool();
            if (!failure.empty()) break;
        }
        bool destination_is_directory = false;
        bool destination_exists = !fresh_parent && PathExists(entry.destination, &destination_is_directory);
        if (tree_replay && entry.directory &&
            destination_exists != current_tree_dirs.contains(dir_key(entry.destination))) {
            // Fail before the normal conflict handler can rename/replace the
            // unexpected leaf, even if it appeared just after the preflight.
            failure_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            failure = L"The copy retry target changed | " + entry.destination;
            tree_binding_safe = false;
            break;
        }
        bool allowed_empty_root_hit = false;
        if (primary_tree_safe_without_walk && destination_exists) {
            if (destination_is_directory) {
                if (allowed_empty_roots.erase(dir_key(entry.destination)) > 0) {
                    const DWORD cur_attrs = GetFileAttributesW(LongPathForApi(entry.destination).c_str());
                    if (cur_attrs == INVALID_FILE_ATTRIBUTES || (cur_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                        !IsEmptyPlainDirectory(entry.destination)) {
                        downgrade_target_tree();
                    } else {
                        allowed_empty_root_hit = true;
                    }
                } else {
                    downgrade_target_tree();
                }
            } else {
                const DWORD cur_attrs = GetFileAttributesW(LongPathForApi(entry.destination).c_str());
                if (cur_attrs == INVALID_FILE_ATTRIBUTES || (cur_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                    downgrade_target_tree();
            }
        }
        // Taken now though the scan found it free (another program, or an
        // earlier root of this transfer with the same name): what is there
        // is not this root's to undo as a whole.
        if (destination_exists) entry.destination_preexisting = true;
        // Source and target can only be one object when the target exists.
        if (destination_exists && SameFileObject(entry.source, entry.destination)) {
            if (entry.directory) {
                skipped_prefixes.Add(entry.source);
                if (!tree_source.empty()) intentionally_skipped_tree_dirs.Add(entry.source);
            }
            mark_skipped(entry);
            continue;
        }
        ConflictChoice choice = repeated;
        bool conflict = destination_exists &&
            !(entry.directory && !entry.reparse && destination_is_directory);
        if (req.generated_output && req.is_undo && destination_exists) {
            if (!item_failed(entry, HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), Win32Message(ERROR_ALREADY_EXISTS), entry.destination)) break;
            continue;
        }
        bool selected_apply_all = false;
        if (conflict && medium_pool_enabled) {
            drain_pool();
            if (!failure.empty() || stop_requested()) break;
        }
        if (conflict && !apply_all) {
            ConflictItemInfo info;
            info.task_id = task_id;
            info.source = entry.source;
            info.destination = entry.destination;
            info.source_size = entry.bytes;
            info.source_modified = entry.modified;
            info.source_is_directory = entry.directory;
            TransferEntry destination_entry;
            if (ReadEntryMetadata(entry.destination, destination_entry)) {
                info.destination_size = destination_entry.bytes;
                info.destination_modified = destination_entry.modified;
                info.destination_is_directory = destination_entry.directory;
            }
            if (!conflict_snapshot_enabled) {
            // Dedicated benchmark executable only: the original repeated scan.
            for (size_t j = index; j < entries.size(); ++j) {
                if (entries[j].renamed) continue;
                if (stage_report.enabled) ++stage_report.conflict_count_probes;
                bool dest_dir = false;
                if (PathExists(entries[j].destination, &dest_dir) &&
                    !(entries[j].directory && !entries[j].reparse && dest_dir)) ++info.remaining;
            }
            } else {
            snapshot_conflicts(index + 1);
            if (cancelled) break;
            info.remaining = pending_known_conflicts + 1;
            info.remaining_is_snapshot = true;
            }
            info.ordinal = ++conflicts_asked;
            info.type = req.type;
            info.keep_both_name = FileName(UniqueCopyPath(entry.destination, entry.directory));
            {
                std::lock_guard<std::mutex> lock(transfer_control_mutex_);
                info.token = next_conflict_token_++;
                pending_conflict_ = info;
                diagnostics::runtime::Event("operation_conflict_wait", {{"task", task_id}, {"token", info.token},
                    {"directory", info.source_is_directory}, {"remaining", info.remaining}});
                resolved_conflict_token_ = 0;
            }
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::WaitingForConflict;
                st.current_item = FileName(entry.source);
                st.summary = l10n::Get(l10n::StringId::WaitingForFileConflictsToBeResolved).c_str();
                st.bytes_per_second = 0.0;
                st.eta_seconds = 0;
            });
            const ULONGLONG held_from = GetTickCount64();
            std::unique_lock<std::mutex> lock(transfer_control_mutex_);
            transfer_control_cv_.wait(lock, [&] {
                return transfer_cancel_.load() || resolved_conflict_token_ == info.token;
            });
            held_ms += GetTickCount64() - held_from;
            if (transfer_cancel_.load()) {
                pending_conflict_.reset();
                cancelled = true;
                break;
            }
            choice = resolved_conflict_choice_;
            selected_apply_all = resolved_conflict_apply_all_;
            pending_conflict_.reset();
            lock.unlock();
            if (choice == ConflictChoice::Cancel) {
                cancelled = true;
                transfer_cancel_.store(true);
                item_control_.Cancel();
                break;
            }
            if (selected_apply_all) {
                apply_all = true;
                repeated = choice;
            }
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Running;
                st.summary = ProgressSummary(req.type, entries.size());
                st.bytes_per_second = rate.speed();
                st.eta_seconds = eta.seconds();
            });
        }

        if (conflict && choice == ConflictChoice::Skip) {
            if (entry.directory) {
                skipped_prefixes.Add(entry.source);
                if (!tree_source.empty()) intentionally_skipped_tree_dirs.Add(entry.source);
            }
            mark_skipped(entry);
            continue;
        }
        if (conflict && entry.directory) tree_binding_safe = false; // rewritten or replaced directory topology
        if (conflict && choice == ConflictChoice::KeepBoth) {
            const std::wstring old_destination = entry.destination;
            const std::wstring unique = UniqueCopyPath(entry.destination, entry.directory);
            entry.destination = unique;
            if (entry.directory) {
                // Every later entry under old_destination is renamed with it.
                // Entries form one pre-order run per root, every destination in
                // a run lies under its root's destination, and keep-both names
                // stay in the same parent. So a later run can hold a match only
                // if its root's destination and old_destination nest; other runs
                // are skipped whole (this used to scan every entry per
                // keep-both folder). Unexpected layouts scan everything.
                const auto rewrite = [&](size_t from, size_t to) {
                    for (size_t j = from; j < to; ++j) {
                        if (StartsWithPath(entries[j].destination, old_destination)) {
                            entries[j].destination = unique + entries[j].destination.substr(old_destination.size());
                            retire_known_conflict(j);
                        }
                    }
                };
                std::vector<size_t> runs;
                for (const size_t first : root_entries)
                    if (first != std::wstring::npos) runs.push_back(first);
                bool layout_ok = !runs.empty() && runs.front() == 0;
                for (size_t r = 1; layout_ok && r < runs.size(); ++r) layout_ok = runs[r - 1] < runs[r];
                if (!layout_ok || runs.back() > entries.size()) {
                    rewrite(index + 1, entries.size());
                } else {
                    size_t run = static_cast<size_t>(std::upper_bound(runs.begin(), runs.end(), index) - runs.begin());
                    rewrite(index + 1, run < runs.size() ? runs[run] : entries.size());
                    for (; run < runs.size(); ++run) {
                        const std::wstring& root_destination = entries[runs[run]].destination;
                        if (!StartsWithPath(root_destination, old_destination) &&
                            !StartsWithPath(old_destination, root_destination)) continue;
                        rewrite(runs[run], run + 1 < runs.size() ? runs[run + 1] : entries.size());
                    }
                }
            }
            destination_exists = false;
            destination_is_directory = false;
        }
        // Cancel/Skip have already left; KeepBoth has a different destination.
        // Never stop a copy source: only an actual namespace mutation needs it.
        const auto source_reader = req.type == OpType::Move ? preview_file::ForMutation(entry.source) : nullptr;
        const auto target_reader = conflict && choice == ConflictChoice::Replace ?
            preview_file::ForMutation(entry.destination) : nullptr;
        if ((source_reader || target_reader) && stop_requested()) { cancelled = true; break; }
        if (req.type == OpType::Move && !entry.directory && !entry.reparse) {
            const auto version = receipt::Read(entry.source);
            const auto* selected = receipt::Find(req.source_versions, entry.source);
            const ULARGE_INTEGER modified{entry.modified.dwLowDateTime, entry.modified.dwHighDateTime};
            if (!version.Valid() || version.Directory() || version.bytes != entry.bytes ||
                static_cast<ULONGLONG>(version.written) != modified.QuadPart || (selected && !selected->Same(version))) {
                const auto hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
                if (!item_failed(entry, hr, TransferFailureText(hr), entry.source)) break;
                continue;
            }
            move_receipts.emplace(index, receipt::Move{entry.source, entry.destination, version, {}});
        }
        if (req.generated_output && !req.is_undo && conflict && choice == ConflictChoice::Replace) {
            const auto backup_path = UniqueTemporaryPath(entry.destination, L".pulse-generated-original-", task_id, index);
            ReplacementBackup backup;
            DWORD error = ERROR_SUCCESS;
            if (!CreateBoundReplacementBackup(entry.destination, backup_path, backup, error, &transfer_cancel_)) {
                if (!item_failed(entry, HRESULT_FROM_WIN32(error), TransferFailureText(HRESULT_FROM_WIN32(error)), entry.destination)) break;
                continue;
            }
            replacement_backups.push_back(std::move(backup));
            OutputDebugStringW((L"Pulse generated original retained: " + backup_path + L"\n").c_str());
            destination_exists = false;
            destination_is_directory = false;
            conflict = false;
            entry.destination_preexisting = false;
        }
        if (conflict && choice == ConflictChoice::Replace &&
            (entry.directory != destination_is_directory || entry.reparse)) {
            if (req.type == OpType::Move) {
                if (!item_failed(entry, HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS),
                                 FailureReason(l10n::Get(l10n::StringId::CannotAtomicallyReplaceATargetOfADifferentTypeOrAReparsePoin).c_str()),
                                 entry.destination)) break;
                continue;
            }
            const std::wstring backup = UniqueTemporaryPath(
                entry.destination, L".pulse-backup-", task_id, index);
            ReplacementBackup bound_backup;
            DWORD backup_error = ERROR_SUCCESS;
            if (!CreateBoundReplacementBackup(entry.destination, backup, bound_backup, backup_error, &transfer_cancel_)) {
                const DWORD code = backup_error;
                if (!item_failed(entry, HRESULT_FROM_WIN32(code),
                                 FailureReason(l10n::Get(l10n::StringId::CouldNotSafelyBackUpTheItemBeingReplaced).c_str(),
                                               TransferFailureText(HRESULT_FROM_WIN32(code))),
                                 entry.destination)) break;
                continue;
            }
            replacement_backups.push_back(std::move(bound_backup));
            destination_exists = false;
            destination_is_directory = false;
        }

        if (entry.reparse) {
            if (medium_pool_enabled) {
                drain_pool();
                if (!failure.empty() || stop_requested()) break;
            }
            std::wstring error;
            if (!ensure_parent(parent_dir, error) || !CopyReparsePoint(entry, error)) {
                if (!item_failed(entry, E_FAIL, ErrorWithoutPath(error), entry.source)) break;
                continue;
            }
            if (req.type == OpType::Move) {
                DWORD remove_error = ERROR_SUCCESS;
                if (!RemoveMovedSourceItem(entry.source, entry.directory, remove_error)) {
                    const HRESULT hr = HRESULT_FROM_WIN32(remove_error);
                    // The link now exists at the target too; nothing is lost.
                    if (!item_failed(entry, hr, FailureReason(l10n::Get(l10n::StringId::MoveCopiedSourceKept).c_str(),
                                                              TransferFailureText(hr)), entry.source)) break;
                    continue;
                }
                entry.source_removed = true;
            }
            failures_in_a_row = 0;
            entry.completed = true;
            ++processed_items;
            complete_eta_item(entry);
            publish_progress(entry, entry.bytes, entry.bytes, processed_items);
            committed_bytes += entry.bytes;
            continue;
        }

        // A move on one volume whose target name is free (inside a folder that
        // is being merged into, or a keep-both name) is a rename, not a copy, a
        // flush and a delete: a folder goes with everything in it. Anything the
        // rename refuses (another volume below a mount point, a lock, a name
        // taken meanwhile) takes the copy path below as before.
        // "Replace" of a file by a file is the same rename, replacing the target
        // atomically (as ReplaceFileW below would, without the copy).
        const bool rename_replace = rename_moves && destination_exists && conflict && choice == ConflictChoice::Replace &&
            !entry.directory && !entry.reparse && !destination_is_directory;
        if (rename_moves && (!destination_exists || rename_replace) && !req.generated_output &&
            MoveFileExW(LongPathForApi(entry.source).c_str(), LongPathForApi(entry.destination).c_str(),
                        rename_replace ? MOVEFILE_REPLACE_EXISTING : 0)) {
            entry.renamed = true;
            move_receipts.erase(index);
            entry.completed = true;
            entry.source_removed = true;
            if (entry.directory) {
                // Its contents moved with it; they still count as progress, and
                // the folder alone is what was moved (and what undo moves back).
                for (size_t j = index + 1; j < entries.size() && StartsWithPath(entries[j].source, entry.source); ++j)
                    entries[j].renamed = true;
            }
            ready_dirs.insert(dir_key(entry.destination));
            failures_in_a_row = 0;
            if (entry.bytes >= kDirectCopyMaxBytes) large_remaining -= (std::min)(large_remaining, entry.bytes);
            ++processed_items;
            complete_eta_item(entry);
            ++renamed_in_merge;
            publish_progress(entry, entry.bytes, entry.bytes, processed_items);
            committed_bytes += entry.bytes;
            continue;
        } else if (rename_moves && (!destination_exists || rename_replace) && !req.generated_output &&
                   GetLastError() == ERROR_NOT_SAME_DEVICE) {
            rename_moves = false;  // a mount point in the way: the rest is copied as before
        }

        if (entry.directory) {
            const std::wstring key = dir_key(entry.destination);
            const bool can_record_topology = inherit_tree_topology && (index == 0 || proven_topology_parent);
            DWORD merged_attributes = INVALID_FILE_ATTRIBUTES;
            DWORD* observed = inherit_merge_topology && can_record_topology ? &merged_attributes : nullptr;
            bool created_here = false;
            if (tree_replay) {
                if (!current_tree_dirs.contains(key)) {
                    // Do not merge an unexpected directory or follow a reparse
                    // point that appeared since validation. Do not recursively
                    // create the parents; they must be present in the plan.
                    if (!ready_dirs.contains(parent_key) || destination_exists) {
                        failure_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
                        failure = L"The copy retry target changed | " + entry.destination;
                        tree_binding_safe = false;
                        break;
                    }
                    DWORD directory_error = ERROR_SUCCESS;
                    const auto identity = measure_work(stage_report.directory_create_work, [&] {
                        return copy_retry_pins.CreateChild(entry.destination, parent_dir, parent_key == dir_key(req.dest_dir),
                            FileName(entry.destination), remainder_target->id.volume, directory_error);
                    });
                    if (!identity) {
                        failure_hr = HRESULT_FROM_WIN32(directory_error);
                        failure = TransferFailureText(failure_hr) + L" | " + entry.destination;
                        if (directory_error == ERROR_FILE_INVALID) tree_binding_safe = false;
                        break;
                    }
                    current_tree_dirs.emplace(key, *identity);
                    // Re-test target existence for children even in a newly
                    // created directory: another process can still create files.
                }
            } else {
            if (primary_tree_safe_without_walk && !destination_exists && !fresh_parent && !ready_dirs.contains(parent_key)) {
                std::wstring parent_error;
                (void)ensure_parent(parent_dir, parent_error);
            }
            if (fresh_parent || ready_dirs.contains(parent_key)) {
                // The parent exists, so one CreateDirectory does it; an
                // existing folder of that name is merged into.
                if (measure_work(stage_report.directory_create_work, [&] {
                        return CreateDirectoryW(LongPathForApi(entry.destination).c_str(), nullptr);
                    })) {
                    fresh_dirs.insert(key);
                    created_here = true;
                } else {
                    const DWORD code = GetLastError();
                    if (code == ERROR_ALREADY_EXISTS && primary_tree_safe_without_walk && !allowed_empty_root_hit)
                        downgrade_target_tree();
                    bool is_directory = false;
                    if (code != ERROR_ALREADY_EXISTS || !PathExists(entry.destination, &is_directory, observed) || !is_directory) {
                        // Everything inside is left out with it.
                        const HRESULT hr = HRESULT_FROM_WIN32(code);
                        if (!item_failed(entry, hr, FailureReason(l10n::Get(l10n::StringId::CouldNotCreateTheDestinationFolder).c_str(),
                                                                  TransferFailureText(hr)), entry.destination)) break;
                        continue;
                    }
                }
            } else {
                std::wstring error;
                if (!measure_work(stage_report.directory_create_work, [&] {
                        return EnsureDirectories(entry.destination, error, observed);
                    })) {
                    if (!item_failed(entry, E_FAIL, ErrorWithoutPath(error), entry.destination)) break;
                    continue;
                }
                if (primary_tree_safe_without_walk && !allowed_empty_root_hit) {
                    const DWORD cur_attrs = GetFileAttributesW(LongPathForApi(entry.destination).c_str());
                    if (cur_attrs == INVALID_FILE_ATTRIBUTES || (cur_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
                        downgrade_target_tree();
                }
                if (!destination_exists) fresh_dirs.insert(key);
            }
            if (!tree_source.empty() && tree_binding_safe) {
                const auto identity = CaptureGeneratedDirectory(entry.destination);
                if (!identity || identity->volume != remainder_target->id.volume ||
                    (!identity->index_high && !identity->index_low)) tree_binding_safe = false;
                else current_tree_dirs.emplace(key, *identity);
            }
            }
            const bool plain_merge = observed && merged_attributes != INVALID_FILE_ATTRIBUTES &&
                (merged_attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY;
            if (can_record_topology && (created_here || plain_merge)) {
                topology_ancestors.push_back(index);
                if (plain_merge && stage_report.enabled) ++stage_report.checked_merge_topology_dirs;
            }
            failures_in_a_row = 0;
            ready_dirs.insert(key);
            entry.directory_prepared = true;
            ++processed_items;
            complete_eta_item(entry);
            const ULONGLONG now_dir = GetTickCount64();
            if (entries.size() <= kEveryItemMaxTotal ||
                last_progress_publish_ms == 0 || now_dir - last_progress_publish_ms >= kProgressNotifyMs) {
                last_progress_publish_ms = now_dir;
                ++progress_publishes_sent;
                const uint64_t pooled = pool_progress.Total();
                observe_eta((std::min)(total_bytes, pooled > UINT64_MAX - committed_bytes ? UINT64_MAX : committed_bytes + pooled));
                SetProgressStatus([&](OpStatus& st) {
                    st.current_item = FileName(entry.source);
                    st.completed_items = processed_items;
                    st.eta_seconds = transfer_eta_seconds;
                    if (st.total_bytes == 0 && st.total_items > 0)
                        st.percent = static_cast<float>((std::min)(99.0, st.completed_items * 100.0 / st.total_items));
                });
            } else {
                ++progress_publishes_suppressed;
            }
            continue;
        }

        if (std::wstring error; !fresh_parent && !ensure_parent(parent_dir, error)) {
            if (!item_failed(entry, E_FAIL, ErrorWithoutPath(error), entry.destination)) break;
            continue;
        }

        // Generated staging files are already fully written and flushed. A
        // same-volume publication (including a backed-up replacement) is a rename.
        if (req.generated_output && req.type == OpType::Move && !destination_exists &&
            MoveFileExW(entry.source.c_str(), entry.destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            entry.completed = true;
            entry.source_removed = true;
            entry.destination_written = true;
            failures_in_a_row = 0;
            ++processed_items;
            complete_eta_item(entry);
            publish_progress(entry, entry.bytes, entry.bytes, processed_items);
            committed_bytes += entry.bytes;
            if (entry.bytes >= kDirectCopyMaxBytes) large_remaining -= (std::min)(large_remaining, entry.bytes);
            continue;
        }
        const bool direct = !destination_exists && entry.bytes < kDirectCopyMaxBytes;
        const bool pooled_large = scheduler_config.enabled && medium_pool_enabled &&
            TransferFeatureEnabled(L"PULSE_LARGE_COPY_POOL") && !destination_exists && entry.bytes >= kDirectCopyMaxBytes;
        if (pool && (direct || pooled_large) && !entry.directory && !entry.reparse &&
            (entry.bytes < kProgressCallbackMinBytes || medium_pool_enabled)) {
            auto job_devices = measure_work(stage_report.device_lookup_work, [&] {
                if (proven_topology_parent && entry.bytes < kProgressCallbackMinBytes) {
                    if (!tried_tree_devices) {
                        tried_tree_devices = true;
                        auto source = device_identities.Resolve(entries.front().source);
                        auto target = device_identities.Resolve(entries.front().destination);
                        const auto local_disk = [](const TransferDeviceIdentity& endpoint) {
                            return endpoint.resources.size() == 1 && endpoint.resources.front().starts_with(L"disk:") &&
                                   endpoint.tiny_capacity >= 2;
                        };
                        if (local_disk(source) && local_disk(target)) {
                            source.capacity = source.tiny_capacity;
                            target.capacity = target.tiny_capacity;
                            tree_devices = std::make_shared<TransferDevicePair>(std::move(source), std::move(target), device_budget);
                        }
                    }
                    if (tree_devices) {
                        if (stage_report.enabled) ++stage_report.inherited_device_lookups;
                        return tree_devices;
                    }
                }
                return devices_for(entry, parent_dir);
            });
            // Two oversized verified SSD streams may overlap copy and SHA reads.
            // The weight bounds admission; SHA buffers remain 1 MiB per worker.
            const bool overlap = overlap_large_verification && entry.bytes > (256ull << 20) &&
                job_devices && job_devices->source.capacity == 4 && job_devices->target.capacity == 4;
            const uint64_t admission_bytes = overlap ? (128ull << 20) : entry.bytes;
            while (!pool->HasRoom(admission_bytes) && failure.empty() && !stop_requested())
                poll_pool(true);
            if (!failure.empty() || cancelled) break;
            if (!fresh_parent) pooled_destinations.insert(dir_key(entry.destination));
            if (medium_pool_enabled && (entry.bytes >= kProgressCallbackMinBytes || bounded_verification))
                pool_progress.Admit(index);
            if (stage_report.enabled) ++stage_report.pooled_files;
            const bool staging_required = bounded_verification || pooled_large || req.type == OpType::Move;
            const std::wstring pooled_target = staging_required
                ? UniqueTemporaryPath(entry.destination, bounded_verification ? L".pulse-verify-" : L".pulse-copy-", task_id, index) : entry.destination;
            if (staging_required) verified_staging.emplace(index, pooled_target);
            // Worker paths are API-only (results return by index): deep trees need the \\?\ form.
            SmallCopyJob job{index, LongPathForApi(entry.source), LongPathForApi(pooled_target), entry.attributes,
                             req.type == OpType::Move, entry.bytes};
            job.verify = bounded_verification;
            job.staged = staging_required;
            job.spindles = task_spindles;
            job.devices = std::move(job_devices);
            job.admission_bytes = admission_bytes;
            if (pooled_large && !target.block_clone) {
                MEMORYSTATUSEX memory{};
                memory.dwLength = sizeof(memory);
                job.unbuffered = target.slow || target.spinning ||
                    (GlobalMemoryStatusEx(&memory) && large_remaining > memory.ullAvailPhys / 2);
                // Several of these run at once: smaller chunks bound the memory, and
                // never on one spinning disk, where parallel copies only make it seek.
                if (const LargeCopyPlan* plan = chunk_plan_for(job.source, parent_dir); plan && !big_chunk_one_spindle) {
                    LargeCopyPlan pooled = *plan;
                    pooled.chunk = (std::min<size_t>)(pooled.chunk, 16u << 20);
                    pooled.overlap = true;
                    job.chunked = pooled;
                    job.admission_bytes = (std::min<uint64_t>)(job.admission_bytes ? job.admission_bytes : entry.bytes, 64ull << 20);
                }
            }
            match_phase_plan(job.chunked ? &*job.chunked : nullptr);
            job.phase_eta = phase_eta;
            pool->Submit(std::move(job));
            continue;
        }
        if (!scheduler_config.enabled && !enumeration && pool && !entry.deferred && !destination_exists) {
            entry.deferred = true;
            deferred_large.push_back(index);
            continue;
        }
        if (medium_pool_enabled || budgeted_task) {
            drain_pool();
            if (!failure.empty() || stop_requested()) break;
        }
        // The disk turn before the device permit (released after it).
        SpindleTurn serial_turn;
        const auto turn_abort = [&] { return transfer_cancel_.load() || stopping_.load(); };
        if (!task_spindles->empty() && !serial_turn.Acquire(*task_spindles, turn_task.get(), turn_abort)) {
            cancelled = true;
            break;
        }
        TransferDeviceBudget::Lease serial_lease;
        TransferDeviceIdentity serial_origin, serial_destination;
        // One copy stream holds its buffers, not its file, in memory: a big file
        // charged at full size kept the shared budget's byte cap (a memory
        // guard) full for every disk, so nothing else could start anywhere.
        // Per-disk capacity still keeps streams on one disk in turn.
        const uint64_t serial_weight = (std::min<uint64_t>)(entry.bytes, 64ull << 20);
        // A paused copy gives its device permit back, so other operations on
        // the same disk carry on, and takes one again on resume (false: cancelled).
        const auto reacquire_serial = [&]() -> bool {
            if (!serial_turn.Reacquire(turn_abort)) return false;
            if (!budgeted_task || serial_lease) return true;
            TransferDeviceBudget::Waiter waiter;
            for (;;) {
                if (transfer_cancel_.load() || stopping_.load()) return false;
                if (transfer_pause_.load()) {
                    waiter.Reset();
                    serial_turn.Release();
                    if (stop_requested() || !serial_turn.Reacquire(turn_abort)) return false;
                    continue;
                }
                serial_lease = waiter ? device_budget.TryAcquire(waiter)
                    : device_budget.TryAcquire(serial_origin, serial_destination, serial_weight);
                if (serial_lease) return true;
                if (!waiter) waiter = device_budget.Wait(serial_origin, serial_destination, serial_weight, budget_task);
                if (waiter) waiter.WaitForChange();
                else {
                    std::unique_lock control(transfer_control_mutex_);
                    transfer_control_cv_.wait_for(control, std::chrono::milliseconds(2), [&] {
                        return transfer_cancel_.load() || stopping_.load();
                    });
                }
            }
        };
        if (budgeted_task) {
            const auto origin = source_device(entry);
            const auto destination = target_device(parent_dir);
            serial_origin = origin;
            serial_destination = destination;
            if (stage_report.enabled && entry.bytes >= 64ull * 1024 * 1024) {
                const auto all_physical = [](const TransferDeviceIdentity& identity) {
                    return !identity.resources.empty() && std::all_of(identity.resources.begin(), identity.resources.end(),
                        [](const std::wstring& resource) { return resource.starts_with(L"disk:"); });
                };
                const bool known = all_physical(origin) && all_physical(destination);
                const bool shared = known && std::any_of(origin.resources.begin(), origin.resources.end(),
                    [&](const std::wstring& resource) {
                        return std::find(destination.resources.begin(), destination.resources.end(), resource) != destination.resources.end();
                    });
                diagnostics::runtime::Event("copy_device_topology", {{"task", task_id},
                    {"physical_known", known}, {"shared_physical_device", shared}});
            }
            TransferDeviceBudget::Waiter budget_waiter;
            for (;;) {
                if (transfer_cancel_.load() || stopping_.load()) { cancelled = true; break; }
                if (transfer_pause_.load()) {
                    budget_waiter.Reset();
                    // Pause may arrive after the spindle was acquired but
                    // before a device permit. Other lanes still need the disk.
                    serial_turn.Release();
                    diagnostics::runtime::Event("copy_paused_before_permit",
                        {{"task", task_id}, {"spindles", task_spindles->size()}});
                    if (stop_requested() || !serial_turn.Reacquire(turn_abort)) { cancelled = true; break; }
                    continue;
                }
                serial_lease = budget_waiter ? device_budget.TryAcquire(budget_waiter)
                    : device_budget.TryAcquire(origin, destination, serial_weight);
                if (serial_lease) break;
                if (!budget_waiter) budget_waiter = device_budget.Wait(origin, destination, serial_weight, budget_task);
                if (budget_waiter) budget_waiter.WaitForChange();
                else {
                    std::unique_lock control(transfer_control_mutex_);
                    transfer_control_cv_.wait_for(control, std::chrono::milliseconds(2), [&] {
                        return transfer_cancel_.load() || stopping_.load() || transfer_pause_.load();
                    });
                }
            }
            if (cancelled) break;
        }
        bool unbuffered = false;
        if (entry.bytes >= kDirectCopyMaxBytes && !target.block_clone) {
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            // Large spinning-disk workloads retain direct I/O to avoid long
            // dirty-page throttles. Small, fully enumerated copy jobs may use
            // the bounded cache policy below; it does not promise durability.
            unbuffered = target.slow || target.spinning ||
                (GlobalMemoryStatusEx(&memory) && large_remaining > memory.ullAvailPhys / 2);
            if (target.spinning && !target.slow && req.type == OpType::Copy && !verify_requested &&
                !enumeration && total_bytes <= (2ull << 30) && entry.bytes <= (512ull << 20) &&
                TransferFeatureEnabled(L"PULSE_SMALL_HDD_COPY_BUFFER", true)) {
                const bool memory_known = GlobalMemoryStatusEx(&memory) != FALSE;
                if (UseBoundedHddCopyBuffer(IsSolidToSpinningTransfer(entry.source, parent_dir), req.type == OpType::Copy, verify_requested,
                    enumeration != nullptr, target.spinning, target.slow, memory_known,
                    total_bytes, entry.bytes, memory.ullAvailPhys)) {
                    unbuffered = false;
                    diagnostics::runtime::Event("bounded_hdd_buffer_selected", {{"task", task_id},
                        {"file_bytes", entry.bytes}, {"task_bytes", total_bytes},
                        {"available_bytes", memory.ullAvailPhys}});
                }
            }
        }
        if (stage_report.enabled && entry.bytes >= 64ull * 1024 * 1024) {
            MEMORYSTATUSEX observed_memory{};
            observed_memory.dwLength = sizeof(observed_memory);
            const bool memory_known = GlobalMemoryStatusEx(&observed_memory) != FALSE;
            diagnostics::runtime::Event("copy_buffer_policy", {{"task", task_id},
                {"file_bytes", entry.bytes}, {"remaining_large_bytes", large_remaining},
                {"unbuffered", unbuffered}, {"slow", target.slow}, {"spinning", target.spinning},
                {"block_clone", target.block_clone}, {"memory_known", memory_known},
                {"available_bytes", observed_memory.ullAvailPhys}});
        }
        // API-only paths: deep trees need the \\?\ form; entry paths stay as shown and recorded.
        const std::wstring api_source = LongPathForApi(entry.source);
        const std::wstring api_destination = LongPathForApi(entry.destination);
        const std::wstring copy_destination = LongPathForApi(direct ? entry.destination
            : UniqueTemporaryPath(entry.destination, L".pulse-copy-", task_id, index));
        const bool replacing = destination_exists && choice == ConflictChoice::Replace;

        uint64_t known_file_total = entry.bytes;
        CopyProgressContext context;
        context.cancel = &transfer_cancel_;
        context.pause = &transfer_pause_;
        context.report = [&](uint64_t done, uint64_t actual_total) {
            if (stage_report.enabled && !stage_report.timing.copy_callback_seen)
                stage_report.timing.ObserveCopyCallback(GetTickCount64(), done);
            if (actual_total > 0 && actual_total != known_file_total) {
                if (actual_total > known_file_total) total_bytes += actual_total - known_file_total;
                else total_bytes -= (std::min)(total_bytes, known_file_total - actual_total);
                known_file_total = actual_total;
                entry.bytes = actual_total;
                SetProgressStatus([&](OpStatus& st) { st.total_bytes = total_bytes; });
            }
            // Keep serial and admitted pool work disjoint in the overall total.
            active_serial_entry = &entry;
            active_serial_bytes = actual_total > 0 ? (std::min)(done, actual_total) : done;
            poll_pool(false);
            publish_progress(entry, done, actual_total, processed_items);
        };

        VerificationStamp source_before_copy;
        if (verify_requested) {
            DWORD error = ERROR_SUCCESS;
            if (!CaptureVerificationStamp(entry.source, source_before_copy, error)) {
                if (!item_failed(entry, HRESULT_FROM_WIN32(error), TransferFailureText(HRESULT_FROM_WIN32(error)), entry.source)) break;
                continue;
            }
        }
        const auto current_item = item_control_.Begin(task_id, transfer_cancel_);
        context.skip = &current_item->cancel;
        active_serial_entry = &entry;
        active_serial_bytes = 0;
        diagnostics::runtime::Event("operation_item_begin", {{"task", task_id}, {"token", current_item->token},
            {"type", static_cast<uint64_t>(req.type)}, {"bytes", entry.bytes}});
        SetStatus([&](OpStatus& st) {
            st.current_item_token = current_item->token;
            st.current_item = FileName(entry.source);
        });
        HRESULT copy_result = E_FAIL;
        bool retain_failed_attempt = false;
        // A direct copy that lost the name to another writer must not delete
        // that writer's file.
        auto discard_copy = [&] {
            if (retain_failed_attempt) return;
            if (direct && (copy_result == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) ||
                           copy_result == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)))
                return;
            if (copy_result == HRESULT_FROM_WIN32(ERROR_REQUEST_ABORTED)) return;
            if (context.owned_output) {
                DWORD cleanup_error = ERROR_SUCCESS;
                if (!DeleteVerifiedOutput(copy_destination, *context.owned_output, cleanup_error))
                    diagnostics::runtime::Event("copy_cleanup_retained", {{"task", task_id}, {"error", cleanup_error}});
            } else if (direct && !verify_requested) {
                DeleteFileW(copy_destination.c_str());
            } else {
                diagnostics::runtime::Event("copy_cleanup_retained", {{"task", task_id}, {"error", ERROR_INVALID_HANDLE}});
            }
        };
        bool resume = false;
        // A performance capability fallback must preserve link semantics.
        DWORD extra_flags = COPY_FILE_COPY_SYMLINK | (unbuffered ? COPY_FILE_NO_BUFFERING : 0);
        // Unbuffered between local disks: big chunks instead of CopyFile2's
        // ~1 MiB requests (large_file_copy.h). S_FALSE: CopyFile2 copies it.
        bool copied_in_chunks = false;
        // Large files onto a local solid-state disk take the same path: buffered,
        // the copy "ends" with gigabytes still on their way out of the cache.
        // (A spinning target that chose the bounded cache above keeps it.)
        const bool large_to_solid = !unbuffered && !target.spinning && !target.block_clone &&
            entry.bytes >= kDirectCopyMaxBytes;
        const LargeCopyPlan* chunk_plan = (unbuffered || large_to_solid) ? chunk_plan_for(api_source, parent_dir) : nullptr;
        match_phase_plan(chunk_plan);
        if (chunk_plan) {
            LargeCopyControl control;
            control.cancel = &transfer_cancel_;
            control.skip = &current_item->cancel;
            control.pause = &transfer_pause_;
            control.report = [&](uint64_t done, uint64_t total) {
                if (phase_eta) {
                    if (transfer_pause_.load()) phase_eta->Invalidate();
                    phase_eta->Progress(index, GetTickCount64(), done);
                }
                context.report(done, total);
            };
            control.prepared = [&](bool simple_stream) {
                if (!phase_eta) return;
                if (!simple_stream || transfer_pause_.load()) phase_eta->Invalidate();
                else phase_eta->Prepared(index, GetTickCount64());
            };
            control.checkpoint = [&] {
                if (!serial_turn.Contended()) return true;
                if (phase_eta) phase_eta->Invalidate();
                serial_lease.Reset();
                serial_turn.Release();
                return reacquire_serial() && !current_item->cancel.load();
            };
            control.wait_while_paused = [&] {
                if (phase_eta) phase_eta->Invalidate();
                SetStatus([&](OpStatus& st) {
                    st.phase = OpPhase::Paused;
                    st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Paused).c_str();
                    st.bytes_per_second = 0.0;
                    st.eta_seconds = 0;
                });
                const ULONGLONG held_from = GetTickCount64();
                serial_lease.Reset();
                serial_turn.Release();
                {
                    std::unique_lock<std::mutex> lock(transfer_control_mutex_);
                    transfer_control_cv_.wait(lock, [&] {
                        return transfer_cancel_.load() || current_item->cancel.load() || !transfer_pause_.load();
                    });
                }
                held_ms += GetTickCount64() - held_from;
                if (transfer_cancel_.load() || current_item->cancel.load() || !reacquire_serial()) return false;
                SetStatus([&](OpStatus& st) {
                    st.phase = OpPhase::Running;
                    st.summary = ProgressSummary(req.type, entries.size());
                    st.bytes_per_second = rate.speed();
                    st.eta_seconds = eta.seconds();
                });
                return true;
            };
            const bool log_chunk = stage_report.enabled && entry.bytes >= 64ull * 1024 * 1024;
            if (log_chunk) diagnostics::runtime::Event("copy_api_begin", {{"task", task_id},
                {"bytes", entry.bytes}, {"backend", 1}});
            if (phase_eta) phase_eta->Begin(index, GetTickCount64(), entry.bytes);
            const HRESULT chunked = measure_work(stage_report.serial_copy_work_ms, [&] {
                return CopyLargeFile(api_source, copy_destination, true, *chunk_plan, control, &context.owned_output);
            });
            if (phase_eta) phase_eta->Finish(index, GetTickCount64(), chunked == S_OK && !transfer_pause_.load());
            if (log_chunk) diagnostics::runtime::Event("copy_api_end", {{"task", task_id},
                {"hr", static_cast<uint64_t>(static_cast<uint32_t>(chunked))}, {"backend", 1}});
            if (chunked != S_FALSE) {
                copy_result = chunked;
                copied_in_chunks = true;
            }
        }
        for (; !copied_in_chunks;) {
            context.pause_sent = false;
            COPYFILE2_EXTENDED_PARAMETERS parameters{};
            parameters.dwSize = sizeof(parameters);
            parameters.dwCopyFlags = extra_flags;
            if (!resume) parameters.dwCopyFlags |= COPY_FILE_FAIL_IF_EXISTS;
            if (resume) parameters.dwCopyFlags |= COPY_FILE_RESUME_FROM_PAUSE;
            parameters.pfCancel = nullptr;
            // Small files finish within one callback interval; the callback
            // only adds a round trip per file. Pause and cancel are checked
            // between files for them.
            if (context.skip || entry.bytes >= kProgressCallbackMinBytes || verify_requested || !direct || req.type == OpType::Move) {
                parameters.pProgressRoutine = CopyProgress;
                parameters.pvCallbackContext = &context;
            }
            const bool log_copy = stage_report.enabled && entry.bytes >= 64ull * 1024 * 1024;
            const auto copy_started = log_copy ? GetTickCount64() : 0;
            if (log_copy) diagnostics::runtime::Event("copy_api_begin", {{"task", task_id},
                {"bytes", entry.bytes}, {"flags", parameters.dwCopyFlags}, {"resume", resume},
                {"callback", parameters.pProgressRoutine != nullptr}});
            copy_result = measure_work(stage_report.serial_copy_work_ms, [&] {
                return CopyFile2(api_source.c_str(), copy_destination.c_str(), &parameters);
            });
            if (log_copy) diagnostics::runtime::Event("copy_api_end", {{"task", task_id},
                {"elapsed_ms", GetTickCount64() - copy_started}, {"hr", static_cast<uint64_t>(static_cast<uint32_t>(copy_result))}});
            if (copy_result == HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER) && (extra_flags & COPY_FILE_NO_BUFFERING) && !resume) {
                if (context.owned_output) {
                    DWORD cleanup_error = ERROR_SUCCESS;
                    if (!DeleteVerifiedOutput(copy_destination, *context.owned_output, cleanup_error)) {
                        retain_failed_attempt = true;
                        diagnostics::runtime::Event("copy_performance_fallback", {{"task", task_id},
                            {"error", ERROR_INVALID_PARAMETER}, {"cleanup_error", cleanup_error},
                            {"removed_flag", 0}, {"buffered_retry", false}});
                        break;
                    }
                    context.owned_output.reset();
                }
                extra_flags &= ~COPY_FILE_NO_BUFFERING;
                context.last_report = 0;
                diagnostics::runtime::Event("copy_performance_fallback", {{"task", task_id}, {"error", ERROR_INVALID_PARAMETER},
                    {"removed_flag", COPY_FILE_NO_BUFFERING}, {"buffered_retry", true}});
                continue;
            }
            if (copy_result != HRESULT_FROM_WIN32(ERROR_REQUEST_PAUSED)) break;

            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Paused;
                st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Paused).c_str();
                st.bytes_per_second = 0.0;
                st.eta_seconds = 0;
            });
            const ULONGLONG held_from = GetTickCount64();
            serial_lease.Reset();
            serial_turn.Release();
            std::unique_lock<std::mutex> lock(transfer_control_mutex_);
            transfer_control_cv_.wait(lock, [&] {
                return transfer_cancel_.load() || current_item->cancel.load() || !transfer_pause_.load();
            });
            lock.unlock();
            held_ms += GetTickCount64() - held_from;
            if (transfer_cancel_.load() || !reacquire_serial()) {
                cancelled = true;
                break;
            }
            resume = true;
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Running;
                st.summary = ProgressSummary(req.type, entries.size());
                st.bytes_per_second = rate.speed();
                st.eta_seconds = eta.seconds();
            });
        }
        const bool item_skipped = item_control_.Finish(current_item);
        SetStatus([](OpStatus& st) { st.current_item_token = 0; });
        diagnostics::runtime::Event("operation_item_end", {{"task", task_id}, {"token", current_item->token},
            {"hr", static_cast<uint32_t>(copy_result)}, {"skip", item_skipped}, {"cancel", transfer_cancel_.load()}});
        if (item_skipped && !transfer_cancel_.load()) {
            discard_copy();
            restore_backup(entry.destination);
            active_serial_entry = nullptr;
            active_serial_bytes = 0;
            published_bytes = committed_bytes + pool_progress.Total();
            mark_skipped(entry);
            continue;
        }
        if (cancelled || transfer_cancel_.load()) {
            cancelled = true;
            discard_copy();
            break;
        }
        if (FAILED(copy_result)) {
            discard_copy();
            if (!item_failed(entry, copy_result, TransferFailureText(copy_result), entry.source)) break;
            continue;
        }

        if (verify_requested) {
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Verifying;
                st.summary = l10n::Get(l10n::StringId::Verifying).c_str() + FileName(entry.source);
                st.bytes_per_second = 0.0;
                st.eta_seconds = 0;
            });

            auto wait_if_paused = [&] {
                if (!transfer_pause_.load() || transfer_cancel_.load()) return;
                SetStatus([&](OpStatus& st) {
                    st.phase = OpPhase::Paused;
                    st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Paused).c_str();
                });
                const ULONGLONG held_from = GetTickCount64();
                serial_lease.Reset();
                serial_turn.Release();
                std::unique_lock<std::mutex> lock(transfer_control_mutex_);
                transfer_control_cv_.wait(lock, [&] {
                    return transfer_cancel_.load() || !transfer_pause_.load();
                });
                lock.unlock();
                held_ms += GetTickCount64() - held_from;
                if (!transfer_cancel_.load() && !reacquire_serial()) transfer_cancel_.store(true);
                if (!transfer_cancel_.load()) SetStatus([&](OpStatus& st) {
                    st.phase = OpPhase::Verifying;
                    st.summary = l10n::Get(l10n::StringId::Verifying).c_str() + FileName(entry.source);
                });
            };
            if (!serial_verifier) serial_verifier = std::make_unique<SHA256VerificationWorker>();
            const auto verification = serial_verifier->Verify(api_source, copy_destination,
                transfer_cancel_, wait_if_paused, &source_before_copy, context.owned_output.get());
            stage_report.source_hash_work_ms += std::chrono::nanoseconds(verification.source_wall_ns);
            stage_report.target_hash_work_ms += std::chrono::nanoseconds(verification.target_wall_ns);
            if (!verification.Success()) {
                discard_copy();
                if (transfer_cancel_.load()) { cancelled = true; break; }
                const DWORD error = verification.win32_error ? verification.win32_error : ERROR_CRC;
                if (!item_failed(entry, HRESULT_FROM_WIN32(error),
                    VerificationFailureText(verification, HRESULT_FROM_WIN32(error)), entry.source)) break;
                continue;
            }
            SetStatus([&](OpStatus& st) { st.phase = OpPhase::Running; });
        }

        if (!direct && SameFileObject(entry.source, entry.destination)) {
            discard_copy();
            mark_skipped(entry);
            continue;
        }
        if (replacing) {
            DWORD old_attributes = GetFileAttributesW(api_destination.c_str());
            if (old_attributes != INVALID_FILE_ATTRIBUTES &&
                (old_attributes & FILE_ATTRIBUTE_READONLY))
                SetFileAttributesW(api_destination.c_str(), old_attributes & ~FILE_ATTRIBUTE_READONLY);
            if (!measure_work(stage_report.commit_work_ms, [&] { return ReplaceFileW(api_destination.c_str(), copy_destination.c_str(), nullptr,
                              REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr); }) &&
                !measure_work(stage_report.commit_work_ms, [&] { return MoveFileExW(copy_destination.c_str(), api_destination.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH); })) {
                const DWORD error = GetLastError();
                discard_copy();
                if (!item_failed(entry, HRESULT_FROM_WIN32(error), TransferFailureText(HRESULT_FROM_WIN32(error)),
                                 entry.destination)) break;
                continue;
            }
        } else if (!direct) {
            DWORD commit_error = ERROR_INVALID_HANDLE;
            const bool committed = context.owned_output && measure_work(stage_report.commit_work_ms, [&] {
                return CommitVerifiedOutput(copy_destination, api_destination, *context.owned_output, commit_error);
            });
            if (!committed) {
                discard_copy();
                if (!item_failed(entry, HRESULT_FROM_WIN32(commit_error), TransferFailureText(HRESULT_FROM_WIN32(commit_error)),
                                 entry.destination)) break;
                continue;
            }
        }

        entry.destination_written = true;
        if (req.type == OpType::Move) {
            // Written out now; the source goes with its batch (commit_moves).
            if (DWORD flush_error = 0; !FlushCopyToDisk(api_destination, entry.attributes, flush_error, false)) {
                if (!flush_error) flush_error = ERROR_WRITE_FAULT;
                diagnostics::runtime::Event("move_commit_failed", {{"task", task_id}, {"stage", 1},
                    {"error", flush_error}, {"source", preview::DiagnosticPathId(entry.source)},
                    {"destination", preview::DiagnosticPathId(entry.destination)}});
                failure_hr = HRESULT_FROM_WIN32(flush_error);
                failure = l10n::Get(l10n::StringId::MoveKeptSourceNotFlushed).c_str() + entry.destination +
                          L" | " + Win32Message(flush_error);
                break;
            }
            if (!queue_move(index, context.owned_output.get())) break;
        } else {
            entry.completed = true;
        }
        failures_in_a_row = 0;
        if (entry.bytes >= kDirectCopyMaxBytes)
            large_remaining -= (std::min)(large_remaining, entry.bytes);
        ++processed_items;
        complete_eta_item(entry);
        publish_progress(entry, entry.bytes, entry.bytes, processed_items);
        committed_bytes += entry.bytes;
    }

    active_serial_entry = nullptr;
    active_serial_bytes = 0;
    if (pool) {
        if (!failure.empty() || cancelled || transfer_cancel_.load()) pool->Stop();
        drain_pool();
        pool.reset();
    }
    if (phase_profile) {
        // reset joined all workers and merged their local counters; closing waits
        // are separate from supply gaps and do not imply producer starvation.
        const auto& workers = phase_profile->workers;
        diagnostics::runtime::Event("copy_phase_profile", {{"task", task_id},
            {"copy_us", workers.copy_work_ns / 1000}, {"copy_calls", workers.copy_calls},
            {"budget_wait_us", workers.budget_wait_ns / 1000}, {"queue_start_us", workers.queue_start_ns / 1000},
            {"queue_supply_us", workers.queue_supply_ns / 1000}, {"queue_close_us", workers.queue_close_ns / 1000},
            {"apply_us", phase_profile->apply_ns / 1000}, {"apply_calls", phase_profile->apply_calls},
            {"apply_empty_calls", phase_profile->apply_empty_calls}, {"apply_results", phase_profile->apply_results},
            {"includes_pause", true}});
    }
    // Flush/commit latency is not byte throughput; do not retain a stale countdown here.
    SetStatus([](OpStatus& st) { st.eta_seconds = 0; });
    // Copies already written out finish their move, on failure and cancel
    // too (as each finished move used to).
    commit_moves();
    if (renamed_in_merge)
        diagnostics::runtime::Event("move_renamed_in_merge", {{"task", task_id}, {"items", renamed_in_merge}});
    std::vector<std::wstring> generated_directories;
    std::vector<GeneratedDirectoryReceipt> generated_directory_receipts;
    struct CopyCountReceipt {
        size_t first, end;
        std::wstring root;
        TransferWork total;
    };
    std::vector<CopyCountReceipt> copy_receipts;
    // Reuse the existing in-order result pass; never enumerate the copied tree again.
    if (req.type == OpType::Copy && !req.is_undo && !req.generated_output && !tree_replay &&
        req.sources.size() <= RecentCopyWorkCache::kCapacity) {
        for (size_t root = 0; root < root_entries.size(); ++root) {
            const size_t first = root_entries[root];
            if (first == std::wstring::npos) continue;
            if (first >= entries.size() || (!copy_receipts.empty() && first <= copy_receipts.back().first)) {
                copy_receipts.clear();
                break;
            }
            if (!copy_receipts.empty()) copy_receipts.back().end = first;
            const auto& entry = entries[first];
            const std::wstring intended = JoinPath(req.dest_dir, root_name(req.sources[root]));
            const bool independent = !entry.destination_preexisting || _wcsicmp(entry.destination.c_str(), intended.c_str()) != 0;
            copy_receipts.push_back({first, entries.size(), entry.directory && !entry.reparse && independent
                ? entry.destination : std::wstring{}, {}});
        }
    }
    size_t receipt_index = 0;
    for (const auto& done : entries) {
        const size_t item_index = static_cast<size_t>(&done - entries.data());
        while (receipt_index + 1 < copy_receipts.size() && item_index >= copy_receipts[receipt_index].end) ++receipt_index;
        if (receipt_index < copy_receipts.size()) {
            auto& receipt = copy_receipts[receipt_index];
            if (!receipt.root.empty() && item_index >= receipt.first && item_index < receipt.end) {
                if (done.directory && !done.reparse) ++receipt.total.directories;
                else {
                    ++receipt.total.files;
                    if (!RecursiveWorkStats::Add(receipt.total.bytes, done.bytes)) receipt.root.clear();
                }
            }
        }
        const bool new_container = req.generated_output && done.directory && !done.renamed &&
            done.directory_prepared && !done.destination_preexisting;
        if (new_container) {
            generated_directories.push_back(done.destination);
            if (auto receipt = CaptureGeneratedDirectory(done.destination)) generated_directory_receipts.push_back(std::move(*receipt));
        }
        if (done.source_removed) moved_sources_.push_back(done.source);
        if (!done.completed && !new_container) continue;
        completed_sources.push_back(done.source);
        completed_destinations.push_back(done.destination);
    }

    if (failure.empty() && !stop_requested()) {
        // Directory finalization has its own measured cost, not the earlier data rate.
        if (req.type == OpType::Copy && std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
                return entry.directory_prepared && !entry.reparse;
            })) {
            SetStatus([&](OpStatus& st) {
                st.phase = OpPhase::Running;
                st.summary = l10n::Get(l10n::StringId::OpEtaFinishing).c_str();
                st.eta_detail = {};
                st.eta_detail.task_id = task_id;
                st.eta_detail.stage = EtaStage::Finishing;
                st.current_item.clear();
                st.bytes_per_second = 0;
                st.eta_seconds = 0;
                st.transferred_bytes = (std::min)(committed_bytes, total_bytes);
                st.completed_items = processed_items;
                if (st.total_bytes > 0)
                    st.percent = static_cast<float>((std::min)(99.0,
                        static_cast<double>(st.transferred_bytes) * 100.0 / st.total_bytes));
                else if (st.total_items > 0)
                    st.percent = static_cast<float>((std::min)(99.0, st.completed_items * 100.0 / st.total_items));
            });
        }
        eta.Reset(rate_now(), eta_completed);
        eta_reset_pending = false;
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (stop_requested()) break;
            if (!it->directory_prepared) continue;
            if (req.type == OpType::Move) {
                DWORD error = ERROR_SUCCESS;
                if (RemoveMovedSourceItem(it->source, true, error)) {
                    moved_sources_.push_back(it->source);
                } else {
                    const bool intentionally_retained = error == ERROR_DIR_NOT_EMPTY &&
                        std::any_of(skipped_sources.begin(), skipped_sources.end(), [&](const auto& skipped) {
                            return StartsWithPath(skipped, it->source);
                        });
                    if (!intentionally_retained && error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
                        diagnostics::runtime::Event("move_commit_failed", {{"task", task_id}, {"stage", 4},
                            {"error", error}, {"source", preview::DiagnosticPathId(it->source)},
                            {"destination", preview::DiagnosticPathId(it->destination)}});
                        if (failure.empty()) failure_hr = HRESULT_FROM_WIN32(error);
                        if (!failure.empty()) failure += L"; ";
                        failure += Win32Message(error) + L" | " + it->source;
                    }
                }
            } else if (!it->reparse) {
                DWORD metadata_error = ERROR_SUCCESS;
                if (measure_work(stage_report.directory_metadata_work, [&] {
                        return SetCopiedDirectoryMetadata(*it, metadata_error);
                    })) {
                    it->directory_finalized = true;
                } else {
                    const HRESULT hr = HRESULT_FROM_WIN32(metadata_error);
                    if (IsStopTransferError(hr)) {
                        failure_hr = hr;
                        failure = TransferFailureText(hr) + L" | " + it->destination;
                        break;
                    }
                    // Content remains committed when only this directory fails.
                    if (item_failures.size() < kMaxReportedFailures)
                        item_failures.push_back({it->source, it->destination, Win32Message(metadata_error), hr});
                    ++failed_items;
                }
            }
            ++eta_completed.directories;
            const uint64_t now = GetTickCount64();
            if (last_progress_publish_ms == 0 || now - last_progress_publish_ms >= kProgressNotifyMs) {
                last_progress_publish_ms = now;
                observe_eta(committed_bytes);
                SetProgressStatus([&](OpStatus& st) { st.eta_seconds = transfer_eta_seconds; });
            }
        }
    }

    // Replacements that could not be put back, appended to the result text so
    // the kept ".pulse-backup-" copy can be recovered by hand.
    std::wstring rollback_note;
    std::vector<std::pair<std::wstring, std::wstring>> generated_backups;
    PathPrefixSet restored;
    if (req.generated_output && !req.is_undo) {
        for (const auto& backup : replacement_backups) {
            const bool published = std::any_of(completed_destinations.begin(), completed_destinations.end(),
                [&](const auto& path) { return _wcsicmp(path.c_str(), backup.original.c_str()) == 0; });
            if (published) generated_backups.emplace_back(backup.original, backup.backup);
            else {
                DWORD error = ERROR_SUCCESS;
                if (!RestoreBoundReplacementBackup(backup, error))
                    rollback_note += L" | " + backup.backup + L" | " + Win32Message(error);
            }
        }
    } else if (failure.empty() && !cancelled) {
        for (const auto& backup : replacement_backups) {
            DWORD error = ERROR_SUCCESS;
            if (!CleanupBoundReplacementBackup(backup, error, &transfer_cancel_)) {
                // A directory identity cannot authorize deleting newly added
                // children. Preserve it and surface incomplete cleanup.
                if (failure.empty()) failure_hr = HRESULT_FROM_WIN32(error);
                if (!failure.empty()) failure += L"; ";
                failure += Win32Message(error) + l10n::Get(l10n::StringId::OriginalKeptAt).c_str() + backup.backup;
            }
        }
    } else {
        std::vector<std::wstring> restored_originals;
        for (auto it = replacement_backups.rbegin(); it != replacement_backups.rend(); ++it) {
            DWORD error = ERROR_SUCCESS;
            if (RestoreBoundReplacementBackup(*it, error)) {
                restored_originals.push_back(it->original);
            } else {
                rollback_note += l10n::Get(l10n::StringId::CouldNotRestore).c_str() + it->original +
                    l10n::Get(l10n::StringId::OriginalKeptAt).c_str() + it->backup + L" | " +
                    Win32Message(error);
            }
        }
        // One pass: a set lookup per completed item and an in-order compaction,
        // instead of a scan of the restored list and a mid-vector erase each.
        for (const auto& original : restored_originals) restored.Add(original);
        PathPrefixSet unmoved;  // exact paths only: a lookup at full length
        size_t kept = 0;
        for (size_t i = 0; i < completed_destinations.size(); ++i) {
            if (!restored.empty() && restored.Covers(completed_destinations[i])) {
                unmoved.Add(completed_sources[i]);
                continue;
            }
            if (kept != i) {
                completed_destinations[kept] = std::move(completed_destinations[i]);
                completed_sources[kept] = std::move(completed_sources[i]);
            }
            ++kept;
        }
        completed_destinations.resize(kept);
        completed_sources.resize(kept);
        if (!unmoved.empty())
            std::erase_if(moved_sources_, [&](const auto& moved) { return unmoved.ContainsExactly(moved); });
    }

    size_t cancel_collapsed_roots = 0;
    size_t published_partial_sources = completed_sources.size();
    if (tree_replay && !completed_destinations.empty()) {
        // A whole-directory undo could remove files copied by the previous
        // task. Record only exact copied file leaves, never a merged directory.
        OpRequest committed = req;
        committed.sources = completed_sources;
        PushUndo(committed, task_id, &completed_destinations);
    } else if (!tree_replay && failure.empty() && !cancelled && failed_items == 0) {
        OpRequest committed = req;
        committed.generated_backups = generated_backups;
        committed.generated_directories = generated_directories;
        committed.generated_directory_receipts = generated_directory_receipts;
        committed.sources.clear();
        std::vector<std::wstring> committed_destinations;
        // Each root and what was scanned under it are one run of entries
        // (pre-order), up to the next root's entry.
        for (size_t root_index = 0; root_index < req.sources.size(); ++root_index) {
            const size_t first = root_entries[root_index];
            if (first == std::wstring::npos) continue;
            const TransferEntry& found = entries[first];
            const std::wstring original_destination = JoinPath(req.dest_dir,
                                                               root_name(req.sources[root_index]));
            const bool independent_root = !found.destination_preexisting
                || _wcsicmp(found.destination.c_str(), original_destination.c_str()) != 0;
            if (independent_root) {
                std::erase(committed.generated_directories, found.destination);
                committed.sources.push_back(req.sources[root_index]);
                committed_destinations.push_back(found.destination);
                continue;
            }
            size_t end = entries.size();
            for (size_t next = root_index + 1; next < req.sources.size(); ++next)
                if (root_entries[next] != std::wstring::npos) { end = root_entries[next]; break; }
            for (size_t item = first; item < end; ++item) {
                if (!entries[item].completed && !(req.generated_output && entries[item].directory_prepared &&
                    !entries[item].destination_preexisting)) continue;
                committed.sources.push_back(entries[item].source);
                committed_destinations.push_back(entries[item].destination);
            }
        }
        if (!committed_destinations.empty()) PushUndo(committed, task_id, &committed_destinations);
    } else if (!tree_replay && !completed_destinations.empty()) {
        OpRequest partial = req;
        partial.generated_backups = generated_backups;
        partial.generated_directories = generated_directories;
        partial.generated_directory_receipts = generated_directory_receipts;
        std::vector<std::wstring> collapsed_roots;
        std::vector<std::wstring> partial_sources;
        std::vector<std::wstring> partial_destinations;
        if (req.type == OpType::Copy && tree_source.empty()) {
            // A separately retried tree can acquire new files under this
            // root. Never allow the old partial undo to delete them en bloc.
            for (size_t root_index = 0; root_index < req.sources.size(); ++root_index) {
                const size_t first = root_entries[root_index];
                if (first == std::wstring::npos) continue;
                const TransferEntry& found = entries[first];
                if (!found.directory || found.reparse || (!found.directory_prepared && !found.completed)) continue;
                const std::wstring original_destination = JoinPath(req.dest_dir, root_name(req.sources[root_index]));
                const bool independent_root = !found.destination_preexisting
                    || _wcsicmp(found.destination.c_str(), original_destination.c_str()) != 0;
                if (!independent_root) continue;
                const bool has_completed_descendant = std::any_of(
                    completed_destinations.begin(), completed_destinations.end(),
                    [&](const std::wstring& dst) { return StartsWithPath(dst, found.destination); });
                if (!has_completed_descendant) continue;
                std::erase(partial.generated_directories, found.destination);
                collapsed_roots.push_back(found.destination);
                partial_sources.push_back(req.sources[root_index]);
                partial_destinations.push_back(found.destination);
                ++cancel_collapsed_roots;
            }
        }
        if (collapsed_roots.empty()) {
            partial.sources = completed_sources;
            published_partial_sources = partial.sources.size();
            PushUndo(partial, task_id, &completed_destinations);
        } else {
            for (size_t i = 0; i < completed_sources.size() && i < completed_destinations.size(); ++i) {
                const bool covered = std::any_of(collapsed_roots.begin(), collapsed_roots.end(),
                    [&](const std::wstring& root_dst) { return StartsWithPath(completed_destinations[i], root_dst); });
                if (covered) continue;
                partial_sources.push_back(completed_sources[i]);
                partial_destinations.push_back(completed_destinations[i]);
            }
            partial.sources = std::move(partial_sources);
            published_partial_sources = partial.sources.size();
            PushUndo(partial, task_id, &partial_destinations);
        }
    }

    // A durable destination can remain even when removing its source fails.
    // Publish disk changes separately from success/undo and identity remapping.
    size_t published_refresh_dirs = 0;
    if (tree_replay || !failure.empty() || cancelled || transfer_cancel_.load() || failed_items != 0) {
        CompletedOperation refresh;
        refresh.task_id = task_id;
        refresh.type = req.type;
        refresh.refresh_only = true;
        std::unordered_set<std::wstring> seen;
        const auto add_directory = [&](const std::wstring& directory) {
            if (!directory.empty() && seen.insert(directory).second)
                refresh.refresh_directories.push_back(directory);
        };
        bool any_written = false;
        constexpr size_t kMaxPartialRefreshDirs = 64;
        for (const auto& entry : entries) {
            if (!entry.destination_written && !entry.directory_prepared && !entry.completed) continue;
            any_written = true;
            if (refresh.refresh_directories.size() < kMaxPartialRefreshDirs) {
                add_directory(ParentOf(entry.destination));
                if (req.type == OpType::Move) add_directory(ParentOf(entry.source));
            }
        }
        if (any_written) {
            add_directory(req.dest_dir);
            for (const auto& source : req.sources) add_directory(ParentOf(source));
            for (size_t root_index = 0; root_index < req.sources.size(); ++root_index) {
                const size_t first = root_entries[root_index];
                if (first != std::wstring::npos && entries[first].directory)
                    add_directory(entries[first].destination);
            }
            for (const auto& directory : req.refresh_directories) add_directory(directory);
            published_refresh_dirs = refresh.refresh_directories.size();
            std::lock_guard<std::mutex> lock(mutex_);
            completions_.push_back(std::move(refresh));
        }
    }
    {
        std::lock_guard<std::mutex> lock(transfer_control_mutex_);
        pending_conflict_.reset();
    }
    const bool transfer_cancelled = cancelled || transfer_cancel_.load();
    diagnostics::runtime::Event("file_transfer_result", {{"task", task_id},
        {"hresult", static_cast<uint32_t>(failure_hr)}, {"has_error", !failure.empty() || failed_items != 0}, {"failed_items", failed_items},
        {"cancelled", transfer_cancelled}, {"completed_sources", completed_sources.size()}});
    diagnostics::runtime::Event("copy_progress_stats", {{"task", task_id},
        {"publishes_sent", progress_publishes_sent},
        {"publishes_suppressed", progress_publishes_suppressed},
        {"cancel_collapsed_roots", cancel_collapsed_roots},
        {"published_partial_sources", published_partial_sources},
        {"refresh_dirs", published_refresh_dirs}});
    // Items held open by another program say by which (a bounded number:
    // each probe asks Restart Manager).
    if (!transfer_cancelled) {
        size_t probed = 0;
        for (auto& failed : item_failures) {
            if (probed >= 16) break;
            if (!IsLockLikeError(failed.hr)) continue;
            ++probed;
            const auto owners = FindLockOwners(LockProbeFiles(failed.source, 16), CurrentModuleDirectory());
            if (owners.empty()) continue;
            const LockOwner& owner = owners.front();
            const std::wstring name = owner.app_name.empty() ? owner.image_name : owner.app_name;
            if (name.empty()) continue;
            const std::wstring format = l10n::Get(l10n::StringId::TransferInUseBy).c_str();
            if (format.find(L"%s") == std::wstring::npos) continue;
            wchar_t text[512];
            swprintf_s(text, format.c_str(), name.c_str());
            failed.reason = text;
        }
    }
    // One failed item and it is in use: the file-in-use dialog, as when the
    // task stopped there; its retry covers just that item.
    std::optional<LockReport> single_lock;
    if (!transfer_cancelled && failure.empty() && failed_items == 1 && item_failures.size() == 1 &&
        IsLockLikeError(item_failures.front().hr)) {
        OpRequest narrowed = req;
        narrowed.sources = {item_failures.front().source};
        narrowed.copied_move = item_failures.front().copied_move;
        narrowed.source_versions = failed_versions;
        narrowed.dest_dir = ParentOf(item_failures.front().destination);
        narrowed.new_name.clear();
        if (_wcsicmp(FileName(item_failures.front().source).c_str(),
                     FileName(item_failures.front().destination).c_str()) != 0)
            narrowed.new_name = FileName(item_failures.front().destination);
        single_lock = ProbeLock(narrowed, task_id, item_failures.front().hr,
                                item_failures.front().reason + L" | " + item_failures.front().source);
    }
    const LockReport lock_report = single_lock ? *single_lock
        : !transfer_cancelled && !failure.empty()
        ? (move_lock_report ? *move_lock_report : ProbeLock(req, task_id, failure_hr, failure))
        : LockReport{};
    CopyRemainderPtr next_retry;
    if (!transfer_cancelled && retry_target_unavailable) {
        next_retry = remainder; // No writes occurred. Keep the original binding.
    } else if (!transfer_cancelled && RetryableCopyStop(failure_hr) && remainder_target && tree_binding_safe &&
               (!tree_source.empty() || entries.size() == req.sources.size()) &&
               entries.size() <= kMaxCopyRemainderEntries) {
        std::unordered_set<std::wstring> seen_destinations;
        std::unordered_set<std::wstring> skipped(skipped_sources.begin(), skipped_sources.end());
        auto pending = std::make_shared<CopyRemainder>();
        pending->directory = req.dest_dir;
        pending->directory_id = remainder_target->id;
        pending->volume_path = remainder_target->volume_path;
        pending->verify = verify_requested;
        pending->tree_source = tree_source;
        pending->tree_destination = tree_destination;
        const bool is_tree = !tree_source.empty();
        size_t path_chars = 0;
        bool safe = true;
        std::unordered_set<std::wstring> completed_names;
        for (const auto& entry : entries)
            if (entry.completed && !restored.Covers(entry.destination))
                completed_names.insert(dir_key(entry.destination));
        for (const auto& entry : entries) {
            if (is_tree && !StartsWithPath(entry.source, tree_source)) { safe = false; break; }
            const auto expected = is_tree ? tree_destination + entry.source.substr(tree_source.size())
                                          : JoinPath(req.dest_dir, FileName(entry.source));
            const auto key = dir_key(expected);
            if ((!is_tree && entry.directory) || entry.reparse || !seen_destinations.insert(key).second) {
                safe = false;
                break;
            }
            if (((entry.completed || entry.directory_finalized) && !restored.Covers(entry.destination)) ||
                (is_tree && intentionally_skipped_tree_dirs.Covers(entry.source)) ||
                (skipped.contains(entry.source) && !entry.had_item_failure &&
                    !(is_tree && skipped_prefixes.Covers(entry.source)))) continue;
            if (entry.destination != expected || completed_names.contains(key) || (entry.directory && restored.Covers(entry.destination))) {
                safe = false; // A renamed, restored, or aliased destination cannot be replayed as a plain tree.
                break;
            }
            path_chars += entry.source.size() + (is_tree ? entry.destination.size() : 0);
            if (path_chars > kMaxCopyRemainderPathChars) { safe = false; break; }
            pending->sources.push_back(entry.source);
            pending->versions.push_back({entry.bytes, entry.created, entry.modified, entry.accessed, entry.attributes, entry.directory});
            if (is_tree) pending->tree_destinations.push_back(entry.destination);
        }
        if (safe && is_tree && !pending->sources.empty()) {
            const auto base_key = dir_key(req.dest_dir);
            std::unordered_set<std::wstring> pending_dirs;
            std::unordered_set<std::wstring> required;
            for (size_t i = 0; i < pending->sources.size(); ++i)
                if (pending->versions[i].directory) pending_dirs.insert(dir_key(pending->tree_destinations[i]));
            for (size_t i = 0; safe && i < pending->sources.size(); ++i) {
                auto p = pending->versions[i].directory ? pending->tree_destinations[i] : ParentOf(pending->tree_destinations[i]);
                for (;;) {
                    const auto key = dir_key(p);
                    if (key == base_key || !required.insert(key).second) break;
                    const auto known = current_tree_dirs.find(key);
                    if (known != current_tree_dirs.end()) {
                        path_chars += known->second.path.size();
                        if (path_chars > kMaxCopyRemainderPathChars) { safe = false; break; }
                        pending->tree_directories.push_back(known->second);
                    } else if (!pending_dirs.contains(key)) { safe = false; break; }
                    const auto parent = ParentOf(p);
                    if (p == parent) { safe = false; break; }
                    p = parent;
                }
            }
            std::sort(pending->tree_directories.begin(), pending->tree_directories.end(), [](const auto& a, const auto& b) {
                return a.path.size() < b.path.size();
            });
        }
        if (safe && !pending->sources.empty()) next_retry = std::move(pending);
    }
    if (next_retry) {
        std::lock_guard lock(mutex_);
        copy_remainders_.emplace_back(task_id, std::move(next_retry));
        while (copy_remainders_.size() > 4) copy_remainders_.pop_front();
    }
    if (failed_items > 0 && !tree_replay && (req.type != OpType::Copy || failure.empty())) {
        auto retry = MakeFailedRetryTemplate(req);
        retry.source_versions = failed_versions;
        std::lock_guard<std::mutex> lock(mutex_);
        failed_retries_.push_back(FailedItemsRetry{task_id, std::move(retry), item_failures});
        while (failed_retries_.size() > 8) failed_retries_.pop_front();
    }
    rollback_note = kept_backup_note + rollback_note;
    if (!transfer_cancelled && failure.empty() && failed_items == 0 && skipped_sources.empty()) {
        const uint64_t copied_tick = GetTickCount64();
        for (const auto& receipt : copy_receipts)
            if (!receipt.root.empty()) RecentCopyHints().Remember(receipt.root, receipt.total, copied_tick, receipt_epoch);
    }
    const bool stopped_copy = req.type == OpType::Copy && (transfer_cancelled || !failure.empty());
    uint64_t confirmed_items = 0, confirmed_bytes = 0, discovered_bytes = 0;
    if (stopped_copy) {
        // A progress callback includes temporary data and can be throttled.
        // Report retained work after workers and backup rollback have settled.
        for (const auto& entry : entries) {
            discovered_bytes += (std::min)(entry.bytes, UINT64_MAX - discovered_bytes);
            if ((!entry.completed && !entry.directory_finalized) || restored.Covers(entry.destination)) continue;
            ++confirmed_items;
            if (entry.completed)
                confirmed_bytes += (std::min)(entry.bytes, UINT64_MAX - confirmed_bytes);
        }
    }
    SetStatus([&](OpStatus& st) {
        st.active = false;
        st.pause_requested = false;
        st.completed_ops++;
        st.bytes_per_second = 0.0;
        st.eta_seconds = 0;
        if (stopped_copy) {
            st.total_items = entries.size();
            st.total_bytes = discovered_bytes;
            st.completed_items = confirmed_items;
            st.transferred_bytes = confirmed_bytes;
            const uint64_t estimated_total = discovered_bytes ? discovered_bytes : entries.size();
            const uint64_t confirmed = discovered_bytes ? confirmed_bytes : confirmed_items;
            st.percent = !st.enumeration_complete || !estimated_total ? -1.0f :
                static_cast<float>((std::min)(99.0, static_cast<double>(confirmed) * 100.0 / estimated_total));
        }
        st.locked_path = lock_report.path;
        st.lock_owners = lock_report.owners;
        st.failures = item_failures;
        st.failed_items = failed_items;
        if (transfer_cancelled) {
            st.phase = OpPhase::Failed;
            st.last_error_hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
            st.last_error = l10n::Get(l10n::StringId::Canceled).c_str() + rollback_note;
            st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Canceled_2).c_str();
        } else if (!failure.empty()) {
            st.phase = OpPhase::Failed;
            st.last_error_hr = FAILED(failure_hr) ? failure_hr : E_FAIL;
            st.last_error = failure + rollback_note;
            st.summary = std::wstring(OpVerb(req.type)) + l10n::Get(l10n::StringId::Failed).c_str();
        } else if (failed_items > 0) {
            // The rest went through; the dialog lists what did not.
            st.phase = OpPhase::Failed;
            st.percent = 100.0f;
            st.transferred_bytes = st.total_bytes;
            st.completed_items = st.total_items;
            st.last_error = item_failures.front().reason + L" | " + item_failures.front().source + rollback_note;
            wchar_t text[128];
            swprintf_s(text, l10n::Get(l10n::StringId::TransferItemsFailed).c_str(),
                       static_cast<int>((std::min<uint64_t>)(failed_items, INT_MAX)));
            st.summary = text;
        } else {
            st.phase = OpPhase::Completed;
            st.percent = 100.0f;
            st.transferred_bytes = st.total_bytes;
            st.completed_items = st.total_items;
            st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
            st.last_error.clear();
            st.last_error_hr = S_OK;
        }
    });
    transfer_active_.store(false);
}

void OpsManager::RunShellOp(const OpRequest& req, uint64_t task_id) {
    RecentCopyHints().BeginMutation(req.type == OpType::RealDelete || req.type == OpType::RecycleDelete);
    ControlledTransferResult rename_result;
    struct RenameCompletion {
        const OpRequest& request;
        ControlledTransferResult& result;
        ~RenameCompletion() {
            if (request.rename_completed) request.rename_completed(std::move(result));
        }
    } rename_completion{req, rename_result};
    if (req.rename_completed) {
        for (size_t i = 0; i < req.sources.size(); ++i) {
            ControlledTransferItem item;
            item.source = req.sources[i];
            if (i < req.new_names.size()) item.destination = JoinPath(ParentOf(req.sources[i]), req.new_names[i]);
            rename_result.items.push_back(std::move(item));
        }
        rename_result.error = ERROR_OPERATION_ABORTED;
    }
    if ((req.type == OpType::CreateFolder || req.type == OpType::CreateTextFile ||
         req.type == OpType::RealDelete) && IsShellTransferRequest(req)) {
        RunShellItemOp(req, task_id);
        return;
    }
    {
        std::lock_guard lock(mutex_);
        shell_cancel_requested_ = active_item_ && active_item_->seq == task_id && active_item_->cancel_requested;
    }
    shell_activity_tick_ = GetTickCount64();
    // Status: active.
    SetStatus([&](OpStatus& st) {
        st.active = true;
        st.can_pause = true;
        st.authorization = AuthorizationState::None;
        st.can_skip_authorization = false;
        st.type = req.type;
        st.task_id = task_id;
        st.eta_detail = {};
        st.phase = OpPhase::Running;
        st.percent = 0.0f;
        st.summary = Describe(req);
        st.last_error.clear();
        st.last_error_hr = S_OK;
        st.failures.clear();
        st.failed_items = 0;
        st.locked_path.clear();
        st.lock_owners.clear();
        st.source_label = SourceLabelFor(req.sources);
        st.destination_label.clear();
        st.current_item = req.type == OpType::EmptyRecycle ? OpVerb(OpType::EmptyRecycle)
            : req.sources.empty() ? std::wstring() : FileName(req.sources.front());
        st.total_bytes = st.transferred_bytes = 0;
        st.total_items = req.type == OpType::EmptyRecycle ? 0
            : (req.sources.empty() ? 1 : req.sources.size());
        st.completed_items = 0;
        st.bytes_per_second = st.peak_bytes_per_second = 0.0;
        st.items_per_second = st.peak_items_per_second = 0.0;
        st.speed_basis = SpeedBasisFor(req.type);
        st.eta_seconds = 0;
        if (req.type == OpType::EmptyRecycle) st.percent = -1.0f;
    });

    if (req.type == OpType::RemoveEmptyFolder) {
        // RemoveDirectoryW itself enforces emptiness, including hidden files
        // and children arriving after the original listing. Never recurse.
        DWORD error = ERROR_INVALID_PARAMETER;
        if (req.sources.size() == 1) {
            const auto api = LongPathForApi(req.sources.front());
            const DWORD attrs = GetFileAttributesW(api.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) error = GetLastError();
            else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
                error = ERROR_DIRECTORY;
            else if (stopping_.load() || shell_cancel_requested_.load()) error = ERROR_CANCELLED;
            else error = RemoveDirectoryW(api.c_str()) ? ERROR_SUCCESS : GetLastError();
        }
        if (error == ERROR_SUCCESS) PushUndo(req, task_id);
        SetStatus([&](OpStatus& st) {
            st.active = false;
            ++st.completed_ops;
            st.phase = error ? OpPhase::Failed : OpPhase::Completed;
            st.completed_items = error ? 0 : st.total_items;
            st.last_error_hr = HRESULT_FROM_WIN32(error);
            st.last_error = error ? Win32Message(error) : std::wstring{};
        });
        return;
    }

    DuplicateCleanupGuard duplicate_guard;
    std::optional<OpRequest> verified_cleanup;
    size_t unverified_sources = 0;
    const auto cleanup_verification_error = [] {
        std::wstring message = l10n::Get(l10n::StringId::DuplicateFilesChangedOrCouldNotBeVerifiedScanAgainBeforeClea);
        return message.empty() ? std::wstring(L"Some duplicate groups changed or could not be verified. Scan them again.") : message;
    };
    if (req.duplicate_cleanup) {
        SetStatus([](OpStatus& st) { st.phase = OpPhase::Verifying; st.percent = -1.0f; st.can_pause = false; });
        const auto cancelled = [&] { return stopping_.load() || shell_cancel_requested_.load(); };
        const auto start = GetTickCount64();
        auto verified = (req.type == OpType::RecycleDelete || (req.type == OpType::RealDelete && req.source_versions))
            ? duplicate_guard.ValidateSelection(req.duplicate_groups, req.sources, cancelled, req.source_versions)
            : DuplicateCleanupGuard::Selection{};
        unverified_sources = req.sources.size() - verified.accepted.size();
        if (req.delete_report) req.delete_report->rejected_groups = verified.rejected_groups;
        diagnostics::runtime::Event("duplicate_cleanup_verification", {
            {"task", task_id}, {"bytes_read", verified.bytes_read}, {"groups", req.duplicate_groups.size()},
            {"accepted", verified.accepted.size()}, {"rejected_groups", verified.rejected_groups},
            {"plan_valid", verified.plan_valid}, {"cancelled", verified.cancelled},
            {"elapsed_ms", GetTickCount64() - start}});
        if (!verified.plan_valid || verified.cancelled || cancelled() || verified.accepted.empty()) {
            SetStatus([&](OpStatus& st) {
                st.active = false;
                st.phase = OpPhase::Failed;
                ++st.completed_ops;
                st.last_error_hr = HRESULT_FROM_WIN32(cancelled() ? ERROR_CANCELLED : ERROR_FILE_INVALID);
                st.last_error = cancelled() ? l10n::Get(l10n::StringId::Canceled).c_str() : cleanup_verification_error();
            });
            return;
        }
#ifdef PULSE_ELEVATED_HOST
        if (unverified_sources) {
            // The app owns filtered guarded requests; never let the helper
            // fall back to using the original, unfiltered source list.
            SetStatus([&](OpStatus& st) {
                st.active = false;
                st.phase = OpPhase::Failed;
                ++st.completed_ops;
                st.last_error_hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
                st.last_error = cleanup_verification_error();
            });
            return;
        }
#endif
        verified_cleanup = req;
        verified_cleanup->sources = std::move(verified.accepted);
        verified_cleanup->source_versions = std::move(verified.versions);
        verified_cleanup->duplicate_groups.clear(); // keeper and candidate handles still live
        SetStatus([](OpStatus& st) { st.phase = OpPhase::Running; st.percent = 0.0f; });
    }

#ifndef PULSE_ELEVATED_HOST
    if (req.type == OpType::RecycleDelete || req.type == OpType::RealDelete) {
        RunAuthorizedDelete(verified_cleanup ? *verified_cleanup : req, task_id);
        return;
    }
#endif
    if (req.type == OpType::EmptyRecycle) {
        // Delete the enumerated payloads. Shell queries below are read-only.
        SetStatus([](OpStatus& st) {
            st.can_pause = false;
            st.current_item = OpVerb(OpType::EmptyRecycle);
            st.summary = st.current_item;
            st.percent = -1.0f;
        });
        TransferRateEstimator recycle_rate;
        recycle_rate.Reset(GetTickCount64(), 0);
        const ULONGLONG started = GetTickCount64();
        const auto cancelled = [this] { return stopping_.load() || shell_cancel_requested_.load(); };
        const auto progress = [&](const recycle_empty::Progress& p) {
            SetStatus([&](OpStatus& st) {
                if (!st.active || st.type != OpType::EmptyRecycle) return;
                st.total_items = p.total_items;
                st.completed_items = p.removed_items;
                st.total_bytes = (std::max)(p.total_bytes, p.deleted_bytes);
                st.transferred_bytes = p.deleted_bytes;
                st.percent = st.total_bytes ? 100.0f * static_cast<float>(st.transferred_bytes) / static_cast<float>(st.total_bytes)
                    : p.total_items ? 100.0f * static_cast<float>(p.removed_items) / static_cast<float>(p.total_items) : -1.0f;
                st.current_item = p.current.empty() ? OpVerb(OpType::EmptyRecycle) : p.current;
                recycle_rate.Observe(GetTickCount64(), st.transferred_bytes, st.total_bytes);
                st.bytes_per_second = recycle_rate.speed();
                st.peak_bytes_per_second = (std::max)(st.peak_bytes_per_second, st.bytes_per_second);
                st.eta_seconds = recycle_rate.eta_seconds();
            });
        };
        const auto bin_folders = recycle_empty::CurrentUserBinFolders();
        recycle_empty::Result result = recycle_empty::EmptyFolders(bin_folders, cancelled, progress);
        result.cancelled = result.cancelled || cancelled();
        HRESULT hr = S_OK;
        HRESULT initial_query = E_PENDING;
        uint64_t shell_items = 0;
        if (!result.cancelled) {
            SHQUERYRBINFO left{};
            left.cbSize = sizeof(left);
            initial_query = SHQueryRecycleBinW(nullptr, &left);
            hr = initial_query == S_OK && left.i64NumItems >= 0 ? S_OK :
                FAILED(initial_query) ? initial_query : E_UNEXPECTED;
            result.cancelled = result.cancelled || cancelled();
            if (!result.cancelled && initial_query == S_OK && left.i64NumItems > 0) {
                shell_items = static_cast<uint64_t>(left.i64NumItems);
                // A second all-drives purge could consume arrivals after our pass.
                // Recheck stale Shell counts below, without deleting anything else.
                hr = HRESULT_FROM_WIN32(ERROR_DIR_NOT_EMPTY);
            }
        }
        result.cancelled = result.cancelled || cancelled();
        // Tell the Shell to invalidate the view before a bounded read-only
        // verification, so stale counts after the direct pass can settle.
        recycle_empty::NotifyShell();
        recycle_empty::EmptyVerification verified;
        if (!result.cancelled && FAILED(hr) &&
            !recycle_empty::IsCancellation(hr) && !bin_folders.empty()) {
            verified = recycle_empty::VerifyAfterShellFailure(
                [](LONGLONG& items) {
                    SHQUERYRBINFO after{};
                    after.cbSize = sizeof(after);
                    const HRESULT status = SHQueryRecycleBinW(nullptr, &after);
                    if (status == S_OK) items = after.i64NumItems;
                    return status;
                },
                [&] { return recycle_empty::ConfirmEmptyFolders(bin_folders, cancelled); },
                cancelled, [](DWORD delay) { Sleep(delay); });
        }
        result.cancelled = result.cancelled || cancelled() || recycle_empty::IsCancellation(hr);
        const HRESULT completion = recycle_empty::FinalizeResult(result, hr, bin_folders,
            verified.query, verified.items, verified.physical, cancelled);
        diagnostics::runtime::Event("recycle_empty_result", {{"task", task_id},
            {"items", result.removed_items}, {"files", result.deleted_files},
            {"bytes", result.deleted_bytes}, {"failed", result.failed_entries},
            {"error", static_cast<uint32_t>(result.first_error)}, {"cancelled", result.cancelled},
            {"shell_items", shell_items}, {"shell_hresult", static_cast<uint32_t>(hr)},
            {"completion_hresult", static_cast<uint32_t>(completion)},
            {"verify_hresult", static_cast<uint32_t>(verified.query)},
            {"initial_query_hresult", static_cast<uint32_t>(initial_query)},
            {"attempted_shell_empty", false}, {"verify_attempts", verified.attempts},
            {"verify_items_known", verified.items >= 0},
            {"verify_items", static_cast<uint64_t>(verified.items < 0 ? 0 : verified.items)},
            {"verify_physical_error", verified.physical},
            {"elapsed_ms", GetTickCount64() - started}});

        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.current_item.clear();
            st.enumeration_complete = true;
            st.percent = -1.0f;
            st.completed_ops++;
            st.bytes_per_second = 0;
            st.eta_seconds = 0;
            if (result.cancelled) {
                st.phase = OpPhase::Failed;
                st.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
                st.summary = st.last_error;
            } else if (FAILED(completion)) {
                st.last_error_hr = completion;
                st.phase = OpPhase::Failed;
                st.last_error = l10n::Get(l10n::StringId::CouldNotEmptyTheRecycleBin).c_str();
                st.summary = st.last_error;
            } else {
                st.phase = OpPhase::Completed;
                st.completed_items = st.total_items;
                st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
            }
        });
        return;
    }

    auto& client = ipc::ShellClient::Instance();

    // A drive takes a label, not a file name: "Label (C:)" is not one.
    std::wstring drive_root;
    if (req.type == OpType::Rename && req.sources.size() == 1 && DriveRootOf(req.sources.front(), drive_root)) {
        std::wstring error;
        HRESULT drive_hr = S_OK;
        const bool renamed = !shell_cancel_requested_.load() && !stopping_.load() &&
            RenameDriveLabel(drive_root, req.new_name, ui_hwnd_.load(), &error, &drive_hr);
        if (!renamed && FAILED(drive_hr) && drive_hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
            LogRenameFailure(L"drive_label", drive_hr, drive_root);
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.percent = -1.0f;
            ++st.completed_ops;
            if (renamed) {
                OpRequest shown = req;  // the label set, not the typed " (Z:)"
                shown.new_name = DriveLabelFromRename(req.new_name, drive_root.front());
                st.completed_items = st.total_items;
                st.phase = OpPhase::Completed;
                st.last_error_hr = S_OK;
                st.summary = Describe(shown) + l10n::Get(l10n::StringId::Completed).c_str();
            } else {
                st.phase = OpPhase::Failed;
                st.last_error_hr = drive_hr;
                st.last_error = error.empty() ? l10n::Get(l10n::StringId::Canceled).c_str() : error;
            }
        });
        return;
    }

    if (req.type == OpType::Rename || req.type == OpType::BatchRename) {
        bool valid = !req.sources.empty() && (req.type != OpType::Rename || req.sources.size() == 1);
        if (req.rename_authorized || !req.authorized_rename_identities.empty()) {
            valid = valid && req.type == OpType::BatchRename && req.rename_authorized &&
                req.authorized_rename_identities.size() == req.sources.size() &&
                req.new_names.size() == req.sources.size();
        }
        const bool authority_valid = !req.rename_authorized || req.rename_authorized();
        std::wstring invalid_reason;
        for (size_t i = 0; i < req.sources.size(); ++i) {
            const auto& name = req.type == OpType::BatchRename && i < req.new_names.size() ? req.new_names[i] : req.new_name;
            if (valid && !req.sources[i].empty() && !IsRenameComponent(name)) invalid_reason = RenameNameText(name);
            valid = valid && !req.sources[i].empty() && IsRenameComponent(name);
        }
        if (!valid || !authority_valid || shell_cancel_requested_.load() || stopping_.load()) {
            const bool cancelled = !authority_valid || shell_cancel_requested_.load() || stopping_.load();
            rename_result.error = cancelled ? ERROR_CANCELLED : ERROR_INVALID_PARAMETER;
            for (auto& item : rename_result.items) {
                item.state = cancelled ? ControlledTransferState::Cancelled : ControlledTransferState::Failed;
                item.error = rename_result.error;
            }
            const HRESULT reject_hr = HRESULT_FROM_WIN32(rename_result.error);
            if (!cancelled)
                LogRenameFailure(L"validation", reject_hr, req.sources.empty() ? std::wstring{} : req.sources.front());
            SetStatus([&](OpStatus& st) {
                st.active = false; st.phase = OpPhase::Failed; st.percent = -1.0f;
                ++st.completed_ops;
                st.last_error_hr = reject_hr;
                st.last_error = cancelled ? l10n::Get(l10n::StringId::Canceled).c_str()
                    : !invalid_reason.empty() ? invalid_reason : l10n::Get(l10n::StringId::InvalidName_2).c_str();
            });
            return;
        }
    }

    std::wstring rename_handoff;
    const auto rename_item = [&](const std::wstring& source, const std::wstring& name,
                                 std::wstring* error, DWORD* code, HRESULT* out_hr = nullptr, size_t index = 0) {
        if (shell_cancel_requested_.load() || stopping_.load() ||
            (req.rename_authorized && !req.rename_authorized())) {
            *error = l10n::Get(l10n::StringId::Canceled);
            *code = ERROR_CANCELLED;
            if (out_hr) *out_hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
            return RenameResult::Rejected;
        }
        auto result = RenameInProcess(source, name, error, code,
            !req.authorized_rename_identities.empty() ? &req.authorized_rename_identities[index] :
            req.authorized_rename_identity ? &*req.authorized_rename_identity : nullptr,
            [&] { return shell_cancel_requested_.load() || stopping_.load() ||
                          (req.rename_authorized && !req.rename_authorized()); });
        HRESULT item_hr = result == RenameResult::Completed ? S_OK
            : HRESULT_FROM_WIN32(*code ? *code : ERROR_INVALID_NAME);
#ifndef PULSE_ELEVATED_HOST
        // The legacy elevation helper captures fresh path identities. A caller-bound
        // reviewed batch must not replace its confirmed identities with those objects.
        if (!req.rename_authorized && result == RenameResult::Rejected &&
            (*code == ERROR_ACCESS_DENIED || *code == ERROR_PRIVILEGE_NOT_HELD ||
             *code == ERROR_ELEVATION_REQUIRED)) {
            ElevatedTransferCallbacks callbacks;
            callbacks.authorization = [this](bool awaiting) {
                SetStatus([&](OpStatus& status) {
                    status.can_pause = false;
                    status.authorization = awaiting ? AuthorizationState::Requesting : AuthorizationState::None;
                });
            };
            const auto elevated = TransferWithElevatedHelper({source}, ParentOf(source), true,
                UiWindow(), shell_cancel_requested_, ShellCollisionPolicy::System,
                std::move(callbacks), name, true);
            if (elevated.mutated && elevated.sources.size() == 1 && elevated.destinations.size() == 1) {
                *code = ERROR_SUCCESS;
                if (out_hr) *out_hr = S_OK;
                return RenameResult::Completed;
            }
            if (!elevated.cancelled && rename_handoff.empty()) rename_handoff = ParentOf(source);
            const NormalizedError norm = NormalizeHResult(elevated.hr);
            item_hr = elevated.cancelled ? HRESULT_FROM_WIN32(ERROR_CANCELLED)
                : (FAILED(elevated.hr) ? elevated.hr : E_FAIL);
            *code = elevated.cancelled ? ERROR_CANCELLED : norm.win32;
            if (elevated.cancelled) shell_cancel_requested_.store(true);
            *error = elevated.cancelled ? l10n::Get(l10n::StringId::Canceled)
                : elevated.error.empty() ? FormatOpFailureText(OpFailureContext::Rename, norm) : elevated.error;
            if (!elevated.cancelled) LogRenameFailure(L"elevated_rename", item_hr, source);
        } else if (result == RenameResult::Rejected && *code != ERROR_CANCELLED) {
            LogRenameFailure(L"in_process_rename", item_hr, source);
        }
#else
        if (result == RenameResult::Rejected && *code != ERROR_CANCELLED) {
            LogRenameFailure(L"elevated_host_rename", item_hr, source);
        }
#endif
        if (out_hr) *out_hr = item_hr;
        return result;
    };

    if (req.type == OpType::BatchRename) {
        rename_result.error = ERROR_SUCCESS;
        std::vector<std::wstring> ok_sources;
        std::vector<std::wstring> ok_names;
        std::vector<std::wstring> ok_destinations;
        std::wstring last_error;
        HRESULT last_hr = S_OK;
        bool cancelled = false;
        for (size_t i = 0; i < req.sources.size(); ++i) {
            if (stopping_.load() || shell_cancel_requested_.load()) { cancelled = true; break; }
            const std::wstring& name = i < req.new_names.size() ? req.new_names[i] : req.new_name;
            SetStatus([&](OpStatus& st) {
                st.current_item = FileName(req.sources[i]);
                st.completed_items = i;
                if (!req.sources.empty())
                    st.percent = 100.0f * static_cast<float>(i) / static_cast<float>(req.sources.size());
            });
            if (stopping_.load() || shell_cancel_requested_.load()) { cancelled = true; break; }
            // Each item uses the same no-overwrite filesystem rename.
            std::wstring local_error;
            DWORD local_code = ERROR_SUCCESS;
            HRESULT local_hr = S_OK;
            const auto local = rename_item(req.sources[i], name, &local_error, &local_code, &local_hr, i);
            if (i < rename_result.items.size()) {
                auto& outcome = rename_result.items[i];
                outcome.state = local == RenameResult::Completed ? ControlledTransferState::Moved :
                    local_code == ERROR_CANCELLED ? ControlledTransferState::Cancelled : ControlledTransferState::Failed;
                outcome.error = local_code ? local_code : (FAILED(local_hr) ? static_cast<DWORD>(local_hr) : ERROR_SUCCESS);
                if (local != RenameResult::Completed) rename_result.error = outcome.error;
            }
            if (local_code == ERROR_CANCELLED) { cancelled = true; break; }
            if (local == RenameResult::Rejected) {
                last_error = local_error;
                last_hr = local_hr;
                if (req.rename_authorized) break;
                continue;
            }
            if (local == RenameResult::Completed) {
                ok_sources.push_back(req.sources[i]);
                ok_names.push_back(name);
                ok_destinations.push_back(JoinPath(ParentOf(req.sources[i]), name));
                continue;
            }

        }
        current_req_id_.store(0);
        shell_cancel_requested_ = false;
        if (!ok_sources.empty()) {
            OpRequest recorded = req;
            recorded.sources = ok_sources;
            recorded.new_names = ok_names;
            recorded.authorized_rename_identities.clear();
            recorded.rename_authorized = {};
            recorded.rename_completed = {};
            PushUndo(recorded, task_id, &ok_destinations);
        }
        rename_result.complete = !cancelled && ok_sources.size() == req.sources.size();
        if (cancelled) {
            rename_result.error = ERROR_CANCELLED;
            for (auto& outcome : rename_result.items) if (outcome.state == ControlledTransferState::NotStarted) {
                outcome.state = ControlledTransferState::Cancelled;
                outcome.error = ERROR_CANCELLED;
            }
        }
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.percent = -1.0f;
            st.completed_ops++;
            st.completed_items = ok_sources.size();
            if (!cancelled) st.native_handoff_directory = rename_handoff;
            if (cancelled) {
                st.phase = OpPhase::Failed;
                st.last_error_hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                st.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
            } else if (ok_sources.empty() || (req.rename_authorized && !last_error.empty())) {
                st.phase = OpPhase::Failed;
                st.last_error_hr = last_hr;
                st.last_error = last_error.empty() ? FormatOpFailureText(OpFailureContext::Rename, last_hr) : last_error;
            } else {
                st.phase = OpPhase::Completed;
                st.last_error_hr = S_OK;
                st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
                if (ok_sources.size() != req.sources.size()) {
                    st.last_error = last_error;
                    st.last_error_hr = last_hr;
                }
            }
        });
        return;
    }

    // A single rename shares the batch path's validation and no-overwrite rules.
    if (req.type == OpType::Rename && req.sources.size() == 1) {
        std::wstring local_error;
        DWORD local_code = ERROR_SUCCESS;
        HRESULT local_hr = S_OK;
        OpRequest completed = req;
        auto local = rename_item(completed.sources.front(), completed.new_name, &local_error, &local_code, &local_hr);
        if (local == RenameResult::Rejected && req.collision_policy == CollisionPolicy::KeepBoth &&
            (local_code == ERROR_ALREADY_EXISTS || local_code == ERROR_FILE_EXISTS)) {
            const DWORD src_attrs = GetFileAttributesW(LongPathForApi(completed.sources.front()).c_str());
            const bool is_dir = src_attrs != INVALID_FILE_ATTRIBUTES && (src_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const size_t dot = is_dir ? std::wstring::npos : req.new_name.find_last_of(L'.');
            const bool has_ext = dot != std::wstring::npos && dot > 0;
            const std::wstring stem = has_ext ? req.new_name.substr(0, dot) : req.new_name;
            const std::wstring ext = has_ext ? req.new_name.substr(dot) : std::wstring();
            for (int n = 2; n < 1000 && local == RenameResult::Rejected &&
                 (local_code == ERROR_ALREADY_EXISTS || local_code == ERROR_FILE_EXISTS); ++n) {
                if (shell_cancel_requested_.load() || stopping_.load()) {
                    local_code = ERROR_CANCELLED;
                    local_hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
                    local_error = l10n::Get(l10n::StringId::Canceled);
                    break;
                }
                completed.new_name = stem + L" (" + std::to_wstring(n) + L")" + ext;
                local_error.clear();
                local_code = ERROR_SUCCESS;
                local_hr = S_OK;
                local = rename_item(completed.sources.front(), completed.new_name, &local_error, &local_code, &local_hr);
            }
        }
        if (local == RenameResult::Rejected) {
            // A handle held elsewhere: name the program and offer the retry,
            // like delete and move (the folder case probes files inside it).
            const LockReport lock_report = FAILED(local_hr)
                ? ProbeLock(req, task_id, local_hr, local_error) : LockReport{};
            SetStatus([&](OpStatus& st) {
                st.active = false; st.phase = OpPhase::Failed; st.percent = -1.0f;
                ++st.completed_ops; st.last_error = local_error;
                st.last_error_hr = local_hr;
                st.native_handoff_directory = rename_handoff;
                st.locked_path = lock_report.path;
                st.lock_owners = lock_report.owners;
            });
            return;
        }
        if (local == RenameResult::Completed) {
            PushUndo(completed, task_id);
            SetStatus([&](OpStatus& st) {
                st.active = false;
                st.percent = -1.0f;
                st.completed_ops++;
                st.completed_items = st.total_items;
                st.phase = OpPhase::Completed;
                st.last_error_hr = S_OK;
                st.summary = Describe(completed) + l10n::Get(l10n::StringId::Completed).c_str();
            });
            return;
        }
    }

    if (req.type == OpType::CreateFolder || req.type == OpType::CreateTextFile) {
        std::wstring local_error;
        DWORD create_error = ERROR_SUCCESS;
        HRESULT create_hr = S_OK;
        bool cancelled = shell_cancel_requested_.load() || stopping_.load();
        OpRequest completed = req;
        bool created = !cancelled && CreateInProcess(completed, &local_error, &create_error);
        if (!created && !cancelled) create_hr = HRESULT_FROM_WIN32(create_error);
        if (!created && !req.sources.empty() && req.collision_policy == CollisionPolicy::KeepBoth) {
            const auto& original = req.sources.front();
            const auto leaf = FileName(original);
            const auto dot = leaf.find_last_of(L'.');
            const size_t split = req.type == OpType::CreateTextFile && dot != std::wstring::npos && dot > 0
                ? original.size() - leaf.size() + dot : original.size();
            for (uint64_t suffix = 2; !created && !cancelled &&
                 (create_error == ERROR_FILE_EXISTS || create_error == ERROR_ALREADY_EXISTS); ++suffix) {
                cancelled = shell_cancel_requested_.load() || stopping_.load();
                if (cancelled) break;
                completed.sources.front() = original.substr(0, split) + L" (" +
                    std::to_wstring(suffix) + L")" + original.substr(split);
                created = CreateInProcess(completed, &local_error, &create_error);
                create_hr = created ? S_OK : HRESULT_FROM_WIN32(create_error);
            }
        }
#ifndef PULSE_ELEVATED_HOST
        if (!created && !cancelled && (req.type == OpType::CreateFolder ||
            (req.template_file.empty() && req.template_data.empty())) &&
            (create_error == ERROR_ACCESS_DENIED || create_error == ERROR_PRIVILEGE_NOT_HELD ||
             create_error == ERROR_ELEVATION_REQUIRED)) {
            SetStatus([](OpStatus& st) {
                st.can_pause = false;
            });
            ElevatedTransferCallbacks callbacks;
            callbacks.authorization = [this](bool awaiting) {
                SetStatus([&](OpStatus& st) {
                    st.authorization = awaiting ? AuthorizationState::Requesting : AuthorizationState::None;
                });
            };
            const auto create = req.type == OpType::CreateFolder ? CreateFolderWithElevatedHelper : CreateEmptyFileWithElevatedHelper;
            const auto result = create(completed.sources.front(), UiWindow(), shell_cancel_requested_, std::move(callbacks));
            created = result.mutated && result.destinations.size() == 1;
            cancelled = result.cancelled;
            if (created) {
                completed.sources = result.destinations;
                create_hr = S_OK;
            } else if (!cancelled && FAILED(result.hr)) {
                create_hr = result.hr;
                local_error = result.error.empty() ? FormatOpFailureText(OpFailureContext::Create, result.hr) : result.error;
            }
        }
#endif
        if (created) PushUndo(completed, task_id);
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.authorization = AuthorizationState::None;
            st.percent = -1.0f;
            st.completed_ops++;
            if (created) {
                st.completed_items = st.total_items;
                st.phase = OpPhase::Completed;
                st.last_error_hr = S_OK;
                st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
            } else {
                st.phase = OpPhase::Failed;
                st.last_error_hr = cancelled ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : create_hr;
                st.last_error = cancelled ? l10n::Get(l10n::StringId::Canceled) : local_error;
                if (!cancelled && !req.sources.empty() && (create_error == ERROR_ACCESS_DENIED ||
                    create_error == ERROR_PRIVILEGE_NOT_HELD || create_error == ERROR_ELEVATION_REQUIRED))
                    st.native_handoff_directory = ParentOf(req.sources.front());
            }
        });
        shell_cancel_requested_ = false;
        return;
    }

    // A recycle undo batch runs here too: the history replay needs to know
    // exactly which originals came back (the Shell host reports one HRESULT).
    const bool recycle_undo_batch = req.is_undo && req.undo_of == OpType::RecycleDelete && !req.generated_output;
    if ((!own_shell_client_ || req.generated_output || recycle_undo_batch) && req.type == OpType::RestoreRecycle) {
        shell::RecycleRestoreIndex lookup;
        std::wstring error;
        // Preserve original paths as partial-retry keys. Copy only this batch's
        // exact receipts; never touch the filesystem while holding the history lock.
        std::map<std::wstring, std::wstring> receipts, renamed;
        uint64_t step = 0;
        if (recycle_undo_batch) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (history_replay_ && history_replay_->active_task == task_id && !history_replay_->redo) {
                step = history_replay_->steps[history_replay_->step];
                for (const auto& entry : undo_) if (entry.task_id == step) {
                    for (const auto& path : req.sources)
                        if (const auto it = entry.recycle_payloads.find(path); it != entry.recycle_payloads.end())
                            receipts.emplace(*it);
                    break;
                }
            }
        }
        OpRequest restored = req;
        restored.sources.clear();
        for (size_t i = 0; i < req.sources.size(); ++i) {
            if (shell_cancel_requested_.load() || stopping_.load()) break;
            const auto& source = req.sources[i];
            if (req.sources.size() > 1) SetStatus([&](OpStatus& st) {
                st.current_item = FileName(source);
                st.completed_items = i;
                st.percent = 100.0f * static_cast<float>(i) / static_cast<float>(req.sources.size());
            });
            std::wstring one_error;
            const auto it = receipts.find(source);
            const bool exact_payload = it != receipts.end();
            std::wstring actual;
            if (recycle::RestoreOneFromRecycle(exact_payload ? it->second : source, one_error, lookup,
                    req.generated_output, &actual, exact_payload ? &source : nullptr)) {
                restored.sources.push_back(source);
                if (step && recycle::CanonPath(actual) != recycle::CanonPath(source))
                    renamed.emplace(source, std::move(actual));
            } else if (error.empty()) error = l10n::ServiceErrorText(one_error);
        }
        const bool cancelled = shell_cancel_requested_.load() || stopping_.load();
        if (!renamed.empty()) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& entry : undo_) if (entry.task_id == step) {
                if (entry.destinations.empty()) entry.destinations = entry.sources;
                for (size_t j = 0; j < entry.sources.size(); ++j)
                    if (const auto it = renamed.find(entry.sources[j]); it != renamed.end()) entry.destinations[j] = it->second;
                break;
            }
        }
        if (recycle_undo_batch) restored_by_last_request_ = restored.sources;
        if (!restored.sources.empty()) PushUndo(restored, task_id);
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.can_pause = false;
            ++st.completed_ops;
            st.completed_items = restored.sources.size();
            st.phase = !cancelled && restored.sources.size() == req.sources.size()
                ? OpPhase::Completed : OpPhase::Failed;
            st.last_error = cancelled ? std::wstring(l10n::Get(l10n::StringId::Canceled)) : error;
            if (st.phase == OpPhase::Completed) st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
        });
        return;
    }

    const auto accepted = [this](uint32_t request) { RegisterShellRequest(request); };
    uint32_t id = 0;
    switch (req.type) {
    case OpType::Copy:
    case OpType::Move:
    case OpType::EmptyRecycle:
    case OpType::BatchRename:
        break;
    case OpType::RecycleDelete: id = client.DeleteRecycle(req.sources, accepted); break;
    case OpType::RealDelete: id = client.RealDelete(req.sources, accepted); break;
    case OpType::Rename: // Handled above; never send rename to the Shell host.
        break;
    case OpType::CreateFolder:   // Handled above, in process.
    case OpType::CreateTextFile:
        break;
    case OpType::RestoreRecycle:
        id = client.RestoreRecycle(req.sources, accepted);
        break;
    }
    if (shell_cancel_requested_.load() && id != 0) client.Cancel(id);

    if (id == 0) {
        SetStatus([&](OpStatus& st) {
            st.active = false;
            st.phase = OpPhase::Failed;
            st.percent = -1.0f;
            st.last_error = l10n::Get(l10n::StringId::TheFileOperationServiceIsNotRunning).c_str();
            st.completed_ops++;
        });
        return;
    }

    uint32_t hr = 0;
    bool cancelled = false;
    std::wstring error;
    if (!WaitShellDone(id, hr, cancelled, error)) return;
    diagnostics::runtime::Event("file_operation_shell_result", {{"task", task_id},
        {"request", id}, {"hresult", hr}, {"cancelled", cancelled}});

    const bool ok = SUCCEEDED((HRESULT)hr) && !cancelled;
    if (ok) PushUndo(req, task_id);
    const LockReport lock_report = !cancelled && FAILED((HRESULT)hr)
        ? ProbeLock(req, task_id, static_cast<HRESULT>(hr), error) : LockReport{};

    SetStatus([&](OpStatus& st) {
        st.active = false;
        st.percent = -1.0f;
        st.completed_ops++;
        st.locked_path = lock_report.path;
        st.lock_owners = lock_report.owners;
        if (cancelled) {
            st.phase = OpPhase::Failed;
            st.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
        } else if (FAILED((HRESULT)hr)) {
            st.phase = OpPhase::Failed;
            st.last_error = error.empty() ? l10n::Get(l10n::StringId::OpFailed).c_str() : error;
        } else {
            st.phase = OpPhase::Completed;
            st.completed_items = st.total_items;
            st.summary = Describe(req) + l10n::Get(l10n::StringId::Completed).c_str();
        }
    });
}

void OpsManager::RegisterShellRequest(uint32_t id) {
    if (!id) return;
    std::lock_guard<std::mutex> lock(done_mutex_);
    shell_request_ids_.insert(id);
    current_req_id_.store(id);
}

bool OpsManager::WaitShellDone(uint32_t id, uint32_t& hr, bool& cancelled, std::wstring& error) {
    auto& client = ipc::ShellClient::Instance();
    constexpr ULONGLONG kShellInactivityTimeoutMs = 10ull * 60ull * 1000ull;
    bool interrupted = false;
    {
        std::unique_lock<std::mutex> lock(done_mutex_);
        while (!done_results_.contains(id) && !stopping_.load()) {
            done_cv_.wait_for(lock, std::chrono::seconds(5));
            if (done_results_.contains(id)) break;
            const ULONGLONG activity = shell_activity_tick_.load();
            if (GetTickCount64() - activity < kShellInactivityTimeoutMs) continue;
            lock.unlock();
            client.Abort(id);
            lock.lock();
        }
        const auto result = done_results_.find(id);
        interrupted = result == done_results_.end();
        if (!interrupted) {
            hr = result->second.hr;
            cancelled = result->second.cancelled;
            // Preserve raw host error text; the UI localizes known messages.
            error = std::move(result->second.error);
            done_results_.erase(result);
        }
        shell_request_ids_.erase(id);
    }
    uint32_t expected = id;
    current_req_id_.compare_exchange_strong(expected, 0);
    shell_cancel_requested_ = false;
    if (interrupted) {
        SetStatus([](OpStatus& st) {
            st.active = false;
            st.phase = OpPhase::Failed;
            st.last_error = l10n::Get(l10n::StringId::OperationStopped).c_str();
            st.summary = l10n::Get(l10n::StringId::OperationStopped).c_str();
            st.completed_ops++;
        });
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Undo stack JSON persistence (minimal parser, same style as StagingTray).
// ---------------------------------------------------------------------------
std::wstring OpsManager::UndoToJson() const {
    return *UndoJsonSnapshot();
}

namespace {
// The persisted fields of one undo entry, copied out of the lock to serialize.
struct UndoJsonFields {
    size_t index = 0;  // position in undo_
    OpType type = OpType::Copy;
    bool supported = true;
    std::vector<std::wstring> sources;
    std::vector<std::wstring> destinations;
    std::wstring dest_dir;
    std::wstring new_name;
};
bool UndoFragmentFits(const UndoJsonFragment& json, const UndoEntry& e) {
    return json.text && json.type == static_cast<int>(e.type) && json.supported == e.supported &&
        json.sources == e.sources.size() && json.destinations == e.destinations.size() &&
        json.dest_dir == e.dest_dir && json.new_name == e.new_name;
}
std::wstring UndoEntryJson(const UndoJsonFields& e) {
    std::wstring out;
    wchar_t head[64];
    swprintf_s(head, L"  {\"type\":%d,\"sup\":%s,", (int)e.type, e.supported ? L"true" : L"false");
    out += head;
    out += L"\"dest\":\"";
    pulse::json::Escape(e.dest_dir, out);
    out += L"\",\"name\":\"";
    pulse::json::Escape(e.new_name, out);
    out += L"\",\"src\":[";
    for (size_t j = 0; j < e.sources.size(); ++j) {
        out += L"\"";
        pulse::json::Escape(e.sources[j], out);
        out += L"\"";
        if (j + 1 < e.sources.size()) out += L",";
    }
    out += L"],\"dst\":[";
    for (size_t j = 0; j < e.destinations.size(); ++j) {
        out += L"\"";
        pulse::json::Escape(e.destinations[j], out);
        out += L"\"";
        if (j + 1 < e.destinations.size()) out += L",";
    }
    out += L"]}";
    return out;
}
}  // namespace

// Each entry's JSON text is cached on the entry, so the lock is held only to
// collect cached texts and copy the entries that changed (usually the one just
// recorded), instead of a deep copy of the whole history (27 ms for 100 steps
// of 1000 paths). The output is byte-for-byte what the full rebuild produced.
std::shared_ptr<const std::wstring> OpsManager::UndoJsonSnapshot() const {
    std::vector<std::shared_ptr<const std::wstring>> parts;
    std::vector<UndoJsonFields> stale;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (undo_json_cache_ && undo_json_cached_revision_ == undo_json_revision_)
            return undo_json_cache_;
        revision = undo_json_revision_;
        parts.reserve(undo_.size());
        for (size_t i = 0; i < undo_.size(); ++i) {
            const auto& e = undo_[i];
            if (e.generated_output) continue;
            if (UndoFragmentFits(e.json, e)) {
                parts.push_back(e.json.text);
            } else {
                parts.emplace_back();
                stale.push_back({i, e.type, e.supported, e.sources, e.destinations, e.dest_dir, e.new_name});
                if (e.type == OpType::RecycleDelete) {
                    // In a persisted delete record, dst is the actual Recycle Bin destination.
                    auto& payloads = stale.back().destinations;
                    payloads.clear();
                    if (!e.recycle_payloads.empty()) for (const auto& source : e.sources) {
                        const auto it = e.recycle_payloads.find(source);
                        payloads.push_back(it == e.recycle_payloads.end() ? std::wstring{} : it->second);
                    }
                }
            }
        }
    }
    std::vector<std::shared_ptr<const std::wstring>> built;
    built.reserve(stale.size());
    for (const auto& fields : stale) built.push_back(std::make_shared<const std::wstring>(UndoEntryJson(fields)));
    size_t length = 2;
    for (size_t i = 0, next = 0; i < parts.size(); ++i) {
        if (!parts[i]) parts[i] = built[next++];
        length += parts[i]->size() + 2;
    }
    std::wstring out;
    out.reserve(length + 1);
    out += L"[\n";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += L",\n";
        out += *parts[i];
        out += L"\n";
    }
    out += L"]";
    auto snapshot = std::make_shared<const std::wstring>(std::move(out));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (revision == undo_json_revision_) {
            // Same revision: undo_ holds the same entries at the same places.
            for (size_t k = 0; k < stale.size(); ++k) {
                const auto& fields = stale[k];
                if (fields.index >= undo_.size()) continue;
                const auto& e = undo_[fields.index];
                if (e.generated_output || e.type != fields.type || e.supported != fields.supported ||
                    e.dest_dir != fields.dest_dir || e.new_name != fields.new_name ||
                    e.sources.size() != fields.sources.size() ||
                    (e.type != OpType::RecycleDelete && e.destinations.size() != fields.destinations.size())) continue;
                e.json.text = built[k];
                e.json.type = static_cast<int>(fields.type);
                e.json.supported = fields.supported;
                e.json.sources = fields.sources.size();
                e.json.destinations = e.destinations.size();
                e.json.dest_dir = fields.dest_dir;
                e.json.new_name = fields.new_name;
            }
            if (undo_json_cache_ && undo_json_cached_revision_ == revision)
                return undo_json_cache_;
            undo_json_cache_ = snapshot;
            undo_json_cached_revision_ = revision;
        }
    }
    return snapshot;
}

bool OpsManager::UndoFromJson(const std::wstring& in) {
    std::deque<UndoEntry> parsed;
    size_t i = in.find(L'[');
    if (i == std::wstring::npos) return false;
    ++i;
    auto skipWs = [&] {
        while (i < in.size() && (in[i] == L' ' || in[i] == L'\n' || in[i] == L'\r' || in[i] == L'\t' || in[i] == L',')) ++i;
    };
    auto skipSpace = [&] {
        while (i < in.size() && (in[i] == L' ' || in[i] == L'\n' ||
               in[i] == L'\r' || in[i] == L'\t')) ++i;
    };
    auto readString = [&](std::wstring& out) -> bool {
        skipWs();
        if (i >= in.size() || in[i] != L'"') return false;
        ++i;
        out.clear();
        while (i < in.size() && in[i] != L'"') {
            // Plain runs in one append: the history holds thousands of paths.
            size_t run = i;
            while (run < in.size() && in[run] != L'"' && in[run] != L'\\') ++run;
            if (run > i) {
                out.append(in, i, run - i);
                i = run;
                continue;
            }
            if (in[i] == L'\\' && i + 1 < in.size()) {
                ++i;
                if (in[i] == L'n') out += L'\n';
                else if (in[i] == L'r') out += L'\r';
                else if (in[i] == L't') out += L'\t';
                else out += in[i];
            } else {
                out += in[i];
            }
            ++i;
        }
        if (i < in.size()) ++i;
        return true;
    };
    auto readValue = [&](const std::wstring& key, std::wstring& val) -> bool {
        skipWs();
        if (i >= in.size() || in[i] != L'"') return false;
        std::wstring k;
        if (!readString(k)) return false;
        skipWs();
        if (i >= in.size() || in[i] != L':') return false;
        ++i;
        skipWs();
        if (k != key) return false;
        if (i < in.size() && in[i] == L'"') return readString(val);
        size_t start = i;
        while (i < in.size() && in[i] != L',' && in[i] != L'}' && in[i] != L']') ++i;
        val = in.substr(start, i - start);
        while (!val.empty() && (val.back() == L' ')) val.pop_back();
        return true;
    };

    while (true) {
        skipWs();
        if (i >= in.size() || in[i] == L']') break;
        if (in[i] != L'{') return false;
        ++i;
        UndoEntry e;
        std::wstring v;
        if (!readValue(L"type", v)) return false;
        e.type = (OpType)_wtoi(v.c_str());
        skipWs();
        if (i < in.size() && in[i] == L',') ++i;
        if (!readValue(L"sup", v)) return false;
        e.supported = (v == L"true");
        skipWs();
        if (i < in.size() && in[i] == L',') ++i;
        if (!readValue(L"dest", e.dest_dir)) return false;
        skipWs();
        if (i < in.size() && in[i] == L',') ++i;
        if (!readValue(L"name", e.new_name)) return false;
        skipWs();
        if (i < in.size() && in[i] == L',') ++i;
        // src array
        skipWs();
        if (i >= in.size() || in[i] != L'"') return false;
        std::wstring k;
        if (!readString(k) || k != L"src") return false;
        skipWs();
        if (i >= in.size() || in[i] != L':') return false;
        ++i;
        skipWs();
        if (i >= in.size() || in[i] != L'[') return false;
        ++i;
        while (true) {
            skipWs();
            if (i >= in.size()) return false;
            if (in[i] == L']') { ++i; break; }
            std::wstring s;
            if (!readString(s)) return false;
            e.sources.push_back(std::move(s));
        }
        skipSpace();
        // Version 2 adds actual committed destination paths. Version 1 ended
        // the object after src, so this field must remain optional.
        if (i < in.size() && in[i] == L',') {
            ++i;
            skipSpace();
            std::wstring destination_key;
            if (!readString(destination_key) || destination_key != L"dst") return false;
            skipSpace();
            if (i >= in.size() || in[i] != L':') return false;
            ++i;
            skipSpace();
            if (i >= in.size() || in[i] != L'[') return false;
            ++i;
            while (true) {
                skipWs();
                if (i >= in.size()) return false;
                if (in[i] == L']') { ++i; break; }
                std::wstring destination;
                if (!readString(destination)) return false;
                e.destinations.push_back(std::move(destination));
            }
            skipSpace();
        }
        if (i < in.size() && in[i] == L'}') ++i;
        if (e.type == OpType::RecycleDelete && !e.destinations.empty()) {
            if (e.destinations.size() != e.sources.size()) return false;
            for (size_t j = 0; j < e.sources.size(); ++j)
                if (!e.destinations[j].empty()) e.recycle_payloads.emplace(e.sources[j], std::move(e.destinations[j]));
            e.destinations.clear();
        }
        parsed.push_back(std::move(e));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (history_replay_ || active_item_ || AnyLaneBusyLocked() || !queue_.empty()) return false;
    for (auto& entry : parsed) entry.task_id = next_seq_++;
    undo_ = std::move(parsed);
    redo_.clear();
    history_progress_.clear();
    history_restored_.clear();
    TrimUndoHistory(undo_);
    ++undo_json_revision_;
    BumpUiRevision();
    return true;
}

#include "ops_manager_interactive.inl"

} // namespace pulse::ops
