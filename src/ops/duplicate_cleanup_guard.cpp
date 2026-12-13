#include "duplicate_cleanup_guard.h"
#include "operation_receipt.h"
#include <algorithm>
#include <array>
#include <set>

namespace pulse::ops {
namespace {
std::wstring Win32Path(const std::wstring& value) {
    if (value.starts_with(L"\\\\?\\")) return value;
    if (value.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + value.substr(2);
    if (value.size() >= 3 && value[1] == L':' && value[2] == L'\\') return L"\\\\?\\" + value;
    return value;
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
    const auto verified_handle = [&](HANDLE handle, const std::wstring& path) {
        const auto actual = receipt::File::FromHandle(handle);
        const auto* before = receipt::Find(expected, path);
        if (!actual.Valid() || (expected && (!before || !before->Same(actual)))) return false;
        versions->emplace(path, actual);
        return true;
    };
    std::array<unsigned char, 64 * 1024> kept_bytes{}, extra_bytes{};
    auto same = [&](HANDLE keeper, HANDLE candidate) {
        LARGE_INTEGER beginning{};
        if (!SetFilePointerEx(keeper, beginning, nullptr, FILE_BEGIN)) return false;
        for (;;) {
            if (cancelled()) return false;
            DWORD kept_read = 0, extra_read = 0;
            const bool ok = ReadFile(keeper, kept_bytes.data(), static_cast<DWORD>(kept_bytes.size()), &kept_read, nullptr) &&
                            ReadFile(candidate, extra_bytes.data(), static_cast<DWORD>(extra_bytes.size()), &extra_read, nullptr);
            result.bytes_read += static_cast<uint64_t>(kept_read) + extra_read;
            if (!ok || kept_read != extra_read ||
                !std::equal(kept_bytes.begin(), kept_bytes.begin() + kept_read, extra_bytes.begin())) return false;
            if (!kept_read) return true;
        }
    };
    for (const auto& group : groups) {
        if (cancelled()) break;
        const size_t start = handles_.size();
        const HANDLE keeper = Open(group.keeper, true);
        bool valid = keeper != INVALID_HANDLE_VALUE && verified_handle(keeper, group.keeper.path);
        for (const auto& extra : group.extras) {
            if (!valid || cancelled()) { valid = false; break; }
            const HANDLE candidate = Open(extra, false);
            valid = candidate != INVALID_HANDLE_VALUE && verified_handle(candidate, extra.path) && same(keeper, candidate);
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
