#include "bandizip_fast_drop.h"

#include "../common/path_utils.h"

#include <windows.h>
#include <cstring>
#include <mutex>

namespace pulse::ops {
namespace {

constexpr wchar_t kMappingName[] = L"BandizipDragDropExtMapping";
constexpr wchar_t kMutexName[] = L"BandizipDragDropExtMutex";
constexpr DWORD kMappingBytes = 4096;
constexpr WORD kMappingVersion = 0x0201;

struct MappingState {
    std::mutex lock;
    HANDLE mapping = nullptr;
    HANDLE mutex = nullptr;
};

// Keep the named objects alive for the lifetime of this process: Bandizip
// opens the mapping only after DoDragDrop returns.
MappingState& State() {
    static MappingState state;
    return state;
}

bool EnsureHandles(MappingState& state) {
    if (!state.mapping) {
        state.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                           0, kMappingBytes, kMappingName);
    }
    if (!state.mutex) {
        state.mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    }
    return state.mapping && state.mutex;
}

} // namespace

bool WriteBandizipDropTarget(std::wstring destination) {
    std::wstring path = path::StripExtendedPathPrefix(destination);
    if (path.empty() || path.size() > (kMappingBytes - sizeof(WORD)) / sizeof(wchar_t) - 1)
        return false;

    MappingState& state = State();
    // This is called from the OLE Drop UI thread. Never wait behind another
    // Pulse window or process; fail fast and let Bandizip report the failed drop.
    std::unique_lock lock(state.lock, std::try_to_lock);
    if (!lock.owns_lock() || !EnsureHandles(state)) return false;

    const DWORD wait = WaitForSingleObject(state.mutex, 0);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return false;

    void* view = MapViewOfFile(state.mapping, FILE_MAP_WRITE, 0, 0, kMappingBytes);
    if (!view) {
        ReleaseMutex(state.mutex);
        return false;
    }

    std::memset(view, 0, kMappingBytes);
    auto* bytes = static_cast<BYTE*>(view);
    std::memcpy(bytes, &kMappingVersion, sizeof(kMappingVersion));
    std::memcpy(bytes + sizeof(kMappingVersion), path.c_str(),
                (path.size() + 1) * sizeof(wchar_t));
    FlushViewOfFile(view, kMappingBytes);
    UnmapViewOfFile(view);
    ReleaseMutex(state.mutex);
    return true;
}

} // namespace pulse::ops
