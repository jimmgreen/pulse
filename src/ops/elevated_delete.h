#pragma once
#include "elevated_transfer.h"
#include "native_recycle.h"
#include <shobjidl.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
namespace pulse::ops {
// Stable diagnostic stages; observer runs synchronously on the existing STA.
enum class DeleteStage : uint32_t {
    Policy = 1, SizePreflight, CreateItem, GetParent, BindTransfer, GetBin,
    Advise, RecycleItem, Unadvise, ConfirmMissing,
    CreateOperation = 20, QueueDelete, PerformOperations, QueryAborted,
    NativeRecycle = 30, NativeRecycleQuota = 31
};
using DeleteStageObserver = std::function<void(DeleteStage, bool, HRESULT)>;

struct DeleteHooks {
    const receipt::Version* bound_source = nullptr;
    RecyclePair* pair = nullptr;
    native_recycle::ScanProgressFn on_scan;
    std::function<void(const native_recycle::RecycleMetrics&)> on_native_metrics;
};

// A cancellation may race the committed move. Publish both outcomes.
inline bool RecordNativeRecycle(const native_recycle::NativeRecycleResult& native, bool cancelled,
                                const std::wstring& source, ShellTransferResult& result) {
    result.hr = native.hr;
    result.cancelled = native.cancelled || cancelled || result.hr == HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (result.cancelled && SUCCEEDED(result.hr)) result.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (native.mutated) result.mutated = true;
    if (FAILED(native.hr) || !native.mutated) return false;
    result.sources.push_back(source);
    if (!native.recycled_payload.empty()) result.destinations.push_back(native.recycled_payload);
    return true;
}

// STA worker only. Recycle uses ITransferSource::RecycleItem, never DeleteItem.
// Permanent deletion uses IFileOperation. Neither requests elevation or Shell UI.
// Only local fixed volumes have a Recycle Bin: on a share (\\server\share, a
// mapped drive) or a removable drive a delete is permanent, which Explorer
// confirms first. `volume_error`: the volume lookup failed (the path is not
// judged; the delete itself reports why).
bool RecycleBinAvailable(const std::wstring& path, DWORD* volume_error = nullptr);

// What the Recycle Bin of a path's volume will take. The Shell does not
// refuse what the bin cannot keep, it deletes it for good: a bin turned off
// ("Don't move files to the Recycle Bin", or by policy) or an item larger
// than the bin's maximum size. Both are checked before anything is touched.
struct RecycleBinLimits {
    bool disabled = false;   // NukeOnDelete or the NoRecycleFiles policy
    uint64_t max_bytes = 0;  // the bin's maximum size; 0 = not known
    uint64_t used_bytes = 0; // the volume's used space (nothing larger can exist)
};
RecycleBinLimits ReadRecycleBinLimits(const std::wstring& path, DWORD* volume_error = nullptr);
// Advisory snapshot only; execution must still check current recycle policy.
struct RecyclePolicy {
    bool available = false;
    DWORD volume_error = 0;
    RecycleBinLimits limits;
};
RecyclePolicy QueryRecyclePolicy(const std::wstring& path);

// A recycle the bin would turn into a permanent delete: the item is larger
// than the bin. Nothing was deleted.
constexpr HRESULT kRecycleBinTooSmall = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x7A10);
// S_OK when `path` can go to the bin; COPYENGINE_E_RECYCLE_BIN_NOT_FOUND when
// the bin is off; kRecycleBinTooSmall when it is larger than the bin. Folders
// are measured (links not entered), stopping once past the limit; a folder that
// cannot be listed fails with its Win32 error while a limit must be proven, as
// its size is unknown. `measure_folders` false: only files are judged (advisory
// preflight). An advisory caller that already probed this path can reuse its attributes.
HRESULT CheckRecycleFits(const std::wstring& path, const RecycleBinLimits& limits, std::atomic<bool>& cancel,
                         bool measure_folders = true, const WIN32_FILE_ATTRIBUTE_DATA* advisory_attributes = nullptr);
// Shell objects one recycle task reuses from item to item: the Recycle Bin,
// the transfer source of the folder last recycled from and that folder's
// volume check. Same STA thread as the deletes; release before CoUninitialize.
// Folders to tell the Shell about, keyed by lower-cased path.
using RecycledParents = std::unordered_map<std::wstring, std::wstring>;
class RecycleCache {
public:
    RecycleCache();
    ~RecycleCache();
    RecycleCache(const RecycleCache&) = delete;
    RecycleCache& operator=(const RecycleCache&) = delete;
    struct State;
    State& state() { return *state_; }
private:
    std::unique_ptr<State> state_;
};
// The Shell item of a file-system path. With `folder` (the Shell item of the
// path's parent folder) a plain name is created from it, which skips parsing
// the whole path; anything else, or a failure, parses the full path.
HRESULT CreateItemForPath(const std::wstring& path, IShellItem* folder, IShellItem** item);
ShellTransferResult DeleteWithCurrentToken(const std::vector<std::wstring>& sources,
    bool permanent, HWND owner, std::atomic<bool>& cancel, ShellTransferProgress progress = {},
    RecycleCache* cache = nullptr, DeleteStageObserver observer = {},
    const DeleteHooks* hooks = nullptr);
// Finalizes native recycle batch notifications (icon/folder refresh) and
// schedules background Recycle Bin quota compaction if any bin exceeded limits.
struct RecycleBatchQuotaSummary {
    uint64_t quota_enqueue_ms = 0;
    uint32_t queued_bins = 0, not_queued_bins = 0;
    uint64_t notify_ms = 0;          // batched Shell notifications at the end
    uint32_t notified_parents = 0;   // folders told about in that final batch
};
RecycleBatchQuotaSummary FlushRecycleCache(RecycleCache& cache);
}
