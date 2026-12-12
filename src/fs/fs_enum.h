// fs_enum.h — Directory enumeration: NtQueryDirectoryFile primary,
// FindFirstFileExW+LARGE_FETCH fallback. No Shell COM, no reparse following.
#pragma once
#include <atomic>
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <memory>

namespace pulse::fs {

enum class LinkKind { None, SymbolicLink, Junction };

inline LinkKind ClassifyLink(DWORD attrs, DWORD reparse_tag) {
    if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return LinkKind::None;
    if (reparse_tag == IO_REPARSE_TAG_SYMLINK) return LinkKind::SymbolicLink;
    if (reparse_tag == IO_REPARSE_TAG_MOUNT_POINT) return LinkKind::Junction;
    return LinkKind::None;
}

struct DirEntryHistory {
    std::wstring recycle_path;
    std::wstring change_type_text;
    std::wstring change_old_path;
};

struct DirEntryShell {
    std::wstring link_target;
    std::wstring link_destination;
    uint64_t link_target_size = 0;
    FILETIME link_target_mtime{};
    uint64_t drive_total = 0;
    uint64_t drive_free = 0;
    std::wstring drive_fs;
    std::wstring shell_id;
};

// Allocate only populated field groups. A copied row owns its own values.
template<class T>
class EntryFields {
public:
    EntryFields() = default;
    EntryFields(const EntryFields& other) : p_(other.p_ ? std::make_unique<T>(*other.p_) : nullptr) {}
    EntryFields(EntryFields&&) noexcept = default;
    EntryFields& operator=(EntryFields other) noexcept {
        p_.swap(other.p_);
        return *this;
    }
    const T& Get() const { return p_ ? *p_ : empty_; }
    T& Mutable() {
        if (!p_) p_ = std::make_unique<T>();
        return *p_;
    }
    explicit operator bool() const { return p_ != nullptr; }

private:
    inline static const T empty_{};
    std::unique_ptr<T> p_;
};

// Search, tag and expanded tree rows normally need just the absolute path.
struct DirEntryExtra {
    std::wstring full_path;
    EntryFields<DirEntryHistory> history;
    EntryFields<DirEntryShell> shell;
};

inline bool IsUnsetExtra(const std::wstring& value) { return value.empty(); }
inline bool IsUnsetExtra(uint64_t value) { return value == 0; }
inline bool IsUnsetExtra(const FILETIME& value) { return !value.dwLowDateTime && !value.dwHighDateTime; }

// An out-of-line field keeps its member syntax through an MSVC property:
// reading an unset one yields its default; writing a non-default value
// allocates the record. Mutate a field only by assigning it.
// A read is a call, so a reference into the record does not extend the life
// of a temporary entry: `const auto& p = tab->EntryAt(i).recycle_path;` was
// left pointing at freed memory (还原 found no payload and did nothing).
// Reading a temporary entry therefore yields a copy; a named one, a reference.
#define PULSE_DIR_ENTRY_FIELD(Type, field, read, write)                             \
    __declspec(property(get = field##_get, put = field##_put)) Type field;          \
    const Type& field##_get() const& { return read.field; }                         \
    Type field##_get() const&& { return read.field; }                               \
    void field##_put(Type value) {                                                   \
        if (!IsUnsetExtra(value) || !IsUnsetExtra(field##_get())) write.field = std::move(value); \
    }
#define PULSE_DIR_ENTRY_EXTRA(group, Type, field) \
    PULSE_DIR_ENTRY_FIELD(Type, field, extra_.Get().group.Get(), extra_.Mutable().group.Mutable())

struct DirEntry {
    std::wstring name;
    uint64_t size = 0;
    FILETIME mtime{};
    FILETIME ctime{}; // creation time; zero when the source has none (index hits, recycle bin)
    FILETIME atime{}; // last access time; same rule
    DWORD attrs = 0;
    DWORD reparse_tag = 0; // Unknown tags, including cloud placeholders, are not links.
    bool is_dir : 1 = false;
    bool is_reparse : 1 = false;
    bool cloud_recall : 1 = false;
    uint8_t drive_type = 0; // GetDriveTypeW for "This PC" rows, 0 otherwise
    // "This PC" program icon (网盘程序入口, full_path "shell:::{CLSID}"):
    // 0 none, 1 other, 2 Baidu, 3 WPS. Never a file operation source.
    uint8_t pc_launcher = 0;
    // "This PC" phone (full_path pulse:device:<key>, see device_source.h
    // kPcDevice*): 0 none. Never a file operation source.
    uint8_t pc_device = 0;
    // pulse:networks row group (app::GroupBy::Network): 0 none, 1 pinned,
    // 2 mapped network drive, 3 device found on this network, 4 recent.
    uint8_t net_group = 0;
    // pulse:networks device rows (app::LanDeviceKind): 0 none, 1 PC, 2 NAS, 3 Mac.
    uint8_t net_kind = 0;
    bool change_record_only : 1 = false; // Historical deleted/moved-out item, never a file operation source.
    bool link_target_is_dir : 1 = false;
    bool drive_locked : 1 = false; // "This PC" rows: BitLocker volume not unlocked yet
    bool drive_remote_like : 1 = false; // "This PC" rows: mapped or user-mode (cloud) mount, see drive_kind.h
    EntryFields<DirEntryExtra> extra_;

    PULSE_DIR_ENTRY_FIELD(std::wstring, full_path, extra_.Get(), extra_.Mutable()) // empty = parent+name
    PULSE_DIR_ENTRY_EXTRA(history, std::wstring, recycle_path) // $R payload when listing pulse:recycle; not a .lnk target
    PULSE_DIR_ENTRY_EXTRA(history, std::wstring, change_type_text)
    PULSE_DIR_ENTRY_EXTRA(history, std::wstring, change_old_path)
    // Resolved .lnk target (empty = not a link or unresolvable). The fields
    // above always describe the .lnk file itself; these describe the target.
    PULSE_DIR_ENTRY_EXTRA(shell, std::wstring, link_target)
    // Worker-read, immediate destination for display only; may no longer exist.
    // Does not change the entry's identity or shortcut penetration semantics.
    PULSE_DIR_ENTRY_EXTRA(shell, std::wstring, link_destination)
    PULSE_DIR_ENTRY_EXTRA(shell, uint64_t, link_target_size)
    PULSE_DIR_ENTRY_EXTRA(shell, FILETIME, link_target_mtime)
    // "This PC" rows: capacity and bytes available to the user; 0 = unknown
    // (no media). Read on the worker thread with the rest of the listing.
    PULSE_DIR_ENTRY_EXTRA(shell, uint64_t, drive_total)
    PULSE_DIR_ENTRY_EXTRA(shell, uint64_t, drive_free)
    // "This PC" rows: the volume's file system (NTFS, exFAT, ...); empty = unknown.
    PULSE_DIR_ENTRY_EXTRA(shell, std::wstring, drive_fs)
    // Phone rows (pulse:device:): the item's shell parsing name, so the
    // shell host can run Explorer's own verbs on it. Empty elsewhere.
    PULSE_DIR_ENTRY_EXTRA(shell, std::wstring, shell_id)
};

#undef PULSE_DIR_ENTRY_EXTRA
#undef PULSE_DIR_ENTRY_FIELD
// Allow for the debug iterator proxy in std::wstring (88 bytes in x64 Release).
static_assert(sizeof(DirEntry) <= sizeof(std::wstring) + 56);

// pulse:tag: / pulse:search: / pulse:workspace: — not filesystem paths.
bool IsVirtualPath(const std::wstring& path);
bool IsUncPath(const std::wstring& path);

enum class NetStatus { Unknown = 0, Online, Slow, Offline };

// Canonical long-path prefix for Win32 APIs.
std::wstring NormalizePath(std::wstring path);
std::wstring ParentPath(const std::wstring& path);

// "计算图形.dwg.lnk" -> "计算图形.dwg" for display.
std::wstring StripLnkSuffix(const std::wstring& name);

// Enumerate a directory into out. Throws std::runtime_error on failure.
void EnumerateDirectory(const std::wstring& path, std::vector<DirEntry>& out, const std::atomic_bool* cancelled = nullptr);
// 显示隐藏共享 (Settings → 网络位置): a server's share list also lists the
// administrative disk shares whose names end in '$' (C$, ADMIN$). Off by default.
void SetShowHiddenShares(bool show);
struct EnumerationOptions {
    std::function<bool()> cancelled;
    DWORD timeout_ms = 15000;
};
// Bounded caller wait. Retired I/O retains its own buffers until the provider
// completes; callbacks are consulted only by the caller, never by retired work.
void EnumerateDirectory(const std::wstring& path, std::vector<DirEntry>& out, const EnumerationOptions& options);

// Metadata-only lookup for worker-side updates; never follows the target.
DWORD ReadReparseTag(const std::wstring& path);

} // namespace pulse::fs
