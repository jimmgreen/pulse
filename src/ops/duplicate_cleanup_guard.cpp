#include "duplicate_cleanup_guard.h"
#include "operation_receipt.h"
#include <algorithm>
#include <set>

namespace pulse::ops {
namespace {
constexpr DWORD kCompareChunkBytes = 4 * 1024 * 1024;

std::wstring Win32Path(const std::wstring& value) {
    if (value.starts_with(L"\\\\?\\")) return value;
    if (value.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + value.substr(2);
    if (value.size() >= 3 && value[1] == L':' && value[2] == L'\\') return L"\\\\?\\" + value;
    return value;
}

bool SameFileIdentity(const receipt::Version& a, const receipt::Version& b) {
    return a.Valid() && b.Valid() && a.volume == b.volume && a.high == b.high && a.low == b.low;
}

bool ReadExact(HANDLE handle, unsigned char* dest, DWORD length, DWORD& out_read) {
    out_read = 0;
    while (out_read < length) {
        DWORD got = 0;
        if (!ReadFile(handle, dest + out_read, length - out_read, &got, nullptr) || got == 0) return false;
        out_read += got;
    }
    return true;
}

bool AtEof(HANDLE handle, uint64_t& bytes_read) {
    unsigned char probe = 0;
    DWORD got = 0;
    if (!ReadFile(handle, &probe, 1, &got, nullptr)) return false;
    bytes_read += got;
    return got == 0;
}
}

DuplicateCleanupGuard::~DuplicateCleanupGuard() {
    for (HANDLE handle : handles_) CloseHandle(handle);
}

HANDLE DuplicateCleanupGuard::Open(const DuplicateCleanupFile& file, bool keeper) {
    const DWORD share = FILE_SHARE_READ | (keeper ? 0 : FILE_SHARE_DELETE);
    HANDLE handle = CreateFileW(Win32Path(file.path).c_str(), GENERIC_READ,
        share, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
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
    handles_.push_back(handle);
    return handle;
}

DuplicateCleanupGuard::Selection DuplicateCleanupGuard::ValidateSelection(
    const std::vector<DuplicateCleanupGroup>& groups, const std::vector<std::wstring>& sources,
    const std::function<bool()>& cancelled, const receipt::Snapshot& expected) {
    Selection result;
    if (groups.empty() || sources.empty() || !handles_.empty()) return result;
    const auto less = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    };
    std::set<std::wstring, decltype(less)> keepers, candidates;
    for (const auto& group : groups) keepers.insert(Win32Path(group.keeper.path));
    size_t source = 0;
    for (const auto& group : groups) {
        if (cancelled()) { result.cancelled = true; return result; }
        if (group.extras.empty()) return result;
        for (const auto& extra : group.extras) {
            const auto key = Win32Path(extra.path);
            if (source >= sources.size() || sources[source++] != extra.path || extra.size != group.keeper.size ||
                keepers.contains(key) || !candidates.insert(key).second) return result;
        }
    }
    if (source != sources.size()) return result;
    result.plan_valid = true;
    auto versions = std::make_shared<receipt::Sources>();
    result.versions = versions;
    const auto verified_handle = [&](HANDLE handle, const std::wstring& path, receipt::Version* out_version = nullptr) {
        const auto actual = receipt::File::FromHandle(handle);
        const auto* before = receipt::Find(expected, path);
        if (!actual.Valid() || (expected && (!before || !before->Same(actual)))) return false;
        versions->emplace(path, actual);
        if (out_version) *out_version = actual;
        return true;
    };
    uint64_t max_file_size = 0;
    for (const auto& group : groups) max_file_size = (std::max)(max_file_size, group.keeper.size);
    const size_t buf_bytes = static_cast<size_t>((std::min)(static_cast<uint64_t>(kCompareChunkBytes), max_file_size));
    std::vector<unsigned char> kept_bytes(buf_bytes);
    std::vector<unsigned char> extra_bytes(buf_bytes);
    std::vector<HANDLE> candidate_handles;
    for (const auto& group : groups) {
        if (cancelled()) break;
        const size_t start = handles_.size();
        receipt::Version keeper_version{};
        const HANDLE keeper = Open(group.keeper, true);
        bool valid = keeper != INVALID_HANDLE_VALUE && verified_handle(keeper, group.keeper.path, &keeper_version);
        candidate_handles.clear();
        candidate_handles.reserve(group.extras.size());
        for (const auto& extra : group.extras) {
            if (!valid || cancelled()) { valid = false; break; }
            const HANDLE candidate = Open(extra, false);
            receipt::Version candidate_version{};
            valid = candidate != INVALID_HANDLE_VALUE &&
                verified_handle(candidate, extra.path, &candidate_version) &&
                !SameFileIdentity(keeper_version, candidate_version);
            if (valid) candidate_handles.push_back(candidate);
        }
        if (valid) {
            // Read the keeper once per group and stream-compare against every candidate in full.
            uint64_t remaining = group.keeper.size;
            while (remaining > 0 && valid) {
                if (cancelled()) { valid = false; break; }
                const DWORD want = static_cast<DWORD>((std::min)(remaining, static_cast<uint64_t>(buf_bytes)));
                DWORD kept_read = 0;
                const bool keeper_ok = ReadExact(keeper, kept_bytes.data(), want, kept_read);
                result.bytes_read += kept_read;
                if (!keeper_ok) { valid = false; break; }
                for (HANDLE candidate : candidate_handles) {
                    if (cancelled()) { valid = false; break; }
                    DWORD extra_read = 0;
                    const bool extra_ok = ReadExact(candidate, extra_bytes.data(), want, extra_read);
                    result.bytes_read += extra_read;
                    if (!extra_ok ||
                        !std::equal(kept_bytes.begin(), kept_bytes.begin() + want, extra_bytes.begin())) {
                        valid = false;
                        break;
                    }
                }
                remaining -= want;
            }
            if (valid && (cancelled() || !AtEof(keeper, result.bytes_read))) valid = false;
            for (HANDLE candidate : candidate_handles) {
                if (!valid || cancelled() || !AtEof(candidate, result.bytes_read)) {
                    valid = false;
                    break;
                }
            }
        }
        if (valid) {
            for (const auto& extra : group.extras) result.accepted.push_back(extra.path);
        } else {
            ++result.rejected_groups;
            while (handles_.size() > start) { CloseHandle(handles_.back()); handles_.pop_back(); }
        }
    }
    result.cancelled = cancelled();
    if (result.cancelled) result.accepted.clear();
    return result;
}

bool DuplicateCleanupGuard::Validate(const std::vector<DuplicateCleanupGroup>& groups,
                                     const std::vector<std::wstring>& sources,
                                     const std::function<bool()>& cancelled) {
    const auto selection = ValidateSelection(groups, sources, cancelled);
    return selection.plan_valid && !selection.cancelled && !selection.rejected_groups;
}

} // namespace pulse::ops
