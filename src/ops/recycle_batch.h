#pragma once
#include "operation_receipt.h"
#include <unordered_set>

namespace pulse::ops {
// Only the task which created the native pair can issue this receipt.
struct RecyclePair {
    std::wstring original, payload, index;
    receipt::Version data, record;

    bool Valid() const {
        const auto slash = payload.find_last_of(L"\\/");
        if (slash == std::wstring::npos || payload.size() <= slash + 3 ||
            payload.compare(slash + 1, 2, L"$R") || index.size() != payload.size() ||
            index.compare(0, slash + 1, payload, 0, slash + 1) ||
            index.compare(slash + 1, 2, L"$I") || index.compare(slash + 3, std::wstring::npos, payload, slash + 3))
            return false;
        return !original.empty() && data.Valid() && record.Valid() && data.volume == record.volume &&
            !((data.attributes | record.attributes) & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    }
};

// Worker-only writes until ready. No shared history or clock-based lookup.
struct DeleteReport {
    std::atomic<bool> ready{false};
    std::atomic<size_t> count{0};
    size_t rejected_groups = 0;
    std::unordered_set<std::wstring> completed;
    std::vector<RecyclePair> pairs;
    bool CanPurge() const {
        return ready.load(std::memory_order_acquire) && !pairs.empty() && pairs.size() == completed.size();
    }
};

inline DWORD PurgeRecyclePair(const RecyclePair& pair, bool& mutated) {
    if (!pair.Valid()) return ERROR_FILE_INVALID;
    // Pin the index for the entire commit. Keep it if payload deletion fails.
    receipt::File index(pair.index, DELETE, FILE_SHARE_READ);
    if (!index) return GetLastError();
    if (!pair.record.Same(index.Read())) return ERROR_FILE_INVALID;
    const DWORD removed = receipt::RemoveFile(pair.payload, pair.data, true);
    if (removed != ERROR_SUCCESS) return removed;
    mutated = true;
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(index.Get(), FileDispositionInfo, &disposition, sizeof(disposition))
        ? ERROR_SUCCESS : GetLastError();
}
} // namespace pulse::ops
