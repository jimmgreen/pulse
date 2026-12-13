// native_recycle.h - Direct NTFS/local-volume Recycle Bin move ($I v2 + $R).
//
// ITransferSource::RecycleItem walks large trees (e.g. 158k-file node_modules)
// through the Shell (~45 s) and then synchronously purges expired Recycle Bin
// items via single-threaded Shell deletion (+55 s after the folder already
// vanished from disk). Moving directly into <Drive>:\$Recycle.Bin\<SID> with
// a standard Windows v2 $I record reduces the same operation to a single fast
// FindFirstFileExW measurement (~2-3 s, live progress, instant cancel) plus an
// O(1) same-volume MoveFileExW (<1 ms), while preserving 100% Explorer and
// Pulse Undo/Restore compatibility. Excess Recycle Bin quota is compacted
// asynchronously on a low-priority background thread so the foreground delete
// never hangs after the source has already moved.
#pragma once

#include "../common/current_user_security.h"
#include "../common/path_utils.h"
#include "../common/recycle_index.h"
#include "../common/recycle_mutation_fence.h"
#include "../common/worker_thread.h"
#include "recycle_empty.h"
#include "recycle_batch.h"

#include <windows.h>
#include <sherrors.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace pulse::ops::native_recycle {

enum class FallbackReason : uint32_t {
    None = 0,
    UnsupportedPath = 1,
    InsideRecycleBin = 2,
    DifferentVolume = 3,
    NotFixedDrive = 4,
    NoUserSid = 5,
    BinNotInitialized = 6,
    ReparseOrCloudRoot = 7,
    BinIndexCreateFailed = 8,
    MoveFallback = 9
};

struct ScanProgress {
    uint64_t scanned_items = 0;
    uint64_t scanned_bytes = 0;
    bool moving = false;
};

using ScanProgressFn = std::function<void(const ScanProgress&)>;

struct RecycleMetrics {
    bool used_native = false;
    FallbackReason fallback = FallbackReason::None;
    DWORD fallback_win32_error = 0;
    uint64_t scanned_items = 0;
    uint64_t scanned_bytes = 0;
    uint64_t scan_ms = 0;
    uint64_t index_write_ms = 0;
    uint64_t move_ms = 0;
    uint64_t notify_ms = 0;
    uint64_t quota_check_ms = 0;
    uint64_t bin_used_bytes = 0;
    uint64_t bin_max_bytes = 0;
    uint32_t quota_victims_queued = 0;
    uint64_t quota_victim_bytes = 0;
};

struct NativeRecycleResult {
    bool handled = false;       // true = succeeded or definitive error; false = fall back to Shell
    HRESULT hr = S_OK;
    bool cancelled = false;
    bool mutated = false;
    bool is_directory = false;
    std::wstring recycled_payload; // $R path on success
    std::wstring bin_dir;          // X:\$Recycle.Bin\<SID>
    RecycleMetrics metrics;
};

struct QuotaCompactionEvent {
    uint64_t elapsed_ms = 0;
    uint64_t plan_ms = 0, used_bytes = 0;
    uint32_t victims_planned = 0, stale_scans = 0;
    bool used_upper_bound = false, policy_changed = false;
    uint64_t freed_bytes = 0;
    uint32_t victims_removed = 0;
    uint32_t victims_failed = 0;
    uint64_t files_deleted = 0;
    DWORD first_error = ERROR_SUCCESS;
    bool stopped = false;
};

using QuotaCompactionObserver = std::function<void(const QuotaCompactionEvent&)>;

struct QuotaIdentity {
    DWORD serial = 0, high = 0, low = 0;
    bool valid() const { return high || low; }
    bool operator==(const QuotaIdentity&) const = default;
};

struct QuotaVictim {
    std::wstring index_path;
    std::wstring payload_path;
    uint64_t size_bytes = 0;
    uint64_t deleted_ft = 0;
    FILETIME index_created{}, index_modified{};
    uint64_t index_bytes = 0;
    QuotaIdentity index_identity, payload_identity;
};

inline std::vector<QuotaVictim> PlanQuotaCompaction(const std::wstring& bin_dir, uint64_t max_bytes,
    const std::unordered_set<std::wstring>& protected_payloads_upper, uint64_t& out_used_bytes,
    bool* used_is_upper_bound = nullptr, uint64_t older_than = UINT64_MAX,
    const std::function<bool()>& keep_reading = {});

namespace detail {

constexpr DWORD kCloudOrReparseMask =
    FILE_ATTRIBUTE_REPARSE_POINT |
    FILE_ATTRIBUTE_OFFLINE |
    0x00040000u | // FILE_ATTRIBUTE_RECALL_ON_OPEN
    0x00080000u | // FILE_ATTRIBUTE_PINNED
    0x00100000u | // FILE_ATTRIBUTE_UNPINNED
    0x00400000u;  // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS

inline std::wstring NormalizePlainPath(std::wstring_view raw) {
    std::wstring plain = pulse::path::StripExtendedPathPrefix(raw);
    for (auto& ch : plain) {
        if (ch == L'/') ch = L'\\';
    }
    while (plain.size() > 3 && plain.back() == L'\\') plain.pop_back();
    return plain;
}

inline std::wstring ExtendedPath(const std::wstring& plain) {
    if (plain.starts_with(L"\\\\?\\")) return plain;
    if (plain.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + plain.substr(2);
    return L"\\\\?\\" + plain;
}

inline std::wstring UpperFold(std::wstring value) {
    for (auto& ch : value) ch = static_cast<wchar_t>(towupper(ch));
    return value;
}

inline bool IsLocalDrivePath(const std::wstring& plain) {
    return plain.size() > 3 &&
        ((plain[0] >= L'A' && plain[0] <= L'Z') || (plain[0] >= L'a' && plain[0] <= L'z')) &&
        plain[1] == L':' && plain[2] == L'\\';
}

inline bool IsInsideRecycleBinPath(const std::wstring& plain) {
    if (plain.size() < 15) return false;
    const std::wstring prefix = UpperFold(plain.substr(2, 13));
    if (prefix != L"\\$RECYCLE.BIN") return false;
    return plain.size() == 15 || plain[15] == L'\\';
}

inline std::wstring ExtractExtension(const std::wstring& plain) {
    const size_t slash = plain.find_last_of(L'\\');
    const std::wstring_view leaf = slash == std::wstring::npos
        ? std::wstring_view(plain)
        : std::wstring_view(plain).substr(slash + 1);
    const size_t dot = leaf.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= leaf.size()) return {};
    const std::wstring_view ext = leaf.substr(dot);
    if (ext.size() > 16) return {};
    for (wchar_t ch : ext) {
        if (ch == L' ' || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|')
            return {};
    }
    return std::wstring(ext);
}

inline std::wstring GenerateSixCharTag() {
    static constexpr wchar_t kAlphabet[] = L"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    static std::atomic<uint64_t> counter{0};
    uint64_t seed = 0;
    using RtlGenRandomFn = BOOLEAN(WINAPI*)(PVOID, ULONG);
    if (HMODULE advapi = GetModuleHandleW(L"advapi32.dll")) {
        if (FARPROC proc = GetProcAddress(advapi, "SystemFunction036")) {
            RtlGenRandomFn gen = nullptr;
            static_assert(sizeof(gen) == sizeof(proc));
            memcpy(&gen, &proc, sizeof(gen));
            gen(&seed, sizeof(seed));
        }
    }
    if (seed == 0) {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        seed = static_cast<uint64_t>(qpc.QuadPart) ^
            (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
            (static_cast<uint64_t>(GetCurrentThreadId()) << 16);
    }
    seed ^= ++counter * 0xBF58476D1CE4E5B9ull;
    std::wstring tag(6, L'0');
    for (size_t i = 0; i < 6; ++i) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        tag[i] = kAlphabet[(seed * 0x2545F4914F6CDD1Dull) % 36u];
    }
    return tag;
}

inline void NotifyShellPath(LONG event_id, const wchar_t* path) {
    if (!path || !*path) return;
    using ChangeNotifyFn = void(WINAPI*)(LONG, UINT, LPCVOID, LPCVOID);
    if (HMODULE shell = GetModuleHandleW(L"shell32.dll")) {
        if (FARPROC proc = GetProcAddress(shell, "SHChangeNotify")) {
            ChangeNotifyFn notify = nullptr;
            static_assert(sizeof(notify) == sizeof(proc));
            memcpy(&notify, &proc, sizeof(notify));
            notify(event_id, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, path, nullptr);
        }
    }
}

inline void NotifyShellRecycleBin() {
    HMODULE shell = GetModuleHandleW(L"shell32.dll");
    if (!shell) return;
    using GetKnownIdListFn = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PIDLIST_ABSOLUTE*);
    using ChangeNotifyFn = void(WINAPI*)(LONG, UINT, LPCVOID, LPCVOID);
    using FreeIdListFn = void(WINAPI*)(PIDLIST_ABSOLUTE);
    using UpdateIconFn = void(WINAPI*)();
    if (FARPROC get_id = GetProcAddress(shell, "SHGetKnownFolderIDList")) {
        if (FARPROC notify_proc = GetProcAddress(shell, "SHChangeNotify")) {
            if (FARPROC free_proc = GetProcAddress(shell, "ILFree")) {
                GetKnownIdListFn get_fn = nullptr;
                ChangeNotifyFn notify_fn = nullptr;
                FreeIdListFn free_fn = nullptr;
                memcpy(&get_fn, &get_id, sizeof(get_fn));
                memcpy(&notify_fn, &notify_proc, sizeof(notify_fn));
                memcpy(&free_fn, &free_proc, sizeof(free_fn));
                PIDLIST_ABSOLUTE bin = nullptr;
                if (SUCCEEDED(get_fn(FOLDERID_RecycleBinFolder, 0, nullptr, &bin)) && bin) {
                    notify_fn(SHCNE_UPDATEDIR, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, bin, nullptr);
                    free_fn(bin);
                }
            }
        }
    }
    if (FARPROC proc = GetProcAddress(shell, "SHUpdateRecycleBinIcon")) {
        UpdateIconFn update = nullptr;
        static_assert(sizeof(update) == sizeof(proc));
        memcpy(&update, &proc, sizeof(update));
        update();
    }
}

inline bool WriteAll(HANDLE handle, const BYTE* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(size - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(handle, data + offset, chunk, &written, nullptr) || written == 0)
            return false;
        offset += written;
    }
    return true;
}

inline bool DirectoryMoveAccessDeniedIsInUse(const std::wstring& ext_source, const std::wstring& plain_source) {
    // On NTFS, MoveFileExW on a directory containing an open handle returns
    // ERROR_ACCESS_DENIED rather than ERROR_SHARING_VIOLATION. Verify whether
    // the caller actually holds DELETE on the directory and FILE_DELETE_CHILD
    // on its parent so locked trees trigger in-use/Restart-Manager handling
    // instead of a spurious UAC prompt.
    HANDLE dir = CreateFileW(ext_source.c_str(), DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (dir == INVALID_HANDLE_VALUE) return false;
    CloseHandle(dir);

    const size_t slash = plain_source.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash < 2) return false;
    const std::wstring parent = slash == 2 ? plain_source.substr(0, 3) : plain_source.substr(0, slash);
    HANDLE parent_handle = CreateFileW(ExtendedPath(parent).c_str(), FILE_DELETE_CHILD,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (parent_handle == INVALID_HANDLE_VALUE) return false;
    CloseHandle(parent_handle);
    return true;
}

inline bool DeleteBatchParallel(const std::vector<std::wstring>& files, const std::atomic<bool>& stop,
                                uint64_t& deleted_files, DWORD& first_error) {
    if (files.empty()) return true;
    const unsigned workers = files.size() < 64
        ? 1u
        : (std::clamp)(std::thread::hardware_concurrency() / 2u, 2u, 4u);
    if (workers <= 1u) {
        bool ok = true;
        for (const auto& file : files) {
            if (stop.load(std::memory_order_relaxed)) return false;
            const DWORD err = pulse::recycle_empty::detail::DeleteOneFile(file);
            if (err == ERROR_SUCCESS) ++deleted_files;
            else {
                ok = false;
                if (first_error == ERROR_SUCCESS) first_error = err;
            }
        }
        return ok;
    }

    std::atomic<size_t> next{0};
    std::atomic<uint64_t> done{0};
    std::atomic<DWORD> err_out{ERROR_SUCCESS};
    std::atomic<bool> failed{false};
    auto run = [&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            if (stop.load(std::memory_order_relaxed)) break;
            const size_t idx = next.fetch_add(1, std::memory_order_relaxed);
            if (idx >= files.size()) break;
            const DWORD err = pulse::recycle_empty::detail::DeleteOneFile(files[idx]);
            if (err == ERROR_SUCCESS) {
                done.fetch_add(1, std::memory_order_relaxed);
            } else {
                failed.store(true, std::memory_order_relaxed);
                DWORD expected = ERROR_SUCCESS;
                err_out.compare_exchange_strong(expected, err);
            }
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) {
        try {
            pool.push_back(StartWorkerThread(run));
        } catch (...) {
            run();
            break;
        }
    }
    for (auto& t : pool) if (t.joinable()) t.join();
    deleted_files += done.load(std::memory_order_relaxed);
    if (const DWORD err = err_out.load(); err != ERROR_SUCCESS && first_error == ERROR_SUCCESS)
        first_error = err;
    return !failed.load() && !stop.load();
}

class QuotaHandle {
public:
    explicit QuotaHandle(HANDLE handle) : handle_(handle) {}
    ~QuotaHandle() { Close(); }
    QuotaHandle(const QuotaHandle&) = delete;
    QuotaHandle& operator=(const QuotaHandle&) = delete;
    HANDLE get() const { return handle_; }
    void Close() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE));
    }
private:
    HANDLE handle_;
};

inline QuotaIdentity IdentityOf(HANDLE handle, BY_HANDLE_FILE_INFORMATION* found = nullptr) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &info)) return {};
    if (found) *found = info;
    return {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
}

inline QuotaIdentity SnapshotQuotaIdentity(const std::wstring& path) {
    QuotaHandle handle(CreateFileW(ExtendedPath(path).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return IdentityOf(handle.get());
}

inline bool DeleteBoundQuotaEntry(HANDLE handle, DWORD attrs, DWORD& first_error) {
    FILE_BASIC_INFO basic{};
    const bool readonly = (attrs & FILE_ATTRIBUTE_READONLY) != 0;
    if (readonly) {
        basic.FileAttributes = attrs & ~FILE_ATTRIBUTE_READONLY;
        if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic))) {
            if (first_error == ERROR_SUCCESS) first_error = GetLastError();
            return false;
        }
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition))) return true;
    if (first_error == ERROR_SUCCESS) first_error = GetLastError();
    if (readonly) {
        basic.FileAttributes = attrs;
        SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic));
    }
    return false;
}

// Deletes one recycled $R payload (file or arbitrarily deep directory tree)
// in bounded memory chunks, removing its $I record ONLY after the payload is
// completely gone so interrupted compaction never leaves hidden orphan data.
inline bool PurgeOneVictim(const QuotaVictim& victim, const std::atomic<bool>& stop,
                           uint64_t& files_deleted, DWORD& first_error,
                           const std::function<bool()>& still_current = {}) {
    if (stop.load() || (still_current && !still_current())) return false;
    const std::wstring ext_payload = ExtendedPath(victim.payload_path);
    const std::wstring ext_index = ExtendedPath(victim.index_path);
    // DELETE without FILE_SHARE_DELETE pins each object against a path-based
    // restore (including the shell host). If restore got there first, or
    // either pathname was reused, the old plan cannot touch the replacement.
    constexpr DWORD access = DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES;
    constexpr DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    QuotaHandle payload(CreateFileW(ext_payload.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr));
    QuotaHandle index_handle(CreateFileW(ext_index.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING, flags, nullptr));
    BY_HANDLE_FILE_INFORMATION index{}, root{};
    pulse::recycle::IndexRecord record;
    if (!victim.payload_identity.valid() || IdentityOf(payload.get(), &root) != victim.payload_identity ||
        !victim.index_identity.valid() || IdentityOf(index_handle.get(), &index) != victim.index_identity ||
        (index.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        ((static_cast<uint64_t>(index.nFileSizeHigh) << 32) | index.nFileSizeLow) != victim.index_bytes ||
        CompareFileTime(&index.ftCreationTime, &victim.index_created) != 0 ||
        CompareFileTime(&index.ftLastWriteTime, &victim.index_modified) != 0 ||
        !pulse::recycle::ReadIndex(ext_index, record) || record.size != victim.size_bytes ||
        ((static_cast<uint64_t>(record.deleted.dwHighDateTime) << 32) | record.deleted.dwLowDateTime) != victim.deleted_ft) {
        if (first_error == ERROR_SUCCESS) first_error = ERROR_FILE_INVALID;
        return false;
    }
    if (stop.load() || (still_current && !still_current())) return false;

    bool ok = true;
    const bool folder = (root.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (folder && !(root.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<std::wstring> pending{ext_payload};
        std::vector<std::wstring> folders{ext_payload};
        std::vector<std::wstring> file_batch;
        file_batch.reserve(4096);
        constexpr size_t kBatchLimit = 4096;
        while (!pending.empty() && !stop.load(std::memory_order_relaxed)) {
            const std::wstring dir = std::move(pending.back());
            pending.pop_back();
            WIN32_FIND_DATAW data{};
            HANDLE find = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &data,
                                           FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (find == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    ok = false;
                    if (first_error == ERROR_SUCCESS) first_error = err;
                }
                continue;
            }
            struct Close { HANDLE h; ~Close() { FindClose(h); } } close{find};
            do {
                if (stop.load(std::memory_order_relaxed)) break;
                if (pulse::recycle_empty::detail::IsDots(data.cFileName)) continue;
                std::wstring child = dir + L"\\" + data.cFileName;
                if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    folders.push_back(child);
                    if (!(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                        pending.push_back(std::move(child));
                } else {
                    file_batch.push_back(std::move(child));
                    if (file_batch.size() >= kBatchLimit) {
                        if (!DeleteBatchParallel(file_batch, stop, files_deleted, first_error)) ok = false;
                        file_batch.clear();
                    }
                }
            } while (FindNextFileW(find, &data));
        }
        if (!file_batch.empty() && !stop.load(std::memory_order_relaxed)) {
            if (!DeleteBatchParallel(file_batch, stop, files_deleted, first_error)) ok = false;
            file_batch.clear();
        }
        if (ok && !stop.load(std::memory_order_relaxed)) {
            for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
                if (stop.load(std::memory_order_relaxed)) { ok = false; break; }
                if (*it == ext_payload) continue; // remove the pinned root by handle below
                const DWORD err = pulse::recycle_empty::detail::RemoveOneFolder(*it);
                if (err != ERROR_SUCCESS) {
                    ok = false;
                    if (first_error == ERROR_SUCCESS) first_error = err;
                }
            }
        }
    }

    if (!ok || stop.load(std::memory_order_relaxed) ||
        !DeleteBoundQuotaEntry(payload.get(), root.dwFileAttributes, first_error)) return false;
    payload.Close();
    if (GetFileAttributesW(ext_payload.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD missing = GetLastError();
    if (missing != ERROR_FILE_NOT_FOUND && missing != ERROR_PATH_NOT_FOUND) return false;
    if (!folder) ++files_deleted;
    return DeleteBoundQuotaEntry(index_handle.get(), index.dwFileAttributes, first_error);
}

using QuotaProtection = std::shared_ptr<const std::unordered_set<std::wstring>>;

struct QuotaJob {
    std::wstring bin;
    QuotaIdentity directory_identity;
    uint64_t max_bytes = 0, cutoff = 0;
    std::vector<QuotaProtection> protected_batches;
    std::function<bool()> policy_ok;
    uint64_t policy_epoch = 0, insertion_epoch = 0;
};

class BackgroundQuotaCompactor {
public:
    explicit BackgroundQuotaCompactor(bool notify_shell = true) : notify_shell_(notify_shell) {}
    static BackgroundQuotaCompactor& Instance() {
        static BackgroundQuotaCompactor instance;
        return instance;
    }

    void SetEnabled(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled_.exchange(enabled) != enabled) ++policy_epoch_;
        if (!enabled) queue_.clear();
    }

    bool IsEnabled() const { return enabled_.load(); }

    void SetObserver(QuotaCompactionObserver observer) {
        std::lock_guard<std::mutex> lock(mutex_);
        observer_ = std::move(observer);
    }

    bool Enqueue(QuotaJob job) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || shutting_down_) return false;
        job.policy_epoch = policy_epoch_.load();
        const auto merge_refs = [](auto& dst, const auto& src) {
            for (const auto& ref : src) {
                if (std::find(dst.begin(), dst.end(), ref) != dst.end()) continue;
                if (dst.size() >= 32) return false;
                dst.push_back(ref);
            }
            return true;
        };
        if (active_ && active_->directory_identity == job.directory_identity && active_->bin == job.bin) {
            job.cutoff = (std::min)(job.cutoff, active_->cutoff);
            if (!merge_refs(job.protected_batches, active_->protected_batches)) return false;
        }
        for (auto& queued : queue_) {
            if (queued.directory_identity == job.directory_identity && queued.bin == job.bin &&
                queued.max_bytes == job.max_bytes && queued.policy_epoch == job.policy_epoch) {
                // Retain the older safety horizon, and both batches' protected
                // names. Coalescing must never increase eligibility for purge.
                queued.cutoff = (std::min)(queued.cutoff, job.cutoff);
                queued.insertion_epoch = (std::max)(queued.insertion_epoch, job.insertion_epoch);
                if (!merge_refs(queued.protected_batches, job.protected_batches)) {
                    // Never leave an earlier request with only part of the protection.
                    queued.policy_epoch = 0;
                    return false;
                }
                return true;
            }
        }
        if (queue_.size() >= 32) return false; // quota maintenance is optional, never block the delete
        queue_.push_back(std::move(job));
        if (!worker_.joinable()) {
            stop_.store(false);
            try {
                worker_ = StartWorkerThread([this] { WorkerLoop(); });
            } catch (...) {
                queue_.clear();
                return false;
            }
        }
        cv_.notify_one();
        return true;
    }

    void Shutdown() {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shutting_down_ = true;
            enabled_ = false;
            ++policy_epoch_;
            stop_.store(true);
            queue_.clear();
            to_join = std::move(worker_);
        }
        cv_.notify_all();
        if (to_join.joinable()) to_join.join();
    }

    ~BackgroundQuotaCompactor() { Shutdown(); }

private:
    void Work(const QuotaJob& job, QuotaCompactionEvent& ev) {
        const auto enabled = [&] {
            return !stop_.load() && enabled_.load() && policy_epoch_.load() == job.policy_epoch &&
                   pulse::recycle::bin_insertions.load() == job.insertion_epoch;
        };
        if (!enabled()) { ev.stopped = true; return; }
        // Work on the captured volume GUID path, not whatever a drive letter
        // happens to resolve to when the worker wakes.
        QuotaHandle pinned(CreateFileW(job.bin.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION bin_info{};
        if (IdentityOf(pinned.get(), &bin_info) != job.directory_identity ||
            (bin_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
            ev.first_error = ERROR_FILE_INVALID;
            return;
        }
        if (job.policy_ok && !job.policy_ok()) { ev.policy_changed = true; return; }
        std::unordered_set<std::wstring> protected_paths;
        for (const auto& batch : job.protected_batches)
            for (const auto& path : *batch) {
                if (!enabled()) { ev.stopped = true; return; }
                const auto leaf = path.find_last_of(L"\\/");
                if (leaf != std::wstring::npos)
                    protected_paths.insert(UpperFold(job.bin + L"\\" + path.substr(leaf + 1)));
            }
        // A new recycle or restore during the scan invalidates it. Retry a
        // bounded number of times and leave excess temporarily rather than
        // keeping foreground file operations or Undo waiting for this worker.
        for (int attempt = 0; attempt < 3 && enabled(); ++attempt) {
            const auto revision = pulse::recycle::CaptureQuotaRevision();
            if (!revision) {
                ++ev.stale_scans;
                Sleep(60);
                continue;
            }
            const auto current = [&] { return enabled() && pulse::recycle::QuotaRevisionStillCurrent(*revision); };
            const auto start = GetTickCount64();
            auto victims = PlanQuotaCompaction(job.bin, job.max_bytes, protected_paths,
                                               ev.used_bytes, &ev.used_upper_bound, job.cutoff, current);
            ev.plan_ms += GetTickCount64() - start;
            ev.victims_planned = static_cast<uint32_t>(victims.size());
            if (!current()) { ++ev.stale_scans; continue; }
            if (!victims.empty() && job.policy_ok && !job.policy_ok()) { ev.policy_changed = true; return; }
            for (const auto& victim : victims) {
                if (!current()) break;
                if (PurgeOneVictim(victim, stop_, ev.files_deleted, ev.first_error, current)) {
                    ++ev.victims_removed;
                    ev.freed_bytes += (std::min)(victim.size_bytes, UINT64_MAX - ev.freed_bytes);
                } else if (current()) {
                    ++ev.victims_failed;
                }
            }
            if (current()) return;
            ++ev.stale_scans;
        }
        ev.stopped = true;
    }

    void WorkerLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_.load() || !queue_.empty(); });
                if (stop_.load()) break;
                active_.emplace(std::move(queue_.front()));
                queue_.pop_front();
            }
            const auto started = GetTickCount64();
            QuotaCompactionEvent ev;
            try { Work(*active_, ev); } catch (...) {
                if (ev.first_error == ERROR_SUCCESS) ev.first_error = ERROR_OUTOFMEMORY;
                ev.stopped = true;
            }
            ev.elapsed_ms = GetTickCount64() - started;
            if (notify_shell_ && ev.victims_removed) NotifyShellRecycleBin();
            QuotaCompactionObserver observer;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                observer = observer_;
                active_.reset();
            }
            if (observer) { try { observer(ev); } catch (...) {} }
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<QuotaJob> queue_;
    std::optional<QuotaJob> active_; // immutable while the worker owns it
    std::thread worker_;
    std::atomic<bool> stop_{false}, enabled_{false};
    std::atomic<uint64_t> policy_epoch_{0};
    bool shutting_down_ = false;
    const bool notify_shell_;
    QuotaCompactionObserver observer_;
};

} // namespace detail

inline void EnableBackgroundQuotaCompaction(bool enabled) {
    detail::BackgroundQuotaCompactor::Instance().SetEnabled(enabled);
}

inline void SetQuotaCompactionObserver(QuotaCompactionObserver observer) {
    detail::BackgroundQuotaCompactor::Instance().SetObserver(std::move(observer));
}

inline void ShutdownBackgroundQuotaCompaction() {
    detail::BackgroundQuotaCompactor::Instance().Shutdown();
}

// Builds a standard Windows Vista+/10/11 v2 $I index file compatible with
// Explorer and pulse::recycle::ParseIndex / RestoreSelectedRecyclePayload.
inline std::vector<BYTE> BuildIndexV2(std::wstring_view original_path, uint64_t size_bytes,
                                      FILETIME deleted_utc) {
    const std::wstring plain = detail::NormalizePlainPath(original_path);
    if (plain.empty() || plain.size() + 1 > pulse::recycle::kMaxPathUnits) return {};
    if (!pulse::recycle::SupportedAbsolutePath(plain)) return {};
    const uint32_t units = static_cast<uint32_t>(plain.size() + 1);
    std::vector<BYTE> out(28 + static_cast<size_t>(units) * 2, 0);
    const auto put_le = [&](size_t offset, uint64_t value, size_t count) {
        for (size_t i = 0; i < count; ++i)
            out[offset + i] = static_cast<BYTE>((value >> (8 * i)) & 0xFFu);
    };
    put_le(0, 2u, 8);
    put_le(8, size_bytes, 8);
    put_le(16, deleted_utc.dwLowDateTime, 4);
    put_le(20, deleted_utc.dwHighDateTime, 4);
    put_le(24, units, 4);
    for (size_t i = 0; i < plain.size(); ++i) {
        const uint16_t ch = static_cast<uint16_t>(plain[i]);
        out[28 + i * 2] = static_cast<BYTE>(ch & 0xFFu);
        out[28 + i * 2 + 1] = static_cast<BYTE>((ch >> 8) & 0xFFu);
    }
    return out;
}

// Fast single-pass directory measurement using FindFirstFileExW(FindExInfoBasic,
// LARGE_FETCH). Stops immediately on cancellation or once bytes exceed `limit`
// (when limit > 0), and emits throttled ScanProgress callbacks (~50 ms).
// With a limit, a folder that cannot be listed fails the measurement with its
// Win32 error (so does a listing that ends early): its size is unknown, so the
// limit cannot be shown to hold and the bin quota is never passed on a partial
// count. A folder that vanished
// during the walk holds nothing and is skipped.
inline HRESULT MeasureFolderFast(const std::wstring& plain_folder, uint64_t limit_bytes,
                                 std::atomic<bool>& cancel, uint64_t& out_items,
                                 uint64_t& out_bytes, const ScanProgressFn& on_progress = {}) {
    out_items = 0;
    out_bytes = 0;
    std::vector<std::wstring> pending{detail::ExtendedPath(plain_folder)};
    ULONGLONG last_report = 0;
    uint64_t since_check = 0;
    while (!pending.empty()) {
        if (cancel.load(std::memory_order_relaxed)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        const std::wstring current = std::move(pending.back());
        pending.pop_back();
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW((current + L"\\*").c_str(), FindExInfoBasic, &data,
                                       FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (limit_bytes == 0 || err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) continue;
            return HRESULT_FROM_WIN32(err != ERROR_SUCCESS ? err : ERROR_ACCESS_DENIED);
        }
        struct Close { HANDLE h; ~Close() { FindClose(h); } } close{find};
        do {
            if ((++since_check & 255u) == 0) {
                if (cancel.load(std::memory_order_relaxed)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
                if (on_progress) {
                    const ULONGLONG now = GetTickCount64();
                    if (now - last_report >= 50) {
                        last_report = now;
                        on_progress({out_items, out_bytes, false});
                    }
                }
            }
            if (pulse::recycle_empty::detail::IsDots(data.cFileName)) continue;
            ++out_items;
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    pending.push_back(current + L"\\" + data.cFileName);
            } else {
                const uint64_t sz = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
                out_bytes = sz > UINT64_MAX - out_bytes ? UINT64_MAX : out_bytes + sz;
                if (limit_bytes > 0 && out_bytes > limit_bytes)
                    return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x7A10); // kRecycleBinTooSmall
            }
        } while (FindNextFileW(find, &data));
        // A listing cut short is a partial count, the same as one never started.
        if (limit_bytes > 0) {
            const DWORD next_error = GetLastError();
            if (next_error != ERROR_NO_MORE_FILES)
                return HRESULT_FROM_WIN32(next_error != ERROR_SUCCESS ? next_error : ERROR_ACCESS_DENIED);
        }
    }
    if (cancel.load(std::memory_order_relaxed)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (on_progress) on_progress({out_items, out_bytes, true});
    return S_OK;
}

// Count validated index records first. Including orphans gives a conservative
// upper bound: when even that fits, there cannot be a quota victim. Only an
// over-limit sample needs a second pass to establish which payloads still exist.
inline std::vector<QuotaVictim> PlanQuotaCompaction(const std::wstring& bin_dir, uint64_t max_bytes,
                                                    const std::unordered_set<std::wstring>& protected_payloads_upper,
                                                    uint64_t& out_used_bytes, bool* used_is_upper_bound,
                                                    uint64_t older_than, const std::function<bool()>& keep_reading) {
    out_used_bytes = 0;
    if (used_is_upper_bound) *used_is_upper_bound = false;
    if (bin_dir.empty() || max_bytes == 0) return {};
    WIN32_FIND_DATAW data{};
    const std::wstring ext_bin = detail::ExtendedPath(bin_dir);
    HANDLE find = FindFirstFileExW((ext_bin + L"\\$I*").c_str(), FindExInfoBasic, &data,
                                   FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return {};
    struct Close { HANDLE h; ~Close() { FindClose(h); } } close{find};

    struct IndexSample {
        std::wstring name;
        uint64_t size, deleted_ft, index_bytes;
        FILETIME index_created, index_modified;
    };
    const auto add_bytes = [](uint64_t a, uint64_t b) {
        return a + (std::min)(b, UINT64_MAX - a);
    };
    std::vector<IndexSample> records;
    uint64_t upper_bound = 0;
    do {
        if (keep_reading && !keep_reading()) return {};
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const std::wstring_view name = data.cFileName;
        if (name.size() < 3 || name[0] != L'$' || (name[1] != L'I' && name[1] != L'i')) continue;
        pulse::recycle::IndexRecord rec;
        if (!pulse::recycle::ReadIndex(ext_bin + L"\\" + data.cFileName, rec)) continue;
        upper_bound = add_bytes(upper_bound, rec.size);
        const uint64_t ft = (static_cast<uint64_t>(rec.deleted.dwHighDateTime) << 32) | rec.deleted.dwLowDateTime;
        records.push_back({std::wstring(name), rec.size, ft,
            (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow,
            data.ftCreationTime, data.ftLastWriteTime});
    } while (FindNextFileW(find, &data));

    // Do not act on a directory enumeration that failed partway through.
    if (GetLastError() != ERROR_NO_MORE_FILES) return {};
    if (upper_bound <= max_bytes) {
        out_used_bytes = upper_bound;
        if (used_is_upper_bound) *used_is_upper_bound = true;
        return {};
    }

    std::vector<QuotaVictim> candidates;
    for (auto& rec : records) {
        if (keep_reading && !keep_reading()) return {};
        std::wstring r_name = rec.name;
        r_name[1] = L'R';
        if (GetFileAttributesW((ext_bin + L"\\" + r_name).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        out_used_bytes = add_bytes(out_used_bytes, rec.size);
        std::wstring r_path = bin_dir + L"\\" + r_name;
        const auto created = (static_cast<uint64_t>(rec.index_created.dwHighDateTime) << 32) |
                             rec.index_created.dwLowDateTime;
        if (rec.deleted_ft >= older_than || created >= older_than ||
            protected_payloads_upper.contains(detail::UpperFold(r_path))) continue;
        candidates.push_back({bin_dir + L"\\" + rec.name, std::move(r_path), rec.size, rec.deleted_ft,
                              rec.index_created, rec.index_modified, rec.index_bytes});
    }
    if (out_used_bytes <= max_bytes) return {};
    std::sort(candidates.begin(), candidates.end(), [](const QuotaVictim& a, const QuotaVictim& b) {
        return a.deleted_ft < b.deleted_ft;
    });
    uint64_t excess = out_used_bytes - max_bytes;
    std::vector<QuotaVictim> victims;
    uint64_t planned = 0;
    for (auto& c : candidates) {
        if (keep_reading && !keep_reading()) return {};
        if (planned >= excess) break;
        c.index_identity = detail::SnapshotQuotaIdentity(c.index_path);
        c.payload_identity = detail::SnapshotQuotaIdentity(c.payload_path);
        if (!c.index_identity.valid() || !c.payload_identity.valid()) return {};
        planned = add_bytes(planned, c.size_bytes);
        victims.push_back(std::move(c));
    }
    return victims;
}

inline uint64_t QuotaClock() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

// Capture only the bin identity on the caller. No enumeration or quota
// planning happens until the background worker receives the job.
inline bool ScheduleQuotaCompactionOwned(const std::wstring& bin_dir, uint64_t max_bytes, uint64_t batch_started,
    detail::QuotaProtection protected_paths, std::function<bool()> policy_ok = {},
    detail::BackgroundQuotaCompactor& worker = detail::BackgroundQuotaCompactor::Instance()) {
    if (bin_dir.empty() || !max_bytes || !worker.IsEnabled()) return false;
    try {
        detail::QuotaHandle directory(CreateFileW(detail::ExtendedPath(bin_dir).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        const auto id = detail::IdentityOf(directory.get(), &info);
        if (!id.valid() ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
            return false;
        const DWORD needed = GetFinalPathNameByHandleW(directory.get(), nullptr, 0, VOLUME_NAME_GUID);
        if (!needed || needed > 32768) return false;
        std::wstring canonical(needed, L'\0');
        const DWORD length = GetFinalPathNameByHandleW(directory.get(), canonical.data(), needed, VOLUME_NAME_GUID);
        if (!length || length >= needed) return false;
        canonical.resize(length);
        // Preserve consecutive recycles and the ordinary immediate Undo
        // window. If all remaining items are recent, leave quota temporarily
        // exceeded; only a fresh recycle request may reconsider them.
        constexpr uint64_t grace = 30ull * 10000000;
        const auto cutoff = batch_started > grace ? batch_started - grace : 0;
        if (QuotaClock() < batch_started) return false;
        detail::QuotaJob job{canonical, id, max_bytes, cutoff, {}, std::move(policy_ok)};
        job.insertion_epoch = pulse::recycle::bin_insertions.load();
        if (protected_paths && !protected_paths->empty()) job.protected_batches.push_back(std::move(protected_paths));
        return worker.Enqueue(std::move(job));
    } catch (...) { return false; }
}

inline bool ScheduleQuotaCompaction(const std::wstring& bin_dir, uint64_t max_bytes, uint64_t batch_started,
    const std::unordered_set<std::wstring>& protected_paths, std::function<bool()> policy_ok = {},
    detail::BackgroundQuotaCompactor& worker = detail::BackgroundQuotaCompactor::Instance()) {
    try {
        auto owned = std::make_shared<const std::unordered_set<std::wstring>>(protected_paths);
        return ScheduleQuotaCompactionOwned(bin_dir, max_bytes, batch_started, std::move(owned), std::move(policy_ok), worker);
    } catch (...) { return false; }
}

// Attempts a direct same-volume Recycle Bin move for `source` into `bin_dir_override`
// (empty = current user's <Drive>:\$Recycle.Bin\<SID>).
// Returns result.handled = false when the caller should fall back to Shell RecycleItem.
inline NativeRecycleResult RecycleItemNative(const std::wstring& source, uint64_t max_bytes,
                                             std::atomic<bool>& cancel,
                                             const ScanProgressFn& on_progress = {},
                                             bool emit_shell_notify = true,
                                             const std::wstring& bin_dir_override = {},
                                             const std::wstring& cached_bin_dir = {},
                                             const receipt::Version* expected = nullptr,
                                             RecyclePair* pair = nullptr) {
    NativeRecycleResult out;
    out.metrics.bin_max_bytes = max_bytes;
    if (cancel.load()) {
        out.handled = true;
        out.cancelled = true;
        out.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        return out;
    }

    const std::wstring plain = detail::NormalizePlainPath(source);
    if (!detail::IsLocalDrivePath(plain)) {
        out.metrics.fallback = FallbackReason::UnsupportedPath;
        return out;
    }
    if (bin_dir_override.empty() && detail::IsInsideRecycleBinPath(plain)) {
        out.metrics.fallback = FallbackReason::InsideRecycleBin;
        return out;
    }

    const std::wstring ext_source = detail::ExtendedPath(plain);
    WIN32_FILE_ATTRIBUTE_DATA root_info{};
    if (!GetFileAttributesExW(ext_source.c_str(), GetFileExInfoStandard, &root_info)) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            out.handled = true;
            out.hr = HRESULT_FROM_WIN32(err);
            return out;
        }
        out.metrics.fallback = FallbackReason::UnsupportedPath;
        out.metrics.fallback_win32_error = err;
        return out;
    }

    if ((root_info.dwFileAttributes & detail::kCloudOrReparseMask) != 0) {
        out.metrics.fallback = FallbackReason::ReparseOrCloudRoot;
        return out;
    }

    std::wstring bin_dir = bin_dir_override;
    if (bin_dir.empty()) {
        const std::wstring drive_root = plain.substr(0, 3);
        if (!cached_bin_dir.empty() &&
            cached_bin_dir.size() >= 3 &&
            towupper(cached_bin_dir[0]) == towupper(drive_root[0])) {
            bin_dir = cached_bin_dir;
        } else {
            wchar_t vol_root[MAX_PATH]{};
            if (!GetVolumePathNameW(ext_source.c_str(), vol_root, MAX_PATH)) {
                out.metrics.fallback = FallbackReason::DifferentVolume;
                out.metrics.fallback_win32_error = GetLastError();
                return out;
            }
            const std::wstring vol_plain = pulse::path::StripExtendedPathPrefix(vol_root);
            if (vol_plain.size() != 3 || towupper(vol_plain[0]) != towupper(drive_root[0]) ||
                vol_plain[1] != L':' || vol_plain[2] != L'\\') {
                out.metrics.fallback = FallbackReason::DifferentVolume;
                return out;
            }
            if (GetDriveTypeW(drive_root.c_str()) != DRIVE_FIXED) {
                out.metrics.fallback = FallbackReason::NotFixedDrive;
                return out;
            }
            const std::wstring sid = pulse::CurrentUserSidString();
            if (sid.empty()) {
                out.metrics.fallback = FallbackReason::NoUserSid;
                return out;
            }
            bin_dir = drive_root + L"$Recycle.Bin\\" + sid;
        }
        const DWORD bin_attrs = GetFileAttributesW(detail::ExtendedPath(bin_dir).c_str());
        if (bin_attrs == INVALID_FILE_ATTRIBUTES || !(bin_attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            out.metrics.fallback = FallbackReason::BinNotInitialized;
            out.metrics.fallback_win32_error = bin_attrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_DIRECTORY;
            return out;
        }
    }
    out.bin_dir = bin_dir;
    out.is_directory = (root_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

    // 1. Single-pass measurement + quota limit check (zero mutation on failure/cancel).
    const ULONGLONG scan_start = GetTickCount64();
    uint64_t item_bytes = 0;
    uint64_t item_count = 1;
    if (out.is_directory) {
        const HRESULT measure_hr = MeasureFolderFast(plain, max_bytes, cancel, item_count, item_bytes, on_progress);
        out.metrics.scan_ms = GetTickCount64() - scan_start;
        out.metrics.scanned_items = item_count;
        out.metrics.scanned_bytes = item_bytes;
        if (FAILED(measure_hr)) {
            out.handled = true;
            out.hr = measure_hr;
            out.cancelled = (measure_hr == HRESULT_FROM_WIN32(ERROR_CANCELLED));
            out.metrics.used_native = true;
            return out;
        }
    } else {
        item_bytes = (static_cast<uint64_t>(root_info.nFileSizeHigh) << 32) | root_info.nFileSizeLow;
        out.metrics.scanned_items = 1;
        out.metrics.scanned_bytes = item_bytes;
        if (max_bytes > 0 && item_bytes > max_bytes) {
            out.handled = true;
            out.hr = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x7A10); // kRecycleBinTooSmall
            out.metrics.used_native = true;
            return out;
        }
    }

    if (cancel.load()) {
        out.handled = true;
        out.cancelled = true;
        out.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        out.metrics.used_native = true;
        return out;
    }

    // A duplicate may have been renamed since the final content comparison.
    // Commit via the same handle we check, never a second lookup by name.
    std::optional<receipt::File> bound;
    if (expected) {
        bound.emplace(source, DELETE, FILE_SHARE_READ);
        if (!*bound || !expected->Same(bound->Read())) {
            out.handled = true;
            out.hr = HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            return out;
        }
    }

    // 2. Atomically reserve $I v2 index and write metadata.
    const pulse::recycle::BinMutation mutation(true);
    const ULONGLONG idx_start = GetTickCount64();
    FILETIME deleted_utc{};
    GetSystemTimeAsFileTime(&deleted_utc);
    const std::vector<BYTE> index_bytes = BuildIndexV2(plain, item_bytes, deleted_utc);
    if (index_bytes.empty()) {
        out.metrics.fallback = FallbackReason::UnsupportedPath;
        return out;
    }

    const std::wstring ext = detail::ExtractExtension(plain);
    std::wstring i_path, r_path, ext_i_path, ext_r_path;
    HANDLE i_handle = INVALID_HANDLE_VALUE;
    DWORD last_create_err = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const std::wstring tag = detail::GenerateSixCharTag();
        i_path = bin_dir + L"\\$I" + tag + ext;
        r_path = bin_dir + L"\\$R" + tag + ext;
        ext_i_path = detail::ExtendedPath(i_path);
        ext_r_path = detail::ExtendedPath(r_path);
        if (GetFileAttributesW(ext_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        i_handle = CreateFileW(ext_i_path.c_str(), GENERIC_WRITE | (pair ? FILE_READ_ATTRIBUTES : 0), 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (i_handle != INVALID_HANDLE_VALUE) break;
        last_create_err = GetLastError();
        if (last_create_err == ERROR_FILE_EXISTS || last_create_err == ERROR_ALREADY_EXISTS) continue;
        break;
    }
    if (i_handle == INVALID_HANDLE_VALUE) {
        out.metrics.fallback = FallbackReason::BinIndexCreateFailed;
        out.metrics.fallback_win32_error = last_create_err;
        return out;
    }
    // The record must reach the disk before the rename makes $R visible: the
    // rename is journaled metadata and can outlive a power loss that drops the
    // cached $I data, leaving a payload the bin can neither show nor restore.
    // About 1.3 ms per item on a SATA SSD; a failed flush falls back untouched.
    const bool wrote = detail::WriteAll(i_handle, index_bytes.data(), index_bytes.size()) &&
                       FlushFileBuffers(i_handle);
    const DWORD write_err = wrote ? ERROR_SUCCESS : GetLastError();
    const auto written_index = pair && wrote ? receipt::File::FromHandle(i_handle) : receipt::Version{};
    CloseHandle(i_handle);
    out.metrics.index_write_ms = GetTickCount64() - idx_start;
    if (!wrote) {
        DeleteFileW(ext_i_path.c_str());
        out.metrics.fallback = FallbackReason::BinIndexCreateFailed;
        out.metrics.fallback_win32_error = write_err;
        return out;
    }

    // 3. O(1) atomic same-volume rename into $R.
    const ULONGLONG move_start = GetTickCount64();
    BOOL moved = FALSE;
    if (cancel.load()) {
        DeleteFileW(ext_i_path.c_str());
        out.handled = out.cancelled = true;
        out.hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        return out;
    }
    if (bound) {
        const auto bytes = static_cast<DWORD>(ext_r_path.size() * sizeof(wchar_t));
        std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + bytes);
        auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
        rename->FileNameLength = bytes;
        memcpy(rename->FileName, ext_r_path.data(), bytes);
        moved = SetFileInformationByHandle(bound->Get(), FileRenameInfo, rename, static_cast<DWORD>(storage.size()));
    } else moved = MoveFileExW(ext_source.c_str(), ext_r_path.c_str(), 0);
    const DWORD move_err = moved ? ERROR_SUCCESS : GetLastError();
    out.metrics.move_ms = GetTickCount64() - move_start;

    if (!moved) {
        DeleteFileW(ext_i_path.c_str());
        if (move_err == ERROR_NOT_SAME_DEVICE || move_err == ERROR_INVALID_PARAMETER) {
            out.metrics.fallback = FallbackReason::MoveFallback;
            out.metrics.fallback_win32_error = move_err;
            return out;
        }
        out.handled = true;
        out.metrics.used_native = true;
        if (out.is_directory && move_err == ERROR_ACCESS_DENIED &&
            detail::DirectoryMoveAccessDeniedIsInUse(ext_source, plain)) {
            out.hr = HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
        } else {
            out.hr = HRESULT_FROM_WIN32(move_err);
        }
        return out;
    }

    // 4. Success: emit lightweight non-blocking Shell notifications.
    out.handled = true;
    out.mutated = true;
    out.hr = S_OK;
    out.recycled_payload = r_path;
    if (pair && bound && written_index.Valid()) {
        const auto index = receipt::Read(i_path);
        if (index.volume == written_index.volume && index.high == written_index.high &&
            index.low == written_index.low && index.created == written_index.created && index.bytes == written_index.bytes)
            *pair = {source, r_path, i_path, bound->Read(), index};
    }
    bound.reset();
    out.metrics.used_native = true;

    if (emit_shell_notify) {
        const ULONGLONG notify_start = GetTickCount64();
        detail::NotifyShellPath(out.is_directory ? SHCNE_RMDIR : SHCNE_DELETE, plain.c_str());
        detail::NotifyShellPath(out.is_directory ? SHCNE_MKDIR : SHCNE_CREATE, r_path.c_str());
        out.metrics.notify_ms = GetTickCount64() - notify_start;
    }
    return out;
}

} // namespace pulse::ops::native_recycle
