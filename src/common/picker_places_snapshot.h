#pragma once
#include <windows.h>
#include <sddl.h>
#include <string>
#include <vector>
#include <cstring>
#include <cstdint>
#include <memory>
#include <cwchar>

namespace pulse::picker_places {
struct Entry { std::wstring path, label; bool open = false, pinned = false; bool operator==(const Entry&) const = default; };
struct Workspace { std::wstring root, name; uint32_t color_rgb = 0; bool operator==(const Workspace&) const = default; };
struct StarredItem { std::wstring path; uint32_t kind = 0; std::wstring group; bool operator==(const StarredItem&) const = default; };
struct StarredGroup { std::wstring id, name; bool operator==(const StarredGroup&) const = default; };
struct SelectedItem {
    std::wstring path;
    bool is_directory = false;
    uint64_t size = 0;
    bool operator==(const SelectedItem&) const = default;
};
inline constexpr size_t kMaxSelectedItems = 64;
struct TrayItem {
    uint64_t id = 0, batch_id = 0, shelf_id = 0;
    std::wstring path, label;
    bool is_directory = false;
    uint64_t size = 0;
    bool exists = false, inflight = false, owned_snippet = false;
    DWORD attrs = 0;
    uint32_t content_kind = 0;
    std::wstring domain, source_label;
    bool operator==(const TrayItem&) const = default;
};
inline constexpr size_t kMaxTrayItems = 64; // rows per legacy mapping / paged chunk
inline constexpr size_t kMaxTraySnapshotItems = 4096;
struct Snapshot {
    std::vector<TrayItem> tray_items;
    bool tray_available = false;
    uint64_t tray_shelf_id = 0, tray_revision = 0, tray_total_count = 0;
    std::wstring tray_shelf_name;
    HWND tray_source = nullptr;
    DWORD tray_publisher_pid = 0;
    std::vector<SelectedItem> selected_items;
    HWND selection_source = nullptr;
    bool selection_available = false;
    std::wstring current;
    std::vector<Entry> folders;
    std::vector<Workspace> workspaces;
    std::vector<Entry> networks;
    std::vector<Entry> cloud;
    std::vector<StarredItem> starred_items;
    std::vector<StarredGroup> starred_groups;
    HWND endpoint = nullptr;
    DWORD endpoint_pid = 0;
    bool shared_available = false;
    bool jump_policy_available = false;
    bool save_followup_available = false;
    bool auto_jump = false, remember = false, pinyin = false, index = false;
    std::wstring archive_worker;
    std::vector<Entry> quick_access;
    bool quick_access_available = false;
    bool sidebar_actions_available = false;
    bool operator==(const Snapshot&) const = default;
};
void PublishArchiveRuntime(const Snapshot& snapshot);
void ReadArchiveRuntime(Snapshot& snapshot);
void PublishSaveCapability(const Snapshot& snapshot);
void ReadSaveCapability(Snapshot& snapshot);
void PublishTray(const Snapshot& snapshot);
void ReadTray(Snapshot& snapshot);
void PublishSelection(const Snapshot& snapshot);
void ReadSelection(Snapshot& snapshot);
void PublishJumpPolicy(const Snapshot& snapshot);
void ReadJumpPolicy(Snapshot& snapshot);
void PublishShared(const Snapshot& snapshot);
void ReadShared(Snapshot& snapshot);
namespace detail {
constexpr DWORD kMagic = 0x31535050;
struct Row { DWORD path_length, label_length, flags; wchar_t path[1024], label[128]; };
struct Payload { DWORD magic, version, pid, count, current_length; ULONGLONG timestamp; wchar_t current[1024]; Row rows[96]; };
struct Blob { volatile LONG sequence; Payload payload; };
static_assert(sizeof(Blob) <= 256 * 1024);
inline std::wstring Name() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<unsigned char> buffer(bytes);
    const BOOL ok = bytes && GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes);
    CloseHandle(token);
    if (!ok) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return {};
    DWORD session = 0;
    const BOOL session_ok = ProcessIdToSessionId(GetCurrentProcessId(), &session);
    std::wstring name = session_ok ? L"Local\\Pulse.PickerPlaces.1." + std::to_wstring(session) + L"." + sid : L"";
    LocalFree(sid);
    return name;
}
struct Writer {
    HANDLE mapping = nullptr, mutex = nullptr;
    Blob* blob = nullptr;
    explicit Writer(const std::wstring& name = Name()) {
        if (name.empty()) return;
        mutex = CreateMutexW(nullptr, FALSE, (name + L".Lock").c_str());
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Blob), name.c_str());
        if (mapping) blob = static_cast<Blob*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Blob)));
    }
    ~Writer() { if (blob) UnmapViewOfFile(blob); if (mapping) CloseHandle(mapping); if (mutex) CloseHandle(mutex); }
};
inline bool Valid(const Payload& p) {
    if (p.magic != kMagic || p.version != 1 || !p.pid || p.count > 96 || p.current_length > 1024) return false;
    const auto now = GetTickCount64();
    if (p.timestamp > now || now - p.timestamp > 10000) return false;
    if (wmemchr(p.current, L'\0', p.current_length)) return false;
    for (DWORD i = 0; i < p.count; ++i) {
        const auto& r = p.rows[i];
        if (!r.path_length || r.path_length > 1024 || r.label_length > 128 || (r.flags & ~3u)) return false;
        if (wmemchr(r.path, L'\0', r.path_length) || wmemchr(r.label, L'\0', r.label_length)) return false;
    }
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, p.pid);
    if (!process) return false;
    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}
}
namespace detail {
inline void PublishRows(Writer& writer, const std::wstring& current, const std::vector<Entry>& entries) {
    if (!writer.blob || !writer.mutex) return;
    // Allocate the bounded copy off the stack before taking the writer lock.
    auto p = std::make_unique<detail::Payload>();
    p->magic = detail::kMagic; p->version = 1; p->pid = GetCurrentProcessId(); p->timestamp = GetTickCount64();
    if (current.size() <= 1024) {
        p->current_length = static_cast<DWORD>(current.size());
        std::memcpy(p->current, current.data(), current.size() * sizeof(wchar_t));
    }
    for (const auto& entry : entries) {
        if (p->count == 96) break;
        if (entry.path.empty() || entry.path.size() > 1024 || entry.label.size() > 128) continue;
        auto& r = p->rows[p->count++];
        r.path_length = static_cast<DWORD>(entry.path.size()); r.label_length = static_cast<DWORD>(entry.label.size());
        r.flags = (entry.open ? 1u : 0u) | (entry.pinned ? 2u : 0u);
        std::memcpy(r.path, entry.path.data(), entry.path.size() * sizeof(wchar_t));
        std::memcpy(r.label, entry.label.data(), entry.label.size() * sizeof(wchar_t));
    }
    const DWORD wait = WaitForSingleObject(writer.mutex, 0);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return;
    LONG sequence = InterlockedCompareExchange(&writer.blob->sequence, 0, 0);
    if (sequence & 1) InterlockedIncrement(&writer.blob->sequence);
    InterlockedIncrement(&writer.blob->sequence);
    std::memcpy(&writer.blob->payload, p.get(), sizeof(*p));
    InterlockedIncrement(&writer.blob->sequence);
    ReleaseMutex(writer.mutex);
}
// A separate list keeps v1 pins and v2/v3 places byte-compatible with older
// picker hosts. Its rows never displace user favorites or network locations.
// The pins mapping has no current directory. Older readers ignore this field
// and older writers leave it empty, including for an explicitly empty pin list.
inline constexpr wchar_t kSidebarActions[] = L"pulse:sidebar-actions:1";
inline std::wstring QuickAccessName() {
    const auto base = Name();
    return base.empty() ? base : base + L".pins.1";
}
inline std::wstring CloudName() {
    const auto base = Name();
    return base.empty() ? base : base + L".cloud.1";
}
}
inline void Publish(const Snapshot& snapshot) {
    PublishTray(snapshot);
    PublishSelection(snapshot);
    PublishShared(snapshot);
    PublishJumpPolicy(snapshot);
    PublishArchiveRuntime(snapshot);
    PublishSaveCapability(snapshot);
    static detail::Writer writer;
    detail::PublishRows(writer, snapshot.current, snapshot.folders);
    static std::unique_ptr<detail::Writer> pins;
    if (!snapshot.quick_access_available) pins.reset();
    else {
        if (!pins) pins = std::make_unique<detail::Writer>(detail::QuickAccessName());
        detail::PublishRows(*pins, detail::kSidebarActions, snapshot.quick_access);
    }
    static std::unique_ptr<detail::Writer> cloud;
    if (!cloud && !snapshot.cloud.empty()) cloud = std::make_unique<detail::Writer>(detail::CloudName());
    if (cloud) detail::PublishRows(*cloud, {}, snapshot.cloud);
}
namespace detail {
inline Snapshot ReadMapping(const std::wstring& name, DWORD publisher = 0, bool* available = nullptr) {
    if (available) *available = false;
    Snapshot result;
    if (name.empty()) return result;
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
    if (!mapping) return result;
    const auto* blob = static_cast<const detail::Blob*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(detail::Blob)));
    auto p = std::make_unique<detail::Payload>();
    bool copied = false;
    if (blob) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            const LONG before = blob->sequence;
            MemoryBarrier();
            if (before & 1) continue;
            std::memcpy(p.get(), &blob->payload, sizeof(*p));
            MemoryBarrier();
            if (before == blob->sequence) { copied = true; break; }
        }
        UnmapViewOfFile(blob);
    }
    CloseHandle(mapping);
    if (!copied || (publisher && p->pid != publisher) || !detail::Valid(*p)) return result;
    if (available) *available = true;
    result.current.assign(p->current, p->current_length);
    for (DWORD i = 0; i < p->count; ++i) {
        const auto& r = p->rows[i];
        result.folders.push_back({std::wstring(r.path, r.path_length), std::wstring(r.label, r.label_length), (r.flags & 1) != 0, (r.flags & 2) != 0});
    }
    return result;
}
}
inline Snapshot Read() { auto result = detail::ReadMapping(detail::Name()); ReadShared(result); ReadJumpPolicy(result); ReadSelection(result); ReadTray(result); ReadArchiveRuntime(result); ReadSaveCapability(result); return result; }
}
#include "picker_places_shared.h"
#include "picker_jump_policy.h"
#include "picker_selection_shared.h"
#include "picker_tray_shared.h"
#include "picker_archive_runtime_shared.h"
#include "picker_save_capability_shared.h"

