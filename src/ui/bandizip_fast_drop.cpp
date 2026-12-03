// bandizip_fast_drop.cpp — See bandizip_fast_drop.h for the contract.
#include "bandizip_fast_drop.h"
#include <shellapi.h>
#include <shlobj.h>
#include <cstring>

namespace pulse::ui {
namespace {

struct HandleGuard {
    HANDLE handle = nullptr;
    ~HandleGuard() {
        if (handle) CloseHandle(handle);
    }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    explicit HandleGuard(HANDLE h) noexcept : handle(h) {}
};

struct MapViewGuard {
    void* ptr = nullptr;
    ~MapViewGuard() {
        if (ptr) UnmapViewOfFile(ptr);
    }
    MapViewGuard(const MapViewGuard&) = delete;
    MapViewGuard& operator=(const MapViewGuard&) = delete;
    explicit MapViewGuard(void* p) noexcept : ptr(p) {}
};

struct MutexLockGuard {
    HANDLE handle = nullptr;
    ~MutexLockGuard() {
        if (handle) ReleaseMutex(handle);
    }
    MutexLockGuard(const MutexLockGuard&) = delete;
    MutexLockGuard& operator=(const MutexLockGuard&) = delete;
    explicit MutexLockGuard(HANDLE h) noexcept : handle(h) {}
};

bool IsAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool IsAsciiHex(wchar_t c) noexcept {
    return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f');
}

bool HasInvalidPathChar(std::wstring_view text, size_t start_index) noexcept {
    for (size_t i = start_index; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c < 32) return true;
        switch (c) {
        case L':':
        case L'*':
        case L'?':
        case L'"':
        case L'<':
        case L'>':
        case L'|':
            return true;
        default:
            break;
        }
    }
    return false;
}

bool StartsWithUncExtendedPrefix(std::wstring_view text) noexcept {
    return text.size() >= 8 && text[0] == L'\\' && text[1] == L'\\' &&
           text[2] == L'?' && text[3] == L'\\' &&
           (text[4] == L'U' || text[4] == L'u') &&
           (text[5] == L'N' || text[5] == L'n') &&
           (text[6] == L'C' || text[6] == L'c') &&
           text[7] == L'\\';
}

bool QueryFormatHGlobal(IDataObject* obj, CLIPFORMAT format) {
    if (!obj || !format) return false;
    FORMATETC fmt{format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    return obj->QueryGetData(&fmt) == S_OK;
}

CLIPFORMAT ShellIdListFormat() {
    static CLIPFORMAT fmt = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    return fmt;
}

CLIPFORMAT FileDescriptorWFormat() {
    static CLIPFORMAT fmt = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    return fmt;
}

CLIPFORMAT PreferredDropEffectFormat() {
    static CLIPFORMAT fmt = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
    return fmt;
}

bool IsBandizipSegment(std::wstring_view segment) noexcept {
    if (segment.size() < 8) return false; // "BNZ." + >= 4 hex digits
    if ((segment[0] != L'B' && segment[0] != L'b') ||
        (segment[1] != L'N' && segment[1] != L'n') ||
        (segment[2] != L'Z' && segment[2] != L'z') ||
        segment[3] != L'.') {
        return false;
    }
    for (size_t i = 4; i < segment.size(); ++i) {
        if (!IsAsciiHex(segment[i])) return false;
    }
    return true;
}

} // namespace

std::wstring NormalizeBandizipDropPath(std::wstring_view dest_dir) {
    if (dest_dir.empty()) return {};
    std::wstring path;
    if (StartsWithUncExtendedPrefix(dest_dir)) {
        path.reserve(dest_dir.size() - 6);
        path.assign(L"\\\\");
        path.append(dest_dir.substr(8));
    } else if (dest_dir.size() >= 4 && dest_dir.substr(0, 4) == L"\\\\?\\") {
        path.assign(dest_dir.substr(4));
    } else {
        path.assign(dest_dir);
    }

    for (wchar_t& c : path) {
        if (c == L'/') c = L'\\';
    }

    // Physical drive path: X:\ or X:\sub\dir
    if (path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == L':' && path[2] == L'\\') {
        if (HasInvalidPathChar(path, 2)) return {};
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        if (path.size() > kBandizipFastDropMaxPathChars) return {};
        return path;
    }

    // Standard UNC share path: \\server\share or \\server\share\sub\dir
    if (path.size() >= 5 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'\\') {
        if (HasInvalidPathChar(path, 2)) return {};
        const size_t share_slash = path.find(L'\\', 2);
        if (share_slash == std::wstring::npos || share_slash <= 2) return {};
        const std::wstring_view server(path.data() + 2, share_slash - 2);
        if (server == L"." || server == L"..") return {};
        while (path.size() > share_slash + 1 && path.back() == L'\\') path.pop_back();
        if (path.size() <= share_slash + 1) return {}; // bare \\server\ without share
        const size_t next_slash = path.find(L'\\', share_slash + 1);
        const size_t share_len = (next_slash == std::wstring::npos ? path.size() : next_slash) - (share_slash + 1);
        if (share_len == 0) return {};
        if (path.size() > kBandizipFastDropMaxPathChars) return {};
        return path;
    }

    return {};
}

bool IsBandizipTempPath(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.remove_suffix(1);
    const size_t leaf_sep = path.find_last_of(L"\\/");
    if (leaf_sep == std::wstring_view::npos) return false;
    const std::wstring_view parent = path.substr(0, leaf_sep);
    size_t pos = 0;
    while (pos < parent.size()) {
        while (pos < parent.size() && (parent[pos] == L'\\' || parent[pos] == L'/')) ++pos;
        if (pos >= parent.size()) break;
        const size_t end = parent.find_first_of(L"\\/", pos);
        const size_t count = end == std::wstring_view::npos ? parent.size() - pos : end - pos;
        if (IsBandizipSegment(parent.substr(pos, count))) return true;
        if (end == std::wstring_view::npos) break;
        pos = end + 1;
    }
    return false;
}

bool IsBandizipFastDropAvailable(const BandizipFastDropNames& names) {
    if (!names.mapping || !names.mapping[0]) return false;
    HandleGuard mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, names.mapping));
    if (!mapping.handle) return false;
    MapViewGuard view(MapViewOfFile(mapping.handle, FILE_MAP_READ, 0, 0, kBandizipFastDropMappingBytes));
    if (!view.ptr) return false;
    const auto* bytes = static_cast<const uint8_t*>(view.ptr);
    return bytes[0] == kBandizipFastDropVersion &&
           (bytes[1] == kBandizipFastDropStateReady || bytes[1] == kBandizipFastDropStateWritten);
}

bool IsBandizipFastDropObject(IDataObject* obj, const BandizipFastDropNames& names) {
    if (!obj || !IsBandizipFastDropAvailable(names)) return false;
    if (!QueryFormatHGlobal(obj, CF_HDROP)) return false;
    if (QueryFormatHGlobal(obj, ShellIdListFormat()) ||
        QueryFormatHGlobal(obj, FileDescriptorWFormat()) ||
        QueryFormatHGlobal(obj, PreferredDropEffectFormat())) {
        return false;
    }
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (FAILED(obj->GetData(&fmt, &medium))) return false;
    bool zero_files = false;
    if (medium.tymed == TYMED_HGLOBAL && medium.hGlobal) {
        zero_files = DragQueryFileW(static_cast<HDROP>(medium.hGlobal), 0xFFFFFFFF, nullptr, 0) == 0;
    }
    ReleaseStgMedium(&medium);
    return zero_files;
}

bool PublishBandizipFastDropPath(std::wstring_view dest_dir, const BandizipFastDropNames& names) {
    const std::wstring normalized = NormalizeBandizipDropPath(dest_dir);
    if (normalized.empty() || normalized.size() > kBandizipFastDropMaxPathChars ||
        !names.mutex || !names.mutex[0] || !names.mapping || !names.mapping[0]) {
        return false;
    }
    HandleGuard mutex(OpenMutexW(SYNCHRONIZE, FALSE, names.mutex));
    if (!mutex.handle) return false;
    HandleGuard mapping(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, names.mapping));
    if (!mapping.handle) return false;

    const DWORD wait = WaitForSingleObject(mutex.handle, kBandizipFastDropMutexTimeoutMs);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return false;
    MutexLockGuard lock(mutex.handle);

    MapViewGuard view(MapViewOfFile(mapping.handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kBandizipFastDropMappingBytes));
    if (!view.ptr) return false;
    auto* bytes = static_cast<uint8_t*>(view.ptr);
    if (bytes[0] != kBandizipFastDropVersion) return false;

    const size_t copy_bytes = (normalized.size() + 1) * sizeof(wchar_t);
    std::memcpy(bytes + 2, normalized.c_str(), copy_bytes);
    bytes[0x20c] = 0;
    bytes[1] = kBandizipFastDropStateWritten;
    return true;
}

} // namespace pulse::ui
