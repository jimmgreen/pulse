#include "duplicate_cleanup_guard.h"
#include <algorithm>
#include <array>

namespace pulse::ops {
namespace {
constexpr uint64_t kSampleChunk = 64 * 1024;
constexpr size_t kMaxSamples = 3;

struct SampleWindow {
    uint64_t offset = 0;
    DWORD length = 0;
};

std::wstring Win32Path(const std::wstring& value) {
    if (value.starts_with(L"\\\\?\\")) return value;
    if (value.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + value.substr(2);
    if (value.size() >= 3 && value[1] == L':' && value[2] == L'\\') return L"\\\\?\\" + value;
    return value;
}

size_t BuildSampleWindows(uint64_t file_size, std::array<SampleWindow, kMaxSamples>& out) {
    if (file_size == 0) return 0;
    if (file_size <= kSampleChunk * kMaxSamples) {
        size_t count = 0;
        for (uint64_t offset = 0; offset < file_size && count < kMaxSamples; offset += kSampleChunk) {
            const uint64_t remaining = file_size - offset;
            out[count++] = {offset, static_cast<DWORD>((std::min)(remaining, kSampleChunk))};
        }
        return count;
    }
    const uint64_t mid = (file_size / 2) - (kSampleChunk / 2);
    const uint64_t tail = file_size - kSampleChunk;
    out[0] = {0, static_cast<DWORD>(kSampleChunk)};
    out[1] = {mid, static_cast<DWORD>(kSampleChunk)};
    out[2] = {tail, static_cast<DWORD>(kSampleChunk)};
    return 3;
}

bool ReadExactAt(HANDLE handle, uint64_t offset, unsigned char* dest, DWORD length) {
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle, pos, nullptr, FILE_BEGIN)) return false;
    DWORD total = 0;
    while (total < length) {
        DWORD got = 0;
        if (!ReadFile(handle, dest + total, length - total, &got, nullptr) || got == 0) return false;
        total += got;
    }
    return true;
}
}

DuplicateCleanupGuard::~DuplicateCleanupGuard() {
    for (HANDLE handle : handles_) CloseHandle(handle);
}

HANDLE DuplicateCleanupGuard::Open(const DuplicateCleanupFile& file, bool keeper, FileIdentity* identity) {
    const DWORD share = FILE_SHARE_READ | (keeper ? 0 : FILE_SHARE_DELETE);
    HANDLE handle = CreateFileW(Win32Path(file.path).c_str(), GENERIC_READ,
        share, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return handle;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool valid = GetFileInformationByHandle(handle, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        ((static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow) == file.size &&
        ((static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
            info.ftLastWriteTime.dwLowDateTime) == file.modified;
    if (!valid) {
        CloseHandle(handle);
        return INVALID_HANDLE_VALUE;
    }
    if (identity) {
        *identity = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    }
    handles_.push_back(handle);
    return handle;
}

bool DuplicateCleanupGuard::Validate(const std::vector<DuplicateCleanupGroup>& groups,
                                     const std::vector<std::wstring>& sources,
                                     const std::function<bool()>& cancelled) {
    if (groups.empty() || sources.empty() || !handles_.empty()) return false;
    size_t source = 0;
    std::vector<unsigned char> keeper_samples(kSampleChunk * kMaxSamples);
    std::vector<unsigned char> extra_sample(kSampleChunk);
    std::array<SampleWindow, kMaxSamples> windows{};
    for (const auto& group : groups) {
        if (cancelled() || group.extras.empty()) return false;
        FileIdentity keeper_id{};
        HANDLE keeper = Open(group.keeper, true, &keeper_id);
        if (keeper == INVALID_HANDLE_VALUE) return false;
        const size_t sample_count = BuildSampleWindows(group.keeper.size, windows);
        std::array<bool, kMaxSamples> keeper_loaded{};
        for (const auto& extra : group.extras) {
            if (cancelled() || source >= sources.size() || sources[source++] != extra.path ||
                extra.size != group.keeper.size) return false;
            FileIdentity extra_id{};
            HANDLE candidate = Open(extra, false, &extra_id);
            if (candidate == INVALID_HANDLE_VALUE) return false;
            if (keeper_id == extra_id) return false;
            for (size_t i = 0; i < sample_count; ++i) {
                if (cancelled()) return false;
                unsigned char* keeper_buf = keeper_samples.data() + i * kSampleChunk;
                if (!keeper_loaded[i]) {
                    if (!ReadExactAt(keeper, windows[i].offset, keeper_buf, windows[i].length))
                        return false;
                    keeper_loaded[i] = true;
                }
                if (!ReadExactAt(candidate, windows[i].offset, extra_sample.data(), windows[i].length))
                    return false;
                if (!std::equal(keeper_buf, keeper_buf + windows[i].length, extra_sample.begin()))
                    return false;
            }
        }
    }
    return source == sources.size() && !cancelled();
}

} // namespace pulse::ops
